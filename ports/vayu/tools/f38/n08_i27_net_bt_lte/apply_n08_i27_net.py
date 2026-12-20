#!/usr/bin/env python3
"""
apply_n08_i27_net.py -- Idempotent Round f38 port for HakiOS iOS 27 (xnu-12377, vayu / SM8150):
  1. USB self-heal (f37b): vayu_usb_stable=1, usb_idle_ms=5 (plugged), usb_unplugged_ms=200
     strictly gated on !usb_vbus_present() (PM8150B 0x213:0x10 bit 4 == 0 via hakios_spmi_peek),
     vayu_usbnet_ecm_is_configured() + addressed check in usb_recovery_poll(), xnu-12377 WB DMA.
  2. Wi-Fi roaming (f37b) + AWDL (awdl0): vayu_wifi_roam_fix=1, vayu_wifi_reconn=1, vayu_wifi_ps=1,
     vayu_wifi_out_save=1, vayu_wifi_poll_idle_ms=20, and new xnu-12377 vayu_wifi_awdl.{h,c}
     (uses vayu_display_is_off(), <sys/vayu_dma_compat.h>, weak HakiosWLANAWDLStart/Stop).
  3. Bluetooth + AirDrop (iOS 27): vayu_bt_ble_fix=1 (0xfce9 + ext adv 0x2036..0x2042 refused with
     status 0x01 forcing legacy LE Continuity path, 64KB kctl, ENOBUFS backpressure, H4-safe
     inject, 1ms RX poll, 64B TX chunk, session reconnect cleanup) + vayu_bt_vsc_truth + umbrella.
  4. LTE Mobile Data (vayu_cell27=1 + vayu_i27_f38=1): vayu_ipa_tx_nopad=1, vayu_ipa_ap_wan_route=1,
     self-contained vayu_ipa_dl_fix5=2 receiver, vayu_gsi_mainline=1, vayu_ipa_uc_skip=1,
     vayu_cell_wda_dl_agg=0, vayu_cell_roam_fix=1 (WDS 0x22 auto-reconnect + DATA_FAILED recovery
     + CS reattach), vayu_cell_lte_pref=1, vayu_cell_signal_fix=1, vayu_cell_net_reassert_default(),
     vayu_ipa_idle_ms=20 & glink idle backoff (90s warmup, 10ms/25ms via vayu_display_is_off()).

ALL changes are strictly opt-in behind default-off (=0) boot-args:
  - Umbrella: vayu_i27_f38=1 (default 0; every sub-flag individually overridable with =0 or =N).
  - Without vayu_i27_f38=1 and without individual flags, default behavior is unchanged.

Supports both:
  - flat layout (e.g. a copy of ctx/i27_k/ in /tmp/n08_test/i27_k/)
  - full XNU tree layout (bsd/dev/, bsd/sys/, bsd/conf/files)
"""
import argparse
import os
import sys

VAYU_WIFI_AWDL_H = r'''/*
 * Software Apple Wireless Direct Link (AWDL) virtual interface & sync/election engine
 * for HakiOS on POCO X3 Pro (vayu, WCN3990), ported to xnu-12377 (Round f38).
 *
 * Strictly gated behind vayu_wifi_awdl=1 (or vayu_i27_f38=1 with vayu_wifi27_enabled(),
 * overridable via vayu_wifi_awdl=0). When disabled, every entry point is a no-op.
 *
 * MIT License. Copyright (c) 2026 HakiOS vayu contributors.
 */
#ifndef _SYS_VAYU_WIFI_AWDL_H_
#define _SYS_VAYU_WIFI_AWDL_H_

#include <sys/cdefs.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/vayu_wifi_scan.h>

#define VAYU_AWDL_MAX_PEERS     16U
#define VAYU_AWDL_MTU           1484U

struct vayu_awdl_peer_info {
	uint8_t  mac[6];
	uint8_t  master_addr[6];
	uint32_t master_metric;
	uint32_t self_metric;
	int16_t  rssi;
	uint8_t  channel;
	uint8_t  version;
	uint8_t  device_class;
	uint64_t last_ms;
};

struct vayu_awdl_status {
	bool     enabled;
	bool     up;
	bool     attached;
	bool     is_master;
	uint8_t  chan;
	uint16_t freq;
	uint8_t  mac[6];
	uint8_t  master_addr[6];
	uint32_t self_metric;
	uint32_t master_metric;
	uint32_t election_id;
	uint32_t sync_enabled;
	uint32_t opmode;
	uint32_t strategy;
	uint32_t peer_count;
	uint32_t psf_tx;
	uint32_t mif_tx;
	uint32_t af_rx;
	uint32_t data_tx;
	uint32_t data_rx;
	uint32_t data_drop;
	uint32_t mgmt_tx_err;
};

bool vayu_awdl_enabled(void);
void vayu_awdl_reset(int (*log)(const char *fmt, ...) __printflike(1, 2));
void vayu_awdl_set_scan_ops(const struct vayu_scan_ops *ops);
void vayu_awdl_poll(const struct vayu_scan_ops *ops);
void vayu_awdl_stop(const struct vayu_scan_ops *ops);

int  vayu_awdl_iface_create(void);
void vayu_awdl_iface_delete(void);

/* Hook from vayu_wifi_wmi.c: returns non-zero if frame was an Apple AWDL Action Frame consumed here. */
int  vayu_awdl_wmi_rx(uint32_t event_id, const uint8_t *p, uint32_t len);
/* Hook from vayu_wifi_scan.c: returns non-zero if 802.11 data frame carried Apple AWDL LLC/SNAP. */
int  vayu_awdl_rx_data(const uint8_t *f, uint32_t len, uint32_t decap, uint32_t hdr);

/* Apple80211 control queries / setters for awdl0 */
void vayu_awdl_get_status(struct vayu_awdl_status *out);
void vayu_awdl_get_bssid(uint8_t out[6]);
int  vayu_awdl_set_sync_enabled(uint32_t enabled);
int  vayu_awdl_set_opmode(uint32_t mode);
int  vayu_awdl_set_strategy(uint32_t strategy);
int  vayu_awdl_set_election_id(uint32_t id);
int  vayu_awdl_set_channel(uint8_t ch);
void vayu_awdl_note_traffic_reg(const uint8_t *buf, uint32_t len);

/* Optional IOKit IO80211P2PInterface bridge (weak stubs in vayu_wifi_awdl.c on xnu-12377) */
extern bool HakiosWLANAWDLStart(const char *interface, const uint8_t *address);
extern void HakiosWLANAWDLStop(void);

#endif /* _SYS_VAYU_WIFI_AWDL_H_ */
'''

VAYU_WIFI_AWDL_C = r'''/*
 * Software Apple Wireless Direct Link (AWDL) virtual interface (`awdl0`) & sync/election engine
 * for HakiOS on POCO X3 Pro (vayu, WCN3990), ported to xnu-12377 (Round f38).
 *
 * xnu-12377 adaptations vs xnu-8796:
 *  - Uses <sys/vayu_dma_compat.h> (<vm/vm_kern_xnu.h>) for kmem_alloc_contig()/kmem_free().
 *  - Uses <sys/vayu_display_power.h> vayu_display_is_off() (not vayu_cpufreq_display_is_off()).
 *  - Uses vayu_scan_tx_frame(f80211, len, true) (vdev 0, matching i27_k/vayu_wifi_scan.h).
 *  - Provides __attribute__((weak)) HakiosWLANAWDLStart()/HakiosWLANAWDLStop() stubs since
 *    iokit/Kernel/hakios.wlan.cpp is not linked on xnu-12377.
 *  - Strictly gated behind vayu_wifi27_enabled() AND (vayu_wifi_awdl=1 or vayu_i27_f38=1
 *    without vayu_wifi_awdl=0). Default OFF.
 */
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <mach/vm_types.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/kalloc.h>
#include <libkern/libkern.h>
#include <vm/memory_types.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/kpi_mbuf.h>
#include <sys/sockio.h>
#include <sys/sysctl.h>
#include <net/bpf.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <net/if_ether.h>
#include <net/if_types.h>
#include <net/kpi_interface.h>
#include <sys/vayu_12377_abi.h>
#include <sys/vayu_dma_compat.h>
#include <sys/vayu_display_power.h>
#include <sys/vayu_wifi27.h>
#include <sys/vayu_wifi_awdl.h>
#include <sys/vayu_wifi_scan.h>
#include <sys/vayu_wifi_smmu.h>
#include <sys/vayu_wifi_net.h>
#include <sys/hakios.apple80211.h>

extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern void FlushPoC_DcacheRegion(vm_offset_t va, size_t length);

__attribute__((weak)) bool
HakiosWLANAWDLStart(__unused const char *interface, __unused const uint8_t *address)
{
	return false;
}

__attribute__((weak)) void
HakiosWLANAWDLStop(void)
{
}

#define AWDL_EV_MGMT_RX         0x7001U
#define AWDL_CMD_MGMT_TX_SEND   0x7008U
#define AWDL_TAG_ARRAY_BYTE     0x11U
#define AWDL_TAG_MGMT_RX_HDR    0x2cU
#define AWDL_TAG_MGMT_TX        0x1a6U

#define AWDL_MGMT_SLOTS         8U
#define AWDL_MGMT_SLOT_SZ       512U
#define AWDL_MGMT_FRAME_MAX     384U
#define AWDL_MGMT_POOL_LIMIT    (32ULL << 30)

#define AWDL_ACTION_VENDOR      0x7fU
#define AWDL_TYPE               0x08U
#define AWDL_VERSION_1_0        0x10U
#define AWDL_SUBTYPE_PSF        0x00U
#define AWDL_SUBTYPE_MIF        0x03U

#define AWDL_TLV_SYNC_PARAMS    0x04U
#define AWDL_TLV_ELECTION       0x05U
#define AWDL_TLV_CHANSEQ        0x07U
#define AWDL_TLV_DATAPATH       0x0cU
#define AWDL_TLV_ARPA           0x14U
#define AWDL_TLV_VERSION        0x15U

#define AWDL_PEER_EXPIRE_MS     6000U
#define AWDL_PSF_PERIOD_MS      110U
#define AWDL_MIF_EVERY          4U

static const uint8_t awdl_bssid_const[6] = { 0x00, 0x25, 0x00, 0xff, 0x94, 0x73 };
static const uint8_t awdl_oui_const[3]   = { 0x00, 0x17, 0xf2 };
static const uint8_t awdl_bcast_const[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
static const uint8_t awdl_snap_hdr[8]    = { 0xaa, 0xaa, 0x03, 0x00, 0x17, 0xf2, 0x08, 0x00 };

static LCK_GRP_DECLARE(awdl_lck_grp, "vayu-wifi-awdl");
static LCK_MTX_DECLARE(awdl_lock, &awdl_lck_grp);
static LCK_GRP_DECLARE(awdl_mgmt_lck_grp, "vayu-wifi-awdl-mgmt");
static LCK_MTX_DECLARE(awdl_mgmt_lock, &awdl_mgmt_lck_grp);

static int32_t awdl_out_save_arg = -1;

struct awdl_peer {
	bool     used;
	uint8_t  mac[6];
	uint8_t  master_addr[6];
	uint32_t master_metric;
	uint32_t self_metric;
	uint32_t master_counter;
	uint32_t distance;
	int16_t  rssi;
	uint8_t  channel;
	uint8_t  version;
	uint8_t  device_class;
	uint64_t last_ms;
};

static struct {
	int      boot_checked;
	bool     on;
	bool     up;
	bool     attached;
	bool     is_master;
	uint8_t  chan;
	uint16_t freq;
	uint8_t  mac[6];
	uint8_t  master_addr[6];
	uint32_t self_metric;
	uint32_t master_metric;
	uint32_t self_counter;
	uint32_t master_counter;
	uint32_t distance;
	uint32_t election_id;
	uint32_t sync_enabled;
	uint32_t opmode;
	uint32_t strategy;
	uint16_t aw_seq;
	uint16_t data_seq;
	uint32_t tick_count;
	uint64_t last_psf_ms;

	uint32_t psf_tx;
	uint32_t mif_tx;
	uint32_t af_rx;
	uint32_t data_tx;
	uint32_t data_rx;
	uint32_t data_drop;
	uint32_t mgmt_tx_err;

	ifnet_t  ifp;
	vm_offset_t mgmt_va;
	uint64_t mgmt_pa;
	uint32_t desc;

	const struct vayu_scan_ops *ops;
	int (*log)(const char *fmt, ...) __printflike(1, 2);
	struct awdl_peer peers[VAYU_AWDL_MAX_PEERS];
} awdl = {
	.boot_checked = -1,
	.chan = 6,
	.freq = 2437,
	.self_metric = 60,
	.master_metric = 60,
	.sync_enabled = 1,
	.opmode = 1,
};

static uint64_t
awdl_now_ms(void)
{
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000000ULL;
}

static uint32_t
awdl_now_tu(void)
{
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return (uint32_t)((ns / 1024000ULL) & 0xffffffffU);
}

static uint16_t
awdl_rd16(const uint8_t *p)
{
	return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t
awdl_rd32(const uint8_t *p)
{
	return (uint32_t)awdl_rd16(p) | ((uint32_t)awdl_rd16(p + 2) << 16);
}

static uint8_t *
awdl_put16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	return p + 2;
}

static uint8_t *
awdl_put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
	return p + 4;
}

static uint16_t
awdl_chan_to_freq(uint8_t ch)
{
	if (ch >= 1 && ch <= 13) return (uint16_t)(2407U + (uint16_t)ch * 5U);
	if (ch == 14) return 2484U;
	if (ch >= 36 && ch <= 165) return (uint16_t)(5000U + (uint16_t)ch * 5U);
	return 2437U;
}

static uint16_t
awdl_chan_encode_legacy(uint8_t ch)
{
	if (ch <= 14) {
		return (uint16_t)(((uint16_t)ch << 8) | 0x0010U);
	}
	return (uint16_t)(((uint16_t)ch << 8) | 0x0020U);
}

bool
vayu_awdl_enabled(void)
{
	if (awdl.boot_checked < 0) {
		uint32_t v = 0, f38 = 0;
		if (!vayu_wifi27_enabled()) {
			awdl.boot_checked = 0;
			return false;
		}
		if (PE_parse_boot_argn("vayu_i27_f38", &f38, sizeof(f38)) && f38 != 0) {
			v = 1;
		}
		PE_parse_boot_argn("vayu_wifi_awdl", &v, sizeof(v));
		awdl.boot_checked = v != 0 ? (int)v : 0;
	}
	return awdl.boot_checked != 0;
}

void
vayu_awdl_get_bssid(uint8_t out[6])
{
	if (out != NULL) {
		memcpy(out, awdl_bssid_const, 6);
	}
}

static void
awdl_derive_mac(const uint8_t *sta_mac)
{
	if (sta_mac != NULL && (sta_mac[0] | sta_mac[1] | sta_mac[2] | sta_mac[3] | sta_mac[4] | sta_mac[5]) != 0) {
		memcpy(awdl.mac, sta_mac, 6);
		awdl.mac[0] = (uint8_t)((awdl.mac[0] | 0x02U) & ~0x01U);
		awdl.mac[5] ^= 0x02U;
	} else if ((awdl.mac[0] | awdl.mac[1] | awdl.mac[2] | awdl.mac[3] | awdl.mac[4] | awdl.mac[5]) == 0) {
		awdl.mac[0] = 0x02; awdl.mac[1] = 0xaa; awdl.mac[2] = 0xbb;
		awdl.mac[3] = 0xcc; awdl.mac[4] = 0xdd; awdl.mac[5] = 0x02;
	}
}

void
vayu_awdl_reset(int (*log)(const char *fmt, ...))
{
	lck_mtx_lock(&awdl_lock);
	awdl.log = log;
	awdl.on = vayu_awdl_enabled();
	awdl.up = false;
	awdl.is_master = true;
	awdl.chan = 6;
	awdl.freq = 2437;
	awdl.self_metric = 60;
	awdl.master_metric = 60;
	awdl.distance = 0;
	awdl.sync_enabled = 1;
	awdl.opmode = 1;
	awdl.aw_seq = 0;
	awdl.data_seq = 0;
	awdl.last_psf_ms = 0;
	memset(awdl.peers, 0, sizeof(awdl.peers));
	awdl_derive_mac(NULL);
	memcpy(awdl.master_addr, awdl.mac, 6);
	lck_mtx_unlock(&awdl_lock);
	if (awdl.on && log != NULL) {
		log("vayu-wifi: awdl: software AWDL engine armed (vayu_wifi_awdl=%d, social ch %u, MTU %u)\n",
		    awdl.boot_checked, awdl.chan, VAYU_AWDL_MTU);
	}
}

static bool
awdl_mgmt_pool(void)
{
	vm_offset_t kva = 0;
	kern_return_t kr;
	uint64_t pa;

	if (awdl.mgmt_va != 0) {
		return true;
	}
	kr = kmem_alloc_contig(kernel_map, &kva, PAGE_SIZE, PAGE_MASK,
	    (ppnum_t)((AWDL_MGMT_POOL_LIMIT >> PAGE_SHIFT) - 1), 0,
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT);
	if (kr != KERN_SUCCESS || kva == 0) {
		return false;
	}
	FlushPoC_DcacheRegion(kva, PAGE_SIZE);
	__asm__ volatile("dsb sy" ::: "memory");
	pa = kvtophys(kva) & ~((uint64_t)PAGE_MASK);
	if (pa == 0 || pa + PAGE_SIZE > AWDL_MGMT_POOL_LIMIT ||
	    !vayu_wifi_smmu_map_dma(pa, PAGE_SIZE, "awdl mgmt") ||
	    !vayu_wifi_smmu_check_range(pa, PAGE_SIZE, "awdl mgmt")) {
		kmem_free(kernel_map, kva, PAGE_SIZE);
		return false;
	}
	awdl.mgmt_va = ml_io_map_unmappable((vm_offset_t)pa, PAGE_SIZE, VM_WIMG_WCOMB);
	if (awdl.mgmt_va == 0) {
		kmem_free(kernel_map, kva, PAGE_SIZE);
		return false;
	}
	awdl.mgmt_pa = pa;
	return true;
}

static int
awdl_mgmt_tx(const uint8_t *f, uint32_t len, uint32_t chanfreq)
{
	static uint8_t m[4 + 4 + 28 + 4 + AWDL_MGMT_FRAME_MAX];
	uint32_t buf_len, i, slot;
	volatile uint8_t *d;
	uint64_t pa;
	uint8_t *p;
	int rc;

	lck_mtx_lock(&awdl_mgmt_lock);
	if (awdl.ops == NULL || awdl.ops->wmi_send == NULL || len < 24 || len > AWDL_MGMT_SLOT_SZ - 4) {
		awdl.mgmt_tx_err++;
		lck_mtx_unlock(&awdl_mgmt_lock);
		return -1;
	}
	if (!awdl_mgmt_pool()) {
		awdl.mgmt_tx_err++;
		lck_mtx_unlock(&awdl_mgmt_lock);
		return -1;
	}
	buf_len = ((len < AWDL_MGMT_FRAME_MAX ? len : AWDL_MGMT_FRAME_MAX) + 3U) & ~3U;
	awdl.desc++;
	slot = awdl.desc % AWDL_MGMT_SLOTS;
	d = (volatile uint8_t *)(awdl.mgmt_va + slot * AWDL_MGMT_SLOT_SZ);
	for (i = 0; i < AWDL_MGMT_SLOT_SZ; i++) {
		d[i] = 0;
	}
	for (i = 0; i < len; i++) {
		d[i] = f[i];
	}
	__asm__ volatile("dsb sy" ::: "memory");
	pa = awdl.mgmt_pa + slot * AWDL_MGMT_SLOT_SZ;

	p = m;
	p = awdl_put32(p, AWDL_CMD_MGMT_TX_SEND);
	p = awdl_put32(p, (AWDL_TAG_MGMT_TX << 16) | 28U);
	p = awdl_put32(p, 0U);
	p = awdl_put32(p, awdl.desc);
	p = awdl_put32(p, chanfreq);
	p = awdl_put32(p, (uint32_t)pa);
	p = awdl_put32(p, (uint32_t)(pa >> 32));
	p = awdl_put32(p, len);
	p = awdl_put32(p, len < AWDL_MGMT_FRAME_MAX ? len : AWDL_MGMT_FRAME_MAX);
	p = awdl_put32(p, (AWDL_TAG_ARRAY_BYTE << 16) | buf_len);
	memset(p, 0, buf_len);
	memcpy(p, f, len < AWDL_MGMT_FRAME_MAX ? len : AWDL_MGMT_FRAME_MAX);
	p += buf_len;

	rc = awdl.ops->wmi_send(m, (uint32_t)(p - m), 250);
	if (rc != 0) {
		awdl.mgmt_tx_err++;
	}
	lck_mtx_unlock(&awdl_mgmt_lock);
	return rc;
}

static uint8_t *
awdl_put_tlv(uint8_t *p, uint8_t *end, uint8_t type, const void *val, uint16_t len)
{
	if (p == NULL || (size_t)(end - p) < (size_t)len + 3U) {
		return NULL;
	}
	p[0] = type;
	p[1] = (uint8_t)len;
	p[2] = (uint8_t)(len >> 8);
	if (len != 0 && val != NULL) {
		memcpy(p + 3, val, len);
	}
	return p + 3 + len;
}

static uint32_t
awdl_build_action_frame(uint8_t *buf, uint32_t cap, uint8_t subtype)
{
	uint8_t *p = buf, *end = buf + cap;
	uint8_t mac[6], master[6], chan;
	uint32_t self_metric, master_metric, self_cnt, master_cnt, dist, eid, now_tu;
	uint16_t aw_seq, ch_enc;

	lck_mtx_lock(&awdl_lock);
	memcpy(mac, awdl.mac, 6);
	memcpy(master, awdl.master_addr, 6);
	chan = awdl.chan;
	self_metric = awdl.self_metric;
	master_metric = awdl.master_metric;
	self_cnt = awdl.self_counter;
	master_cnt = awdl.master_counter;
	dist = awdl.distance;
	eid = awdl.election_id;
	aw_seq = ++awdl.aw_seq;
	lck_mtx_unlock(&awdl_lock);

	if (cap < 256) {
		return 0;
	}
	memset(buf, 0, cap);

	p[0] = 0xd0; p[1] = 0x00;
	memcpy(p + 4, awdl_bcast_const, 6);
	memcpy(p + 10, mac, 6);
	memcpy(p + 16, awdl_bssid_const, 6);
	p += 24;

	*p++ = AWDL_ACTION_VENDOR;
	memcpy(p, awdl_oui_const, 3);
	p += 3;
	now_tu = awdl_now_tu();
	*p++ = AWDL_TYPE;
	*p++ = AWDL_VERSION_1_0;
	*p++ = subtype;
	*p++ = 0x00;
	p = awdl_put32(p, now_tu);
	p = awdl_put32(p, now_tu);

	{
		uint8_t sync[64];
		memset(sync, 0, sizeof(sync));
		sync[0] = chan;
		sync[1] = 16; sync[2] = 0;
		sync[3] = chan;
		sync[4] = 0;
		sync[5] = 16; sync[6] = 0;
		sync[7] = 110; sync[8] = 0;
		sync[9] = 0x00; sync[10] = 0x18;
		sync[11] = 16; sync[12] = 0;
		sync[13] = 16; sync[14] = 0;
		sync[15] = 16; sync[16] = 0;
		sync[17] = 3; sync[18] = 3; sync[19] = 3; sync[20] = 3;
		memcpy(sync + 21, master, 6);
		sync[27] = 4;
		sync[28] = 0;
		sync[29] = (uint8_t)aw_seq;
		sync[30] = (uint8_t)(aw_seq >> 8);
		ch_enc = awdl_chan_encode_legacy(chan);
		for (unsigned s = 0; s < 16; s++) {
			uint16_t slot_val = (s == 0 || s == 1 || s == 8 || s == 9) ? ch_enc : 0;
			sync[32 + s * 2] = (uint8_t)slot_val;
			sync[32 + s * 2 + 1] = (uint8_t)(slot_val >> 8);
		}
		p = awdl_put_tlv(p, end, AWDL_TLV_SYNC_PARAMS, sync, sizeof(sync));
	}

	{
		uint8_t elec[35];
		uint8_t *q = elec;
		memset(elec, 0, sizeof(elec));
		*q++ = 0;
		q = awdl_put16(q, (uint16_t)eid);
		*q++ = (uint8_t)dist;
		*q++ = 0;
		memcpy(q, master, 6); q += 6;
		q = awdl_put32(q, master_metric);
		q = awdl_put32(q, self_metric);
		q = awdl_put16(q, 0);
		q = awdl_put32(q, master_cnt);
		q = awdl_put32(q, self_cnt);
		p = awdl_put_tlv(p, end, AWDL_TLV_ELECTION, elec, sizeof(elec));
	}

	{
		uint8_t cseq[38];
		memset(cseq, 0, sizeof(cseq));
		cseq[0] = 15;
		cseq[1] = 0;
		cseq[2] = 0;
		cseq[3] = 3;
		cseq[4] = 0xff; cseq[5] = 0xff;
		ch_enc = awdl_chan_encode_legacy(chan);
		for (unsigned s = 0; s < 16; s++) {
			uint16_t slot_val = (s < 4 || (s >= 8 && s < 12)) ? ch_enc : 0;
			cseq[6 + s * 2] = (uint8_t)slot_val;
			cseq[6 + s * 2 + 1] = (uint8_t)(slot_val >> 8);
		}
		p = awdl_put_tlv(p, end, AWDL_TLV_CHANSEQ, cseq, sizeof(cseq));
	}

	{
		uint8_t dp[16];
		memset(dp, 0, sizeof(dp));
		dp[0] = 0x03; dp[1] = 0x80;
		dp[2] = 'U'; dp[3] = 'S'; dp[4] = 0x04;
		dp[5] = (chan == 6) ? 0x01 : (chan == 44 ? 0x02 : 0x04);
		dp[6] = 0x00;
		memcpy(dp + 8, mac, 6);
		p = awdl_put_tlv(p, end, AWDL_TLV_DATAPATH, dp, sizeof(dp));
	}

	{
		uint8_t ver[2] = { AWDL_VERSION_1_0, 0x02 };
		p = awdl_put_tlv(p, end, AWDL_TLV_VERSION, ver, sizeof(ver));
	}

	return p != NULL ? (uint32_t)(p - buf) : 0;
}

static int
awdl_mac_cmp(const uint8_t a[6], const uint8_t b[6])
{
	return memcmp(a, b, 6);
}

static void
awdl_run_election_locked(uint64_t now)
{
	uint8_t best_addr[6];
	uint32_t best_metric = awdl.self_metric;
	uint32_t best_dist = 0;
	bool self_wins = true;

	memcpy(best_addr, awdl.mac, 6);
	for (unsigned i = 0; i < VAYU_AWDL_MAX_PEERS; i++) {
		struct awdl_peer *pr = &awdl.peers[i];
		if (!pr->used) continue;
		if (now - pr->last_ms > AWDL_PEER_EXPIRE_MS) {
			pr->used = false;
			continue;
		}
		if (pr->master_metric > best_metric ||
		    (pr->master_metric == best_metric && awdl_mac_cmp(pr->master_addr, best_addr) > 0)) {
			best_metric = pr->master_metric;
			memcpy(best_addr, pr->master_addr, 6);
			best_dist = pr->distance + 1;
			self_wins = false;
		}
	}
	memcpy(awdl.master_addr, best_addr, 6);
	awdl.master_metric = best_metric;
	awdl.distance = self_wins ? 0 : best_dist;
	awdl.is_master = self_wins;
}

static bool
awdl_parse_action_frame(const uint8_t *f, uint32_t flen, int16_t rssi)
{
	const uint8_t *sa, *body, *end;
	uint8_t peer_master[6], peer_chan = 6, peer_ver = 0, peer_cls = 0;
	uint32_t peer_mmetric = 0, peer_smetric = 0, peer_dist = 0;
	uint64_t now;
	int slot = -1;

	if (flen < 40) return false;
	if ((f[0] & 0xfc) != 0xd0) return false;
	if (f[24] != AWDL_ACTION_VENDOR) return false;
	if (memcmp(f + 25, awdl_oui_const, 3) != 0) return false;
	if (f[28] != AWDL_TYPE) return false;

	sa = f + 10;
	memcpy(peer_master, sa, 6);
	body = f + 40;
	end = f + flen;
	while (body + 3 <= end) {
		uint8_t t = body[0];
		uint16_t l = awdl_rd16(body + 1);
		body += 3;
		if (body + l > end) break;
		if (t == AWDL_TLV_SYNC_PARAMS && l >= 27) {
			peer_chan = body[3] != 0 ? body[3] : body[0];
			memcpy(peer_master, body + 21, 6);
		} else if (t == AWDL_TLV_ELECTION && l >= 19) {
			peer_dist = body[3];
			memcpy(peer_master, body + 5, 6);
			peer_mmetric = awdl_rd32(body + 11);
			peer_smetric = awdl_rd32(body + 15);
		} else if (t == AWDL_TLV_VERSION && l >= 2) {
			peer_ver = body[0];
			peer_cls = body[1];
		}
		body += l;
	}

	now = awdl_now_ms();
	lck_mtx_lock(&awdl_lock);
	awdl.af_rx++;
	if (memcmp(sa, awdl.mac, 6) == 0) {
		lck_mtx_unlock(&awdl_lock);
		return true;
	}
	for (unsigned i = 0; i < VAYU_AWDL_MAX_PEERS; i++) {
		if (awdl.peers[i].used && memcmp(awdl.peers[i].mac, sa, 6) == 0) {
			slot = (int)i;
			break;
		}
		if (!awdl.peers[i].used && slot < 0) {
			slot = (int)i;
		}
	}
	if (slot >= 0) {
		bool is_new = !awdl.peers[slot].used;
		awdl.peers[slot].used = true;
		memcpy(awdl.peers[slot].mac, sa, 6);
		memcpy(awdl.peers[slot].master_addr, peer_master, 6);
		awdl.peers[slot].master_metric = peer_mmetric != 0 ? peer_mmetric : 60;
		awdl.peers[slot].self_metric = peer_smetric != 0 ? peer_smetric : 60;
		awdl.peers[slot].distance = peer_dist;
		awdl.peers[slot].rssi = rssi;
		awdl.peers[slot].channel = peer_chan;
		awdl.peers[slot].version = peer_ver;
		awdl.peers[slot].device_class = peer_cls;
		awdl.peers[slot].last_ms = now;
		if (is_new && awdl.log != NULL) {
			awdl.log("vayu-wifi: awdl: peer discovered xx:xx:xx:xx:%02x:%02x ch=%u rssi=%d metric=%u\n",
			    sa[4], sa[5], peer_chan, (int)rssi, awdl.peers[slot].master_metric);
		}
	}
	awdl_run_election_locked(now);
	lck_mtx_unlock(&awdl_lock);
	return true;
}

int
vayu_awdl_wmi_rx(uint32_t event_id, const uint8_t *p, uint32_t len)
{
	const uint8_t *hdr = NULL, *f = NULL;
	uint32_t o, l, tag, hlen = 0, flen = 0;
	int16_t rssi = -60;

	if (!awdl.on || event_id != AWDL_EV_MGMT_RX || p == NULL || len < 8) {
		return 0;
	}
	for (o = 0; o + 4 <= len; o += 4 + l) {
		l = awdl_rd16(p + o);
		tag = awdl_rd16(p + o + 2);
		if (o + 4 + l > len) break;
		if (tag == AWDL_TAG_MGMT_RX_HDR && hdr == NULL) {
			hdr = p + o + 4;
			hlen = l;
		} else if (tag == AWDL_TAG_ARRAY_BYTE && f == NULL) {
			f = p + o + 4;
			flen = l;
		}
	}
	if (f == NULL || flen < 40) {
		return 0;
	}
	if (hdr != NULL && hlen >= 16) {
		rssi = (int16_t)((int32_t)awdl_rd32(hdr + 4) - 95);
	}
	return awdl_parse_action_frame(f, flen, rssi) ? 1 : 0;
}

static errno_t
awdl_ifnet_output(ifnet_t ifp, mbuf_t m)
{
	uint8_t eth[VAYU_AWDL_MTU + ETHER_HDR_LEN + 16];
	uint8_t f80211[24 + 8 + 8 + VAYU_AWDL_MTU + 16];
	size_t len;
	uint16_t etype, dseq;
	uint8_t *p;
	int rc;

	if (m == NULL) return 0;
	len = mbuf_pkthdr_len(m);
	if (!awdl.on || !awdl.up || len < ETHER_HDR_LEN || len > VAYU_AWDL_MTU + ETHER_HDR_LEN) {
		awdl.data_drop++;
		mbuf_freem(m);
		return 0;
	}
	if (mbuf_copydata(m, 0, len, eth) != 0) {
		awdl.data_drop++;
		mbuf_freem(m);
		return 0;
	}
	bpf_tap_out(ifp, DLT_EN10MB, m, NULL, 0);
	mbuf_freem(m);

	etype = (uint16_t)(((uint16_t)eth[12] << 8) | eth[13]);
	lck_mtx_lock(&awdl_lock);
	dseq = ++awdl.data_seq;
	memset(f80211, 0, 40);
	f80211[0] = 0x08; f80211[1] = 0x00;
	memcpy(f80211 + 4, eth, 6);
	memcpy(f80211 + 10, awdl.mac, 6);
	memcpy(f80211 + 16, awdl_bssid_const, 6);
	lck_mtx_unlock(&awdl_lock);

	p = f80211 + 24;
	memcpy(p, awdl_snap_hdr, 8);
	p += 8;
	p[0] = 0x03; p[1] = 0x04;
	p[2] = (uint8_t)dseq; p[3] = (uint8_t)(dseq >> 8);
	p[4] = 0x00; p[5] = 0x00;
	p[6] = (uint8_t)(etype >> 8); p[7] = (uint8_t)etype;
	p += 8;
	memcpy(p, eth + ETHER_HDR_LEN, len - ETHER_HDR_LEN);
	p += (len - ETHER_HDR_LEN);

	rc = vayu_scan_tx_frame(f80211, (uint32_t)(p - f80211), true);
	if (rc == 0) {
		awdl.data_tx++;
	} else {
		awdl.data_drop++;
	}
	return 0;
}

int
vayu_awdl_rx_data(const uint8_t *f, uint32_t len, uint32_t decap, uint32_t hdr)
{
	const uint8_t *da, *sa, *body;
	uint32_t blen;
	uint16_t etype;
	mbuf_t m = NULL;
	uint8_t *out;
	struct ifnet_stat_increment_param stats;

	if (!awdl.on || !awdl.attached || awdl.ifp == NULL || f == NULL) {
		return 0;
	}
	if (decap != 0 || hdr < 24 || len < hdr + 16) {
		return 0;
	}
	if (memcmp(f + hdr, awdl_snap_hdr, 8) != 0) {
		return 0;
	}
	body = f + hdr + 16;
	blen = len - (hdr + 16);
	if (blen == 0 || blen > VAYU_AWDL_MTU) {
		return 1;
	}
	da = f + 4;
	sa = f + 10;
	etype = (uint16_t)(((uint16_t)f[hdr + 14] << 8) | f[hdr + 15]);

	if (mbuf_allocpacket(MBUF_DONTWAIT, ETHER_HDR_LEN + blen, NULL, &m) != 0 || m == NULL) {
		awdl.data_drop++;
		return 1;
	}
	out = mbuf_data(m);
	memcpy(out, da, 6);
	memcpy(out + 6, sa, 6);
	out[12] = (uint8_t)(etype >> 8);
	out[13] = (uint8_t)etype;
	memcpy(out + ETHER_HDR_LEN, body, blen);
	mbuf_setlen(m, ETHER_HDR_LEN + blen);
	mbuf_pkthdr_setlen(m, ETHER_HDR_LEN + blen);
	mbuf_pkthdr_setrcvif(m, awdl.ifp);
	bpf_tap_in(awdl.ifp, DLT_EN10MB, m, NULL, 0);
	mbuf_pkthdr_setheader(m, out);
	mbuf_pkthdr_adjustlen(m, -ETHER_HDR_LEN);
	mbuf_setdata(m, out + ETHER_HDR_LEN, blen);

	memset(&stats, 0, sizeof(stats));
	stats.packets_in = 1;
	stats.bytes_in = ETHER_HDR_LEN + blen;
	awdl.data_rx++;
	(void)ifnet_input(awdl.ifp, m, &stats);
	return 1;
}

static errno_t
awdl_ifnet_ioctl(ifnet_t ifp, unsigned long cmd, void *data)
{
	switch (cmd) {
	case SIOCSIFADDR:
	case SIOCSIFFLAGS:
		if ((ifnet_flags(ifp) & IFF_UP) != 0) {
			ifnet_set_flags(ifp, IFF_RUNNING, IFF_RUNNING);
			awdl.up = true;
		} else {
			ifnet_set_flags(ifp, 0, IFF_RUNNING);
			awdl.up = false;
		}
		return 0;
	case SIOCADDMULTI:
	case SIOCDELMULTI:
		return 0;
	case SIOCSIFMTU: {
		struct ifreq *ifr = (struct ifreq *)data;
		if (ifr != NULL && ifr->ifr_mtu >= 1280 && ifr->ifr_mtu <= ETHERMTU) {
			ifnet_set_mtu(ifp, (u_int32_t)ifr->ifr_mtu);
			return 0;
		}
		return EINVAL;
	}
	default:
		return hakios_apple80211_ioctl(cmd, data);
	}
}

int
vayu_awdl_iface_create(void)
{
	struct ifnet_init_eparams init = {
		.ver = IFNET_INIT_CURRENT_VERSION,
		.len = sizeof(init),
		.flags = IFNET_INIT_LEGACY | IFNET_INIT_NX_NOAUTO,
		.uniqueid = "hakios-awdl0",
		.uniqueid_len = 12,
		.name = "awdl",
		.unit = 0,
		.softc = &awdl,
		.family = IFNET_FAMILY_ETHERNET,
		.subfamily = IFNET_SUBFAMILY_WIFI,
		.type = IFT_ETHER,
		.output = awdl_ifnet_output,
		.demux = ether_demux,
		.add_proto = ether_add_proto,
		.del_proto = ether_del_proto,
		.check_multi = ether_check_multi,
		.framer_extended = ether_frameout_extended,
		.ioctl = awdl_ifnet_ioctl,
		.broadcast_addr = etherbroadcastaddr,
		.broadcast_len = ETHER_ADDR_LEN,
	};
	ifnet_t ifp = NULL;
	errno_t err;

	if (!vayu_awdl_enabled()) {
		return EOPNOTSUPP;
	}
	lck_mtx_lock(&awdl_lock);
	if (awdl.attached && awdl.ifp != NULL) {
		lck_mtx_unlock(&awdl_lock);
		return 0;
	}
	awdl_derive_mac(awdl.ops != NULL ? awdl.ops->mac : NULL);
	lck_mtx_unlock(&awdl_lock);

	err = ifnet_allocate_extended(&init, &ifp);
	if (err != 0) {
		return err;
	}
	ifnet_set_capabilities_enabled(ifp, 0, -1);
	ifnet_set_addrlen(ifp, ETHER_ADDR_LEN);
	ifnet_set_baudrate(ifp, 100 * 1000 * 1000);
	ifnet_set_mtu(ifp, VAYU_AWDL_MTU);
	ifnet_set_flags(ifp, IFF_UP | IFF_RUNNING | IFF_BROADCAST | IFF_MULTICAST | IFF_SIMPLEX, 0xffff);
	ifnet_set_hdrlen(ifp, ETHER_HDR_LEN);
	ifnet_set_offload(ifp, 0);
	(void)ifnet_set_lladdr(ifp, awdl.mac, ETHER_ADDR_LEN);

	err = ifnet_attach(ifp, NULL);
	if (err != 0) {
		ifnet_release(ifp);
		return err;
	}
	bpfattach(ifp, DLT_EN10MB, ETHER_HDR_LEN);
	lck_mtx_lock(&awdl_lock);
	awdl.ifp = ifp;
	awdl.attached = true;
	awdl.up = true;
	lck_mtx_unlock(&awdl_lock);

	(void)HakiosWLANAWDLStart("awdl0", awdl.mac);
	if (awdl.log != NULL) {
		awdl.log("vayu-wifi: awdl0: attached (MTU %u, MAC xx:xx:xx:xx:%02x:%02x, social ch %u)\n",
		    VAYU_AWDL_MTU, awdl.mac[4], awdl.mac[5], awdl.chan);
	}
	return 0;
}

void
vayu_awdl_iface_delete(void)
{
	ifnet_t ifp;

	if (!awdl.attached) {
		return;
	}
	lck_mtx_lock(&awdl_lock);
	ifp = awdl.ifp;
	awdl.ifp = NULL;
	awdl.attached = false;
	awdl.up = false;
	lck_mtx_unlock(&awdl_lock);

	HakiosWLANAWDLStop();
	if (ifp != NULL) {
		ifnet_set_flags(ifp, 0, IFF_UP | IFF_RUNNING);
		(void)ifnet_detach(ifp);
		ifnet_release(ifp);
	}
}

void
vayu_awdl_set_scan_ops(const struct vayu_scan_ops *ops)
{
	if (!vayu_awdl_enabled()) {
		return;
	}
	lck_mtx_lock(&awdl_lock);
	awdl.ops = ops;
	if (ops != NULL) {
		awdl.log = ops->log;
		awdl_derive_mac(ops->mac);
		memcpy(awdl.master_addr, awdl.mac, 6);
	}
	lck_mtx_unlock(&awdl_lock);
	if (ops != NULL) {
		(void)vayu_awdl_iface_create();
	}
}

void
vayu_awdl_poll(const struct vayu_scan_ops *ops)
{
	uint64_t now;
	uint8_t frame[320];
	uint32_t flen;
	uint8_t subtype;
	uint16_t freq;

	if (!awdl.on || !awdl.up || awdl.sync_enabled == 0) {
		return;
	}
	if (awdl_out_save_arg < 0) {
		uint32_t v = 0, f38 = 0;
		if (PE_parse_boot_argn("vayu_i27_f38", &f38, sizeof(f38)) && f38 != 0) v = 1;
		PE_parse_boot_argn("vayu_wifi_out_save", &v, sizeof(v));
		awdl_out_save_arg = v != 0 ? 1 : 0;
	}
	if (awdl_out_save_arg > 0 && vayu_display_is_off()) {
		return;
	}
	if (ops != NULL && awdl.ops == NULL) {
		awdl.ops = ops;
	}
	now = awdl_now_ms();
	lck_mtx_lock(&awdl_lock);
	awdl_run_election_locked(now);
	if (awdl.last_psf_ms != 0 && now - awdl.last_psf_ms < AWDL_PSF_PERIOD_MS) {
		lck_mtx_unlock(&awdl_lock);
		return;
	}
	awdl.last_psf_ms = now;
	awdl.tick_count++;
	subtype = (awdl.is_master && (awdl.tick_count % AWDL_MIF_EVERY) == 0) ?
	    AWDL_SUBTYPE_MIF : AWDL_SUBTYPE_PSF;
	freq = awdl.freq;
	lck_mtx_unlock(&awdl_lock);

	flen = awdl_build_action_frame(frame, sizeof(frame), subtype);
	if (flen != 0 && awdl_mgmt_tx(frame, flen, freq) == 0) {
		if (subtype == AWDL_SUBTYPE_MIF) awdl.mif_tx++;
		else awdl.psf_tx++;
	}
}

void
vayu_awdl_stop(const struct vayu_scan_ops *ops)
{
	(void)ops;
	if (!awdl.on) return;
	lck_mtx_lock(&awdl_lock);
	awdl.up = false;
	awdl.ops = NULL;
	lck_mtx_unlock(&awdl_lock);
}

void
vayu_awdl_get_status(struct vayu_awdl_status *out)
{
	uint32_t n = 0;
	if (out == NULL) return;
	memset(out, 0, sizeof(*out));
	lck_mtx_lock(&awdl_lock);
	out->enabled = awdl.on;
	out->up = awdl.up;
	out->attached = awdl.attached;
	out->is_master = awdl.is_master;
	out->chan = awdl.chan;
	out->freq = awdl.freq;
	memcpy(out->mac, awdl.mac, 6);
	memcpy(out->master_addr, awdl.master_addr, 6);
	out->self_metric = awdl.self_metric;
	out->master_metric = awdl.master_metric;
	out->election_id = awdl.election_id;
	out->sync_enabled = awdl.sync_enabled;
	out->opmode = awdl.opmode;
	out->strategy = awdl.strategy;
	for (unsigned i = 0; i < VAYU_AWDL_MAX_PEERS; i++) {
		if (awdl.peers[i].used) n++;
	}
	out->peer_count = n;
	out->psf_tx = awdl.psf_tx;
	out->mif_tx = awdl.mif_tx;
	out->af_rx = awdl.af_rx;
	out->data_tx = awdl.data_tx;
	out->data_rx = awdl.data_rx;
	out->data_drop = awdl.data_drop;
	out->mgmt_tx_err = awdl.mgmt_tx_err;
	lck_mtx_unlock(&awdl_lock);
}

int
vayu_awdl_set_sync_enabled(uint32_t enabled)
{
	if (!vayu_awdl_enabled()) return EOPNOTSUPP;
	lck_mtx_lock(&awdl_lock);
	awdl.sync_enabled = enabled != 0 ? 1U : 0U;
	lck_mtx_unlock(&awdl_lock);
	return 0;
}

int
vayu_awdl_set_opmode(uint32_t mode)
{
	if (!vayu_awdl_enabled()) return EOPNOTSUPP;
	lck_mtx_lock(&awdl_lock);
	awdl.opmode = mode;
	lck_mtx_unlock(&awdl_lock);
	return 0;
}

int
vayu_awdl_set_strategy(uint32_t strategy)
{
	if (!vayu_awdl_enabled()) return EOPNOTSUPP;
	lck_mtx_lock(&awdl_lock);
	awdl.strategy = strategy;
	lck_mtx_unlock(&awdl_lock);
	return 0;
}

int
vayu_awdl_set_election_id(uint32_t id)
{
	if (!vayu_awdl_enabled()) return EOPNOTSUPP;
	lck_mtx_lock(&awdl_lock);
	awdl.election_id = id;
	lck_mtx_unlock(&awdl_lock);
	return 0;
}

int
vayu_awdl_set_channel(uint8_t ch)
{
	if (!vayu_awdl_enabled()) return EOPNOTSUPP;
	if (ch != 6 && ch != 44 && ch != 149) return EINVAL;
	lck_mtx_lock(&awdl_lock);
	awdl.chan = ch;
	awdl.freq = awdl_chan_to_freq(ch);
	lck_mtx_unlock(&awdl_lock);
	return 0;
}

void
vayu_awdl_note_traffic_reg(const uint8_t *buf, uint32_t len)
{
	(void)buf;
	if (!awdl.on) return;
	if (awdl.log != NULL) {
		awdl.log("vayu-wifi: awdl: peer traffic registration (%u bytes)\n", len);
	}
}

static int
awdl_ctl_sysctl SYSCTL_HANDLER_ARGS
{
	char buf[192];
	struct vayu_awdl_status st;
	int err;

	(void)oidp; (void)arg1; (void)arg2;
	if (req->newptr == USER_ADDR_NULL) {
		vayu_awdl_get_status(&st);
		snprintf(buf, sizeof(buf),
		    "on=%u up=%u ch=%u role=%s peers=%u psf_tx=%u mif_tx=%u af_rx=%u tx=%u rx=%u drop=%u err=%u mac=..%02x:%02x",
		    st.enabled ? 1 : 0, st.up ? 1 : 0, st.chan,
		    st.is_master ? "master" : "slave",
		    st.peer_count, st.psf_tx, st.mif_tx, st.af_rx,
		    st.data_tx, st.data_rx, st.data_drop, st.mgmt_tx_err,
		    st.mac[4], st.mac[5]);
		return SYSCTL_OUT(req, buf, strlen(buf) + 1);
	}
	if (!vayu_awdl_enabled() || req->newlen == 0 || req->newlen >= sizeof(buf)) {
		return EINVAL;
	}
	err = SYSCTL_IN(req, buf, req->newlen);
	if (err != 0) return err;
	buf[req->newlen] = 0;

	if (strncmp(buf, "up", 2) == 0) {
		err = vayu_awdl_iface_create();
		if (err == 0) {
			lck_mtx_lock(&awdl_lock);
			awdl.up = true;
			awdl.sync_enabled = 1;
			lck_mtx_unlock(&awdl_lock);
		}
		return err;
	}
	if (strncmp(buf, "down", 4) == 0) {
		lck_mtx_lock(&awdl_lock);
		awdl.up = false;
		lck_mtx_unlock(&awdl_lock);
		return 0;
	}
	if (strncmp(buf, "chan ", 5) == 0) {
		uint32_t ch = 0;
		for (const char *s = buf + 5; *s >= '0' && *s <= '9'; s++) {
			ch = ch * 10U + (uint32_t)(*s - '0');
		}
		return vayu_awdl_set_channel((uint8_t)ch);
	}
	if (strncmp(buf, "psf", 3) == 0) {
		uint8_t frame[320];
		uint32_t flen = awdl_build_action_frame(frame, sizeof(frame), AWDL_SUBTYPE_PSF);
		if (flen == 0) return EIO;
		err = awdl_mgmt_tx(frame, flen, awdl.freq);
		if (err == 0) awdl.psf_tx++;
		return err == 0 ? 0 : EIO;
	}
	return EINVAL;
}
SYSCTL_PROC(_kern, OID_AUTO, awdl_ctl, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, awdl_ctl_sysctl, "A", "Software AWDL (awdl0) status and control");
'''


class Patcher:
    def __init__(self, kdir: str, mode: str):
        self.kdir = os.path.abspath(kdir)
        if mode == "auto":
            if os.path.exists(os.path.join(self.kdir, "bsd", "dev", "vayu_usbnet.c")):
                self.mode = "xnu"
            else:
                self.mode = "flat"
        else:
            self.mode = mode
        self.applied = 0
        self.skipped = 0
        self.created = 0

    def resolve(self, rel_xnu: str) -> str:
        if self.mode == "xnu":
            return os.path.join(self.kdir, rel_xnu)
        return os.path.join(self.kdir, os.path.basename(rel_xnu))

    def patch_file(self, rel_xnu: str, edits):
        path = self.resolve(rel_xnu)
        assert os.path.exists(path), f"Missing target file: {path}"
        s = open(path, "r").read()
        orig_balance = s.count("{") - s.count("}")
        changed = False
        for tag, marker, old, new in edits:
            if marker in s:
                self.skipped += 1
                print(f"  [SKIP] {rel_xnu} [{tag}] (already applied)")
                continue
            cnt = s.count(old)
            assert cnt == 1, f"{rel_xnu} [{tag}]: expected 1 match, got {cnt}"
            s = s.replace(old, new, 1)
            changed = True
            self.applied += 1
            print(f"  [OK  ] {rel_xnu} [{tag}]")
        if changed:
            new_balance = s.count("{") - s.count("}")
            assert new_balance == orig_balance, (
                f"{rel_xnu}: brace balance drifted {orig_balance} -> {new_balance}"
            )
            open(path, "w").write(s)

    def write_new(self, rel_xnu: str, content: str):
        path = self.resolve(rel_xnu)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        if os.path.exists(path) and open(path, "r").read() == content:
            self.skipped += 1
            print(f"  [SKIP] {rel_xnu} (identical)")
            return
        assert content.count("{") == content.count("}"), f"{rel_xnu}: unbalanced braces"
        open(path, "w").write(content)
        self.created += 1
        print(f"  [NEW ] {rel_xnu} ({len(content)} B)")


def patch_usb(p: Patcher):
    print("\n=== 1. USB self-heal (f37b -> xnu-12377) ===")
    p.patch_file("bsd/sys/vayu_usbnet.h", [
        ("usb_h_decls", "vayu_usbnet_ecm_is_configured(void);",
         "void vayu_usbnet_setup_arm(void);\n\n"
         "/* ---- the ECM side, for the event loop -------------------------------------------------------- */\n\n"
         "void vayu_usbnet_ecm_init(void);        /* level 3: en2 and its address, once the controller runs */\n"
         "void vayu_usbnet_ecm_ep_event(unsigned int phys, uint32_t event, uint32_t status, uint32_t param);\n"
         "void vayu_usbnet_ecm_disconnect(void);\n"
         "void vayu_usbnet_ecm_reset(void);\n"
         "void vayu_usbnet_ecm_connect(void);\n"
         "void vayu_usbnet_ecm_counters(void);",
         "void vayu_usbnet_setup_arm(void);\n"
         "void vayu_usbnet_setup_done(void);\n"
         "bool vayu_usbnet_stable(void);\n\n"
         "/* ---- the ECM side, for the event loop -------------------------------------------------------- */\n\n"
         "void vayu_usbnet_ecm_init(void);        /* level 3: en2 and its address, once the controller runs */\n"
         "void vayu_usbnet_ecm_ep_event(unsigned int phys, uint32_t event, uint32_t status, uint32_t param);\n"
         "void vayu_usbnet_ecm_disconnect(void);\n"
         "void vayu_usbnet_ecm_reset(void);\n"
         "void vayu_usbnet_ecm_connect(void);\n"
         "void vayu_usbnet_ecm_quiesce_soft(void);\n"
         "bool vayu_usbnet_ecm_is_configured(void);\n"
         "void vayu_usbnet_ecm_counters(void);"),
    ])

    p.patch_file("bsd/dev/vayu_usbnet_ecm.c", [
        ("ecm_vars", "static bool usbnet_configured_ok;",
         "static bool ep0_configured;\n"
         "static int ep0_active = -1;             /* the ep0 direction with a transfer under way (phys), or -1 */\n"
         "static uint32_t ep0_rsc;",
         "static bool ep0_configured;\n"
         "static bool usbnet_configured_ok;\n"
         "static bool ep0_status_wanted;\n"
         "static int ep0_active = -1;             /* the ep0 direction with a transfer under way (phys), or -1 */\n"
         "static uint32_t ep0_rsc;"),
        ("ecm_set_cfg", "usbnet_configured_ok = ep0_configured;",
         "\t\t\tep0_configured = usbnet_configured();\n"
         "\t\t\tif (!ep0_configured) {\n"
         "\t\t\t\tep0_stall();    /* (the host sees the failure: no configured link over dead endpoints) */\n"
         "\t\t\t\treturn;\n"
         "\t\t\t}\n"
         "\t\t\tprintf(\"vayu-usbnet: configured: the endpoints are on\\n\");\n"
         "\t\t} else if (value == 0) {\n"
         "\t\t\tusbnet_data_stop();\n"
         "\t\t\tep0_configured = false;\n"
         "\t\t\tprintf(\"vayu-usbnet: unconfigured\\n\");",
         "\t\t\tep0_configured = usbnet_configured();\n"
         "\t\t\tusbnet_configured_ok = ep0_configured;\n"
         "\t\t\tif (!ep0_configured) {\n"
         "\t\t\t\tep0_stall();    /* (the host sees the failure: no configured link over dead endpoints) */\n"
         "\t\t\t\treturn;\n"
         "\t\t\t}\n"
         "\t\t\tprintf(\"vayu-usbnet: configured: the endpoints are on\\n\");\n"
         "\t\t} else if (value == 0) {\n"
         "\t\t\tusbnet_data_stop();\n"
         "\t\t\tep0_configured = false;\n"
         "\t\t\tusbnet_configured_ok = false;\n"
         "\t\t\tprintf(\"vayu-usbnet: unconfigured\\n\");"),
        ("ecm_ep0_complete", "vayu_usbnet_setup_done();",
         "\tif (phys == USB_EP_EP0OUT) {\n"
         "\t\tif (ep0_state == EP0_STATUS_OUT_SENT) {\n"
         "\t\t\tep0_restart();\n"
         "\t\t\treturn;\n"
         "\t\t}\n"
         "\t\tif (ep0_state != EP0_ARMED) {\n"
         "\t\t\t/* (the host gave up on the request and sent a new SETUP: start over) */\n"
         "\t\t\tprintf(\"vayu-usbnet: ep0: a SETUP while state %u was pending\\n\", ep0_state);\n"
         "\t\t}\n"
         "\t\tep0_setup();\n"
         "\t\treturn;\n"
         "\t}\n"
         "\tif (ep0_state == EP0_DATA_SENT) {\n"
         "\t\tep0_state = EP0_STATUS_OUT;     /* (the status of a control-IN is an OUT) */\n"
         "\t\treturn;\n"
         "\t}",
         "\tif (phys == USB_EP_EP0OUT) {\n"
         "\t\tif (ep0_state == EP0_STATUS_OUT_SENT) {\n"
         "\t\t\tep0_restart();\n"
         "\t\t\treturn;\n"
         "\t\t}\n"
         "\t\tvayu_usbnet_setup_done();\n"
         "\t\tif (ep0_state != EP0_ARMED) {\n"
         "\t\t\t/* (the host gave up on the request and sent a new SETUP: start over) */\n"
         "\t\t\tprintf(\"vayu-usbnet: ep0: a SETUP while state %u was pending\\n\", ep0_state);\n"
         "\t\t}\n"
         "\t\tep0_setup();\n"
         "\t\treturn;\n"
         "\t}\n"
         "\tif (ep0_state == EP0_DATA_SENT) {\n"
         "\t\tep0_state = EP0_STATUS_OUT;     /* (the status of a control-IN is an OUT) */\n"
         "\t\tif (ep0_status_wanted) {\n"
         "\t\t\tep0_status_wanted = false;\n"
         "\t\t\tep0_status_out();\n"
         "\t\t}\n"
         "\t\treturn;\n"
         "\t}"),
        ("ecm_ep0_notready", "ep0_status_wanted = true;",
         "\tif (phys == USB_EP_EP0OUT && (status & 3) == 2 && ep0_state == EP0_STATUS_OUT) {\n"
         "\t\tep0_status_out();\n"
         "\t\treturn;\n"
         "\t}\n"
         "\tprintf(\"vayu-usbnet: ep0: not ready %u in state %u\\n\", status, ep0_state);",
         "\tif (phys == USB_EP_EP0OUT && (status & 3) == 2 && ep0_state == EP0_STATUS_OUT) {\n"
         "\t\tep0_status_out();\n"
         "\t\treturn;\n"
         "\t}\n"
         "\tif (vayu_usbnet_stable() && phys == USB_EP_EP0OUT && (status & 3) == 2 && ep0_state == EP0_DATA_SENT) {\n"
         "\t\tep0_status_wanted = true;\n"
         "\t\treturn;\n"
         "\t}\n"
         "\tprintf(\"vayu-usbnet: ep0: not ready %u in state %u\\n\", status, ep0_state);"),
        ("ecm_data_start", "usbnet_configured_ok = true;",
         "\tif (!usbnet_configured()) {\n"
         "\t\tep0_configured = false;\n"
         "\t\treturn false;\n"
         "\t}\n"
         "\tusbnet_out_fill();",
         "\tif (!usbnet_configured()) {\n"
         "\t\tep0_configured = false;\n"
         "\t\tusbnet_configured_ok = false;\n"
         "\t\treturn false;\n"
         "\t}\n"
         "\tusbnet_configured_ok = true;\n"
         "\tusbnet_out_fill();"),
        ("ecm_reset_quiesce_is_cfg", "vayu_usbnet_ecm_is_configured(void)",
         "void\nvayu_usbnet_ecm_reset(void)\n{\n"
         "\tusbnet_data_stop();\n"
         "\tep0_configured = false;\n"
         "\tep0_alt = 0;\n"
         "\t/* (a halt the host set does not outlive the reset: gadget.c dwc3_clear_stall_all_ep) */\n"
         "\tvayu_usbnet_ep_cmd(USB_EP_NOTIFY, USB_DEPCMD_CLEARSTALL, 0, 0, 0);\n"
         "\tvayu_usbnet_ep_cmd(USB_EP_OUT, USB_DEPCMD_CLEARSTALL, 0, 0, 0);\n"
         "\tvayu_usbnet_ep_cmd(USB_EP_IN, USB_DEPCMD_CLEARSTALL, 0, 0, 0);\n"
         "\t/* (an armed SETUP TRB lives through a bus reset, which is what ep0.c assumes; a request that was\n"
         "\t * under way is ended first, gadget.c:3360 dwc3_ep0_end_control_data) */\n"
         "\tif (ep0_state != EP0_ARMED) {\n"
         "\t\tep0_end();\n"
         "\t\tvayu_usbnet_ep_cmd(USB_EP_EP0OUT, USB_DEPCMD_SETSTALL, 0, 0, 0);\n"
         "\t\tep0_restart();\n"
         "\t}\n"
         "}\n\n"
         "void\nvayu_usbnet_ecm_disconnect(void)\n{\n"
         "\tusbnet_data_stop();\n"
         "\tep0_configured = false;\n"
         "\tep0_alt = 0;\n"
         "\tif (ep0_state != EP0_ARMED) {\n"
         "\t\tep0_end();\n"
         "\t\tep0_restart();\n"
         "\t}\n"
         "}",
         "void\nvayu_usbnet_ecm_reset(void)\n{\n"
         "\tusbnet_data_stop();\n"
         "\tep0_configured = false;\n"
         "\tusbnet_configured_ok = false;\n"
         "\tep0_alt = 0;\n"
         "\tep0_status_wanted = false;\n"
         "\t/* (a halt the host set does not outlive the reset: gadget.c dwc3_clear_stall_all_ep) */\n"
         "\tvayu_usbnet_ep_cmd(USB_EP_NOTIFY, USB_DEPCMD_CLEARSTALL, 0, 0, 0);\n"
         "\tvayu_usbnet_ep_cmd(USB_EP_OUT, USB_DEPCMD_CLEARSTALL, 0, 0, 0);\n"
         "\tvayu_usbnet_ep_cmd(USB_EP_IN, USB_DEPCMD_CLEARSTALL, 0, 0, 0);\n"
         "\tif (vayu_usbnet_stable()) {\n"
         "\t\tep0_end();\n"
         "\t\tep0_length = 0;\n"
         "\t\tep0_wlength = 0;\n"
         "\t\tep0_restart();\n"
         "\t} else if (ep0_state != EP0_ARMED) {\n"
         "\t\tep0_end();\n"
         "\t\tvayu_usbnet_ep_cmd(USB_EP_EP0OUT, USB_DEPCMD_SETSTALL, 0, 0, 0);\n"
         "\t\tep0_restart();\n"
         "\t}\n"
         "}\n\n"
         "void\nvayu_usbnet_ecm_quiesce_soft(void)\n{\n"
         "\tusbnet_data_stop();\n"
         "\tep0_end();\n"
         "\tep0_configured = false;\n"
         "\tusbnet_configured_ok = false;\n"
         "\tep0_alt = 0;\n"
         "\tep0_status_wanted = false;\n"
         "\tep0_length = 0;\n"
         "\tep0_wlength = 0;\n"
         "\tep0_state = EP0_ARMED;\n"
         "\tep0_active = -1;\n"
         "}\n\n"
         "void\nvayu_usbnet_ecm_disconnect(void)\n{\n"
         "\tusbnet_data_stop();\n"
         "\tep0_configured = false;\n"
         "\tusbnet_configured_ok = false;\n"
         "\tep0_alt = 0;\n"
         "\tep0_status_wanted = false;\n"
         "\tif (vayu_usbnet_stable()) {\n"
         "\t\tep0_end();\n"
         "\t\tep0_length = 0;\n"
         "\t\tep0_wlength = 0;\n"
         "\t\tep0_restart();\n"
         "\t} else if (ep0_state != EP0_ARMED) {\n"
         "\t\tep0_end();\n"
         "\t\tep0_restart();\n"
         "\t}\n"
         "}\n\n"
         "bool\nvayu_usbnet_ecm_is_configured(void)\n{\n"
         "\treturn ep0_configured && usbnet_configured_ok;\n"
         "}"),
    ])

    p.patch_file("bsd/dev/vayu_usbnet.c", [
        ("usb_includes_externs", "kernel_thread_start_priority",
         "#include <sys/vayu_loader.h>\n"
         "#include <sys/vayu_usbnet.h>\n",
         "#include <sys/vayu_loader.h>\n"
         "#include <sys/vayu_spmi.h>\n"
         "#include <sys/vayu_usbnet.h>\n\n"
         "extern kern_return_t kernel_thread_start_priority(thread_continue_t continuation, void *parameter,\n"
         "    integer_t priority, thread_t *new_thread);\n"),
        ("usb_defs_and_vbus", "usb_vbus_present(void)",
         "#define DCFG_SPEED_MASK         0x7u\n"
         "#define DCFG_DEVADDR_MASK       USB_DCFG_DEVADDR\n",
         "#define GUCTL1_TX_IPGAP_LINECHECK_DIS (1u << 28) /* sm8150.dtsi: snps,dis-tx-ipgap-linecheck-quirk */\n"
         "#define DCFG_SPEED_MASK         0x7u\n"
         "#define DCFG_DEVADDR_MASK       USB_DCFG_DEVADDR\n"
         "#define DCFG_LPMCAP             (1u << 22)\n"
         "#define DCTL_HIRDTHRES_MASK     (0x1fu << 24)\n"
         "#define DCTL_LPM_NYET_THRES_MASK (0xfu << 20)\n"
         "#define DCTL_U1U2_MASK          ((1u << 9) | (1u << 10) | (1u << 11) | (1u << 12))\n"
         "#define USB_RECOVERY_GRACE_MS   3000u\n"
         "#define USB_RECOVERY_MAX_MS     30000u\n"
         "#define USB_RECOVERY_DETACH_MS  300u\n"
         "#define USB_RECOVERY_MAX_TRIES  5u\n"
         "#define USB_THREAD_PRI_STABLE   92\n"),
        ("usb_state_vars", "usb_unplugged_ms;",
         "static uint32_t usb_level;              /* vayu_usbnet=: what the thread was started for */\n"
         "static uint32_t usb_delay = 30;         /* usbnet_delay=: seconds before the loader is asked */\n"
         "static uint32_t usb_ip = 0x0a0b0002;    /* usbnet_ip=: 10.11.0.2, one uint32 */",
         "static uint32_t usb_level;              /* vayu_usbnet=: what the thread was started for */\n"
         "static uint32_t usb_idle_ms = 5;        /* f37b: keep 5ms while plugged so SET_CONFIGURATION never times out */\n"
         "static uint32_t usb_unplugged_ms;       /* f37b: 200ms deep idle poll strictly when !usb_vbus_present() */\n"
         "static uint32_t usb_stable;             /* vayu_usb_stable=1: SM8150 quirks + safe EP0 + auto recovery */\n"
         "static uint32_t usb_delay = 30;         /* usbnet_delay=: seconds before the loader is asked */\n"
         "static uint32_t usb_ip = 0x0a0b0002;    /* usbnet_ip=: 10.11.0.2, one uint32 */\n"
         "static bool usb_was_addressed;\n"
         "static bool usb_recovery_armed;\n"
         "static uint64_t usb_recovery_deadline;\n"
         "static uint32_t usb_recovery_wait_ms;\n"
         "static uint32_t usb_recovery_tries;\n"
         "static uint32_t usb_recoveries_total;\n\n"
         "bool\nvayu_usbnet_stable(void)\n{\n"
         "\treturn usb_stable != 0;\n"
         "}\n\n"
         "/* PM8150B USBIN_RT_STS (0x213:0x10 bit 4): VBUS present. Cached 1s; fails safe true. */\n"
         "static bool\nusb_vbus_present(void)\n{\n"
         "\tstatic uint64_t next_check = 0;\n"
         "\tstatic bool cached = true;\n"
         "\tuint64_t now = mach_absolute_time();\n"
         "\tuint8_t usbin = 0;\n\n"
         "\tif (now < next_check) {\n"
         "\t\treturn cached;\n"
         "\t}\n"
         "\tclock_interval_to_deadline(1000, NSEC_PER_MSEC, &next_check);\n"
         "\tif (hakios_spmi_peek(0x213, 0x10, &usbin)) {\n"
         "\t\tcached = (usbin & 0x10) != 0;\n"
         "\t} else {\n"
         "\t\tcached = true;\n"
         "\t}\n"
         "\treturn cached;\n"
         "}"),
        ("usb_ep_cmd_timeout_and_lock", "usb_phy_lock == 0 && usb_stable == 0",
         "\tvayu_usbnet_wr(DEP(phys, 0xc), cmd | USB_DEPCMD_CMDACT);\n"
         "\tfor (unsigned int i = 0; i < 100; i++) {        /* 100 x 100 us: 10 ms */\n"
         "\t\treg = rd(dwc3, DEP(phys, 0xc));\n"
         "\t\tif ((reg & USB_DEPCMD_CMDACT) == 0) {\n"
         "\t\t\tdone = true;\n"
         "\t\t\tbreak;\n"
         "\t\t}\n"
         "\t\tdelay(100);\n"
         "\t}\n"
         "\tif (saved != 0) {\n"
         "\t\tvayu_usbnet_wr(GUSB2PHYCFG0, cfg | saved);\n"
         "\t}\n"
         "\tif (!done) {\n"
         "\t\tprintf(\"vayu-usbnet: ep%u: command %#x does not complete in 10 ms\\n\", phys, cmd & 0xf);\n"
         "\t\treturn 0x10;\n"
         "\t}\n"
         "\tif (rsc != NULL) {\n"
         "\t\t*rsc = USB_DEPCMD_GET_RSC(reg);\n"
         "\t}\n"
         "\tif (((reg >> 12) & 0xf) != 0) {\n"
         "\t\tprintf(\"vayu-usbnet: ep%u: command %#x: status %u\\n\", phys, cmd & 0xf, (reg >> 12) & 0xf);\n"
         "\t\treturn (int)((reg >> 12) & 0xf);\n"
         "\t}\n"
         "\treturn 0;\n"
         "}\n\n"
         "int\nvayu_usbnet_ep_cmd_rsc(unsigned int phys, uint32_t cmd, uint32_t param0, uint32_t param1, uint32_t param2,\n"
         "    uint32_t *rsc)\n{\n"
         "\tint result;\n\n"
         "\tif (usb_phy_lock == 0) {\n"
         "\t\treturn ep_cmd_rsc_run(phys, cmd, param0, param1, param2, rsc);\n"
         "\t}",
         "\tvayu_usbnet_wr(DEP(phys, 0xc), cmd | USB_DEPCMD_CMDACT);\n"
         "\t{\n"
         "\t\tunsigned int limit = usb_stable != 0 ? 400u : 100u;\n"
         "\t\tfor (unsigned int i = 0; i < limit; i++) {\n"
         "\t\t\treg = rd(dwc3, DEP(phys, 0xc));\n"
         "\t\t\tif ((reg & USB_DEPCMD_CMDACT) == 0) {\n"
         "\t\t\t\tdone = true;\n"
         "\t\t\t\tbreak;\n"
         "\t\t\t}\n"
         "\t\t\tdelay(i < 100 ? 100 : 1000);\n"
         "\t\t}\n"
         "\t}\n"
         "\tif (saved != 0) {\n"
         "\t\tvayu_usbnet_wr(GUSB2PHYCFG0, cfg | saved);\n"
         "\t}\n"
         "\tif (!done) {\n"
         "\t\tprintf(\"vayu-usbnet: ep%u: command %#x does not complete in %u ms\\n\", phys, cmd & 0xf,\n"
         "\t\t    usb_stable != 0 ? 310u : 10u);\n"
         "\t\treturn 0x10;\n"
         "\t}\n"
         "\tif (rsc != NULL) {\n"
         "\t\t*rsc = USB_DEPCMD_GET_RSC(reg);\n"
         "\t}\n"
         "\tif (((reg >> 12) & 0xf) != 0) {\n"
         "\t\tprintf(\"vayu-usbnet: ep%u: command %#x: status %u\\n\", phys, cmd & 0xf, (reg >> 12) & 0xf);\n"
         "\t\treturn (int)((reg >> 12) & 0xf);\n"
         "\t}\n"
         "\treturn 0;\n"
         "}\n\n"
         "int\nvayu_usbnet_ep_cmd_rsc(unsigned int phys, uint32_t cmd, uint32_t param0, uint32_t param1, uint32_t param2,\n"
         "    uint32_t *rsc)\n{\n"
         "\tint result;\n\n"
         "\tif (usb_phy_lock == 0 && usb_stable == 0) {\n"
         "\t\treturn ep_cmd_rsc_run(phys, cmd, param0, param1, param2, rsc);\n"
         "\t}"),
        ("usb_setup_arm_safe", "vayu_usbnet_setup_done(void)",
         "void\nvayu_usbnet_setup_arm(void)\n{\n"
         "\tuint64_t trb = vayu_usbnet_dma_pa(USB_DMA_EP0_TRB);\n\n"
         "\tvayu_usbnet_trb(USB_DMA_EP0_TRB, vayu_usbnet_dma_pa(USB_DMA_EP0_SETUP), 8,\n"
         "\t    USB_TRB_HWO | USB_TRB_LST | USB_TRB_ISP_IMI | USB_TRB_IOC | USB_TRB_TYPE(USB_TRBCTL_CONTROL_SETUP));\n"
         "\tif (vayu_usbnet_ep_cmd(USB_EP_EP0OUT, USB_DEPCMD_STARTTRANSFER, (uint32_t)(trb >> 32), (uint32_t)trb, 0) != 0) {\n"
         "\t\tprintf(\"vayu-usbnet: ep0: the SETUP transfer cannot be started\\n\");\n"
         "\t}\n"
         "}",
         "static uint32_t ep0_setup_rsc;\n"
         "static bool ep0_setup_active;\n\n"
         "void\nvayu_usbnet_setup_done(void)\n{\n"
         "\tep0_setup_active = false;\n"
         "\tif (usb_stable != 0) {\n"
         "\t\tep0_setup_rsc = 0;\n"
         "\t}\n"
         "}\n\n"
         "void\nvayu_usbnet_setup_arm(void)\n{\n"
         "\tuint64_t trb = vayu_usbnet_dma_pa(USB_DMA_EP0_TRB);\n\n"
         "\tif (usb_stable != 0) {\n"
         "\t\tint error = 0;\n"
         "\t\tif (ep0_setup_active) {\n"
         "\t\t\tuint32_t ctrl = 0, sz = 0;\n"
         "\t\t\t/* xnu-12377 WB DMA: vayu_usbnet_trb_read() runs vayu_usbnet_for_cpu() safely */\n"
         "\t\t\tvayu_usbnet_trb_read(USB_DMA_EP0_TRB, &ctrl, &sz);\n"
         "\t\t\tif ((ctrl & USB_TRB_HWO) != 0 && ((ctrl >> 4) & 0x3f) == USB_TRBCTL_CONTROL_SETUP) {\n"
         "\t\t\t\treturn;\n"
         "\t\t\t}\n"
         "\t\t\tep0_setup_active = false;\n"
         "\t\t\tep0_setup_rsc = 0;\n"
         "\t\t}\n"
         "\t\tfor (unsigned int attempt = 0; attempt < 5; attempt++) {\n"
         "\t\t\tuint32_t rsc = 0;\n"
         "\t\t\tvayu_usbnet_trb(USB_DMA_EP0_TRB, vayu_usbnet_dma_pa(USB_DMA_EP0_SETUP), 8,\n"
         "\t\t\t    USB_TRB_HWO | USB_TRB_LST | USB_TRB_ISP_IMI | USB_TRB_IOC |\n"
         "\t\t\t    USB_TRB_TYPE(USB_TRBCTL_CONTROL_SETUP));\n"
         "\t\t\terror = vayu_usbnet_ep_cmd_rsc(USB_EP_EP0OUT, USB_DEPCMD_STARTTRANSFER,\n"
         "\t\t\t    (uint32_t)(trb >> 32), (uint32_t)trb, 0, &rsc);\n"
         "\t\t\tif (error == 0) {\n"
         "\t\t\t\tep0_setup_rsc = rsc;\n"
         "\t\t\t\tep0_setup_active = true;\n"
         "\t\t\t\treturn;\n"
         "\t\t\t}\n"
         "\t\t\tif (ep0_setup_rsc != 0) {\n"
         "\t\t\t\tvayu_usbnet_ep_cmd(USB_EP_EP0OUT, USB_DEPCMD_ENDTRANSFER | USB_DEPCMD_FORCERM |\n"
         "\t\t\t\t    USB_DEPCMD_CMDIOC | USB_DEPCMD_PARAM(ep0_setup_rsc), 0, 0, 0);\n"
         "\t\t\t\tep0_setup_rsc = 0;\n"
         "\t\t\t\tdelay(1000);\n"
         "\t\t\t} else {\n"
         "\t\t\t\tdelay(500);\n"
         "\t\t\t}\n"
         "\t\t}\n"
         "\t\tprintf(\"vayu-usbnet: ep0: SETUP STARTTRANSFER failed (%d); core recovery armed\\n\", error);\n"
         "\t\treturn;\n"
         "\t}\n"
         "\tvayu_usbnet_trb(USB_DMA_EP0_TRB, vayu_usbnet_dma_pa(USB_DMA_EP0_SETUP), 8,\n"
         "\t    USB_TRB_HWO | USB_TRB_LST | USB_TRB_ISP_IMI | USB_TRB_IOC | USB_TRB_TYPE(USB_TRBCTL_CONTROL_SETUP));\n"
         "\tif (vayu_usbnet_ep_cmd(USB_EP_EP0OUT, USB_DEPCMD_STARTTRANSFER, (uint32_t)(trb >> 32), (uint32_t)trb, 0) != 0) {\n"
         "\t\tprintf(\"vayu-usbnet: ep0: the SETUP transfer cannot be started\\n\");\n"
         "\t}\n"
         "}"),
        ("usb_dwc3_take_and_recovery", "usb_recovery_poll(void)",
         "static bool\ndwc3_take(void)\n{\n"
         "\tuint32_t gctl, dcfg;\n\n"
         "\t/*\n"
         "\t * (1) gadget.c:2150 dwc3_gadget_run_stop(is_on = 0): UEFI's transfers ended first (the data book\n"
         "\t * wants no active transfer when RUN_STOP drops, gadget.c:2200), then RUN_STOP, then UEFI's events\n"
         "\t * acknowledged until the core halts: \"Controller is not halted until the events are acknowledged\"\n"
         "\t * (gadget.c:2216). Run 051220 (usb2): without that, DEVCTRLHLT never came.\n"
         "\t */\n"
         "\treg_write_logged(\"DEVTEN\", DEVTEN, 0);\n"
         "\tfor (unsigned int phys = 0; phys < 16; phys++) {\n"
         "\t\tuint32_t rsc = (rd(dwc3, DEP(phys, 0xc)) >> 16) & 0x7f;     /* the last STARTTRANSFER's index */\n\n"
         "\t\tif ((rd(dwc3, DALEPENA) & (1u << phys)) == 0) {\n"
         "\t\t\tcontinue;\n"
         "\t\t}\n"
         "\t\tprintf(\"vayu-usbnet: ep%u (UEFI's): ENDTRANSFER rsc %u: %d\\n\", phys, rsc, vayu_usbnet_ep_cmd(phys,\n"
         "\t\t    USB_DEPCMD_ENDTRANSFER | USB_DEPCMD_FORCERM | USB_DEPCMD_CMDIOC | USB_DEPCMD_PARAM(rsc), 0, 0, 0));\n"
         "\t\tdelay(100);\n"
         "\t}\n"
         "\treg_write_logged(\"DCTL\", DCTL, rd(dwc3, DCTL) & ~DCTL_RUN_STOP);\n"
         "\tfor (unsigned int ms = 0; ms < 500 && (rd(dwc3, DSTS) & DSTS_DEVCTRLHLT) == 0; ms++) {\n"
         "\t\tuint32_t pending = rd(dwc3, GEVNTCOUNT(0)) & 0xfffc;\n\n"
         "\t\tif (pending != 0) {\n"
         "\t\t\tvayu_usbnet_wr(GEVNTCOUNT(0), pending);      /* (UEFI's events, unread: acknowledged) */\n"
         "\t\t}\n"
         "\t\tdelay_for_interval(1, NSEC_PER_MSEC);\n"
         "\t}\n"
         "\tprintf(\"vayu-usbnet: DSTS %08x, GEVNTCOUNT0 %08x after the stop\\n\", rd(dwc3, DSTS), rd(dwc3, GEVNTCOUNT(0)));\n"
         "\tif ((rd(dwc3, DSTS) & DSTS_DEVCTRLHLT) == 0) {\n"
         "\t\t/* (UEFI's transfers may still be active; the core soft reset below stops the device anyway) */\n"
         "\t\tprintf(\"vayu-usbnet: DSTS.DEVCTRLHLT does not come up in 500 ms; soft reset anyway\\n\");\n"
         "\t}\n\n"
         "\t/* (2) core.c:206 dwc3_core_soft_reset */\n"
         "\treg_write_logged(\"DCTL\", DCTL, rd(dwc3, DCTL) | DCTL_CSFTRST);\n"
         "\tif (!wait_bits(DCTL, DCTL_CSFTRST, false, 100)) {\n"
         "\t\tprintf(\"vayu-usbnet: DCTL.CSFTRST does not clear\\n\");\n"
         "\t\treturn false;\n"
         "\t}\n"
         "\t/* the data book's PHY sync delay after a soft reset (core.c:206, then msleep(50)) */\n"
         "\tdelay_for_interval(50, NSEC_PER_MSEC);\n\n"
         "\t/* (3) device mode; GCTL, GUSB2PHYCFG0 and GUSB3PIPECTL0 otherwise as UEFI left them */\n"
         "\tgctl = rd(dwc3, GCTL);\n"
         "\tif ((gctl & GCTL_PRTCAP_MASK) != GCTL_PRTCAP_DEVICE) {\n"
         "\t\treg_write_logged(\"GCTL\", GCTL, (gctl & ~GCTL_PRTCAP_MASK) | GCTL_PRTCAP_DEVICE);\n"
         "\t}\n"
         "\tprintf(\"vayu-usbnet: GCTL %08x, GUSB2PHYCFG0 %08x\\n\", rd(dwc3, GCTL), rd(dwc3, GUSB2PHYCFG0));\n\n"
         "\t/* (4) event buffer 0 (core.c: dwc3_event_buffers_setup); 1..3 only masked away */\n"
         "\treg_write_logged(\"GEVNTADRLO0\", GEVNTADRLO(0), (uint32_t)vayu_usbnet_dma_pa(USB_DMA_EVENTS));\n"
         "\treg_write_logged(\"GEVNTADRHI0\", GEVNTADRHI(0), (uint32_t)(vayu_usbnet_dma_pa(USB_DMA_EVENTS) >> 32));\n"
         "\t/* (INTMASK: no interrupt is routed; the controller writes events all the same) */\n"
         "\treg_write_logged(\"GEVNTSIZ0\", GEVNTSIZ(0), USB_EVENT_SIZE | GEVNTSIZ_INTMASK);\n"
         "\treg_write_logged(\"GEVNTCOUNT0\", GEVNTCOUNT(0), 0);\n"
         "\tfor (unsigned int n = 1; n < 4; n++) {\n"
         "\t\tchar name[16];\n\n"
         "\t\tif (rd(dwc3, GEVNTSIZ(n)) == 0) {\n"
         "\t\t\tcontinue;\n"
         "\t\t}\n"
         "\t\tsnprintf(name, sizeof(name), \"GEVNTSIZ%u\", n);\n"
         "\t\treg_write_logged(name, GEVNTSIZ(n), rd(dwc3, GEVNTSIZ(n)) | GEVNTSIZ_INTMASK);\n"
         "\t}\n\n"
         "\t/* (5) high speed, address 0 (gadget.c:2165, the run_stop's DCFG) */\n"
         "\tdcfg = rd(dwc3, DCFG) & ~(DCFG_SPEED_MASK | DCFG_DEVADDR_MASK);\n"
         "\treg_write_logged(\"DCFG\", DCFG, dcfg);\n\n"
         "\t/* (6) the endpoints */\n"
         "\tif (!dwc3_endpoints()) {\n"
         "\t\treturn false;\n"
         "\t}\n"
         "\t/* the loader's FIFOs (GTXFIFOSIZ(0) is ep0's): used as they are, not resized */\n"
         "\tprintf(\"vayu-usbnet: GTXFIFOSIZ 1 %08x, 2 %08x%s\\n\", rd(dwc3, GTXFIFOSIZ(1)), rd(dwc3, GTXFIFOSIZ(2)),\n"
         "\t    rd(dwc3, GTXFIFOSIZ(1)) != 0 && rd(dwc3, GTXFIFOSIZ(2)) != 0 ? \"\" :\n"
         "\t    \": NOT ALLOCATED, the notify and bulk IN endpoints will not move\");\n\n"
         "\t/* (7) one SETUP TRB waiting (ep0.c: dwc3_ep0_out_start) */\n"
         "\tvayu_usbnet_setup_arm();\n\n"
         "\t/* (8) the events the loop wants (core.h:405-416) */\n"
         "\treg_write_logged(\"DEVTEN\", DEVTEN, DEVTEN_DISCONNECT | DEVTEN_USBRST | DEVTEN_CONNECTDONE | DEVTEN_ULSTCNG);\n\n"
         "\t/* (9) and run (gadget.c:2185) */\n"
         "\treg_write_logged(\"DCTL\", DCTL, rd(dwc3, DCTL) | DCTL_RUN_STOP);\n"
         "\tif (!wait_bits(DSTS, DSTS_DEVCTRLHLT, false, 100)) {\n"
         "\t\tprintf(\"vayu-usbnet: DSTS.DEVCTRLHLT does not clear: the controller does not run\\n\");\n"
         "\t\treturn false;\n"
         "\t}\n"
         "\tprintf(\"vayu-usbnet: running as a USB device (ECM), waiting for the host\\n\");\n"
         "\treturn true;\n"
         "}",
         "static bool\ndwc3_take_internal(bool is_recovery)\n{\n"
         "\tuint32_t gctl, dcfg, dctl;\n\n"
         "\treg_write_logged(\"DEVTEN\", DEVTEN, 0);\n"
         "\tif (!is_recovery) {\n"
         "\t\tfor (unsigned int phys = 0; phys < 16; phys++) {\n"
         "\t\t\tuint32_t rsc = (rd(dwc3, DEP(phys, 0xc)) >> 16) & 0x7f;\n\n"
         "\t\t\tif ((rd(dwc3, DALEPENA) & (1u << phys)) == 0) {\n"
         "\t\t\t\tcontinue;\n"
         "\t\t\t}\n"
         "\t\t\tprintf(\"vayu-usbnet: ep%u (UEFI's): ENDTRANSFER rsc %u: %d\\n\", phys, rsc, vayu_usbnet_ep_cmd(phys,\n"
         "\t\t\t    USB_DEPCMD_ENDTRANSFER | USB_DEPCMD_FORCERM | USB_DEPCMD_CMDIOC | USB_DEPCMD_PARAM(rsc), 0, 0, 0));\n"
         "\t\t\tdelay(100);\n"
         "\t\t}\n"
         "\t}\n"
         "\treg_write_logged(\"DCTL\", DCTL, rd(dwc3, DCTL) & ~DCTL_RUN_STOP);\n"
         "\tfor (unsigned int ms = 0; ms < (is_recovery ? 100u : 500u) && (rd(dwc3, DSTS) & DSTS_DEVCTRLHLT) == 0; ms++) {\n"
         "\t\tuint32_t pending = rd(dwc3, GEVNTCOUNT(0)) & 0xfffc;\n\n"
         "\t\tif (pending != 0) {\n"
         "\t\t\tvayu_usbnet_wr(GEVNTCOUNT(0), pending);\n"
         "\t\t}\n"
         "\t\tdelay_for_interval(1, NSEC_PER_MSEC);\n"
         "\t}\n"
         "\tprintf(\"vayu-usbnet: DSTS %08x, GEVNTCOUNT0 %08x after the stop\\n\", rd(dwc3, DSTS), rd(dwc3, GEVNTCOUNT(0)));\n"
         "\tif ((rd(dwc3, DSTS) & DSTS_DEVCTRLHLT) == 0) {\n"
         "\t\tprintf(\"vayu-usbnet: DSTS.DEVCTRLHLT does not come up in %u ms; soft reset anyway\\n\",\n"
         "\t\t    is_recovery ? 100u : 500u);\n"
         "\t}\n"
         "\tif (is_recovery) {\n"
         "\t\tdelay_for_interval(USB_RECOVERY_DETACH_MS, NSEC_PER_MSEC);\n"
         "\t\tusb_event_at = 0;\n"
         "\t\tusb_link_state = 0xffffffffu;\n"
         "\t}\n\n"
         "\treg_write_logged(\"DCTL\", DCTL, rd(dwc3, DCTL) | DCTL_CSFTRST);\n"
         "\tif (!wait_bits(DCTL, DCTL_CSFTRST, false, 100)) {\n"
         "\t\tprintf(\"vayu-usbnet: DCTL.CSFTRST does not clear\\n\");\n"
         "\t\treturn false;\n"
         "\t}\n"
         "\tdelay_for_interval(50, NSEC_PER_MSEC);\n\n"
         "\tgctl = rd(dwc3, GCTL);\n"
         "\tif ((gctl & GCTL_PRTCAP_MASK) != GCTL_PRTCAP_DEVICE) {\n"
         "\t\treg_write_logged(\"GCTL\", GCTL, (gctl & ~GCTL_PRTCAP_MASK) | GCTL_PRTCAP_DEVICE);\n"
         "\t}\n"
         "\tif (usb_stable != 0) {\n"
         "\t\tuint32_t phycfg = rd(dwc3, GUSB2PHYCFG0);\n"
         "\t\tuint32_t guctl1 = rd(dwc3, GUCTL1);\n\n"
         "\t\tif ((phycfg & (GUSB2PHYCFG_SUSPHY | GUSB2PHYCFG_ENBLSLPM)) != 0) {\n"
         "\t\t\treg_write_logged(\"GUSB2PHYCFG0\", GUSB2PHYCFG0,\n"
         "\t\t\t    phycfg & ~(GUSB2PHYCFG_SUSPHY | GUSB2PHYCFG_ENBLSLPM));\n"
         "\t\t}\n"
         "\t\tif ((guctl1 & GUCTL1_TX_IPGAP_LINECHECK_DIS) == 0) {\n"
         "\t\t\treg_write_logged(\"GUCTL1\", GUCTL1, guctl1 | GUCTL1_TX_IPGAP_LINECHECK_DIS);\n"
         "\t\t}\n"
         "\t}\n"
         "\tprintf(\"vayu-usbnet: GCTL %08x, GUSB2PHYCFG0 %08x\\n\", rd(dwc3, GCTL), rd(dwc3, GUSB2PHYCFG0));\n\n"
         "\treg_write_logged(\"GEVNTADRLO0\", GEVNTADRLO(0), (uint32_t)vayu_usbnet_dma_pa(USB_DMA_EVENTS));\n"
         "\treg_write_logged(\"GEVNTADRHI0\", GEVNTADRHI(0), (uint32_t)(vayu_usbnet_dma_pa(USB_DMA_EVENTS) >> 32));\n"
         "\treg_write_logged(\"GEVNTSIZ0\", GEVNTSIZ(0), USB_EVENT_SIZE | GEVNTSIZ_INTMASK);\n"
         "\treg_write_logged(\"GEVNTCOUNT0\", GEVNTCOUNT(0), 0);\n"
         "\tfor (unsigned int n = 1; n < 4; n++) {\n"
         "\t\tchar name[16];\n\n"
         "\t\tif (rd(dwc3, GEVNTSIZ(n)) == 0) {\n"
         "\t\t\tcontinue;\n"
         "\t\t}\n"
         "\t\tsnprintf(name, sizeof(name), \"GEVNTSIZ%u\", n);\n"
         "\t\treg_write_logged(name, GEVNTSIZ(n), rd(dwc3, GEVNTSIZ(n)) | GEVNTSIZ_INTMASK);\n"
         "\t}\n\n"
         "\tdcfg = rd(dwc3, DCFG) & ~(DCFG_SPEED_MASK | DCFG_DEVADDR_MASK);\n"
         "\tif (usb_stable != 0) {\n"
         "\t\tdcfg &= ~DCFG_LPMCAP;\n"
         "\t}\n"
         "\treg_write_logged(\"DCFG\", DCFG, dcfg);\n\n"
         "\tif (!dwc3_endpoints()) {\n"
         "\t\treturn false;\n"
         "\t}\n"
         "\tprintf(\"vayu-usbnet: GTXFIFOSIZ 1 %08x, 2 %08x%s\\n\", rd(dwc3, GTXFIFOSIZ(1)), rd(dwc3, GTXFIFOSIZ(2)),\n"
         "\t    rd(dwc3, GTXFIFOSIZ(1)) != 0 && rd(dwc3, GTXFIFOSIZ(2)) != 0 ? \"\" :\n"
         "\t    \": NOT ALLOCATED, the notify and bulk IN endpoints will not move\");\n\n"
         "\tep0_setup_active = false;\n"
         "\tep0_setup_rsc = 0;\n"
         "\tvayu_usbnet_setup_arm();\n\n"
         "\treg_write_logged(\"DEVTEN\", DEVTEN, DEVTEN_DISCONNECT | DEVTEN_USBRST | DEVTEN_CONNECTDONE | DEVTEN_ULSTCNG);\n\n"
         "\tdctl = rd(dwc3, DCTL);\n"
         "\tif (usb_stable != 0) {\n"
         "\t\tdctl &= ~(DCTL_HIRDTHRES_MASK | DCTL_LPM_NYET_THRES_MASK | DCTL_U1U2_MASK);\n"
         "\t}\n"
         "\treg_write_logged(\"DCTL\", DCTL, dctl | DCTL_RUN_STOP);\n"
         "\tif (!wait_bits(DSTS, DSTS_DEVCTRLHLT, false, 100)) {\n"
         "\t\tprintf(\"vayu-usbnet: DSTS.DEVCTRLHLT does not clear: the controller does not run\\n\");\n"
         "\t\treturn false;\n"
         "\t}\n"
         "\tprintf(\"vayu-usbnet: running as a USB device (ECM), waiting for the host\\n\");\n"
         "\treturn true;\n"
         "}\n\n"
         "static bool\ndwc3_take(void)\n{\n"
         "\treturn dwc3_take_internal(false);\n"
         "}\n\n"
         "static void\nusb_arm_recovery(void)\n{\n"
         "\tif (usb_stable == 0 || usb_recovery_armed) {\n"
         "\t\treturn;\n"
         "\t}\n"
         "\tusb_recovery_armed = true;\n"
         "\tusb_recovery_tries = 0;\n"
         "\tusb_recovery_wait_ms = USB_RECOVERY_GRACE_MS;\n"
         "\tclock_interval_to_deadline(usb_recovery_wait_ms, NSEC_PER_MSEC, &usb_recovery_deadline);\n"
         "}\n\n"
         "static void\nusb_recovery_poll(void)\n{\n"
         "\tuint32_t dcfg, dctl, dsts;\n\n"
         "\tif (usb_stable == 0 || usb_quiesced) {\n"
         "\t\treturn;\n"
         "\t}\n"
         "\tdcfg = rd(dwc3, DCFG);\n"
         "\tbool addressed = (dcfg & DCFG_DEVADDR_MASK) != 0;\n"
         "\tbool configured = vayu_usbnet_ecm_is_configured();\n"
         "\tif (addressed && configured) {\n"
         "\t\tusb_was_addressed = true;\n"
         "\t\tif (usb_recovery_armed) {\n"
         "\t\t\tusb_recovery_armed = false;\n"
         "\t\t\tusb_recovery_tries = 0;\n"
         "\t\t}\n"
         "\t\treturn;\n"
         "\t}\n"
         "\tif (addressed && !configured) {\n"
         "\t\t/* f37b: SET_ADDRESS completed but SET_CONFIGURATION #1 failed (e.g. host error -71) */\n"
         "\t\tusb_arm_recovery();\n"
         "\t}\n"
         "\tdctl = rd(dwc3, DCTL);\n"
         "\tdsts = rd(dwc3, DSTS);\n"
         "\tif ((dctl & DCTL_RUN_STOP) != 0 && (dsts & DSTS_DEVCTRLHLT) != 0) {\n"
         "\t\tusb_arm_recovery();\n"
         "\t}\n"
         "\tif (!usb_recovery_armed || mach_absolute_time() < usb_recovery_deadline) {\n"
         "\t\treturn;\n"
         "\t}\n"
         "\tif (!usb_vbus_present()) {\n"
         "\t\tusb_recovery_armed = false;\n"
         "\t\treturn;\n"
         "\t}\n"
         "\tif (usb_recovery_tries >= USB_RECOVERY_MAX_TRIES) {\n"
         "\t\tusb_recovery_armed = false;\n"
         "\t\tprintf(\"vayu-usbnet: recovery: no host after %u soft-resets (unplugged?); waiting quietly\\n\",\n"
         "\t\t    USB_RECOVERY_MAX_TRIES);\n"
         "\t\treturn;\n"
         "\t}\n"
         "\tusb_recovery_tries++;\n"
         "\tusb_recoveries_total++;\n"
         "\tprintf(\"vayu-usbnet: recovery #%u (try %u/%u): DEVADDR=%u cfg=%u for %u ms -> detach (%u ms) + CSFTRST\\n\",\n"
         "\t    usb_recoveries_total, usb_recovery_tries, USB_RECOVERY_MAX_TRIES,\n"
         "\t    (dcfg & DCFG_DEVADDR_MASK) >> 3, configured ? 1u : 0u, usb_recovery_wait_ms,\n"
         "\t    USB_RECOVERY_DETACH_MS);\n"
         "\tvayu_usbnet_ecm_quiesce_soft();\n"
         "\t(void)dwc3_take_internal(true);\n"
         "\tif (usb_recovery_wait_ms < USB_RECOVERY_MAX_MS) {\n"
         "\t\tusb_recovery_wait_ms *= 2;\n"
         "\t\tif (usb_recovery_wait_ms > USB_RECOVERY_MAX_MS) {\n"
         "\t\t\tusb_recovery_wait_ms = USB_RECOVERY_MAX_MS;\n"
         "\t\t}\n"
         "\t}\n"
         "\tclock_interval_to_deadline(usb_recovery_wait_ms, NSEC_PER_MSEC, &usb_recovery_deadline);\n"
         "}"),
        ("usb_event_one_arm", "if (usb_stable != 0 && usb_was_addressed)",
         "\t\tcase 0:\n"
         "\t\t\tprintf(\"vayu-usbnet: the host is gone (disconnect)\\n\");\n"
         "\t\t\tvayu_usbnet_ecm_disconnect();\n"
         "\t\t\tbreak;\n"
         "\t\tcase 1:\n"
         "\t\t\tprintf(\"vayu-usbnet: USB reset\\n\");\n"
         "\t\t\tvayu_usbnet_wr(USB_DCFG, vayu_usbnet_rd(USB_DCFG) & ~DCFG_DEVADDR_MASK);\n"
         "\t\t\tvayu_usbnet_ecm_reset();\n"
         "\t\t\tbreak;\n"
         "\t\tcase 2: {\n"
         "\t\t\tstatic const char *const speed[] = { \"high\", \"full\", \"low\", \"?\", \"super\" };\n"
         "\t\t\tuint32_t dsts = rd(dwc3, DSTS);\n\n"
         "\t\t\tprintf(\"vayu-usbnet: connect done: %s speed (DSTS %08x)\\n\",\n"
         "\t\t\t    speed[(dsts & 7) < 5 ? (dsts & 7) : 3], dsts);\n"
         "\t\t\tvayu_usbnet_ecm_connect();\n"
         "\t\t\tbreak;\n"
         "\t\t}",
         "\t\tcase 0:\n"
         "\t\t\tprintf(\"vayu-usbnet: the host is gone (disconnect)\\n\");\n"
         "\t\t\tvayu_usbnet_ecm_disconnect();\n"
         "\t\t\tif (usb_stable != 0 && usb_was_addressed) {\n"
         "\t\t\t\tusb_arm_recovery();\n"
         "\t\t\t}\n"
         "\t\t\tbreak;\n"
         "\t\tcase 1:\n"
         "\t\t\tprintf(\"vayu-usbnet: USB reset\\n\");\n"
         "\t\t\tvayu_usbnet_wr(USB_DCFG, vayu_usbnet_rd(USB_DCFG) & ~DCFG_DEVADDR_MASK);\n"
         "\t\t\tvayu_usbnet_ecm_reset();\n"
         "\t\t\tusb_arm_recovery();\n"
         "\t\t\tbreak;\n"
         "\t\tcase 2: {\n"
         "\t\t\tstatic const char *const speed[] = { \"high\", \"full\", \"low\", \"?\", \"super\" };\n"
         "\t\t\tuint32_t dsts = rd(dwc3, DSTS);\n\n"
         "\t\t\tprintf(\"vayu-usbnet: connect done: %s speed (DSTS %08x)\\n\",\n"
         "\t\t\t    speed[(dsts & 7) < 5 ? (dsts & 7) : 3], dsts);\n"
         "\t\t\tvayu_usbnet_ecm_connect();\n"
         "\t\t\tusb_arm_recovery();\n"
         "\t\t\tbreak;\n"
         "\t\t}"),
        ("usb_event_loop_vbus", "usb_recovery_poll();",
         "\t\tinterval = (count != 0 || quiet < 1000) ? 1 : 5;\n"
         "\t\tsaid += interval;\n"
         "\t\tif (said >= 30000) {\n"
         "\t\t\tsaid = 0;\n"
         "\t\t\tvayu_usbnet_ecm_counters();\n"
         "\t\t}\n"
         "\t\tdelay_for_interval(interval, NSEC_PER_MSEC);",
         "\t\tinterval = (count != 0 || quiet < 1000 || (usb_stable != 0 && usb_recovery_armed)) ? 1 : usb_idle_ms;\n"
         "\t\tif (count == 0 && quiet >= 1000 && usb_unplugged_ms > interval && !usb_recovery_armed && !usb_vbus_present()) {\n"
         "\t\t\tinterval = usb_unplugged_ms;\n"
         "\t\t}\n"
         "\t\tusb_recovery_poll();\n"
         "\t\tsaid += interval;\n"
         "\t\tif (said >= 30000) {\n"
         "\t\t\tsaid = 0;\n"
         "\t\t\tvayu_usbnet_ecm_counters();\n"
         "\t\t}\n"
         "\t\tdelay_for_interval(interval, NSEC_PER_MSEC);"),
        ("usb_init_f38_umbrella", "vayu_usb_unplugged_ms",
         "\t\tPE_parse_boot_argn(\"usbnet_ip\", &usb_ip, sizeof(usb_ip));\n"
         "\t\tif (!PE_parse_boot_argn(\"usb_handover\", &handover, sizeof(handover)) || handover != 1) {",
         "\t\tPE_parse_boot_argn(\"usbnet_ip\", &usb_ip, sizeof(usb_ip));\n"
         "\t\t{\n"
         "\t\t\tuint32_t f38 = 0;\n"
         "\t\t\tif (PE_parse_boot_argn(\"vayu_i27_f38\", &f38, sizeof(f38)) && f38 != 0) {\n"
         "\t\t\t\t/* f37b/f38: keep plugged usb_idle_ms=5; outdoors (!VBUS), 200ms cuts wakeups to 5 Hz */\n"
         "\t\t\t\tusb_stable = 1;\n"
         "\t\t\t\tusb_unplugged_ms = 200;\n"
         "\t\t\t}\n"
         "\t\t}\n"
         "\t\tPE_parse_boot_argn(\"vayu_usb_idle_ms\", &usb_idle_ms, sizeof(usb_idle_ms));\n"
         "\t\tif (usb_idle_ms < 5) usb_idle_ms = 5;\n"
         "\t\tif (usb_idle_ms > 200) usb_idle_ms = 200;\n"
         "\t\tPE_parse_boot_argn(\"vayu_usb_unplugged_ms\", &usb_unplugged_ms, sizeof(usb_unplugged_ms));\n"
         "\t\tif (usb_unplugged_ms > 500) usb_unplugged_ms = 500;\n"
         "\t\tPE_parse_boot_argn(\"vayu_usb_stable\", &usb_stable, sizeof(usb_stable));\n"
         "\t\tif (!PE_parse_boot_argn(\"usb_handover\", &handover, sizeof(handover)) || handover != 1) {"),
        ("usb_init_priority", "kernel_thread_start_priority(vayu_usbnet_thread",
         "\tif (kernel_thread_start(vayu_usbnet_thread, (void *)(uintptr_t)level, &thread) != KERN_SUCCESS) {",
         "\tif (usb_stable != 0) {\n"
         "\t\tprintf(\"vayu-usbnet: vayu_usb_stable=1 (SM8150 GUCTL1/LPM/SUSPHY quirks, safe EP0, prio %u, \"\n"
         "\t\t    \"idle=%u ms, unplugged=%u ms, auto detach+CSFTRST)\\n\",\n"
         "\t\t    USB_THREAD_PRI_STABLE, usb_idle_ms, usb_unplugged_ms);\n"
         "\t}\n"
         "\tif ((usb_stable != 0 ?\n"
         "\t    kernel_thread_start_priority(vayu_usbnet_thread, (void *)(uintptr_t)level, USB_THREAD_PRI_STABLE, &thread) :\n"
         "\t    kernel_thread_start(vayu_usbnet_thread, (void *)(uintptr_t)level, &thread)) != KERN_SUCCESS) {"),
    ])


def patch_wifi_awdl(p: Patcher):
    print("\n=== 2. Wi-Fi roaming (f37b) + AWDL (awdl0) -> xnu-12377 ===")
    p.write_new("bsd/sys/vayu_wifi_awdl.h", VAYU_WIFI_AWDL_H)
    p.write_new("bsd/dev/vayu_wifi_awdl.c", VAYU_WIFI_AWDL_C)

    if p.mode == "xnu":
        files_path = p.resolve("bsd/conf/files")
        if os.path.exists(files_path):
            p.patch_file("bsd/conf/files", [
                ("conf_files_awdl", "bsd/dev/vayu_wifi_awdl.c",
                 "bsd/dev/vayu_wifi_wmi.c\t\t\t\toptional scion_vayu",
                 "bsd/dev/vayu_wifi_wmi.c\t\t\t\toptional scion_vayu\n"
                 "bsd/dev/vayu_wifi_awdl.c\t\t\t\toptional scion_vayu"),
            ])

    p.patch_file("bsd/sys/vayu_wifi_scan.h", [
        ("scan_h_consec_fail", "vayu_scan_tx_consec_fail(void);",
         "void vayu_scan_tx_stats(uint32_t wmi_credits, uint32_t queued);\n\n#endif /* _SYS_VAYU_WIFI_SCAN_H_ */",
         "void vayu_scan_tx_stats(uint32_t wmi_credits, uint32_t queued);\n"
         "/* f37/f38 (vayu_wifi_roam_fix=1): consecutive HTT TX failures since last ACKed TX or RX MSDU. */\n"
         "uint32_t vayu_scan_tx_consec_fail(void);\n"
         "void vayu_scan_tx_consec_fail_reset(void);\n\n#endif /* _SYS_VAYU_WIFI_SCAN_H_ */"),
    ])

    p.patch_file("bsd/sys/vayu_wifi_sta.h", [
        ("sta_h_note_tx_ok", "vayu_sta_note_tx_ok(void);",
         "bool vayu_sta_serving(void);\n\n#endif /* _SYS_VAYU_WIFI_STA_H_ */",
         "bool vayu_sta_serving(void);\n"
         "/* f37/f38 (vayu_wifi_roam_fix=1): ACKed HTT TX proves AP reachability when FW filters beacons. */\n"
         "void vayu_sta_note_tx_ok(void);\n\n#endif /* _SYS_VAYU_WIFI_STA_H_ */"),
    ])

    p.patch_file("bsd/sys/vayu_wifi_net.h", [
        ("net_h_lease_stop", "vayu_net_lease_drop(void);",
         "void vayu_net_stop(void);\nbool vayu_net_linked(void);",
         "void vayu_net_stop(void);\n"
         "void vayu_net_stop_asked(void);\n"
         "void vayu_net_stop_lost(void);\n"
         "void vayu_net_lease_drop(void);\n"
         "bool vayu_net_linked(void);"),
    ])

    p.patch_file("bsd/dev/vayu_wifi_wmi.c", [
        ("wmi_awdl_inc", "vayu_wifi_awdl.h",
         "#include <sys/vayu_wifi_scan.h>\n#include <sys/vayu_wifi_sta.h>",
         "#include <sys/vayu_wifi_scan.h>\n#include <sys/vayu_wifi_awdl.h>\n#include <sys/vayu_wifi_sta.h>"),
        ("wmi_awdl_rx", "vayu_awdl_wmi_rx(",
         "\tid = rd32(d) & 0xffffffU;\n"
         "\twmi.events++;\n"
         "\tvayu_sta_wmi_rx(id, d + 4, len - 4);",
         "\tid = rd32(d) & 0xffffffU;\n"
         "\twmi.events++;\n"
         "\tif (vayu_awdl_wmi_rx(id, d + 4, len - 4) != 0) {\n"
         "\t\treturn;\n"
         "\t}\n"
         "\tvayu_sta_wmi_rx(id, d + 4, len - 4);"),
    ])

    p.patch_file("bsd/dev/vayu_wifi_scan.c", [
        ("scan_awdl_inc", "vayu_wifi_awdl.h",
         "#include <sys/vayu_wifi_net.h>",
         "#include <sys/vayu_wifi_awdl.h>\n#include <sys/vayu_wifi_net.h>"),
        ("scan_consec_vars", "tx_consec_fail;",
         "static uint32_t tx_sent, tx_done, tx_fail;\n"
         "static uint32_t tx_status[8];",
         "static uint32_t tx_sent, tx_done, tx_fail;\n"
         "static volatile uint32_t tx_consec_fail;\n"
         "static bool scan_roam_fix;\n"
         "static uint32_t tx_status[8];\n"
         "extern void vayu_sta_note_tx_ok(void);"),
        ("scan_reset_f38", "scan_roam_fix =",
         "\tPE_parse_boot_argn(\"vayu_wifi_scan\", &mode, sizeof(mode));",
         "\t{\n"
         "\t\tuint32_t f38 = 0, rf = 0;\n"
         "\t\tif (PE_parse_boot_argn(\"vayu_i27_f38\", &f38, sizeof(f38)) && f38 != 0) {\n"
         "\t\t\tmode = 1;\n"
         "\t\t\trf = 1;\n"
         "\t\t}\n"
         "\t\tPE_parse_boot_argn(\"vayu_wifi_scan\", &mode, sizeof(mode));\n"
         "\t\tPE_parse_boot_argn(\"vayu_wifi_roam_fix\", &rf, sizeof(rf));\n"
         "\t\tscan_roam_fix = (rf != 0);\n"
         "\t\ttx_consec_fail = 0;\n"
         "\t}"),
        ("scan_awdl_rx", "vayu_awdl_rx_data(",
         "\t} else {\n"
         "\t\tvayu_net_rx_80211(f, len, decap, hdr);\n"
         "\t}",
         "\t} else {\n"
         "\t\tif (vayu_awdl_rx_data(f, len, decap, hdr) == 0) {\n"
         "\t\t\tvayu_net_rx_80211(f, len, decap, hdr);\n"
         "\t\t}\n"
         "\t}"),
        ("scan_rx_reset_consec", "tx_consec_fail = 0;\n\t\thtt_in_ord(",
         "\tif (p[0] == T2H_RX_IN_ORD_PADDR_IND && len >= 8 && sc.htt_va != 0 && sc.ring_n != 0) {\n"
         "\t\thtt_in_ord(p, len, true);\n"
         "\t\tsc.in_ord_parsed = true;\n"
         "\t}",
         "\tif (p[0] == T2H_RX_IN_ORD_PADDR_IND && len >= 8 && sc.htt_va != 0 && sc.ring_n != 0) {\n"
         "\t\ttx_consec_fail = 0;\n"
         "\t\thtt_in_ord(p, len, true);\n"
         "\t\tsc.in_ord_parsed = true;\n"
         "\t}"),
        ("scan_tx_compl", "vayu_scan_tx_consec_fail(void)",
         "\tif (st != 0) {\n"
         "\t\ttx_fail += n;\n"
         "\t\tif (tx_fail <= 4 && slog != NULL) {\n"
         "\t\t\tslog(\"vayu-wifi: W25 tx: ERROR %u completion(s) status %u\\n\", n, st);\n"
         "\t\t}\n"
         "\t}\n"
         "}",
         "\tif (st != 0) {\n"
         "\t\ttx_fail += n;\n"
         "\t\ttx_consec_fail += n;\n"
         "\t\tif (tx_fail <= 4 && slog != NULL) {\n"
         "\t\t\tslog(\"vayu-wifi: W25 tx: ERROR %u completion(s) status %u\\n\", n, st);\n"
         "\t\t}\n"
         "\t} else if (n != 0) {\n"
         "\t\ttx_consec_fail = 0;\n"
         "\t\tvayu_sta_note_tx_ok();\n"
         "\t}\n"
         "}\n\n"
         "uint32_t\nvayu_scan_tx_consec_fail(void)\n{\n"
         "\treturn tx_consec_fail;\n"
         "}\n\n"
         "void\nvayu_scan_tx_consec_fail_reset(void)\n{\n"
         "\ttx_consec_fail = 0;\n"
         "}"),
        ("scan_again_prune", "pruned %u stale BSSID(s)",
         "\tlck_mtx_lock(&bss_lock);\n"
         "\tsc.started = sc.done = false;\n"
         "\tsc.done_event = sc.done_reason = 0;\n"
         "\tsc.frames = sc.beacons = sc.probe_resp = sc.bad = sc.other_mgmt = 0;\n"
         "\tsc.logged = 0;\n"
         "\tsc.scan_events = sc.foreign = 0;\n"
         "\tlck_mtx_unlock(&bss_lock);\n"
         "\tif (scan_start_send(o, freqs, n) != 0) {\n"
         "\t\treturn -1;\n"
         "\t}\n"
         "\tw = o->wait(scan_started, 2000);\n"
         "\tif (w > 0 && !sc.done) {\n"
         "\t\tw = o->wait(scan_done, SCAN_WAIT_MS);\n"
         "\t}\n"
         "\tif (w <= 0 && !sc.done) {\n"
         "\t\to->log(\"vayu-wifi: W25r scan: %s (started %u)\\n\", w < 0 ? \"stopped (CE stage abort)\" :\n"
         "\t\t    \"not completed in time\", sc.started ? 1 : 0);\n"
         "\t}\n"
         "\t(void)o->wait(NULL, 200);\n"
         "\to->log(\"vayu-wifi: W25r scan: done: %u beacons, %u unique BSSIDs, end %#x reason %u\\n\",\n"
         "\t    sc.beacons, sc.nbss, sc.done_event, sc.done_reason);\n"
         "\treturn sc.done && sc.done_event == SCAN_EV_COMPLETED ? 0 : -1;",
         "\tuint64_t scan_started_ms = scan_now_ms();\n"
         "\tlck_mtx_lock(&bss_lock);\n"
         "\tsc.started = sc.done = false;\n"
         "\tsc.done_event = sc.done_reason = 0;\n"
         "\tsc.frames = sc.beacons = sc.probe_resp = sc.bad = sc.other_mgmt = 0;\n"
         "\tsc.logged = 0;\n"
         "\tsc.scan_events = sc.foreign = 0;\n"
         "\tlck_mtx_unlock(&bss_lock);\n"
         "\tif (scan_start_send(o, freqs, n) != 0) {\n"
         "\t\treturn -1;\n"
         "\t}\n"
         "\tw = o->wait(scan_started, 2000);\n"
         "\tif (w > 0 && !sc.done) {\n"
         "\t\tw = o->wait(scan_done, SCAN_WAIT_MS);\n"
         "\t}\n"
         "\tif (w <= 0 && !sc.done) {\n"
         "\t\to->log(\"vayu-wifi: W25r scan: %s (started %u)\\n\", w < 0 ? \"stopped (CE stage abort)\" :\n"
         "\t\t    \"not completed in time\", sc.started ? 1 : 0);\n"
         "\t}\n"
         "\t(void)o->wait(NULL, 200);\n"
         "\tif (scan_roam_fix && sc.done && sc.done_event == SCAN_EV_COMPLETED) {\n"
         "\t\tuint32_t keep = 0, pruned = 0;\n"
         "\t\tlck_mtx_lock(&bss_lock);\n"
         "\t\tfor (i = 0; i < sc.nbss; i++) {\n"
         "\t\t\tif (sc.bss[i].seen_ms >= scan_started_ms) {\n"
         "\t\t\t\tif (keep != i) {\n"
         "\t\t\t\t\tsc.bss[keep] = sc.bss[i];\n"
         "\t\t\t\t}\n"
         "\t\t\t\tkeep++;\n"
         "\t\t\t} else {\n"
         "\t\t\t\tpruned++;\n"
         "\t\t\t}\n"
         "\t\t}\n"
         "\t\tsc.nbss = keep;\n"
         "\t\tlck_mtx_unlock(&bss_lock);\n"
         "\t\tif (pruned != 0) {\n"
         "\t\t\to->log(\"vayu-wifi: W25r scan: pruned %u stale BSSID(s), %u fresh (roam_fix)\\n\", pruned, keep);\n"
         "\t\t}\n"
         "\t}\n"
         "\to->log(\"vayu-wifi: W25r scan: done: %u beacons, %u unique BSSIDs, end %#x reason %u\\n\",\n"
         "\t    sc.beacons, sc.nbss, sc.done_event, sc.done_reason);\n"
         "\treturn sc.done && sc.done_event == SCAN_EV_COMPLETED ? 0 : -1;"),
    ])

    p.patch_file("bsd/dev/vayu_wifi_htc_connect.c", [
        ("htcc_includes", "vayu_wifi_awdl.h",
         "#include <sys/vayu_wifi_scan.h>\n#include <sys/vayu_wifi_sta.h>",
         "#include <sys/vayu_wifi_scan.h>\n#include <sys/vayu_wifi_awdl.h>\n#include <sys/vayu_display_power.h>\n#include <sys/vayu_wifi_sta.h>"),
        ("htcc_idle_wait", "htcc_idle_step_ms(void)",
         "static bool htcc_stopped;       /* poll() said stop: the CE block may be down, no reads */\n\n"
         "static bool\nhtcc_wait(bool (*done)(void), uint32_t ms)\n{\n"
         "\tuint32_t waited;\n\n"
         "\tfor (waited = 0; waited < ms; waited++) {\n"
         "\t\tif (!htcc_ops->poll()) {\n"
         "\t\t\thtcc_stopped = true;\n"
         "\t\t\treturn false;\n"
         "\t\t}\n"
         "\t\tif (done != NULL && done()) {\n"
         "\t\t\treturn true;\n"
         "\t\t}\n"
         "\t\thtcc_ops->delay_ms(1);\n"
         "\t}\n"
         "\treturn done == NULL;\n"
         "}",
         "static bool htcc_stopped;       /* poll() said stop: the CE block may be down, no reads */\n"
         "static int32_t htcc_idle_ms_arg = -1;\n\n"
         "static uint32_t\nhtcc_idle_step_ms(void)\n{\n"
         "\tif (htcc_idle_ms_arg < 0) {\n"
         "\t\tuint32_t v = 0, f38 = 0;\n"
         "\t\tif (PE_parse_boot_argn(\"vayu_i27_f38\", &f38, sizeof(f38)) && f38 != 0) v = 20;\n"
         "\t\tPE_parse_boot_argn(\"vayu_wifi_poll_idle_ms\", &v, sizeof(v));\n"
         "\t\tif (v > 100) v = 100;\n"
         "\t\thtcc_idle_ms_arg = (int32_t)v;\n"
         "\t}\n"
         "\tif (htcc_idle_ms_arg <= 1) {\n"
         "\t\treturn 1;\n"
         "\t}\n"
         "\tif (vayu_display_is_off() && !vayu_net_linked()) {\n"
         "\t\treturn (uint32_t)(htcc_idle_ms_arg < 50 ? 50 : htcc_idle_ms_arg);\n"
         "\t}\n"
         "\treturn (uint32_t)htcc_idle_ms_arg;\n"
         "}\n\n"
         "static bool\nhtcc_wait(bool (*done)(void), uint32_t ms)\n{\n"
         "\tuint32_t waited = 0;\n\n"
         "\twhile (waited < ms) {\n"
         "\t\tuint32_t step = 1;\n"
         "\t\tif (!htcc_ops->poll()) {\n"
         "\t\t\thtcc_stopped = true;\n"
         "\t\t\treturn false;\n"
         "\t\t}\n"
         "\t\tif (done != NULL && done()) {\n"
         "\t\t\treturn true;\n"
         "\t\t}\n"
         "\t\tif (done == NULL) {\n"
         "\t\t\tstep = htcc_idle_step_ms();\n"
         "\t\t\tif (step > ms - waited) step = ms - waited;\n"
         "\t\t}\n"
         "\t\thtcc_ops->delay_ms(step);\n"
         "\t\twaited += step;\n"
         "\t}\n"
         "\treturn done == NULL;\n"
         "}"),
        ("htcc_awdl_ops", "vayu_awdl_set_scan_ops(&sops);",
         "\t(void)vayu_sta_run(&sops);",
         "\tvayu_awdl_set_scan_ops(&sops);\n\t(void)vayu_sta_run(&sops);"),
        ("htcc_awdl_reset", "vayu_awdl_reset(ops->log);",
         "\t\tvayu_sta_reset(ops->log);",
         "\t\tvayu_sta_reset(ops->log);\n\t\tvayu_awdl_reset(ops->log);"),
    ])

    p.patch_file("bsd/dev/vayu_wifi_rsn.c", [
        ("rsn_f38_roam", "vayu_i27_f38",
         "\tenabled = 0;\n"
         "\tPE_parse_boot_argn(\"vayu_wifi_roam_fix\", &enabled, sizeof(enabled));",
         "\t{\n"
         "\t\tuint32_t f38 = 0;\n"
         "\t\tenabled = (PE_parse_boot_argn(\"vayu_i27_f38\", &f38, sizeof(f38)) && f38 != 0) ? 1 : 0;\n"
         "\t}\n"
         "\tPE_parse_boot_argn(\"vayu_wifi_roam_fix\", &enabled, sizeof(enabled));"),
    ])

    p.patch_file("bsd/dev/vayu_wifi_net.c", [
        ("net_struct_fields", "bool roam_fix, quiet_join, renewing;",
         "\tbool fallback_armed, fallback_said, fallback_bound;\n"
         "\tuint64_t link_ms;",
         "\tbool fallback_armed, fallback_said, fallback_bound;\n"
         "\tbool roam_fix, quiet_join, renewing;\n"
         "\tuint64_t link_ms, lease_ms, renew_ms;"),
        ("net_lease_drop_impl", "vayu_net_lease_drop(void)",
         "/* a DHCP message for our xid, from the server's port to ours */",
         "void\nvayu_net_lease_drop(void)\n{\n"
         "\tsocket_t so = NULL;\n"
         "\tstruct ifaliasreq ifra;\n"
         "\tstruct sockaddr_in dst, rtmask, gateway, *sin;\n"
         "\tuint32_t ip = ip4_host(net.lease_ip), gw = ip4_host(net.router);\n\n"
         "\tif ((!net.fallback_bound && !(net.roam_fix && net.dhcp_mode == 1)) || ip == 0) {\n"
         "\t\treturn;\n"
         "\t}\n"
         "\tif (gw != 0) {\n"
         "\t\tmemset(&dst, 0, sizeof(dst));\n"
         "\t\tdst.sin_len = sizeof(dst);\n"
         "\t\tdst.sin_family = AF_INET;\n"
         "\t\tmemset(&rtmask, 0, sizeof(rtmask));\n"
         "\t\trtmask.sin_len = sizeof(rtmask);\n"
         "\t\trtmask.sin_family = AF_INET;\n"
         "\t\tmemset(&gateway, 0, sizeof(gateway));\n"
         "\t\tgateway.sin_len = sizeof(gateway);\n"
         "\t\tgateway.sin_family = AF_INET;\n"
         "\t\tgateway.sin_addr.s_addr = htonl(gw);\n"
         "\t\t(void)rtrequest(RTM_DELETE, (struct sockaddr *)(void *)&dst, (struct sockaddr *)(void *)&gateway,\n"
         "\t\t    (struct sockaddr *)(void *)&rtmask, RTF_GATEWAY | RTF_STATIC, NULL);\n"
         "\t}\n"
         "\tif (sock_socket(PF_INET, SOCK_DGRAM, 0, NULL, NULL, &so) == 0 && so != NULL) {\n"
         "\t\tmemset(&ifra, 0, sizeof(ifra));\n"
         "\t\tstrlcpy(ifra.ifra_name, \"en0\", sizeof(ifra.ifra_name));\n"
         "\t\tsin = &ifra.ifra_addr;\n"
         "\t\tsin->sin_len = sizeof(*sin);\n"
         "\t\tsin->sin_family = AF_INET;\n"
         "\t\tsin->sin_addr.s_addr = htonl(ip);\n"
         "\t\t(void)sock_ioctl(so, SIOCDIFADDR, &ifra);\n"
         "\t\tsock_close(so);\n"
         "\t}\n"
         "\tmemset(net.lease_ip, 0, sizeof(net.lease_ip));\n"
         "\tmemset(net.router, 0, sizeof(net.router));\n"
         "\tnet.lease_ms = 0;\n"
         "\tnet.renew_ms = 0;\n"
         "\tnet.renewing = false;\n"
         "}\n\n"
         "/* a DHCP message for our xid, from the server's port to ours */"),
        ("net_dhcp_lease_opt51", "lease_s = (uint32_t)",
         "\tfor (; p + 2 <= end && *p != 255 && p + 2 + p[1] <= end; p += 2 + p[1]) {\n"
         "\t\tif (p[0] == 53 && p[1] >= 1) {\n"
         "\t\t\ttype = p[2];\n"
         "\t\t} else if (p[0] == 1 && p[1] == 4) {\n"
         "\t\t\tmemcpy(net.mask, p + 2, 4);\n"
         "\t\t} else if (p[0] == 3 && p[1] >= 4) {\n"
         "\t\t\tmemcpy(net.router, p + 2, 4);\n"
         "\t\t} else if (p[0] == 6 && p[1] >= 4) {\n"
         "\t\t\tmemcpy(net.dns, p + 2, 4);\n"
         "\t\t}\n"
         "\t}",
         "\tuint32_t lease_s = 0;\n"
         "\tfor (; p + 2 <= end && *p != 255 && p + 2 + p[1] <= end; p += 2 + p[1]) {\n"
         "\t\tif (p[0] == 53 && p[1] >= 1) {\n"
         "\t\t\ttype = p[2];\n"
         "\t\t} else if (p[0] == 1 && p[1] == 4) {\n"
         "\t\t\tmemcpy(net.mask, p + 2, 4);\n"
         "\t\t} else if (p[0] == 3 && p[1] >= 4) {\n"
         "\t\t\tmemcpy(net.router, p + 2, 4);\n"
         "\t\t} else if (p[0] == 6 && p[1] >= 4) {\n"
         "\t\t\tmemcpy(net.dns, p + 2, 4);\n"
         "\t\t} else if (p[0] == 51 && p[1] == 4) {\n"
         "\t\t\tlease_s = (uint32_t)p[2] << 24 | (uint32_t)p[3] << 16 | (uint32_t)p[4] << 8 | p[5];\n"
         "\t\t}\n"
         "\t}"),
        ("net_dhcp_ack_t1", "renew in %u s (roam_fix)",
         "\t\tif (net.fallback_bound || net.dhcp_mode == 1) {\n"
         "\t\t\tnet_assign_address();\n"
         "\t\t}\n"
         "\t} else if (type == 6) {                 /* NAK */\n"
         "\t\tnet.dhcp_state = DHCP_FAILED;\n"
         "\t\tnet.log(\"vayu-wifi: W25 S5 dhcp: ERROR nak from the server\\n\");",
         "\t\tif (net.fallback_bound || net.dhcp_mode == 1) {\n"
         "\t\t\tnet_assign_address();\n"
         "\t\t}\n"
         "\t\tif (net.roam_fix && lease_s != 0) {\n"
         "\t\t\tuint32_t t1 = lease_s / 2U;\n"
         "\t\t\tif (t1 < 30U) t1 = 30U;\n"
         "\t\t\tnet.lease_ms = (uint64_t)lease_s * 1000ULL;\n"
         "\t\t\tnet.renew_ms = now_ms() + (uint64_t)t1 * 1000ULL;\n"
         "\t\t\tnet.renewing = false;\n"
         "\t\t\tnet.log(\"vayu-wifi: W25 S5 dhcp: lease %u s, renew in %u s (roam_fix)\\n\", lease_s, t1);\n"
         "\t\t}\n"
         "\t} else if (type == 6) {                 /* NAK */\n"
         "\t\tif (net.roam_fix && net.renewing) {\n"
         "\t\t\tvayu_net_lease_drop();\n"
         "\t\t\tnet.dhcp_state = DHCP_INIT;\n"
         "\t\t\tnet.dhcp_tries = 0;\n"
         "\t\t\tnet.next_send_ms = now_ms();\n"
         "\t\t\treturn;\n"
         "\t\t}\n"
         "\t\tnet.dhcp_state = DHCP_FAILED;\n"
         "\t\tnet.log(\"vayu-wifi: W25 S5 dhcp: ERROR nak from the server\\n\");"),
        ("net_sta_power_leave", "power 0 -> leaving active link (roam_fix)",
         "static int\nsta_power(bool on)\n{\n"
         "\tnet.log(\"vayu-wifi: W25 sta: power %u (taken; the radio is up)\\n\", on ? 1 : 0);\n"
         "\treturn 0;\n"
         "}",
         "static int\nsta_power(bool on)\n{\n"
         "\tif (net.roam_fix && !on && net.linked && vayu_sta_serving()) {\n"
         "\t\tnet.log(\"vayu-wifi: W25 sta: power 0 -> leaving active link (roam_fix)\\n\");\n"
         "\t\t(void)vayu_sta_ask_leave();\n"
         "\t\treturn 0;\n"
         "\t}\n"
         "\tnet.log(\"vayu-wifi: W25 sta: power %u (taken; the radio is up)\\n\", on ? 1 : 0);\n"
         "\treturn 0;\n"
         "}"),
        ("net_reset_f38_roam", "vayu_wifi_roam_fix",
         "\tPE_parse_boot_argn(\"vayu_wifi_a80211\", &wifi_a80211, sizeof(wifi_a80211));",
         "\t{\n"
         "\t\tuint32_t f38 = 0;\n"
         "\t\tv = (PE_parse_boot_argn(\"vayu_i27_f38\", &f38, sizeof(f38)) && f38 != 0) ? 1 : 0;\n"
         "\t}\n"
         "\tPE_parse_boot_argn(\"vayu_wifi_roam_fix\", &v, sizeof(v));\n"
         "\tnet.roam_fix = v != 0;\n"
         "\tv = 0;\n"
         "\tPE_parse_boot_argn(\"vayu_wifi_quietjoin\", &v, sizeof(v));\n"
         "\tnet.quiet_join = v != 0;\n"
         "\tPE_parse_boot_argn(\"vayu_wifi_a80211\", &wifi_a80211, sizeof(wifi_a80211));"),
        ("net_stop_variants", "vayu_net_stop_lost(void)",
         "void\nvayu_net_stop(void)\n{\n"
         "\tif (net.linked) {\n"
         "\t\tnet.linked = false;\n"
         "\t\thakios_net_link_state(false);\n"
         "\t\t/* W25r: the link is gone (the access point showed us the door, another network is being\n"
         "\t\t * joined, or the run is ending): iOS's Wi-Fi side is told, so that the status bar's Wi-Fi\n"
         "\t\t * icon leaves \"connected\" when the link does. */\n"
         "\t\tif (wifi_a80211 != 0 && net.sta_attached) {\n"
         "\t\t\thakios_apple80211_event(HAKIOS_STA_LINK, 0);\n"
         "\t\t}\n"
         "\t}\n"
         "\t/* a later join starts the lease afresh */\n"
         "\tnet.dhcp_state = DHCP_OFF;\n"
         "\tnet.dhcp_tries = 0;\n"
         "\tnet.fallback_armed = false;\n"
         "\tnet.fallback_said = false;\n"
         "\tnet.fallback_bound = false;\n"
         "\tnet.probe_stage = 0;\n"
         "}",
         "static void\nnet_stop_core(bool tell_a80211)\n{\n"
         "\tif (net.linked) {\n"
         "\t\tnet.linked = false;\n"
         "\t\thakios_net_link_state(false);\n"
         "\t\tif (tell_a80211 && wifi_a80211 != 0 && net.sta_attached) {\n"
         "\t\t\thakios_apple80211_event(HAKIOS_STA_LINK, 0);\n"
         "\t\t}\n"
         "\t}\n"
         "\tnet.dhcp_state = DHCP_OFF;\n"
         "\tnet.dhcp_tries = 0;\n"
         "\tnet.fallback_armed = false;\n"
         "\tnet.fallback_said = false;\n"
         "\tnet.fallback_bound = false;\n"
         "\tnet.probe_stage = 0;\n"
         "\tnet.lease_ms = 0;\n"
         "\tnet.renew_ms = 0;\n"
         "\tnet.renewing = false;\n"
         "}\n\n"
         "void\nvayu_net_stop(void)\n{\n"
         "\tnet_stop_core(true);\n"
         "}\n\n"
         "void\nvayu_net_stop_asked(void)\n{\n"
         "\tnet_stop_core(!net.quiet_join);\n"
         "}\n\n"
         "void\nvayu_net_stop_lost(void)\n{\n"
         "\tnet_stop_core(false);\n"
         "}"),
        ("net_poll_t1_renew", "net.roam_fix && net.renew_ms != 0",
         "\tif (net.dhcp_state == DHCP_BOUND) {\n"
         "\t\tif (net.probe_stage < 3 && now >= net.next_send_ms) {",
         "\tif (net.dhcp_state == DHCP_BOUND) {\n"
         "\t\tif (net.roam_fix && net.renew_ms != 0 && now >= net.renew_ms) {\n"
         "\t\t\tnet.renewing = true;\n"
         "\t\t\tnet.renew_ms = 0;\n"
         "\t\t\tnet.dhcp_state = DHCP_REQUESTING;\n"
         "\t\t\tnet.dhcp_tries = 0;\n"
         "\t\t\tmemcpy(net.offered_ip, net.lease_ip, 4);\n"
         "\t\t\tread_random(&net.xid, sizeof(net.xid));\n"
         "\t\t\tnet.next_send_ms = now;\n"
         "\t\t\tnet.log(\"vayu-wifi: W25 S5 dhcp: T1 renew %u.%u.%u.%u (roam_fix)\\n\", IP4(net.lease_ip));\n"
         "\t\t\treturn 1;\n"
         "\t\t}\n"
         "\t\tif (net.probe_stage < 3 && now >= net.next_send_ms) {"),
    ])

    p.patch_file("bsd/dev/vayu_wifi_sta.c", [
        ("sta_includes", "vayu_cell_net.h",
         "#include <sys/vayu_wifi_sta.h>\n#include <sys/vayu_wifi_smmu.h>",
         "#include <sys/vayu_wifi_sta.h>\n#include <sys/vayu_wifi_smmu.h>\n"
         "#include <sys/vayu_wifi_awdl.h>\n#include <sys/vayu_cell_net.h>\n#include <sys/vayu_display_power.h>"),
        ("sta_ev_roam_defs", "EV_ROAM",
         "#define EV_MGMT_TX_COMPL        0x7006U",
         "#define EV_MGMT_TX_COMPL        0x7006U\n"
         "#define EV_ROAM                 0xb001U\n"
         "#define ROAM_REASON_BEACON_MISS 2U\n"
         "#define RECONN_INTERVALS        5U\n"
         "#define RECONN_SILENCE_MS       6000U\n"
         "#define RECONN_SILENCE_MOST_MS  20000U\n"
         "#define RECONN_FIRST_WAIT_MS    2000U\n"
         "#define RECONN_MOST_WAIT_MS     60000U\n"
         "#define RECONN_SCREEN_OFF_WAIT_MS 180000U\n"
         "#define RECONN_TRIES            6U"),
        ("sta_flags_and_rc", "wifi_out_save;",
         "static bool roam_fix;                   /* vayu_wifi_roam_fix=1: another BSSID of the same network */",
         "static bool roam_fix;                   /* vayu_wifi_roam_fix=1: another BSSID of the same network */\n"
         "static bool wifi_out_save;              /* f37/f38 (vayu_wifi_out_save=1): outdoor screen-off scan backoff */\n"
         "static bool rc_was_disp_off;\n"
         "static bool ps_on;                      /* vayu_wifi_ps=1: static SM power save, no PS off on join */\n"
         "static bool var_persist;                /* vayu_wifi_var_persist=1: keep periodic reconnects */\n\n"
         "static struct {\n"
         "\tbool on, known, proven;\n"
         "\tuint8_t ssid[32], bssid[6];\n"
         "\tuint32_t ssid_len, chan, security;\n"
         "\tuint32_t silence_ms, tries, losses, rejoins;\n"
         "\tuint64_t last_ms, next_ms;\n"
         "} rc;\n\n"
         "static uint64_t\nsta_now_ms(void)\n{\n"
         "\tuint64_t ns = 0;\n"
         "\tabsolutetime_to_nanoseconds(mach_absolute_time(), &ns);\n"
         "\treturn ns / 1000000ULL;\n"
         "}\n\n"
         "static void\nrc_heard(void)\n{\n"
         "\trc.last_ms = sta_now_ms();\n"
         "\trc.proven = true;\n"
         "}"),
        ("sta_reset_f38", "PE_parse_boot_argn(\"vayu_wifi_out_save\"",
         "\t/* i16-06: what may be joined and at what rate, each behind its own argument (all default 0) */\n"
         "\tmode = 0;\n"
         "\tPE_parse_boot_argn(\"vayu_wifi_roam_fix\", &mode, sizeof(mode));\n"
         "\troam_fix = mode != 0;\n"
         "\tif (roam_fix) {\n"
         "\t\ttlog(\"vayu-wifi: W25r roam_fix=1: a scan keeps the strongest BSSID of the name, a join of \"\n"
         "\t\t    \"the same name keeps the cached PMK and sends its PMKID, and only the new AP's EAPOL \"\n"
         "\t\t    \"is taken\\n\");\n"
         "\t}",
         "\tzero(&rc, (uint32_t)sizeof(rc));\n"
         "\t{\n"
         "\t\tuint32_t f38 = 0;\n"
         "\t\t(void)PE_parse_boot_argn(\"vayu_i27_f38\", &f38, sizeof(f38));\n"
         "\t\tmode = f38 != 0 ? 1 : 0;\n"
         "\t\tPE_parse_boot_argn(\"vayu_wifi_reconn\", &mode, sizeof(mode));\n"
         "\t\trc.on = mode != 0;\n"
         "\t\tmode = f38 != 0 ? 1 : 0;\n"
         "\t\tPE_parse_boot_argn(\"vayu_wifi_roam_fix\", &mode, sizeof(mode));\n"
         "\t\troam_fix = mode != 0;\n"
         "\t\tmode = f38 != 0 ? 1 : 0;\n"
         "\t\tPE_parse_boot_argn(\"vayu_wifi_out_save\", &mode, sizeof(mode));\n"
         "\t\twifi_out_save = mode != 0;\n"
         "\t\trc_was_disp_off = false;\n"
         "\t\tmode = f38 != 0 ? 1 : 0;\n"
         "\t\tPE_parse_boot_argn(\"vayu_wifi_ps\", &mode, sizeof(mode));\n"
         "\t\tps_on = mode != 0;\n"
         "\t\tmode = 0;\n"
         "\t\tPE_parse_boot_argn(\"vayu_wifi_var_persist\", &mode, sizeof(mode));\n"
         "\t\tvar_persist = mode != 0;\n"
         "\t}\n"
         "\tif (roam_fix) {\n"
         "\t\ttlog(\"vayu-wifi: W25r roam_fix=1: strongest BSSID, PMKID reuse, HTT TX fail + EV_ROAM/KICKOUT \"\n"
         "\t\t    \"link-loss, LTE failover\\n\");\n"
         "\t}\n"
         "\tif (rc.on) {\n"
         "\t\ttlog(\"vayu-wifi: W25r reconn=1: silent loss watchdog + backoff rejoin (out_save=%u ps=%u)\\n\",\n"
         "\t\t    wifi_out_save ? 1U : 0U, ps_on ? 1U : 0U);\n"
         "\t}"),
        ("sta_frame_rx_rc_heard", "rc_heard();\n\n\tif (st.state == ST_WINDOW)",
         "static void\nframe_rx(const uint8_t *f, uint32_t flen)\n{\n"
         "\tuint32_t fc = f[0] & 0xfcU;\n\n"
         "\tif (st.state == ST_WINDOW) {",
         "static void\nframe_rx(const uint8_t *f, uint32_t flen)\n{\n"
         "\tuint32_t fc = f[0] & 0xfcU;\n\n"
         "\trc_heard();\n\n"
         "\tif (st.state == ST_WINDOW) {"),
        ("sta_htt_rx_rc_heard", "if (msdus != 0) {\n\t\t\trc_heard();",
         "\tif (p[0] == 0x12U && len >= 8) {        /* RX_IN_ORD_PADDR_IND: msdu count at +6 */\n"
         "\t\tst.w_htt_msdus += rd16(p + 6);\n"
         "\t}",
         "\tif (p[0] == 0x12U && len >= 8) {        /* RX_IN_ORD_PADDR_IND: msdu count at +6 */\n"
         "\t\tuint32_t msdus = rd16(p + 6);\n"
         "\t\tst.w_htt_msdus += msdus;\n"
         "\t\tif (msdus != 0) {\n"
         "\t\t\trc_heard();\n"
         "\t\t}\n"
         "\t}"),
        ("sta_boot_joined_rc_up", "boot_joined = true;\n\t\t\trc_link_up();",
         "\t\t} else if (sta_join_do(o) == 0) {\n"
         "\t\t\tboot_joined = true;",
         "\t\t} else if (sta_join_do(o) == 0) {\n"
         "\t\t\tboot_joined = true;\n"
         "\t\t\trc_link_up();"),
        ("sta_wmi_events", "VDEV_STOPPED vdev %u (state %u)",
         "\tcase EV_VDEV_STOPPED:\n"
         "\t\t(void)first_tlv(p, len, v, 1);\n"
         "\t\tst.stopped = true;\n"
         "\t\ttlog(\"vayu-wifi: w23: VDEV_STOPPED vdev %u\\n\", v[0]);\n"
         "\t\tbreak;",
         "\tcase EV_VDEV_STOPPED:\n"
         "\t\t(void)first_tlv(p, len, v, 1);\n"
         "\t\tst.stopped = true;\n"
         "\t\tif (roam_fix && st.state == ST_WINDOW) {\n"
         "\t\t\tst.ap_left = true;\n"
         "\t\t\tst.ap_reason = 3;\n"
         "\t\t}\n"
         "\t\ttlog(\"vayu-wifi: w23: VDEV_STOPPED vdev %u (state %u)\\n\", v[0], st.state);\n"
         "\t\tbreak;"),
        ("sta_wmi_kickout_roam", "case EV_ROAM:",
         "\tcase EV_PEER_STA_KICKOUT:\n"
         "\t\tst.w_kickout++;\n"
         "\t\ttlog(\"vayu-wifi: w23: PEER_STA_KICKOUT (state %u)\\n\", st.state);\n"
         "\t\tbreak;\n"
         "\tdefault:",
         "\tcase EV_PEER_STA_KICKOUT:\n"
         "\t\tst.w_kickout++;\n"
         "\t\tif (roam_fix && st.state == ST_WINDOW) {\n"
         "\t\t\tst.ap_left = true;\n"
         "\t\t\tst.ap_reason = 4;\n"
         "\t\t}\n"
         "\t\ttlog(\"vayu-wifi: w23: PEER_STA_KICKOUT (state %u%s)\\n\", st.state,\n"
         "\t\t    (roam_fix && st.state == ST_WINDOW) ? \", link lost\" : \"\");\n"
         "\t\tbreak;\n"
         "\tcase EV_ROAM:\n"
         "\t\tl = first_tlv(p, len, v, 2);\n"
         "\t\tif (l >= 8) {\n"
         "\t\t\ttlog(\"vayu-wifi: w23: ROAM_EVENT vdev %u reason %u (state %u)\\n\", v[0], v[1], st.state);\n"
         "\t\t\tif (roam_fix && st.state == ST_WINDOW && v[0] == 0 && v[1] == ROAM_REASON_BEACON_MISS) {\n"
         "\t\t\t\tst.ap_left = true;\n"
         "\t\t\t\tst.ap_reason = 4;\n"
         "\t\t\t}\n"
         "\t\t}\n"
         "\t\tbreak;\n"
         "\tdefault:"),
        ("sta_ht_cap_ps", "ps_on ? 0x0000U : 0x000cU",
         "\tuint32_t ap, info = 0x000cU;            /* SM power save: disabled (bits 2-3) */",
         "\tuint32_t ap, info = ps_on ? 0x0000U : 0x000cU;  /* vayu_wifi_ps=1: static SM PS */"),
        ("sta_skip_ps_off", "if (!ps_on) {\n\t\t(void)ps_off(o);",
         "\talen = build_assoc(assoc);\n"
         "\t(void)ps_off(o);",
         "\talen = build_assoc(assoc);\n"
         "\tif (!ps_on) {\n"
         "\t\t(void)ps_off(o);\n"
         "\t}"),
        ("sta_reconn_helpers_and_leave", "vayu_sta_note_tx_ok(void)",
         "static int\nsta_leave_request(const struct vayu_scan_ops *o)\n{\n"
         "\tif (vayu_net_linked()) {\n"
         "\t\tvayu_net_stop();\n"
         "\t}\n"
         "\tjoin_finish(o, st.state >= ST_START && st.state != ST_DONE,\n"
         "\t    st.state >= ST_AUTH && st.state != ST_DONE, st.state >= ST_AUTH && st.state != ST_DONE,\n"
         "\t    st.state >= ST_ASSOC && st.state != ST_DONE);\n"
         "\tvayu_rsn_forget();\n"
         "\to->log(\"vayu-wifi: W25r leave: OK the network is left\\n\");\n"
         "\treturn 0;\n"
         "}",
         "static uint32_t\nrc_silence_ms(uint32_t bintval)\n{\n"
         "\tuint32_t ms = (bintval != 0 ? bintval : 100U) * 1024U / 1000U * RECONN_INTERVALS;\n"
         "\tif (ms < RECONN_SILENCE_MS) return RECONN_SILENCE_MS;\n"
         "\treturn ms > RECONN_SILENCE_MOST_MS ? RECONN_SILENCE_MOST_MS : ms;\n"
         "}\n\n"
         "static uint32_t\nrc_wait_ms(uint32_t tries)\n{\n"
         "\tuint32_t ms = RECONN_FIRST_WAIT_MS;\n"
         "\tfor (; tries > 1 && ms < RECONN_MOST_WAIT_MS; tries--) ms *= 2;\n"
         "\treturn ms > RECONN_MOST_WAIT_MS ? RECONN_MOST_WAIT_MS : ms;\n"
         "}\n\n"
         "static bool\nrc_alive(uint64_t now)\n{\n"
         "\tuint32_t silence = rc.proven ? rc.silence_ms : rc.silence_ms * 3U;\n"
         "\treturn now - rc.last_ms < silence;\n"
         "}\n\n"
         "void\nvayu_sta_note_tx_ok(void)\n{\n"
         "\tif (roam_fix && sta_active && st.state == ST_WINDOW) {\n"
         "\t\trc_heard();\n"
         "\t}\n"
         "}\n\n"
         "static void\nrc_link_up(void)\n{\n"
         "\trc.last_ms = sta_now_ms();\n"
         "\tvayu_scan_tx_consec_fail_reset();\n"
         "\trc.proven = false;\n"
         "\trc.tries = 0;\n"
         "\trc.silence_ms = rc_silence_ms(st.bintval);\n"
         "\tif (!rc.on || st.ssid_len == 0 || st.ssid_len > sizeof(rc.ssid)) return;\n"
         "\tmemcpy(rc.ssid, st.ssid, st.ssid_len);\n"
         "\trc.ssid_len = st.ssid_len;\n"
         "\tmemcpy(rc.bssid, st.bssid, sizeof(rc.bssid));\n"
         "\trc.chan = st.chan;\n"
         "\trc.security = st.rsn ? HAKIOS_STA_WPA2_PSK : HAKIOS_STA_OPEN;\n"
         "\trc.known = true;\n"
         "}\n\n"
         "static void\nrc_forget(void)\n{\n"
         "\trc.known = false;\n"
         "\trc.tries = 0;\n"
         "\trc.next_ms = 0;\n"
         "}\n\n"
         "static void\nrc_lost(void)\n{\n"
         "\trc.losses++;\n"
         "\trc.tries = 0;\n"
         "\trc.proven = false;\n"
         "\trc.next_ms = sta_now_ms() + RECONN_FIRST_WAIT_MS;\n"
         "}\n\n"
         "static void\nlink_lost(const struct vayu_scan_ops *o)\n{\n"
         "\tif (!rc.on && !roam_fix) {\n"
         "\t\tvayu_net_stop();\n"
         "\t\tjoin_finish(o, true, true, true, true);\n"
         "\t\tst.ap_left = false;\n"
         "\t\treturn;\n"
         "\t}\n"
         "\tvayu_net_lease_drop();\n"
         "\tvayu_net_stop_lost();\n"
         "\tjoin_finish(o, true, true, true, true);\n"
         "\thakios_sta_lost(0);\n"
         "\tst.ap_left = false;\n"
         "\tvayu_scan_tx_consec_fail_reset();\n"
         "\tif (roam_fix) {\n"
         "\t\tvayu_cell_net_reassert_default();\n"
         "\t}\n"
         "\tif (rc.on) {\n"
         "\t\trc_lost();\n"
         "\t}\n"
         "}\n\n"
         "static bool\nbssid_heard(const uint8_t *bssid)\n{\n"
         "\tstatic struct vayu_scan_bss found;\n"
         "\tunsigned i, n = vayu_scan_bss_count();\n"
         "\tfor (i = 0; i < n; i++) {\n"
         "\t\tif (vayu_scan_bss_get(i, &found, NULL, 0) && same6(found.bssid, bssid)) return true;\n"
         "\t}\n"
         "\treturn false;\n"
         "}\n\n"
         "static int\nrc_attempt(const struct vayu_scan_ops *o)\n{\n"
         "\tstruct hakios_sta_join what;\n"
         "\tunsigned n;\n"
         "\tint err;\n\n"
         "\tif (vayu_scan_again(o) != 0) {\n"
         "\t\to->log(\"vayu-wifi: W25r reconn: scan did not finish; using last list\\n\");\n"
         "\t}\n"
         "\tn = vayu_scan_bss_count();\n"
         "\tzero(&what, sizeof(what));\n"
         "\twhat.ssid_length = (uint8_t)rc.ssid_len;\n"
         "\tmemcpy(what.ssid, rc.ssid, rc.ssid_len);\n"
         "\twhat.security = (int)rc.security;\n"
         "\tif (rc.tries <= 1) {\n"
         "\t\tif (!roam_fix || bssid_heard(rc.bssid)) {\n"
         "\t\t\tmemcpy(what.bssid, rc.bssid, sizeof(what.bssid));\n"
         "\t\t} else {\n"
         "\t\t\to->log(\"vayu-wifi: W25r reconn: old AP not heard; taking strongest BSSID (roam_fix)\\n\");\n"
         "\t\t}\n"
         "\t}\n"
         "\terr = sta_join_request(o, &what);\n"
         "\tzero(&what, sizeof(what));\n"
         "\tif (err == 0 && roam_fix && !same6(st.bssid, rc.bssid)) {\n"
         "\t\to->log(\"vayu-wifi: W25r reconn: roamed to xx:xx:xx:xx:%02x:%02x ch %u (roam_fix)\\n\",\n"
         "\t\t    st.bssid[4], st.bssid[5], st.chan);\n"
         "\t}\n"
         "\to->log(\"vayu-wifi: W25r reconn: attempt %u/%u (last ch %u, %u heard): %s %d\\n\",\n"
         "\t    rc.tries, RECONN_TRIES, rc.chan, n, err == 0 ? \"OK\" : \"failed\", err);\n"
         "\treturn err;\n"
         "}\n\n"
         "static void\nrc_step(const struct vayu_scan_ops *o, uint64_t now)\n{\n"
         "\tif (!rc.on || !rc.known || vayu_net_linked() || st.state != ST_IDLE || now < rc.next_ms) return;\n"
         "\tif (rc.tries >= RECONN_TRIES) {\n"
         "\t\tif (!var_persist) {\n"
         "\t\t\to->log(\"vayu-wifi: W25r reconn: no link after %u attempts (%u loss, %u rejoin); iOS decides\\n\",\n"
         "\t\t\t    rc.tries, rc.losses, rc.rejoins);\n"
         "\t\t\trc_forget();\n"
         "\t\t\treturn;\n"
         "\t\t}\n"
         "\t\tuint32_t next_wait = (wifi_out_save && vayu_display_is_off()) ?\n"
         "\t\t    RECONN_SCREEN_OFF_WAIT_MS : RECONN_MOST_WAIT_MS;\n"
         "\t\to->log(\"vayu-wifi: W25r reconn: no link after %u attempts; next in %u ms\\n\", rc.tries, next_wait);\n"
         "\t\trc.tries = 0;\n"
         "\t\trc.next_ms = now + next_wait;\n"
         "\t\treturn;\n"
         "\t}\n"
         "\trc.tries++;\n"
         "\tif (rc_attempt(o) == 0) {\n"
         "\t\trc.rejoins++;\n"
         "\t\tif (vayu_net_a80211_link()) {\n"
         "\t\t\thakios_apple80211_event(HAKIOS_STA_LINK, 1);\n"
         "\t\t}\n"
         "\t\treturn;\n"
         "\t}\n"
         "\trc.next_ms = now + rc_wait_ms(rc.tries);\n"
         "}\n\n"
         "static int\nsta_leave_request(const struct vayu_scan_ops *o)\n{\n"
         "\tif (vayu_net_linked()) {\n"
         "\t\tif (roam_fix) {\n"
         "\t\t\tvayu_net_lease_drop();\n"
         "\t\t}\n"
         "\t\tvayu_net_stop_asked();\n"
         "\t}\n"
         "\tjoin_finish(o, st.state >= ST_START && st.state != ST_DONE,\n"
         "\t    st.state >= ST_AUTH && st.state != ST_DONE, st.state >= ST_AUTH && st.state != ST_DONE,\n"
         "\t    st.state >= ST_ASSOC && st.state != ST_DONE);\n"
         "\tvayu_rsn_forget();\n"
         "\tvayu_scan_tx_consec_fail_reset();\n"
         "\tif (roam_fix) {\n"
         "\t\tvayu_cell_net_reassert_default();\n"
         "\t}\n"
         "\to->log(\"vayu-wifi: W25r leave: OK the network is left\\n\");\n"
         "\treturn 0;\n"
         "}"),
        ("sta_run_loop", "vayu_awdl_poll(o);",
         "\t\tif (kind == STA_REQ_SCAN) {\n"
         "\t\t\tresult = sta_scan_request(o);\n"
         "\t\t} else if (kind == STA_REQ_JOIN) {\n"
         "\t\t\tresult = sta_join_request(o, &join);\n"
         "\t\t\tzero(&join, sizeof(join));\n"
         "\t\t} else if (kind == STA_REQ_LEAVE) {\n"
         "\t\t\tresult = sta_leave_request(o);\n"
         "\t\t}\n"
         "\t\tif (kind != STA_REQ_NONE) {\n"
         "\t\t\tlck_mtx_lock(&sta_req_lock);\n"
         "\t\t\treq.result = result;\n"
         "\t\t\treq.done = true;\n"
         "\t\t\tlck_mtx_unlock(&sta_req_lock);\n"
         "\t\t\tthread_wakeup((event_t)&req);\n"
         "\t\t}\n\n"
         "\t\t/* W25 S5/S6: let iOS see the link, and prove the path with our own DHCP when asked */\n"
         "\t\tif (vayu_net_linked() && st.ap_left) {\n"
         "\t\t\to->log(\"vayu-wifi: W25r station: the AP is gone (reason %u), the link is down\\n\", st.ap_reason);\n"
         "\t\t\tvayu_net_stop();\n"
         "\t\t\tjoin_finish(o, true, true, true, true);\n"
         "\t\t}\n"
         "\t\t(void)vayu_net_poll();\n"
         "\t\tif (o->wait(NULL, 100) < 0) {\n"
         "\t\t\tbreak;\n"
         "\t\t}\n"
         "\t}",
         "\t\tif (kind == STA_REQ_SCAN) {\n"
         "\t\t\tresult = sta_scan_request(o);\n"
         "\t\t} else if (kind == STA_REQ_JOIN) {\n"
         "\t\t\trc_forget();\n"
         "\t\t\tresult = sta_join_request(o, &join);\n"
         "\t\t\tif (result == 0) rc_link_up();\n"
         "\t\t\tzero(&join, sizeof(join));\n"
         "\t\t} else if (kind == STA_REQ_LEAVE) {\n"
         "\t\t\trc_forget();\n"
         "\t\t\tresult = sta_leave_request(o);\n"
         "\t\t}\n"
         "\t\tif (kind != STA_REQ_NONE) {\n"
         "\t\t\tlck_mtx_lock(&sta_req_lock);\n"
         "\t\t\treq.result = result;\n"
         "\t\t\treq.done = true;\n"
         "\t\t\tlck_mtx_unlock(&sta_req_lock);\n"
         "\t\t\tthread_wakeup((event_t)&req);\n"
         "\t\t}\n\n"
         "\t\t{\n"
         "\t\t\tuint64_t now = sta_now_ms();\n"
         "\t\t\tif (wifi_out_save) {\n"
         "\t\t\t\tbool disp_off = vayu_display_is_off();\n"
         "\t\t\t\tif (!disp_off && rc_was_disp_off && rc.on && rc.known && !vayu_net_linked() && rc.next_ms > now) {\n"
         "\t\t\t\t\trc.next_ms = now;\n"
         "\t\t\t\t}\n"
         "\t\t\t\trc_was_disp_off = disp_off;\n"
         "\t\t\t}\n"
         "\t\t\tif (vayu_net_linked() && st.ap_left) {\n"
         "\t\t\t\to->log(\"vayu-wifi: W25r station: the AP is gone (reason %u), the link is down\\n\", st.ap_reason);\n"
         "\t\t\t\tlink_lost(o);\n"
         "\t\t\t} else if (vayu_net_linked() && roam_fix && vayu_scan_tx_consec_fail() >= 8 &&\n"
         "\t\t\t    now >= rc.last_ms + 3000ULL) {\n"
         "\t\t\t\to->log(\"vayu-wifi: W25r station: %u consecutive HTT TX failures with no RX in %u ms, \"\n"
         "\t\t\t\t    \"AP unreachable -> link down (roam_fix)\\n\", vayu_scan_tx_consec_fail(),\n"
         "\t\t\t\t    (uint32_t)(now - rc.last_ms));\n"
         "\t\t\t\tlink_lost(o);\n"
         "\t\t\t} else if (vayu_net_linked() && rc.on && !rc_alive(now)) {\n"
         "\t\t\t\to->log(\"vayu-wifi: W25r station: nothing heard from xx:xx:xx:xx:%02x:%02x in %u ms, link down\\n\",\n"
         "\t\t\t\t    st.bssid[4], st.bssid[5], (uint32_t)(now - rc.last_ms));\n"
         "\t\t\t\tlink_lost(o);\n"
         "\t\t\t}\n"
         "\t\t\trc_step(o, now);\n"
         "\t\t}\n"
         "\t\tvayu_awdl_poll(o);\n"
         "\t\t(void)vayu_net_poll();\n"
         "\t\tif (o->wait(NULL, 100) < 0) {\n"
         "\t\t\tbreak;\n"
         "\t\t}\n"
         "\t}"),
        ("sta_awdl_stop", "vayu_awdl_stop(o);",
         "\tvayu_rsn_stop();\n"
         "\to->log(\"vayu-wifi: W25r station: the run is over\\n\");",
         "\tvayu_awdl_stop(o);\n"
         "\tvayu_rsn_stop();\n"
         "\to->log(\"vayu-wifi: W25r station: the run is over\\n\");"),
    ])


def patch_bt_airdrop(p: Patcher):
    print("\n=== 3. Bluetooth + AirDrop BLE Continuity (0xfce9 bridge) -> xnu-12377 ===")
    p.patch_file("bsd/dev/vayu_bt.c", [
        ("bt_ble_fix_state", "bt_ble_fix_enabled(void)",
         "static uint32_t g_lelegacy_cc_logged, g_lelegacy_adv_reports;\n"
         "static uint32_t g_randaddr_mode;",
         "static uint32_t g_lelegacy_cc_logged, g_lelegacy_adv_reports;\n"
         "static uint32_t g_vsc_truth;            /* vayu_bt_vsc_truth: 0 off, 1 unlisted -> 0x01, 2 also 0xfce9 */\n"
         "#define BT_VSC_UNKNOWN          0x01    /* HCI status: Unknown HCI Command */\n"
         "static bool g_ble_fix, g_ble_fix_loaded, g_ble_session_started;\n"
         "static bool g_ble_scan_on, g_ble_adv_on, g_ble_rand_set;\n"
         "static uint32_t g_ble_reconnects, g_ble_ext_refused, g_ble_fce9_refused;\n"
         "static bool g_sc_done, g_lf_done;\n"
         "static uint32_t g_inject_dropped;\n"
         "static uint32_t g_randaddr_mode;\n\n"
         "static bool\nbt_ble_fix_enabled(void)\n{\n"
         "\tuint32_t value = 0, f38 = 0;\n"
         "\tif (!g_ble_fix_loaded) {\n"
         "\t\tbool def_on = PE_parse_boot_argn(\"vayu_i27_f38\", &f38, sizeof(f38)) && f38 != 0;\n"
         "\t\tif (PE_parse_boot_argn(\"vayu_bt_ble_fix\", &value, sizeof(value))) {\n"
         "\t\t\tg_ble_fix = value != 0;\n"
         "\t\t} else if (PE_parse_boot_argn(\"vayu_bt_ble_pay\", &value, sizeof(value))) {\n"
         "\t\t\tg_ble_fix = value != 0;\n"
         "\t\t} else {\n"
         "\t\t\tg_ble_fix = def_on;\n"
         "\t\t}\n"
         "\t\tg_ble_fix_loaded = true;\n"
         "\t\tif (g_ble_fix) {\n"
         "\t\t\tg_leinit_enabled = true;\n"
         "\t\t\tg_lelegacy_enabled = true;\n"
         "\t\t\tg_leanswer_enabled = false;\n"
         "\t\t\tif (g_randaddr_mode == 0 || g_randaddr_mode == 2) {\n"
         "\t\t\t\tg_randaddr_mode = 1;\n"
         "\t\t\t}\n"
         "\t\t\tprintf(\"vayu-bt: ble_fix: on (leinit=1 lelegacy=1 randaddr=%u; 64KB kctl, \"\n"
         "\t\t\t    \"ENOBUFS backpressure, H4-safe inject, 1ms poll, 64B TX chunk, 0xfce9->0x01)\\n\",\n"
         "\t\t\t    (unsigned)g_randaddr_mode);\n"
         "\t\t}\n"
         "\t}\n"
         "\treturn g_ble_fix;\n"
         "}\n\n"
         "static bool\nbt_ble_fix_ext_opcode(uint16_t opcode)\n{\n"
         "\treturn opcode >= 0x2036 && opcode <= 0x2042;\n"
         "}"),
        ("bt_kctl_sizes", "BT_BLE_PAY_IO_CHUNK",
         "#define BT_KCTL_IO_SIZE         256             /* bytes the io thread drains in one turn */",
         "#define BT_KCTL_BLE_FIX_SIZE    (64 * 1024)     /* 64 KB kctl under vayu_bt_ble_fix=1 */\n"
         "#define BT_KCTL_IO_SIZE         256             /* bytes the io thread drains in one turn */\n"
         "#define BT_BLE_PAY_IO_CHUNK     64              /* keeps 128B GENI RX FIFO drained during GATT/Continuity TX */"),
        ("bt_kctl_connect_reset", "new bluetoothd session",
         "\tg_rx_fresh_request = true;\n\n"
         "\tname[0] = 0;",
         "\tg_rx_fresh_request = true;\n"
         "\tif (bt_ble_fix_enabled()) {\n"
         "\t\tif (g_ble_session_started) {\n"
         "\t\t\tg_ble_reconnects++;\n"
         "\t\t}\n"
         "\t\tg_ble_session_started = true;\n"
         "\t\tg_ble_scan_on = false;\n"
         "\t\tg_ble_adv_on = false;\n"
         "\t\tg_ble_rand_set = false;\n"
         "\t\tprintf(\"vayu-bt: ble_fix: new bluetoothd session (reconnects %u): LE state cleared\\n\",\n"
         "\t\t    (unsigned)g_ble_reconnects);\n"
         "\t}\n\n"
         "\tname[0] = 0;"),
        ("bt_kctl_disconnect_reset", "g_sc_done = false;",
         "\t\tg_leinit_reset_pending = true; /* the io thread resets at its next clean boundary */\n"
         "\t\tg_randaddr_reset_pending = true;\n"
         "\t\tg_inject_reset_pending = true;  /* answers queued for this client are not the next one's */",
         "\t\tg_leinit_reset_pending = true; /* the io thread resets at its next clean boundary */\n"
         "\t\tg_randaddr_reset_pending = true;\n"
         "\t\tg_inject_reset_pending = true;  /* answers queued for this client are not the next one's */\n"
         "\t\tif (bt_ble_fix_enabled()) {\n"
         "\t\t\tg_ble_scan_on = false;\n"
         "\t\t\tg_ble_adv_on = false;\n"
         "\t\t\tg_ble_rand_set = false;\n"
         "\t\t\tg_sc_done = false;\n"
         "\t\t\tg_lf_done = false;\n"
         "\t\t}"),
        ("bt_kctl_enobufs_backoff", "waits >= 2000",
         "\tlck_mtx_lock(&kctl_lock);\n"
         "\tif (!g_kctl_connected) {\n"
         "\t\tlck_mtx_unlock(&kctl_lock);\n"
         "\t\treturn false;\n"
         "\t}\n"
         "\terror = ctl_enqueuedata(g_kctl_ref, g_kctl_unit, (void *)bytes, count, 0);\n"
         "\tif (error != 0) {\n"
         "\t\tg_kctl_rx_enobufs++;\n"
         "\t\tg_kctl_rx_enobuf_bytes += count;\n"
         "\t\tif (g_kctl_rx_enobufs == 1 || g_kctl_rx_enobufs % BT_KCTL_LOG_EVERY == 0) {\n"
         "\t\t\tevents = g_kctl_rx_enobufs;\n"
         "\t\t\tlost = g_kctl_rx_enobuf_bytes;\n"
         "\t\t\tlog = true;\n"
         "\t\t}\n"
         "\t}\n"
         "\tlck_mtx_unlock(&kctl_lock);",
         "\tfor (uint32_t waits = 0; ; waits++) {\n"
         "\t\tlck_mtx_lock(&kctl_lock);\n"
         "\t\tif (!g_kctl_connected) {\n"
         "\t\t\tlck_mtx_unlock(&kctl_lock);\n"
         "\t\t\treturn false;\n"
         "\t\t}\n"
         "\t\terror = ctl_enqueuedata(g_kctl_ref, g_kctl_unit, (void *)bytes, count, 0);\n"
         "\t\tif (error == 0) {\n"
         "\t\t\tlck_mtx_unlock(&kctl_lock);\n"
         "\t\t\tbreak;\n"
         "\t\t}\n"
         "\t\tif (!bt_ble_fix_enabled() || error != ENOBUFS || waits >= 2000) {\n"
         "\t\t\tg_kctl_rx_enobufs++;\n"
         "\t\t\tg_kctl_rx_enobuf_bytes += count;\n"
         "\t\t\tif (g_kctl_rx_enobufs == 1 || g_kctl_rx_enobufs % BT_KCTL_LOG_EVERY == 0) {\n"
         "\t\t\t\tevents = g_kctl_rx_enobufs;\n"
         "\t\t\t\tlost = g_kctl_rx_enobuf_bytes;\n"
         "\t\t\t\tlog = true;\n"
         "\t\t\t}\n"
         "\t\t\tlck_mtx_unlock(&kctl_lock);\n"
         "\t\t\tbreak;\n"
         "\t\t}\n"
         "\t\tlck_mtx_unlock(&kctl_lock);\n"
         "\t\tdelay(1000);\n"
         "\t}"),
        ("bt_kctl_reg_64kb", "BT_KCTL_BLE_FIX_SIZE :",
         "\treg.ctl_sendsize = BT_KCTL_SEND_SIZE;\n"
         "\treg.ctl_recvsize = BT_KCTL_RECV_SIZE;",
         "\treg.ctl_sendsize = bt_ble_fix_enabled() ? BT_KCTL_BLE_FIX_SIZE : BT_KCTL_SEND_SIZE;\n"
         "\treg.ctl_recvsize = bt_ble_fix_enabled() ? BT_KCTL_BLE_FIX_SIZE : BT_KCTL_RECV_SIZE;"),
        ("bt_kctl_reg_log", "reg.ctl_sendsize);",
         "\tprintf(\"vayu-bt: kctl: \\\"%s\\\" registered (SOCK_STREAM, %u bytes each way, no root)\\n\",\n"
         "\t    name, (unsigned)BT_KCTL_SEND_SIZE);",
         "\tprintf(\"vayu-bt: kctl: \\\"%s\\\" registered (SOCK_STREAM, %u bytes each way, no root)\\n\",\n"
         "\t    name, (unsigned)reg.ctl_sendsize);"),
        ("bt_inject_h4_safe", "bt_inject_flush(!bt_ble_fix_enabled());",
         "\tif (g_inject_len + count > sizeof(g_inject)) {\n"
         "\t\tbt_inject_flush(true);\n"
         "\t}\n"
         "\tmemcpy(g_inject + g_inject_len, bytes, count);\n"
         "\tif (g_inject_len == 0) {\n"
         "\t\tg_inject_since_us = bt_now_us();\n"
         "\t}\n"
         "\tg_inject_len += count;\n"
         "}\n\n"
         "/* force: the packet in flight has not moved for BT_INJECT_STALL_US; let the answers out anyway. */\n"
         "static void\nbt_inject_flush(bool force)\n{\n"
         "\tuint32_t count = g_inject_len;\n\n"
         "\tif (count == 0) {\n"
         "\t\treturn;\n"
         "\t}\n"
         "\tif (g_h4_rx.framer.in_packet && !force) {",
         "\tif (g_inject_len + count > sizeof(g_inject)) {\n"
         "\t\tbt_inject_flush(!bt_ble_fix_enabled());\n"
         "\t\tif (g_inject_len + count > sizeof(g_inject)) {\n"
         "\t\t\tg_inject_dropped += count;\n"
         "\t\t\treturn;\n"
         "\t\t}\n"
         "\t}\n"
         "\tmemcpy(g_inject + g_inject_len, bytes, count);\n"
         "\tif (g_inject_len == 0) {\n"
         "\t\tg_inject_since_us = bt_now_us();\n"
         "\t}\n"
         "\tg_inject_len += count;\n"
         "}\n\n"
         "/* force: the packet in flight has not moved for BT_INJECT_STALL_US; let the answers out anyway. */\n"
         "static void\nbt_inject_flush(bool force)\n{\n"
         "\tuint32_t count = g_inject_len;\n\n"
         "\tif (count == 0) {\n"
         "\t\treturn;\n"
         "\t}\n"
         "\tif (g_h4_rx.framer.in_packet && (!force || bt_ble_fix_enabled())) {"),
        ("bt_vsc_ble_fix_filter", "forcing legacy LE path",
         "\tif (len < 4 || pkt[0] != BT_H4_CMD) {\n"
         "\t\treturn BT_VSC_PASS;\n"
         "\t}\n"
         "\topcode = bt_le16(pkt + 1);",
         "\tif (bt_ble_fix_enabled() && len >= 4 && pkt[0] == BT_H4_CMD) {\n"
         "\t\tuint16_t ble_opcode = bt_le16(pkt + 1);\n"
         "\t\tif (ble_opcode == 0x0c03) {\n"
         "\t\t\tg_ble_scan_on = false;\n"
         "\t\t\tg_ble_adv_on = false;\n"
         "\t\t\tg_ble_rand_set = false;\n"
         "\t\t} else if (ble_opcode == 0xfce9 || bt_ble_fix_ext_opcode(ble_opcode)) {\n"
         "\t\t\tbt_vsc_answer(ble_opcode, BT_VSC_CC, BT_VSC_UNKNOWN, 0, NULL);\n"
         "\t\t\tif (ble_opcode == 0xfce9) g_ble_fce9_refused++;\n"
         "\t\t\telse g_ble_ext_refused++;\n"
         "\t\t\tif (g_ble_fce9_refused + g_ble_ext_refused == 1 ||\n"
         "\t\t\t    (g_ble_fce9_refused + g_ble_ext_refused) % 8 == 0) {\n"
         "\t\t\t\tprintf(\"vayu-bt: ble_fix: %#06x refused (0x01): forcing legacy LE path\\n\",\n"
         "\t\t\t\t    (unsigned)ble_opcode);\n"
         "\t\t\t}\n"
         "\t\t\treturn BT_VSC_ANSWERED;\n"
         "\t\t} else if (ble_opcode == 0x2005 && len >= 10) {\n"
         "\t\t\tg_ble_rand_set = true;\n"
         "\t\t} else if (ble_opcode == 0xfd48 && len >= 11 && pkt[4] == 0x01) {\n"
         "\t\t\tg_ble_rand_set = true;\n"
         "\t\t} else if (ble_opcode == 0x200c && len >= 5) {\n"
         "\t\t\tg_ble_scan_on = (pkt[4] & 0x01) != 0;\n"
         "\t\t} else if (ble_opcode == 0x200a && len >= 5) {\n"
         "\t\t\tg_ble_adv_on = pkt[4] != 0;\n"
         "\t\t}\n"
         "\t}\n\n"
         "\tif (len < 4 || pkt[0] != BT_H4_CMD) {\n"
         "\t\treturn BT_VSC_PASS;\n"
         "\t}\n"
         "\topcode = bt_le16(pkt + 1);"),
        ("bt_vsc_truth_fce9", "g_vsc_truth >= 2",
         "\tg_vsc_seen++;\n"
         "\tif (opcode == 0xfce2 && len >= 5 && g_olympic_all_bytes != 0 && (rule == NULL || rule->opt_in)) {",
         "\tg_vsc_seen++;\n"
         "\tif (g_vsc_truth >= 2 && opcode == 0xfce9) {\n"
         "\t\tbt_vsc_answer(opcode, BT_VSC_CC, BT_VSC_UNKNOWN, 0, NULL);\n"
         "\t\treturn BT_VSC_ANSWERED;\n"
         "\t}\n"
         "\tif (opcode == 0xfce2 && len >= 5 && g_olympic_all_bytes != 0 && (rule == NULL || rule->opt_in)) {"),
        ("bt_vsc_truth_unlisted", "g_vsc_truth != 0",
         "\t} else if (g_vsc_mode == 2) {\n"
         "\t\taction = BT_VSC_CC;\n"
         "\t\t/* vayu_bt_vsc_fill=N: the caller's byte-stream parser may need a body to step through */\n"
         "\t\tnparams = g_vsc_fill;\n"
         "\t\tparams = g_vsc_zeros;\n"
         "\t} else {",
         "\t} else if (g_vsc_mode == 2) {\n"
         "\t\taction = BT_VSC_CC;\n"
         "\t\tif (g_vsc_truth != 0) {\n"
         "\t\t\tstatus = BT_VSC_UNKNOWN;\n"
         "\t\t\tnparams = 0;\n"
         "\t\t\tparams = NULL;\n"
         "\t\t} else {\n"
         "\t\t\tnparams = g_vsc_fill;\n"
         "\t\t\tparams = g_vsc_zeros;\n"
         "\t\t}\n"
         "\t} else {"),
        ("bt_sc_lf_once_per_session", "g_sc_done = true;",
         "static void\nbt_sc_rewrite(uint8_t *bytes, uint32_t count)\n{\n"
         "\tif (g_vsc_mode == 0) {\n"
         "\t\treturn;\n"
         "\t}\n"
         "\tfor (uint32_t i = 0; i < count; i++) {\n"
         "\t\tuint8_t b = bytes[i];\n\n"
         "\t\tif (g_sc_pos >= 0) {\n"
         "\t\t\tg_sc_pos++;\n"
         "\t\t\tif (g_sc_pos == 7 + 18) {\n"
         "\t\t\t\tbytes[i] = (uint8_t)(b | 0x08);\n"
         "\t\t\t\tprintf(\"vayu-bt: vsc: Supported_Commands octet 18 %#04x -> %#04x (0x0c5b advertised)\\n\",\n"
         "\t\t\t\t    (unsigned)b, (unsigned)bytes[i]);\n"
         "\t\t\t\tg_sc_pos = -1;\n"
         "\t\t\t}",
         "static void\nbt_sc_rewrite(uint8_t *bytes, uint32_t count)\n{\n"
         "\tif (g_vsc_mode == 0 || (bt_ble_fix_enabled() && g_sc_done)) {\n"
         "\t\treturn;\n"
         "\t}\n"
         "\tfor (uint32_t i = 0; i < count; i++) {\n"
         "\t\tuint8_t b = bytes[i];\n\n"
         "\t\tif (g_sc_pos >= 0) {\n"
         "\t\t\tg_sc_pos++;\n"
         "\t\t\tif (g_sc_pos == 7 + 18) {\n"
         "\t\t\t\tbytes[i] = (uint8_t)(b | 0x08);\n"
         "\t\t\t\tprintf(\"vayu-bt: vsc: Supported_Commands octet 18 %#04x -> %#04x (0x0c5b advertised)\\n\",\n"
         "\t\t\t\t    (unsigned)b, (unsigned)bytes[i]);\n"
         "\t\t\t\tg_sc_pos = -1;\n"
         "\t\t\t\tg_sc_done = true;\n"
         "\t\t\t}"),
        ("bt_lf_once_per_session", "g_lf_done = true;",
         "static void\nbt_lf_rewrite(uint8_t *bytes, uint32_t count)\n{\n"
         "\tif (!g_lelegacy_enabled) {\n"
         "\t\treturn;\n"
         "\t}\n"
         "\tfor (uint32_t i = 0; i < count; i++) {\n"
         "\t\tuint8_t b = bytes[i];\n\n"
         "\t\tif (g_lf_pos >= 0) {\n"
         "\t\t\tg_lf_pos++;\n"
         "\t\t\tif (g_lf_pos == 7 + 1) {\n"
         "\t\t\t\tbytes[i] = (uint8_t)(b & ~0x30);\n"
         "\t\t\t\tprintf(\"vayu-bt: lelegacy: LE_Features octet 1 %#04x -> %#04x \"\n"
         "\t\t\t\t    \"(ext/periodic advertising hidden)\\n\", (unsigned)b, (unsigned)bytes[i]);\n"
         "\t\t\t\tg_lf_pos = -1;\n"
         "\t\t\t}",
         "static void\nbt_lf_rewrite(uint8_t *bytes, uint32_t count)\n{\n"
         "\tif (!g_lelegacy_enabled || (bt_ble_fix_enabled() && g_lf_done)) {\n"
         "\t\treturn;\n"
         "\t}\n"
         "\tfor (uint32_t i = 0; i < count; i++) {\n"
         "\t\tuint8_t b = bytes[i];\n\n"
         "\t\tif (g_lf_pos >= 0) {\n"
         "\t\t\tg_lf_pos++;\n"
         "\t\t\tif (g_lf_pos == 7 + 1) {\n"
         "\t\t\t\tbytes[i] = (uint8_t)(b & ~0x30);\n"
         "\t\t\t\tprintf(\"vayu-bt: lelegacy: LE_Features octet 1 %#04x -> %#04x \"\n"
         "\t\t\t\t    \"(ext/periodic advertising hidden)\\n\", (unsigned)b, (unsigned)bytes[i]);\n"
         "\t\t\t\tg_lf_pos = -1;\n"
         "\t\t\t\tg_lf_done = true;\n"
         "\t\t\t}"),
        ("bt_poll_max_1ms", "return BT_TTY_POLL_US;",
         "static uint32_t\nbt_poll_max_us(void)\n{\n"
         "\treturn g_baud > 1000000 ? BT_TTY_POLL_US : BT_TTY_POLL_MAX_US;\n"
         "}",
         "static uint32_t\nbt_poll_max_us(void)\n{\n"
         "\tif (bt_ble_fix_enabled()) {\n"
         "\t\treturn BT_TTY_POLL_US;\n"
         "\t}\n"
         "\treturn g_baud > 1000000 ? BT_TTY_POLL_US : BT_TTY_POLL_MAX_US;\n"
         "}"),
        ("bt_leinit_skip_active", "leinit: skipped (adv=",
         "\tif (tx != &g_vsc_kctl || !g_leinit_enabled || g_leinit_sent ||\n"
         "\t    tx->got != 11 || tx->pkt[0] != BT_H4_CMD || bt_le16(tx->pkt + 1) != 0x200b ||\n"
         "\t    tx->pkt[3] != 7 || (tx->pkt[9] & 3) != 1) {\n"
         "\t\treturn;\n"
         "\t}\n"
         "\tg_leinit_sent = true;",
         "\tif (tx != &g_vsc_kctl || !g_leinit_enabled || g_leinit_sent ||\n"
         "\t    tx->got != 11 || tx->pkt[0] != BT_H4_CMD || bt_le16(tx->pkt + 1) != 0x200b ||\n"
         "\t    tx->pkt[3] != 7 || (tx->pkt[9] & 3) != 1) {\n"
         "\t\treturn;\n"
         "\t}\n"
         "\tif (bt_ble_fix_enabled() && (g_ble_adv_on || g_ble_rand_set || g_randaddr_pending)) {\n"
         "\t\tg_leinit_sent = true;\n"
         "\t\tprintf(\"vayu-bt: leinit: skipped (adv=%u rand_set=%u rand_pend=%u)\\n\",\n"
         "\t\t    g_ble_adv_on ? 1u : 0u, g_ble_rand_set ? 1u : 0u, g_randaddr_pending ? 1u : 0u);\n"
         "\t\treturn;\n"
         "\t}\n"
         "\tg_leinit_sent = true;"),
        ("bt_io_rearm_and_64b_chunk", "BT_BLE_PAY_IO_CHUNK : BT_KCTL_IO_SIZE",
         "\t\tif (g_leinit_reset_pending) {\n"
         "\t\t\tvayu_bt_leinit_rx_reset(&g_leinit_rx);\n"
         "\t\t\tg_leinit_reset_pending = false;\n"
         "\t\t}",
         "\t\tif (g_leinit_reset_pending) {\n"
         "\t\t\tvayu_bt_leinit_rx_reset(&g_leinit_rx);\n"
         "\t\t\tg_leinit_reset_pending = false;\n"
         "\t\t\tif (bt_ble_fix_enabled()) {\n"
         "\t\t\t\tg_leinit_sent = false;\n"
         "\t\t\t}\n"
         "\t\t}"),
        ("bt_io_chunk", "bt_kctl_tx_drain(in, bt_ble_fix_enabled()",
         "\t\t\tuint32_t queued = bt_kctl_tx_drain(in, BT_KCTL_IO_SIZE);",
         "\t\t\tuint32_t queued = bt_kctl_tx_drain(in, bt_ble_fix_enabled() ?\n"
         "\t\t\t    BT_BLE_PAY_IO_CHUNK : BT_KCTL_IO_SIZE);"),
        ("bt_init_f38_umbrella", "PE_parse_boot_argn(\"vayu_bt_vsc_truth\"",
         "\tif (!PE_parse_boot_argn(\"vayu_bt\", &level, sizeof(level)) || level == 0) {\n"
         "\t\tif (g_bt_via_radio27) {\n"
         "\t\t\tlevel = 9;\n"
         "\t\t\tprintf(\"vayu-bt: vayu_radio27=1 vayu_bt_radio27=1 without vayu_bt: defaulting to level 9\\n\");\n"
         "\t\t} else {\n"
         "\t\t\tif (vayu_arg(\"vayu_bt27\")) {\n"
         "\t\t\t\tprintf(\"vayu-bt: vayu_bt27=1 without vayu_bt=N (1..9): probe not started \"\n"
         "\t\t\t\t    \"(pass vayu_bt=9 and loader vayu_bt_loader=2)\\n\");\n"
         "\t\t\t}\n"
         "\t\t\treturn;\n"
         "\t\t}\n"
         "\t}",
         "\t{\n"
         "\t\tuint32_t f38 = 0;\n"
         "\t\tbool f38_on = PE_parse_boot_argn(\"vayu_i27_f38\", &f38, sizeof(f38)) && f38 != 0;\n"
         "\t\tbool have_bt = PE_parse_boot_argn(\"vayu_bt\", &level, sizeof(level));\n"
         "\t\tif (!have_bt) {\n"
         "\t\t\tif (g_bt_via_radio27 || (f38_on && vayu_arg(\"vayu_bt27\"))) {\n"
         "\t\t\t\tlevel = 9;\n"
         "\t\t\t\tprintf(\"vayu-bt: defaulting vayu_bt=9 (f38=%u radio27=%u)\\n\",\n"
         "\t\t\t\t    f38_on ? 1u : 0u, g_bt_via_radio27 ? 1u : 0u);\n"
         "\t\t\t} else {\n"
         "\t\t\t\tif (vayu_arg(\"vayu_bt27\")) {\n"
         "\t\t\t\t\tprintf(\"vayu-bt: vayu_bt27=1 without vayu_bt=N (1..9): probe not started \"\n"
         "\t\t\t\t\t    \"(pass vayu_bt=9 and loader vayu_bt_loader=2)\\n\");\n"
         "\t\t\t\t}\n"
         "\t\t\t\treturn;\n"
         "\t\t\t}\n"
         "\t\t} else if (level == 0) {\n"
         "\t\t\treturn;\n"
         "\t\t}\n"
         "\t\tif (f38_on) {\n"
         "\t\t\tg_vsc_mode = 2;\n"
         "\t\t\tg_dup_bytes = 16;\n"
         "\t\t\tg_keep = true;\n"
         "\t\t\tg_dt = true;\n"
         "\t\t\tg_wait_s = 8;\n"
         "\t\t}\n"
         "\t}\n"
         "\tvalue = 0;\n"
         "\tif (PE_parse_boot_argn(\"vayu_bt_vsc_truth\", &value, sizeof(value))) {\n"
         "\t\tg_vsc_truth = value > 2 ? 2 : value;\n"
         "\t}"),
        ("bt_init_ble_fix_call", "(void)bt_ble_fix_enabled();",
         "\tif (g_vsc_mode != 0) {",
         "\t(void)bt_ble_fix_enabled();\n\tif (g_vsc_mode != 0) {"),
    ])


def patch_lte_cell27(p: Patcher):
    print("\n=== 4. LTE Mobile Data (vayu_cell27=1 + vayu_i27_f38=1) -> xnu-12377 ===")

    # 4a. vayu_cell_net.h + vayu_cell_net.c
    p.patch_file("bsd/sys/vayu_cell_net.h", [
        ("cell_net_h_reassert", "vayu_cell_net_reassert_default(void);",
         "void vayu_cell_net_get_status(struct vayu_cell_net_status *status);\n\n#endif /* KERNEL */",
         "void vayu_cell_net_get_status(struct vayu_cell_net_status *status);\n"
         "/* f37/f38: re-install default route on pdp_ip0 when Wi-Fi en0 drops. */\n"
         "void vayu_cell_net_reassert_default(void);\n\n#endif /* KERNEL */"),
    ])

    p.patch_file("bsd/dev/vayu_cell_net.c", [
        ("cell_net_field", "bool     route_reassert;",
         "\tbool     pending;\n\tuint32_t request_generation;",
         "\tbool     pending;\n\tbool     route_reassert;\n\tuint32_t request_generation;"),
        ("cell_net_thread_reassert", "do_reassert =",
         "\t\twhile (!cell_net.pending) {\n"
         "\t\t\tmsleep(&cell_net.pending, &cell_net_lock, PZERO, \"vayu-cell-net\", NULL);\n"
         "\t\t}\n"
         "\t\trequest = cell_net.request;\n"
         "\t\tcell_net.pending = false;\n"
         "\t\tapplied = cell_net.applied;\n"
         "\t\tlck_mtx_unlock(&cell_net_lock);\n\n"
         "\t\tcell_net_apply(&request, &applied, &so);\n\n"
         "\t\tlck_mtx_lock(&cell_net_lock);\n"
         "\t\tcell_net.applied = applied;\n"
         "\t\tcell_net.applied_generation = request.generation;",
         "\t\tbool do_reassert;\n"
         "\t\twhile (!cell_net.pending && !cell_net.route_reassert) {\n"
         "\t\t\tmsleep(&cell_net.pending, &cell_net_lock, PZERO, \"vayu-cell-net\", NULL);\n"
         "\t\t}\n"
         "\t\tdo_reassert = cell_net.route_reassert && !cell_net.pending;\n"
         "\t\tcell_net.route_reassert = false;\n"
         "\t\trequest = cell_net.request;\n"
         "\t\tcell_net.pending = false;\n"
         "\t\tapplied = cell_net.applied;\n"
         "\t\tlck_mtx_unlock(&cell_net_lock);\n\n"
         "\t\tif (do_reassert) {\n"
         "\t\t\tif (cell_net.default_route && applied.fully_configured && !applied.route_set &&\n"
         "\t\t\t    applied.gateway != 0) {\n"
         "\t\t\t\tapplied.route_set = cell_net_route_add(applied.gateway);\n"
         "\t\t\t}\n"
         "\t\t} else {\n"
         "\t\t\tcell_net_apply(&request, &applied, &so);\n"
         "\t\t}\n\n"
         "\t\tlck_mtx_lock(&cell_net_lock);\n"
         "\t\tcell_net.applied = applied;\n"
         "\t\tif (!do_reassert) {\n"
         "\t\t\tcell_net.applied_generation = request.generation;\n"
         "\t\t}"),
        ("cell_net_init_f38", "vayu_i27_f38",
         "\twant_wds = PE_parse_boot_argn(\"vayu_wds\", &wds, sizeof(wds)) && wds == 1;",
         "\t{\n"
         "\t\tuint32_t f38 = 0;\n"
         "\t\tif (vayu_cell27_on() && PE_parse_boot_argn(\"vayu_i27_f38\", &f38, sizeof(f38)) && f38 != 0) {\n"
         "\t\t\twds = 1;\n"
         "\t\t}\n"
         "\t\tPE_parse_boot_argn(\"vayu_wds\", &wds, sizeof(wds));\n"
         "\t\twant_wds = (wds == 1);\n"
         "\t}"),
        ("cell_net_wds_default_f38", "if (vayu_cell27_on() && PE_parse_boot_argn(\"vayu_i27_f38\", &f38, sizeof(f38)) && f38 != 0) wds_default = 1;",
         "\t\tuint32_t wds_default = 0;\n\n"
         "\t\tPE_parse_boot_argn(\"vayu_wds_default\", &wds_default, sizeof(wds_default));",
         "\t\tuint32_t wds_default = 0, f38 = 0;\n"
         "\t\tif (vayu_cell27_on() && PE_parse_boot_argn(\"vayu_i27_f38\", &f38, sizeof(f38)) && f38 != 0) wds_default = 1;\n"
         "\t\tPE_parse_boot_argn(\"vayu_wds_default\", &wds_default, sizeof(wds_default));"),
        ("cell_net_reassert_fn", "vayu_cell_net_reassert_default(void)",
         "void\nvayu_cell_net_get_status(struct vayu_cell_net_status *status)",
         "void\nvayu_cell_net_reassert_default(void)\n{\n"
         "\tlck_mtx_lock(&cell_net_lock);\n"
         "\tif (cell_net.thread_started && cell_net.default_route && cell_net.request.up &&\n"
         "\t    cell_net.applied.fully_configured && !cell_net.applied.route_set &&\n"
         "\t    cell_net.applied.gateway != 0) {\n"
         "\t\tcell_net.route_reassert = true;\n"
         "\t\twakeup(&cell_net.pending);\n"
         "\t}\n"
         "\tlck_mtx_unlock(&cell_net_lock);\n"
         "}\n\n"
         "void\nvayu_cell_net_get_status(struct vayu_cell_net_status *status)"),
    ])

    # 4b. vayu_cell_data.c
    p.patch_file("bsd/dev/vayu_cell_data.c", [
        ("cell_data_wda_dl_agg_field", "uint32_t wda_ul_agg, wda_dl_agg,",
         "\tuint32_t wda_ul_agg, wda_dl_datagrams, wda_dl_size;",
         "\tuint32_t wda_ul_agg, wda_dl_agg, wda_dl_datagrams, wda_dl_size;"),
        ("cell_data_roam_fix_var_and_handler", "roam_wds_handlers",
         "#include \"vayu_cell_session.inc\"",
         "static uint32_t cell_roam_fix;          /* f37/f38 (vayu_cell_roam_fix=1): sub_done reset, WDS 0x22 reconnect, DATA_FAILED recovery */\n"
         "#include \"vayu_cell_session.inc\"\n\n"
         "static void\nroam_wds_ind(struct qmi_handle *qmi __unused, struct sockaddr_qrtr *from,\n"
         "    struct qmi_txn *txn, const void *raw)\n{\n"
         "\tuint16_t msg_id = 0;\n"
         "\tstruct vayu_session_ind ind;\n\n"
         "\tif (cell_roam_fix == 0 || !data.wds_there || from == NULL || raw == NULL || txn == NULL) return;\n"
         "\tif (from->sq_node != data.wds_node || from->sq_port != data.wds_port) return;\n"
         "\tif (!vayu_session_decode_ex((const uint8_t *)raw, txn->raw_length, &msg_id, &ind, CELL_POLICY_PRIVATE)) return;\n"
         "\tif (msg_id == 0x22 && (ind.valid & 1u) && ind.status == 1 &&\n"
         "\t    data.stage == DATA_UP && !data.cleanup && !data.stop) {\n"
         "\t\tsay(\"vayu-cell-data: WDS PKT_SRVC_STATUS_IND DISCONNECTED (end=%u type=%u reason=%u) -> auto-reconnecting (roam_fix)\\n\",\n"
         "\t\t    (unsigned)ind.end, (unsigned)ind.reason_type, (unsigned)ind.reason);\n"
         "\t\tdata.wds_handle = 0;\n"
         "\t\tdata.session_uncertain = false;\n"
         "\t\tdata.sub_done = false;\n"
         "\t\tdata.cleanup = true;\n"
         "\t\tdata.restart = true;\n"
         "\t\tdata.cleanup_seq++;\n"
         "\t\tdata.next_ms = now_ms() + 1000;\n"
         "\t}\n"
         "}\n\n"
         "static const struct qmi_msg_handler roam_wds_handlers[] = {\n"
         "\t{ .type = QMI_INDICATION, .msg_id = 0x22, .ei = NULL, .decoded_size = 0, .fn = roam_wds_ind, .any = false },\n"
         "\t{ .fn = NULL },\n"
         "};"),
        ("cell_data_wda_use_dl_agg", "req.downlink_aggregation = data.wda_dl_agg;",
         "\treq.uplink_aggregation = data.wda_ul_agg;      /* VAYU_CELL_QMAP unless vayu_cell_wda_ul_agg=0 */\n"
         "\treq.downlink_aggregation = VAYU_CELL_QMAP;",
         "\treq.uplink_aggregation = data.wda_ul_agg;      /* VAYU_CELL_QMAP unless vayu_cell_wda_ul_agg=0 */\n"
         "\treq.downlink_aggregation = data.wda_dl_agg;     /* VAYU_CELL_QMAP unless vayu_cell_wda_dl_agg=0 (f38) */"),
        ("cell_data_cleanup_sub_done", "if (cell_roam_fix != 0) {\n\t\tdata.sub_done = false;",
         "\tdata.cleanup = false;\n"
         "\tif (data.restart && !data.session_uncertain) {\n"
         "\t\tdata.stage = DATA_DPM;\n"
         "\t\tdata.stage_attempts = 0;\n"
         "\t\tdata.next_ms = now_ms() + 3000;\n"
         "\t}\n"
         "\tdata.restart = false;",
         "\tdata.cleanup = false;\n"
         "\tif (cell_roam_fix != 0) {\n"
         "\t\tdata.sub_done = false;\n"
         "\t}\n"
         "\tif (data.restart && !data.session_uncertain) {\n"
         "\t\tdata.stage = DATA_DPM;\n"
         "\t\tdata.stage_attempts = 0;\n"
         "\t\tdata.next_ms = now_ms() + 3000;\n"
         "\t}\n"
         "\tdata.restart = false;"),
        ("cell_data_recover_failed", "WDS Get Packet Service Status (roam recovery)",
         "\tif (data.stage == DATA_FAILED || data.stage == DATA_PORT) {\n"
         "\t\treturn;\n"
         "\t}",
         "\tif (data.stage == DATA_PORT) {\n"
         "\t\treturn;\n"
         "\t}\n"
         "\tif (data.stage == DATA_FAILED) {\n"
         "\t\tif (cell_roam_fix != 0 && !data.stop && data.wds_there) {\n"
         "\t\t\tstruct vayu_cell_wds_pss_resp pss = { 0 };\n"
         "\t\t\tint pret = data_request(\"WDS Get Packet Service Status (roam recovery)\",\n"
         "\t\t\t    data.wds_node, data.wds_port, VAYU_CELL_WDS_GET_PACKET_SERVICE_STATUS,\n"
         "\t\t\t    NULL, NULL, vayu_cell_wds_pss_resp_ei, &pss, &pss.result);\n"
         "\t\t\tif (pret == 0 && pss.status_valid && pss.status == 1) {\n"
         "\t\t\t\tsay(\"vayu-cell-data: roam recovery: WDS DISCONNECTED -> restarting PDN\\n\");\n"
         "\t\t\t\tdata.session_uncertain = false;\n"
         "\t\t\t\tdata.wds_handle = 0;\n"
         "\t\t\t\tdata.sub_done = false;\n"
         "\t\t\t\tdata.stop_attempts = 0;\n"
         "\t\t\t\tdata.stage = DATA_DPM;\n"
         "\t\t\t\tdata.stage_attempts = 0;\n"
         "\t\t\t\tdata.next_ms = now_ms() + 2000;\n"
         "\t\t\t} else if (pret == 0 && pss.status_valid && pss.status == VAYU_CELL_WDS_CONNECTED) {\n"
         "\t\t\t\tsay(\"vayu-cell-data: roam recovery: WDS CONNECTED -> adopting settings\\n\");\n"
         "\t\t\t\tdata.session_uncertain = false;\n"
         "\t\t\t\tdata.stop_attempts = 0;\n"
         "\t\t\t\tdata.stage = DATA_SETTINGS;\n"
         "\t\t\t\tdata.stage_attempts = 0;\n"
         "\t\t\t\tdata.next_ms = now_ms();\n"
         "\t\t\t} else {\n"
         "\t\t\t\tdata.next_ms = now_ms() + 10000;\n"
         "\t\t\t}\n"
         "\t\t}\n"
         "\t\treturn;\n"
         "\t}"),
        ("cell_data_qmi_handlers", "cell_roam_fix != 0 ? roam_wds_handlers : NULL",
         "\tret = qmi_handle_init(&data.qmi, DATA_HANDLE_MAX, &data_qmi_ops, cell_session_diag == 1 ? session_handlers : NULL);",
         "\tret = qmi_handle_init(&data.qmi, DATA_HANDLE_MAX, &data_qmi_ops,\n"
         "\t    cell_session_diag == 1 ? session_handlers : (cell_roam_fix != 0 ? roam_wds_handlers : NULL));"),
        ("cell_data_start_f38", "bool f38_cell = vayu_cell27_on()",
         "\twant_data = PE_parse_boot_argn(\"vayu_cell_data\", &enabled, sizeof(enabled)) && enabled == 1;\n"
         "\twant_lte = PE_parse_boot_argn(\"vayu_cell_lte\", &lte, sizeof(lte)) && lte == 1;\n"
         "\twant_wds = PE_parse_boot_argn(\"vayu_wds\", &wds, sizeof(wds)) && wds == 1;",
         "\tuint32_t f38 = 0;\n"
         "\tbool f38_cell = vayu_cell27_on() && PE_parse_boot_argn(\"vayu_i27_f38\", &f38, sizeof(f38)) && f38 != 0;\n"
         "\tif (f38_cell) { lte = 1; wds = 1; ipv4_only = 1; }\n"
         "\twant_data = PE_parse_boot_argn(\"vayu_cell_data\", &enabled, sizeof(enabled)) && enabled == 1;\n"
         "\tPE_parse_boot_argn(\"vayu_cell_lte\", &lte, sizeof(lte));\n"
         "\tPE_parse_boot_argn(\"vayu_wds\", &wds, sizeof(wds));\n"
         "\twant_lte = (lte == 1);\n"
         "\twant_wds = (wds == 1);"),
        ("cell_data_ipv4_only_f38", "if (ipv4_only != 0) {\n\t\thakios_ipv4_only = 1;",
         "\tif (PE_parse_boot_argn(\"vayu_ipv4_only\", &ipv4_only, sizeof(ipv4_only)) && ipv4_only != 0) {\n"
         "\t\thakios_ipv4_only = 1;\n"
         "\t}",
         "\tPE_parse_boot_argn(\"vayu_ipv4_only\", &ipv4_only, sizeof(ipv4_only));\n"
         "\tif (ipv4_only != 0) {\n"
         "\t\thakios_ipv4_only = 1;\n"
         "\t}"),
        ("cell_data_roam_watch_wda", "vayu_cell_roam_fix=1: sub_done reset",
         "\tPE_parse_boot_argn(\"vayu_cell_session_diag\", &cell_session_diag, sizeof(cell_session_diag));",
         "\tPE_parse_boot_argn(\"vayu_cell_session_diag\", &cell_session_diag, sizeof(cell_session_diag));\n"
         "\tcell_roam_fix = f38_cell ? 1u : 0u;\n"
         "\tPE_parse_boot_argn(\"vayu_cell_roam_fix\", &cell_roam_fix, sizeof(cell_roam_fix));\n"
         "\tif (cell_roam_fix != 0) {\n"
         "\t\tsay(\"vayu-cell-data: vayu_cell_roam_fix=1: sub_done reset + WDS 0x22 auto-reconnect + DATA_FAILED recovery\\n\");\n"
         "\t}"),
        ("cell_data_watch_and_wda_dl", "data.wda_dl_agg = f38_cell ? 0u : VAYU_CELL_QMAP;",
         "\t{\n"
         "\t\tuint32_t watch = 0;\n\n"
         "\t\tPE_parse_boot_argn(\"vayu_cell_data_watch\", &watch, sizeof(watch));\n"
         "\t\tdata.watch_up = watch == 1;",
         "\t{\n"
         "\t\tuint32_t watch = f38_cell ? 1u : 0u;\n\n"
         "\t\tPE_parse_boot_argn(\"vayu_cell_data_watch\", &watch, sizeof(watch));\n"
         "\t\tdata.watch_up = watch == 1;"),
        ("cell_data_wda_dl_agg_parse", "data.wda_dl_agg = v;",
         "\t\tdata.start_retry = PE_parse_boot_argn(\"vayu_cell_start_retry\", &v, sizeof(v)) && v == 1;\n"
         "\t\tv = 0;\n"
         "\t\tdata.profile_log = PE_parse_boot_argn(\"vayu_cell_profile_log\", &v, sizeof(v)) && v == 1;\n"
         "\t\tv = 0;\n"
         "\t\tif (PE_parse_boot_argn(\"vayu_cell_start_profile\", &v, sizeof(v)) && ((v >= 1 && v <= 24) || v == 255)) {\n"
         "\t\t\tdata.start_profile = v;\n"
         "\t\t}\n"
         "\t\tdata.start_timeout_ms = DATA_START_REPLY_MS;\n"
         "\t\tif (PE_parse_boot_argn(\"vayu_cell_start_timeout_ms\", &v, sizeof(v)) && v >= 1000 && v <= 180000) {\n"
         "\t\t\tdata.start_timeout_ms = v;\n"
         "\t\t}",
         "\t\tv = f38_cell ? 1u : 0u;\n"
         "\t\tPE_parse_boot_argn(\"vayu_cell_start_retry\", &v, sizeof(v));\n"
         "\t\tdata.start_retry = (v == 1);\n"
         "\t\tv = 0;\n"
         "\t\tdata.profile_log = PE_parse_boot_argn(\"vayu_cell_profile_log\", &v, sizeof(v)) && v == 1;\n"
         "\t\tv = 0;\n"
         "\t\tif (PE_parse_boot_argn(\"vayu_cell_start_profile\", &v, sizeof(v)) && ((v >= 1 && v <= 24) || v == 255)) {\n"
         "\t\t\tdata.start_profile = v;\n"
         "\t\t}\n"
         "\t\tdata.start_timeout_ms = f38_cell ? 120000u : DATA_START_REPLY_MS;\n"
         "\t\tif (PE_parse_boot_argn(\"vayu_cell_start_timeout_ms\", &v, sizeof(v)) && v >= 1000 && v <= 180000) {\n"
         "\t\t\tdata.start_timeout_ms = v;\n"
         "\t\t}"),
        ("cell_data_wda_dl_agg_set", "DL aggregation %u",
         "\t\tdata.wda_ul_agg = VAYU_CELL_QMAP;\n"
         "\t\tif (PE_parse_boot_argn(\"vayu_cell_wda_ul_agg\", &v, sizeof(v)) && v == 0) {\n"
         "\t\t\tdata.wda_ul_agg = 0;\n"
         "\t\t}\n"
         "\t\tif (data.sub_first || data.dpm_skip || data.wda_ul_agg != VAYU_CELL_QMAP || data.wda_dl_datagrams != 16 ||\n"
         "\t\t    data.wda_dl_size != 0x3800) {\n"
         "\t\t\tsay(\"vayu-cell-data: a11: wds_sub_first %u, dpm %s, WDA UL aggregation %u, DL %u x %#x\\n\", data.sub_first,\n"
         "\t\t\t    data.dpm_skip ? \"skipped\" : \"opened\", data.wda_ul_agg, data.wda_dl_datagrams, data.wda_dl_size);\n"
         "\t\t}",
         "\t\tdata.wda_ul_agg = VAYU_CELL_QMAP;\n"
         "\t\tif (PE_parse_boot_argn(\"vayu_cell_wda_ul_agg\", &v, sizeof(v)) && v == 0) {\n"
         "\t\t\tdata.wda_ul_agg = 0;\n"
         "\t\t}\n"
         "\t\tdata.wda_dl_agg = f38_cell ? 0u : VAYU_CELL_QMAP;\n"
         "\t\tv = data.wda_dl_agg;\n"
         "\t\tif (PE_parse_boot_argn(\"vayu_cell_wda_dl_agg\", &v, sizeof(v)) && v <= 0x11) {\n"
         "\t\t\tdata.wda_dl_agg = v;\n"
         "\t\t}\n"
         "\t\tif (data.sub_first || data.dpm_skip || data.wda_ul_agg != VAYU_CELL_QMAP || data.wda_dl_agg != VAYU_CELL_QMAP ||\n"
         "\t\t    data.wda_dl_datagrams != 16 || data.wda_dl_size != 0x3800) {\n"
         "\t\t\tsay(\"vayu-cell-data: a11: wds_sub_first %u, dpm %s, WDA UL agg %u, DL aggregation %u, DL %u x %#x\\n\",\n"
         "\t\t\t    data.sub_first, data.dpm_skip ? \"skipped\" : \"opened\", data.wda_ul_agg, data.wda_dl_agg,\n"
         "\t\t\t    data.wda_dl_datagrams, data.wda_dl_size);\n"
         "\t\t}"),
        ("cell_data_wds_sub_f38", "v = f38_cell ? 1u : 0u;\n\t\tPE_parse_boot_argn(\"vayu_cell_wds_sub\"",
         "\t\tv = 0;\n"
         "\t\tif (PE_parse_boot_argn(\"vayu_cell_wds_sub\", &v, sizeof(v)) && v >= 1 && v <= 2) {\n"
         "\t\t\tdata.wds_sub = v;\n"
         "\t\t}",
         "\t\tv = f38_cell ? 1u : 0u;\n"
         "\t\tPE_parse_boot_argn(\"vayu_cell_wds_sub\", &v, sizeof(v));\n"
         "\t\tif (v >= 1 && v <= 2) {\n"
         "\t\t\tdata.wds_sub = v;\n"
         "\t\t}"),
    ])

    # 4c. vayu_cell_qmi.h + vayu_cell.c
    p.patch_file("bsd/sys/vayu_cell_qmi.h", [
        ("cell_qmi_ssp_lte_pref", "VAYU_CELL_NAS_MODE_GSM_UMTS_LTE",
         "struct vayu_cell_nas_ssp_req {\n"
         "\tuint8_t duration_valid;\n"
         "\tuint8_t duration;\n"
         "\tuint8_t domain_valid;\n"
         "\tuint32_t domain;\n"
         "};\n\n"
         "static const struct qmi_elem_info vayu_cell_nas_ssp_req_ei[] = {\n"
         "\t{ .data_type = QMI_OPT_FLAG, .elem_len = 1, .elem_size = sizeof(uint8_t), .array_type = NO_ARRAY,\n"
         "\t  .tlv_type = 0x17, .offset = offsetof(struct vayu_cell_nas_ssp_req, duration_valid) },\n"
         "\t{ .data_type = QMI_UNSIGNED_1_BYTE, .elem_len = 1, .elem_size = sizeof(uint8_t), .array_type = NO_ARRAY,\n"
         "\t  .tlv_type = 0x17, .offset = offsetof(struct vayu_cell_nas_ssp_req, duration) },\n"
         "\t{ .data_type = QMI_OPT_FLAG, .elem_len = 1, .elem_size = sizeof(uint8_t), .array_type = NO_ARRAY,\n"
         "\t  .tlv_type = 0x18, .offset = offsetof(struct vayu_cell_nas_ssp_req, domain_valid) },\n"
         "\t{ .data_type = QMI_UNSIGNED_4_BYTE, .elem_len = 1, .elem_size = sizeof(uint32_t), .array_type = NO_ARRAY,\n"
         "\t  .tlv_type = 0x18, .offset = offsetof(struct vayu_cell_nas_ssp_req, domain) },\n"
         "\t{ .data_type = QMI_EOTI },\n"
         "};",
         "#define VAYU_CELL_NAS_MODE_GSM_UMTS_LTE  0x001Cu\n"
         "#define VAYU_CELL_NAS_MODE_LTE_ONLY      0x0010u\n\n"
         "struct vayu_cell_nas_ssp_req {\n"
         "\tuint8_t mode_valid;\n"
         "\tuint16_t mode;\n"
         "\tuint8_t duration_valid;\n"
         "\tuint8_t duration;\n"
         "\tuint8_t domain_valid;\n"
         "\tuint32_t domain;\n"
         "\tuint8_t acq_order_valid;\n"
         "\tuint32_t acq_order_len;\n"
         "\tuint8_t acq_order[4];\n"
         "};\n\n"
         "static const struct qmi_elem_info vayu_cell_nas_ssp_req_ei[] = {\n"
         "\t{ .data_type = QMI_OPT_FLAG, .elem_len = 1, .elem_size = sizeof(uint8_t), .array_type = NO_ARRAY,\n"
         "\t  .tlv_type = 0x11, .offset = offsetof(struct vayu_cell_nas_ssp_req, mode_valid) },\n"
         "\t{ .data_type = QMI_UNSIGNED_2_BYTE, .elem_len = 1, .elem_size = sizeof(uint16_t), .array_type = NO_ARRAY,\n"
         "\t  .tlv_type = 0x11, .offset = offsetof(struct vayu_cell_nas_ssp_req, mode) },\n"
         "\t{ .data_type = QMI_OPT_FLAG, .elem_len = 1, .elem_size = sizeof(uint8_t), .array_type = NO_ARRAY,\n"
         "\t  .tlv_type = 0x17, .offset = offsetof(struct vayu_cell_nas_ssp_req, duration_valid) },\n"
         "\t{ .data_type = QMI_UNSIGNED_1_BYTE, .elem_len = 1, .elem_size = sizeof(uint8_t), .array_type = NO_ARRAY,\n"
         "\t  .tlv_type = 0x17, .offset = offsetof(struct vayu_cell_nas_ssp_req, duration) },\n"
         "\t{ .data_type = QMI_OPT_FLAG, .elem_len = 1, .elem_size = sizeof(uint8_t), .array_type = NO_ARRAY,\n"
         "\t  .tlv_type = 0x18, .offset = offsetof(struct vayu_cell_nas_ssp_req, domain_valid) },\n"
         "\t{ .data_type = QMI_UNSIGNED_4_BYTE, .elem_len = 1, .elem_size = sizeof(uint32_t), .array_type = NO_ARRAY,\n"
         "\t  .tlv_type = 0x18, .offset = offsetof(struct vayu_cell_nas_ssp_req, domain) },\n"
         "\t{ .data_type = QMI_OPT_FLAG, .elem_len = 1, .elem_size = sizeof(uint8_t), .array_type = NO_ARRAY,\n"
         "\t  .tlv_type = 0x1e, .offset = offsetof(struct vayu_cell_nas_ssp_req, acq_order_valid) },\n"
         "\t{ .data_type = QMI_DATA_LEN, .elem_len = 1, .elem_size = sizeof(uint8_t), .array_type = NO_ARRAY,\n"
         "\t  .tlv_type = 0x1e, .offset = offsetof(struct vayu_cell_nas_ssp_req, acq_order_len) },\n"
         "\t{ .data_type = QMI_UNSIGNED_1_BYTE, .elem_len = 4, .elem_size = sizeof(uint8_t), .array_type = VAR_LEN_ARRAY,\n"
         "\t  .tlv_type = 0x1e, .offset = offsetof(struct vayu_cell_nas_ssp_req, acq_order) },\n"
         "\t{ .data_type = QMI_EOTI },\n"
         "};"),
    ])

    p.patch_file("bsd/dev/vayu_cell.c", [
        ("cell_fields", "signal_fix_arg;",
         "\tuint32_t ps_attach_arg, ps_attach_sent;   /* vayu_cell_ps_attach (a11) */\n"
         "\tuint64_t ps_attach_next_ms;",
         "\tuint32_t ps_attach_arg, ps_attach_sent;   /* vayu_cell_ps_attach (a11) */\n"
         "\tuint64_t ps_attach_next_ms;\n"
         "\tuint32_t lte_pref_arg, lte_pref_sent;\n"
         "\tuint64_t lte_pref_next_ms;\n"
         "\tuint32_t roam_fix_arg, cs_reattach_sent;\n"
         "\tuint64_t cs_reattach_next_ms;\n"
         "\tuint32_t signal_fix_arg;"),
        ("cell_lte_pref_and_cs_reattach", "vayu_cell_lte_pref=%u",
         "\t\t\t\tsay(\"vayu-cell: vayu_cell_ps_attach=2: NAS Set System Selection Preference domain CS+PS \"\n"
         "\t\t\t\t    \"(power cycle only): %s\\n\", ret == 0 ? \"the modem agreed\" : \"refused (see above)\");\n"
         "\t\t\t}\n"
         "\t\t}",
         "\t\t\t\tsay(\"vayu-cell: vayu_cell_ps_attach=2: NAS Set System Selection Preference domain CS+PS \"\n"
         "\t\t\t\t    \"(power cycle only): %s\\n\", ret == 0 ? \"the modem agreed\" : \"refused (see above)\");\n"
         "\t\t\t}\n"
         "\t\t}\n"
         "\t\tif (cell.lte_pref_arg != 0 && cell.nas_there && cell.lte_pref_sent < 3u &&\n"
         "\t\t    now_ms() >= cell.lte_pref_next_ms && (!cell.last_registered || record->radio != 8u)) {\n"
         "\t\t\tstruct vayu_cell_nas_ssp_req req = {\n"
         "\t\t\t\t.mode_valid = 1,\n"
         "\t\t\t\t.mode = cell.lte_pref_arg >= 2 ? VAYU_CELL_NAS_MODE_LTE_ONLY : VAYU_CELL_NAS_MODE_GSM_UMTS_LTE,\n"
         "\t\t\t\t.duration_valid = 1,\n"
         "\t\t\t\t.duration = VAYU_CELL_NAS_CHANGE_POWER_CYCLE,\n"
         "\t\t\t\t.domain_valid = 1,\n"
         "\t\t\t\t.domain = VAYU_CELL_NAS_DOMAIN_CS_PS,\n"
         "\t\t\t\t.acq_order_valid = 1,\n"
         "\t\t\t\t.acq_order_len = 3,\n"
         "\t\t\t\t.acq_order = { 0x08, 0x05, 0x04, 0 },\n"
         "\t\t\t};\n"
         "\t\t\tstruct vayu_cell_nas_register_resp rsp = { 0 };\n"
         "\t\t\tcell.lte_pref_sent++;\n"
         "\t\t\tcell.lte_pref_next_ms = now_ms() + 60000;\n"
         "\t\t\tret = cell_request(\"lte selection pref\", cell.nas_node, cell.nas_port,\n"
         "\t\t\t    VAYU_CELL_NAS_SET_SYSTEM_SELECTION_PREF, vayu_cell_nas_ssp_req_ei, &req,\n"
         "\t\t\t    vayu_cell_nas_register_resp_ei, &rsp, &rsp.result);\n"
         "\t\t\tsay(\"vayu-cell: vayu_cell_lte_pref=%u: NAS SSP mode=%#x acq=LTE>UMTS>GSM domain=CS+PS (%u/3): %s\\n\",\n"
         "\t\t\t    cell.lte_pref_arg, (unsigned)req.mode, cell.lte_pref_sent,\n"
         "\t\t\t    ret == 0 ? \"the modem agreed\" : \"refused (see above)\");\n"
         "\t\t}\n"
         "\t\tif (cell.roam_fix_arg != 0 && cell.lte_pref_arg == 1 && cell.nas_there &&\n"
         "\t\t    cell.last_registered && serving->cs_attach_state == 2 &&\n"
         "\t\t    cell.cs_reattach_sent < 5u && now_ms() >= cell.cs_reattach_next_ms) {\n"
         "\t\t\tstruct vayu_cell_nas_ssp_req req = {\n"
         "\t\t\t\t.mode_valid = 1,\n"
         "\t\t\t\t.mode = VAYU_CELL_NAS_MODE_GSM_UMTS_LTE,\n"
         "\t\t\t\t.duration_valid = 1,\n"
         "\t\t\t\t.duration = VAYU_CELL_NAS_CHANGE_POWER_CYCLE,\n"
         "\t\t\t\t.domain_valid = 1,\n"
         "\t\t\t\t.domain = VAYU_CELL_NAS_DOMAIN_CS_PS,\n"
         "\t\t\t\t.acq_order_valid = 1,\n"
         "\t\t\t\t.acq_order_len = 3,\n"
         "\t\t\t\t.acq_order = { 0x08, 0x05, 0x04, 0 },\n"
         "\t\t\t};\n"
         "\t\t\tstruct vayu_cell_nas_register_resp rsp = { 0 };\n"
         "\t\t\tcell.cs_reattach_sent++;\n"
         "\t\t\tcell.cs_reattach_next_ms = now_ms() + 60000;\n"
         "\t\t\tret = cell_request(\"cs reattach\", cell.nas_node, cell.nas_port,\n"
         "\t\t\t    VAYU_CELL_NAS_SET_SYSTEM_SELECTION_PREF, vayu_cell_nas_ssp_req_ei, &req,\n"
         "\t\t\t    vayu_cell_nas_register_resp_ei, &rsp, &rsp.result);\n"
         "\t\t\tsay(\"vayu-cell: vayu_cell_roam_fix=1: CS detached -> NAS SSP domain=CS+PS (%u/5): %s\\n\",\n"
         "\t\t\t    cell.cs_reattach_sent, ret == 0 ? \"the modem agreed\" : \"refused\");\n"
         "\t\t}"),
        ("cell_signal_fix_cache", "cell.signal_fix_arg == 0",
         "\t} else if (cell.last_signal_valid && now_ms() - cell.last_signal_ms <= 60000) {",
         "\t} else if (cell.last_signal_valid && now_ms() - cell.last_signal_ms <= 60000 &&\n"
         "\t    (cell.signal_fix_arg == 0 || cell.last_signal_radio == record->radio || record->radio == 0xff)) {"),
        ("cell_start_f38_defaults", "PE_parse_boot_argn(\"vayu_cell_signal_fix\"",
         "\tPE_parse_boot_argn(\"vayu_cell_online\", &online_arg, sizeof(online_arg));\n"
         "\tPE_parse_boot_argn(\"vayu_cell_provision\", &provision_arg, sizeof(provision_arg));\n"
         "\tPE_parse_boot_argn(\"vayu_cell_register\", &register_arg, sizeof(register_arg));",
         "\tcell.lte_pref_arg = 0;\n"
         "\tcell.lte_pref_sent = 0;\n"
         "\tcell.lte_pref_next_ms = 0;\n"
         "\tcell.roam_fix_arg = 0;\n"
         "\tcell.cs_reattach_sent = 0;\n"
         "\tcell.cs_reattach_next_ms = 0;\n"
         "\tcell.signal_fix_arg = 0;\n"
         "\t{\n"
         "\t\tuint32_t f38 = 0;\n"
         "\t\tif (vayu_cell27_on() && PE_parse_boot_argn(\"vayu_i27_f38\", &f38, sizeof(f38)) && f38 != 0) {\n"
         "\t\t\tonline_arg = 1;\n"
         "\t\t\tprovision_arg = 1;\n"
         "\t\t\tregister_arg = 1;\n"
         "\t\t\tcell.lte_pref_arg = 1;\n"
         "\t\t\tcell.roam_fix_arg = 1;\n"
         "\t\t\tcell.signal_fix_arg = 1;\n"
         "\t\t}\n"
         "\t}\n"
         "\tPE_parse_boot_argn(\"vayu_cell_online\", &online_arg, sizeof(online_arg));\n"
         "\tPE_parse_boot_argn(\"vayu_cell_provision\", &provision_arg, sizeof(provision_arg));\n"
         "\tPE_parse_boot_argn(\"vayu_cell_register\", &register_arg, sizeof(register_arg));\n"
         "\tPE_parse_boot_argn(\"vayu_cell_lte_pref\", &cell.lte_pref_arg, sizeof(cell.lte_pref_arg));\n"
         "\tPE_parse_boot_argn(\"vayu_cell_roam_fix\", &cell.roam_fix_arg, sizeof(cell.roam_fix_arg));\n"
         "\tPE_parse_boot_argn(\"vayu_cell_signal_fix\", &cell.signal_fix_arg, sizeof(cell.signal_fix_arg));"),
    ])

    # 4d. vayu_ipa.c
    p.patch_file("bsd/dev/vayu_ipa.c", [
        ("ipa_prepare_f38", "vayu_i27_f38",
         "\tif (!PE_parse_boot_argn(\"vayu_ipa\", &enabled, sizeof(enabled)) || enabled != 1) {\n"
         "\t\tif (enabled != 0) say(\"vayu-ipa: vayu_ipa=%u refused: only 1 enables IPA\\n\", enabled);\n"
         "\t\treturn;\n"
         "\t}\n"
         "\tif (ipa_prepared) return;\n"
         "\tipa_enabled = true;",
         "\tuint32_t f38 = 0;\n"
         "\tbool f38_cell = vayu_cell27_on() && PE_parse_boot_argn(\"vayu_i27_f38\", &f38, sizeof(f38)) && f38 != 0;\n"
         "\tif (f38_cell) enabled = 1;\n"
         "\tPE_parse_boot_argn(\"vayu_ipa\", &enabled, sizeof(enabled));\n"
         "\tif (enabled != 1) {\n"
         "\t\tif (enabled != 0) say(\"vayu-ipa: vayu_ipa=%u refused: only 1 enables IPA\\n\", enabled);\n"
         "\t\treturn;\n"
         "\t}\n"
         "\tif (ipa_prepared) return;\n"
         "\tipa_enabled = true;\n"
         "\tif (f38_cell) {\n"
         "\t\tipa_uc_skip = 1;\n"
         "\t\tipa_excp_route = 1;\n"
         "\t\tipa_post_auth_ms = 8000;\n"
         "\t}"),
    ])

    # 4e. vayu_ipa_qmi.c
    p.patch_file("bsd/dev/vayu_ipa_qmi.c", [
        ("ipa_qmi_stage_f38", "vayu_i27_f38",
         "uint32_t\nvayu_ipa_qmi_stage(void)\n{\n"
         "\tuint32_t stage = 2;\n\n"
         "\tPE_parse_boot_argn(\"vayu_ipa_qmi\", &stage, sizeof(stage));\n"
         "\treturn stage;\n"
         "}",
         "uint32_t\nvayu_ipa_qmi_stage(void)\n{\n"
         "\tuint32_t stage = 2, f38 = 0;\n\n"
         "\tif (vayu_cell27_on() && PE_parse_boot_argn(\"vayu_i27_f38\", &f38, sizeof(f38)) && f38 != 0) stage = 4;\n"
         "\tPE_parse_boot_argn(\"vayu_ipa_qmi\", &stage, sizeof(stage));\n"
         "\treturn stage;\n"
         "}"),
        ("ipa_qmi_start_f38", "f38_cell_qmi",
         "\tPE_parse_boot_argn(\"vayu_ipa_qmi_vendor_acks\", &qmi_vendor_acks, sizeof(qmi_vendor_acks));\n"
         "\tif (qmi_vendor_acks > 1) qmi_vendor_acks = 0;\n"
         "\tPE_parse_boot_argn(\"vayu_ipa_flt_ack\", &qmi_filter_ack, sizeof(qmi_filter_ack));\n"
         "\tif (qmi_filter_ack > 1) qmi_filter_ack = 0;\n"
         "\tPE_parse_boot_argn(\"vayu_ipa_filter_accept\", &qmi_filter_accept, sizeof(qmi_filter_accept));",
         "\t{\n"
         "\t\tuint32_t f38_cell_qmi = 0;\n"
         "\t\tif (vayu_cell27_on() && PE_parse_boot_argn(\"vayu_i27_f38\", &f38_cell_qmi, sizeof(f38_cell_qmi)) && f38_cell_qmi != 0) {\n"
         "\t\t\tqmi_vendor_acks = 1;\n"
         "\t\t\tqmi_filter_accept = 1;\n"
         "\t\t\tqmi_seq = 3;\n"
         "\t\t}\n"
         "\t}\n"
         "\tPE_parse_boot_argn(\"vayu_ipa_qmi_vendor_acks\", &qmi_vendor_acks, sizeof(qmi_vendor_acks));\n"
         "\tif (qmi_vendor_acks > 1) qmi_vendor_acks = 0;\n"
         "\tPE_parse_boot_argn(\"vayu_ipa_flt_ack\", &qmi_filter_ack, sizeof(qmi_filter_ack));\n"
         "\tif (qmi_filter_ack > 1) qmi_filter_ack = 0;\n"
         "\tPE_parse_boot_argn(\"vayu_ipa_filter_accept\", &qmi_filter_accept, sizeof(qmi_filter_accept));"),
        ("ipa_qmi_seq_f38", "if ((PE_parse_boot_argn(\"vayu_ipa_seq\", &qmi_seq, sizeof(qmi_seq)) || qmi_seq != 0) && qmi_seq != 0)",
         "\tif (PE_parse_boot_argn(\"vayu_ipa_seq\", &qmi_seq, sizeof(qmi_seq)) && qmi_seq != 0) {",
         "\tif ((PE_parse_boot_argn(\"vayu_ipa_seq\", &qmi_seq, sizeof(qmi_seq)) || qmi_seq != 0) && qmi_seq != 0) {"),
    ])

    # 4f. vayu_ipa_data.c (tx_nopad + ap_wan_route + self-contained dl_fix5 + gsi_mainline + ipa_idle_ms)
    p.patch_file("bsd/dev/vayu_ipa_data.c", [
        ("ipa_data_inc_display", "vayu_display_power.h",
         "#include <sys/vayu_ipa_data.h>",
         "#include <sys/vayu_ipa_data.h>\n#include <sys/vayu_cell27.h>\n#include <sys/vayu_display_power.h>"),
        ("ipa_data_hdr_sys_cmd", "IPA_CMD_HDR_SYSTEM",
         "#define IPA_CMD_HDR_LOCAL       9",
         "#define IPA_CMD_HDR_LOCAL       9\n#define IPA_CMD_HDR_SYSTEM      10"),
        ("ipa_data_vars", "tx_nopad;",
         "static uint32_t gsi_mainline;\n"
         "static uint32_t ep11_status,ep2_status_modem;\n"
         "static bool dl_fix4;                    /* vayu_ipa_dl_fix4=1: vayu_ipa_dl_fix4.inc's receiver */",
         "static uint32_t gsi_mainline;\n"
         "static uint32_t ep11_status,ep2_status_modem;\n"
         "static bool dl_fix4;                    /* vayu_ipa_dl_fix4=1: vayu_ipa_dl_fix4.inc's receiver */\n"
         "static uint32_t dl_fix5;                /* f38 (vayu_ipa_dl_fix5=1|2): self-contained EP11 bare-IP/QMAP/status receiver */\n"
         "static uint32_t tx_nopad;               /* f38 (vayu_ipa_tx_nopad=1): mainline SM8150 WAN_TX (HDR=0x44, HDR_EXT=0x1, pad=0) */\n"
         "static int32_t ipa_idle_ms_arg = -1;\n"
         "static volatile uint32_t ipa_tx_seq;"),
        ("ipa_data_endpoint_program", "ch->to_ipa && tx_nopad == 1",
         "\tif (ch->qmap) {\n"
         "\t\tvalue = 4 | 1u << 6 | 2u << 20;\n"
         "\t\tif (!ch->to_ipa) {\n"
         "\t\t\t/* RX: metadata in header byte 1 and packet size at bytes 2..3 is valid. */\n"
         "\t\t\tvalue |= 1u << 7 | 1u << 19;\n"
         "\t\t}\n"
         "\t}\n"
         "\t/* LAN exceptions have no header at this stage: IPA_ROUTE does not retain one. */\n"
         "\tif (vayu_ipa_dl_modern() && ch == WAN_RX) value = vayu_ipa_dl_fix3_hdr();\n"
         "\tipa_wr(ENDP_HDR(ep), value);\n"
         "\tvalue = 0;\n"
         "\tif (ch->qmap) {\n"
         "\t\tvalue = 1 | 1u << 1 | 1u << 3;        /* big endian, pad valid, length includes pad */\n"
         "\t\tif (ch->to_ipa) value |= 2u << 10;    /* 4-byte alignment */\n"
         "\t} else if (!ch->to_ipa) {\n"
         "\t\tvalue = 1 | 1u << 1 | 2u << 10;       /* LAN header padding */\n"
         "\t}\n"
         "\tif (vayu_ipa_dl_modern() && ch == WAN_RX) value = vayu_ipa_dl_fix3_hdr_ext();\n"
         "\tipa_wr(ENDP_HDR_EXT(ep), value);\n"
         "\tvalue = !ch->to_ipa && ch->qmap ? 0xff000000 : 0;\n"
         "\tif (vayu_ipa_dl_modern() && ch == WAN_RX) value = 0;   /* no metadata in the packet */\n"
         "\tipa_wr(ENDP_METADATA_MASK(ep), value);\n"
         "\tif (ch->to_ipa) ipa_wr(ENDP_MODE(ep), ch->command ? 3 | LAN_RX->endpoint << 4 : 0);\n"
         "\tvalue = 0;\n"
         "\tif (!ch->to_ipa && ch->aggregate && !(vayu_ipa_dl_modern() && ch == WAN_RX)) {",
         "\tif (ch->qmap) {\n"
         "\t\tif (ch->to_ipa && tx_nopad == 1) {\n"
         "\t\t\tvalue = 4 | 1u << 6;\n"
         "\t\t} else {\n"
         "\t\t\tvalue = 4 | 1u << 6 | 2u << 20;\n"
         "\t\t\tif (!ch->to_ipa) {\n"
         "\t\t\t\tvalue |= 1u << 7 | 1u << 19;\n"
         "\t\t\t}\n"
         "\t\t}\n"
         "\t}\n"
         "\tif ((vayu_ipa_dl_modern() || dl_fix5 != 0) && ch == WAN_RX) value = dl_fix5 != 0 ? 0u : vayu_ipa_dl_fix3_hdr();\n"
         "\tipa_wr(ENDP_HDR(ep), value);\n"
         "\tvalue = 0;\n"
         "\tif (ch->qmap) {\n"
         "\t\tif (ch->to_ipa && tx_nopad == 1) {\n"
         "\t\t\tvalue = 1;\n"
         "\t\t} else {\n"
         "\t\t\tvalue = 1 | 1u << 1 | 1u << 3;\n"
         "\t\t\tif (ch->to_ipa) value |= 2u << 10;\n"
         "\t\t}\n"
         "\t} else if (!ch->to_ipa) {\n"
         "\t\tvalue = 1 | 1u << 1 | 2u << 10;\n"
         "\t}\n"
         "\tif ((vayu_ipa_dl_modern() || dl_fix5 != 0) && ch == WAN_RX) value = dl_fix5 != 0 ? 0u : vayu_ipa_dl_fix3_hdr_ext();\n"
         "\tipa_wr(ENDP_HDR_EXT(ep), value);\n"
         "\tvalue = !ch->to_ipa && ch->qmap ? 0xff000000 : 0;\n"
         "\tif ((vayu_ipa_dl_modern() || dl_fix5 != 0) && ch == WAN_RX) value = 0;\n"
         "\tipa_wr(ENDP_METADATA_MASK(ep), value);\n"
         "\tif (ch->to_ipa) ipa_wr(ENDP_MODE(ep), ch->command ? 3 | LAN_RX->endpoint << 4 : 0);\n"
         "\tvalue = 0;\n"
         "\tif (!ch->to_ipa && ch->aggregate && !((vayu_ipa_dl_modern() || dl_fix5 != 0) && ch == WAN_RX)) {"),
        ("ipa_data_endp_status_fix5", "ep == 11 && (vayu_ipa_dl_modern() || dl_fix5 != 0)",
         "\tif (ep == 11 && vayu_ipa_dl_modern())\n"
         "\t\tvalue = ep11_status == 1 ? 1 | (uint32_t)ep << 1 : 0;",
         "\tif (ep == 11 && (vayu_ipa_dl_modern() || dl_fix5 != 0))\n"
         "\t\tvalue = ep11_status == 1 ? 1 | (uint32_t)ep << 1 : 0;"),
        ("ipa_data_ap_wan_route", "ap_wan_reassert(void)",
         "static struct dma q6_zero;\n"
         "static uint32_t q6_smem;\n\n"
         "static bool\ntable_images(void)",
         "#define AP_WAN_HDR_BYTES        0x800u\n"
         "#define AP_WAN_HDR_MUX_BYTES    4u\n"
         "#define AP_WAN_HDR_MODEM_OFF    56u\n"
         "#define AP_WAN_V4_RT_HASH       0x488u\n"
         "#define AP_WAN_V4_RT_NHASH      0x508u\n"
         "#define AP_WAN_RT_SLOT_OFF      (8u * 8u)\n"
         "#define AP_WAN_RULE_BYTES       16u\n"
         "#define AP_WAN_RID              0x101u\n"
         "#define AP_WAN_DST_EP           11u\n"
         "#define AP_WAN_RULE_WORD        ((uint64_t)(AP_WAN_DST_EP) << 16 | (uint64_t)1 << 21 | (uint64_t)AP_WAN_RID << 48)\n"
         "static uint32_t ap_wan_route, ap_wan_hdr = 1;\n"
         "static struct dma ap_wan_hdr_image, ap_wan_rule;\n"
         "static bool ap_wan_hdr_sys_init, ap_wan_slot_written, ap_wan_reasserted;\n\n"
         "static bool\nap_wan_active(void)\n{\n"
         "\treturn ap_wan_route == 1;\n"
         "}\n\n"
         "static bool\nap_wan_images(uint64_t *route)\n{\n"
         "\tuint8_t *header, *rule;\n"
         "\tuint64_t word = AP_WAN_RULE_WORD;\n"
         "\tif (!ap_wan_active()) return true;\n"
         "\tif (!pool_take(&ap_wan_hdr_image, AP_WAN_HDR_BYTES, 4096) ||\n"
         "\t    !pool_take(&ap_wan_rule, AP_WAN_RULE_BYTES, 128)) return false;\n"
         "\theader = (uint8_t *)ap_wan_hdr_image.virt;\n"
         "\tif (ap_wan_hdr == 1) {\n"
         "\t\theader[0] = 0x00; header[1] = (uint8_t)VAYU_CELL_NET_MUX; header[2] = 0x00; header[3] = 0x00;\n"
         "\t}\n"
         "\tmemset(header + AP_WAN_HDR_MODEM_OFF, 0, AP_WAN_HDR_MUX_BYTES);\n"
         "\tdma_sync(ap_wan_hdr_image.virt, AP_WAN_HDR_BYTES);\n"
         "\trule = (uint8_t *)ap_wan_rule.virt;\n"
         "\tmemcpy(rule, &word, sizeof(word));\n"
         "\tmemset(rule + sizeof(word), 0, AP_WAN_RULE_BYTES - sizeof(word));\n"
         "\tdma_sync(ap_wan_rule.virt, AP_WAN_RULE_BYTES);\n"
         "\troute[8] = ap_wan_rule.phys;\n"
         "\treturn true;\n"
         "}\n\n"
         "static bool\nap_wan_hdr_setup(void)\n{\n"
         "\tstruct { uint64_t address; } payload = { .address = ap_wan_hdr_image.phys };\n"
         "\tif (!ap_wan_active()) return true;\n"
         "\tif (vayu_ipa_modem_started()) return false;\n"
         "\tif (!ipa_command(\"AP system header table init\", IPA_CMD_HDR_SYSTEM, &payload, sizeof(payload))) return false;\n"
         "\tap_wan_hdr_sys_init = true;\n"
         "\treturn true;\n"
         "}\n\n"
         "static bool\nap_wan_reassert(void)\n{\n"
         "\tstatic const struct { const char *name; uint32_t offset; } slots[] = {\n"
         "\t\t{ \"v4 non-hash\", AP_WAN_V4_RT_NHASH }, { \"v4 hash\", AP_WAN_V4_RT_HASH },\n"
         "\t};\n"
         "\tstruct dma word[2];\n"
         "\tuint64_t address = ap_wan_rule.phys;\n"
         "\tuint32_t o = vayu_ipa_restricted_bytes();\n"
         "\tbool ok = true;\n"
         "\tif (!ap_wan_active() || !ap_wan_hdr_sys_init || vayu_ipa_modem_started()) return false;\n"
         "\tif (!pool_take(&word[0], 8, 128) || !pool_take(&word[1], 8, 128)) return false;\n"
         "\tfor (unsigned i = 0; i < 2; i++) {\n"
         "\t\tstruct { uint64_t flags, source; } payload = {\n"
         "\t\t\t.flags = 8ULL << 16 | (uint64_t)(o + slots[i].offset + AP_WAN_RT_SLOT_OFF) << 32,\n"
         "\t\t\t.source = word[i].phys,\n"
         "\t\t};\n"
         "\t\tmemcpy((void *)word[i].virt, &address, sizeof(address));\n"
         "\t\tdma_sync(word[i].virt, 8);\n"
         "\t\tif (!ipa_command(slots[i].name, IPA_CMD_DMA_SHARED, &payload, sizeof(payload))) ok = false;\n"
         "\t}\n"
         "\tipa_wr(IPA_HASH_FLUSH, 0x1111);\n"
         "\tap_wan_reasserted = ok;\n"
         "\treturn ok;\n"
         "}\n\n"
         "static struct dma q6_zero;\n"
         "static uint32_t q6_smem;\n\n"
         "static bool\ntable_images(void)"),
        ("ipa_data_table_images_hook", "if (!ap_wan_images(route)) return false;",
         "\tfor (unsigned i = 0; i < 15; i++) route[i] = zero_rule.phys;",
         "\tfor (unsigned i = 0; i < 15; i++) route[i] = zero_rule.phys;\n"
         "\tif (!ap_wan_images(route)) return false;"),
        ("ipa_data_tables_setup_hdr", "if (!ap_wan_hdr_setup()) return false;",
         "\tif (!ipa_command(\"header table init\", IPA_CMD_HDR_LOCAL, &header, sizeof(header)) ||",
         "\tif (!ap_wan_hdr_setup()) return false;\n"
         "\tif (!ipa_command(\"header table init\", IPA_CMD_HDR_LOCAL, &header, sizeof(header)) ||"),
        ("ipa_data_dl_fix5_recv", "dl_fix5_receive(ch, buffer, length);",
         "\t\t\tstatus_receive_locked(ch,buffer,length,e->len);\n"
         "\t\t} else if (dl_fix4 == 1 && ch == WAN_RX) dl_fix4_receive(ch,buffer,length);",
         "\t\t\tstatus_receive_locked(ch,buffer,length,e->len);\n"
         "\t\t} else if (dl_fix5 != 0 && ch == WAN_RX) dl_fix5_receive(ch, buffer, length);\n"
         "\t\telse if (dl_fix4 == 1 && ch == WAN_RX) dl_fix4_receive(ch,buffer,length);"),
        ("ipa_data_dl_fix5_impl", "vayu-dl-fix5: FIRST IPv4 DELIVERED",
         "static void\nreceive_event(struct channel *ch, const struct event *e, void *context __unused)",
         "static void\ndl_fix5_receive(struct channel *ch, const uint8_t *buffer, size_t length)\n{\n"
         "\tstatic bool first_logged;\n"
         "\tstatic uint64_t dl5_bufs, dl5_delivered, dl5_dropped;\n"
         "\tconst uint8_t *cur = buffer;\n"
         "\tsize_t rem = length;\n"
         "\tdl5_bufs++;\n"
         "\tif (ep11_status == 1 && rem > 32u) { cur += 32u; rem -= 32u; }\n"
         "\twhile (rem >= 4u) {\n"
         "\t\tif (rem >= 20u && (cur[0] >> 4) == 4u && (cur[0] & 0x0fu) >= 5u) {\n"
         "\t\t\tsize_t iplen = ((size_t)cur[2] << 8) | cur[3];\n"
         "\t\t\tif (iplen >= 20u && iplen <= rem) {\n"
         "\t\t\t\tif (!first_logged) {\n"
         "\t\t\t\t\tfirst_logged = true;\n"
         "\t\t\t\t\tsay(\"vayu-dl-fix5: FIRST IPv4 DELIVERED to %s on %s: %zu bytes, bare IP, bufs=%llu\\n\",\n"
         "\t\t\t\t\t    vayu_cell_net_name(), ch->name, iplen, (unsigned long long)dl5_bufs);\n"
         "\t\t\t\t}\n"
         "\t\t\t\tch->packets++;\n"
         "\t\t\t\tdl5_delivered++;\n"
         "\t\t\t\tlck_mtx_unlock(&ipa_data_lock);\n"
         "\t\t\t\tvayu_cell_net_input(VAYU_CELL_NET_MUX, cur, iplen);\n"
         "\t\t\t\tlck_mtx_lock(&ipa_data_lock);\n"
         "\t\t\t\tcur += iplen; rem -= iplen;\n"
         "\t\t\t\tcontinue;\n"
         "\t\t\t}\n"
         "\t\t}\n"
         "\t\t/* 4-byte zero-length QMAP prefix {flags=0, mux, len=0} inserted by AP header table */\n"
         "\t\tif (cur[0] == 0x00 && cur[2] == 0x00 && cur[3] == 0x00) {\n"
         "\t\t\tcur += 4u; rem -= 4u;\n"
         "\t\t\tcontinue;\n"
         "\t\t}\n"
         "\t\tstruct vayu_qmap_header hdr;\n"
         "\t\tconst uint8_t *pkt = NULL;\n"
         "\t\tsize_t pkt_len = 0;\n"
         "\t\tif (vayu_qmap_next(&cur, &rem, &hdr, &pkt, &pkt_len)) {\n"
         "\t\t\tif (!hdr.command && !hdr.next_header && pkt_len >= 20u && (pkt[0] >> 4) == 4u) {\n"
         "\t\t\t\tif (!first_logged) {\n"
         "\t\t\t\t\tfirst_logged = true;\n"
         "\t\t\t\t\tsay(\"vayu-dl-fix5: FIRST IPv4 DELIVERED to %s on %s: %zu bytes, QMAP mux=%u\\n\",\n"
         "\t\t\t\t\t    vayu_cell_net_name(), ch->name, pkt_len, (unsigned)hdr.mux_id);\n"
         "\t\t\t\t}\n"
         "\t\t\t\tch->packets++;\n"
         "\t\t\t\tdl5_delivered++;\n"
         "\t\t\t\tlck_mtx_unlock(&ipa_data_lock);\n"
         "\t\t\t\tvayu_cell_net_input(VAYU_CELL_NET_MUX, pkt, pkt_len);\n"
         "\t\t\t\tlck_mtx_lock(&ipa_data_lock);\n"
         "\t\t\t}\n"
         "\t\t\tcontinue;\n"
         "\t\t}\n"
         "\t\tdl5_dropped++;\n"
         "\t\tch->dropped++;\n"
         "\t\tbreak;\n"
         "\t}\n"
         "}\n\n"
         "static void\nreceive_event(struct channel *ch, const struct event *e, void *context __unused)"),
        ("ipa_data_tx_nopad_pad", "pad = tx_nopad != 0 ? 0u",
         "\tpad = (4 - (length & 3)) & 3;",
         "\tpad = tx_nopad != 0 ? 0u : ((4 - (length & 3)) & 3);"),
        ("ipa_data_tx_seq_bump", "__atomic_fetch_add(&ipa_tx_seq",
         "\tch->packets++;\n"
         "\tch->bytes += length;\n"
         "\tfirst_packet(\"sent\", ch->name, (uint32_t)length);",
         "\tch->packets++;\n"
         "\tch->bytes += length;\n"
         "\t__atomic_fetch_add(&ipa_tx_seq, 1u, __ATOMIC_RELEASE);\n"
         "\tfirst_packet(\"sent\", ch->name, (uint32_t)length);"),
        ("ipa_data_thread_idle", "vayu_ipa_idle_ms",
         "static void\nipa_data_thread(void *argument __unused, wait_result_t wait __unused)\n{\n"
         "\twhile (!stopping) {\n"
         "\t\tif (ready) {\n"
         "\t\t\tlck_mtx_lock(&ipa_data_lock);\n"
         "\t\t\tchannel_events(WAN_RX, receive_event, NULL);\n"
         "\t\t\tchannel_events(LAN_RX, receive_event, NULL);\n"
         "\t\t\tchannel_events(WAN_TX, transmit_event, NULL);\n"
         "\t\t\tlck_mtx_unlock(&ipa_data_lock);\n"
         "\t\t}\n"
         "\t\tdelay_for_interval(2, NSEC_PER_MSEC);\n"
         "\t}\n"
         "\tthread_running = false;\n"
         "\tthread_terminate(current_thread());\n"
         "}",
         "static void\nipa_data_thread(void *argument __unused, wait_result_t wait __unused)\n{\n"
         "\tuint32_t idle_passes = 0;\n"
         "\tuint32_t last_tx = __atomic_load_n(&ipa_tx_seq, __ATOMIC_ACQUIRE);\n\n"
         "\tif (ipa_idle_ms_arg < 0) {\n"
         "\t\tuint32_t v = 0, f38 = 0;\n"
         "\t\tif (vayu_cell27_on() && PE_parse_boot_argn(\"vayu_i27_f38\", &f38, sizeof(f38)) && f38 != 0) v = 20;\n"
         "\t\tPE_parse_boot_argn(\"vayu_ipa_idle_ms\", &v, sizeof(v));\n"
         "\t\tif (v > 50) v = 50;\n"
         "\t\tipa_idle_ms_arg = (int32_t)v;\n"
         "\t}\n"
         "\twhile (!stopping) {\n"
         "\t\tunsigned ev = 0;\n"
         "\t\tif (ready) {\n"
         "\t\t\tlck_mtx_lock(&ipa_data_lock);\n"
         "\t\t\tev += channel_events(WAN_RX, receive_event, NULL);\n"
         "\t\t\tev += channel_events(LAN_RX, receive_event, NULL);\n"
         "\t\t\tev += channel_events(WAN_TX, transmit_event, NULL);\n"
         "\t\t\tlck_mtx_unlock(&ipa_data_lock);\n"
         "\t\t}\n"
         "\t\tuint32_t cur_tx = __atomic_load_n(&ipa_tx_seq, __ATOMIC_ACQUIRE);\n"
         "\t\tif (ev != 0 || cur_tx != last_tx) {\n"
         "\t\t\tlast_tx = cur_tx;\n"
         "\t\t\tidle_passes = 0;\n"
         "\t\t} else if (idle_passes < 1000) {\n"
         "\t\t\tidle_passes++;\n"
         "\t\t}\n"
         "\t\tuint32_t ms = 2;\n"
         "\t\tif (ipa_idle_ms_arg > 2 && idle_passes >= 25) {\n"
         "\t\t\tms = (uint32_t)ipa_idle_ms_arg;\n"
         "\t\t\tif (vayu_display_is_off() && ms < 50) ms = 50;\n"
         "\t\t}\n"
         "\t\tdelay_for_interval(ms, NSEC_PER_MSEC);\n"
         "\t}\n"
         "\tthread_running = false;\n"
         "\tthread_terminate(current_thread());\n"
         "}"),
        ("ipa_data_prepare_f38", "PE_parse_boot_argn(\"vayu_ipa_tx_nopad\"",
         "\tif (prepared) return ready;\n"
         "\tif (!PE_parse_boot_argn(\"vayu_ipa_data\", &enabled, sizeof(enabled)) || enabled == 0) return true;\n"
         "\tif (enabled != 1) {\n"
         "\t\tsay(\"vayu-ipa-data: vayu_ipa_data=%u refused: only 1 enables GSI\\n\", enabled);\n"
         "\t\treturn false;\n"
         "\t}\n"
         "\tPE_parse_boot_argn(\"vayu_ipa_data_trace\", &trace, sizeof(trace));\n"
         "\tPE_parse_boot_argn(\"vayu_ipa_data_trace_ms\", &mmio_trace_ms, sizeof(mmio_trace_ms));\n"
         "\tPE_parse_boot_argn(\"vayu_gsi_mainline\", &gsi_mainline, sizeof(gsi_mainline));",
         "\tif (prepared) return ready;\n"
         "\tuint32_t f38 = 0;\n"
         "\tbool f38_cell = vayu_cell27_on() && PE_parse_boot_argn(\"vayu_i27_f38\", &f38, sizeof(f38)) && f38 != 0;\n"
         "\tif (f38_cell) enabled = 1;\n"
         "\tPE_parse_boot_argn(\"vayu_ipa_data\", &enabled, sizeof(enabled));\n"
         "\tif (enabled == 0) return true;\n"
         "\tif (enabled != 1) {\n"
         "\t\tsay(\"vayu-ipa-data: vayu_ipa_data=%u refused: only 1 enables GSI\\n\", enabled);\n"
         "\t\treturn false;\n"
         "\t}\n"
         "\tPE_parse_boot_argn(\"vayu_ipa_data_trace\", &trace, sizeof(trace));\n"
         "\tPE_parse_boot_argn(\"vayu_ipa_data_trace_ms\", &mmio_trace_ms, sizeof(mmio_trace_ms));\n"
         "\tgsi_mainline = f38_cell ? 1u : 0u;\n"
         "\tPE_parse_boot_argn(\"vayu_gsi_mainline\", &gsi_mainline, sizeof(gsi_mainline));\n"
         "\ttx_nopad = f38_cell ? 1u : 0u;\n"
         "\tPE_parse_boot_argn(\"vayu_ipa_tx_nopad\", &tx_nopad, sizeof(tx_nopad));\n"
         "\tif (tx_nopad > 2) tx_nopad = 0;\n"
         "\tap_wan_route = f38_cell ? 1u : 0u;\n"
         "\tPE_parse_boot_argn(\"vayu_ipa_ap_wan_route\", &ap_wan_route, sizeof(ap_wan_route));\n"
         "\tif (ap_wan_route > 1) ap_wan_route = 0;\n"
         "\tap_wan_hdr = 1u;\n"
         "\tPE_parse_boot_argn(\"vayu_ipa_ap_wan_hdr\", &ap_wan_hdr, sizeof(ap_wan_hdr));\n"
         "\tif (ap_wan_hdr > 1) ap_wan_hdr = 1u;\n"
         "\tdl_fix5 = f38_cell ? 2u : 0u;\n"
         "\tPE_parse_boot_argn(\"vayu_ipa_dl_fix5\", &dl_fix5, sizeof(dl_fix5));\n"
         "\tif (dl_fix5 > 2) dl_fix5 = 0;\n"
         "\tif (tx_nopad != 0 || ap_wan_route != 0 || dl_fix5 != 0) {\n"
         "\t\tsay(\"vayu-ipa-data: f38 LTE path: gsi_mainline=%u tx_nopad=%u ap_wan_route=%u dl_fix5=%u\\n\",\n"
         "\t\t    gsi_mainline, tx_nopad, ap_wan_route, dl_fix5);\n"
         "\t}"),
        ("ipa_data_reassert_after_fix4", "ap_wan_reassert()",
         "\tif (!vayu_ipa_dl_fix4_prepare() || !vayu_ipa_dl_fix3_prepare()) {\n"
         "\t\tsay(\"vayu-ipa-data: the WAN downlink tables are not programmed; channels left stopped\\n\");\n"
         "\t\t(void)channels_down();\n"
         "\t\tmmio_trace = false;\n"
         "\t\treturn false;\n"
         "\t}",
         "\tif (!vayu_ipa_dl_fix4_prepare() || !vayu_ipa_dl_fix3_prepare()) {\n"
         "\t\tsay(\"vayu-ipa-data: the WAN downlink tables are not programmed; channels left stopped\\n\");\n"
         "\t\t(void)channels_down();\n"
         "\t\tmmio_trace = false;\n"
         "\t\treturn false;\n"
         "\t}\n"
         "\tif (ap_wan_active() && vayu_ipa_dl_modern()) {\n"
         "\t\t(void)ap_wan_reassert();\n"
         "\t}"),
    ])

    # 4g. vayu_modem.c + vayu_rmtfs.c + vayu_pas.c
    p.patch_file("bsd/dev/vayu_modem.c", [
        ("modem_f38_defaults", "f38_cell_modem",
         "\tPE_parse_boot_argn(\"vayu_modem_wait\", &wait_s, sizeof(wait_s));\n"
         "\tPE_parse_boot_argn(\"vayu_modem_listen\", &listen_s, sizeof(listen_s));",
         "\t{\n"
         "\t\tuint32_t f38_cell_modem = 0;\n"
         "\t\tif (cell27 && PE_parse_boot_argn(\"vayu_i27_f38\", &f38_cell_modem, sizeof(f38_cell_modem)) && f38_cell_modem != 0) {\n"
         "\t\t\tlisten_s = 3600;\n"
         "\t\t\tkeep = 1;\n"
         "\t\t\tchan = 1;\n"
         "\t\t\tfw_wait_s = 60;\n"
         "\t\t\tdelay_s = 15;\n"
         "\t\t}\n"
         "\t}\n"
         "\tPE_parse_boot_argn(\"vayu_modem_wait\", &wait_s, sizeof(wait_s));\n"
         "\tPE_parse_boot_argn(\"vayu_modem_listen\", &listen_s, sizeof(listen_s));"),
        ("modem_fw_wait_keep_f38", "if (!have_fw_wait && cell27 && fw_wait_s == 0)",
         "\tif (!have_fw_wait && cell27) {\n"
         "\t\tfw_wait_s = 10;\n"
         "\t}",
         "\tif (!have_fw_wait && cell27 && fw_wait_s == 0) {\n"
         "\t\tfw_wait_s = 10;\n"
         "\t}"),
        ("modem_ipa_client_f38", "PE_parse_boot_argn(\"vayu_i27_f38\", &f38, sizeof(f38)) && f38 != 0) enabled = 1;",
         "\tif (!vayu_cell27_on()) {                /* the cellular domain's own switch (sys/vayu_cell27.h) */\n"
         "\t\treturn false;\n"
         "\t}\n"
         "\treturn PE_parse_boot_argn(\"vayu_ipa\", &enabled, sizeof(enabled)) && enabled == 1;",
         "\tif (!vayu_cell27_on()) {                /* the cellular domain's own switch (sys/vayu_cell27.h) */\n"
         "\t\treturn false;\n"
         "\t}\n"
         "\t{\n"
         "\t\tuint32_t f38 = 0;\n"
         "\t\tif (PE_parse_boot_argn(\"vayu_i27_f38\", &f38, sizeof(f38)) && f38 != 0) enabled = 1;\n"
         "\t}\n"
         "\tPE_parse_boot_argn(\"vayu_ipa\", &enabled, sizeof(enabled));\n"
         "\treturn enabled == 1;"),
    ])

    p.patch_file("bsd/dev/vayu_rmtfs.c", [
        ("rmtfs_inc_cell27", "vayu_cell27.h",
         "#include <sys/vayu_pas.h>\n#include <sys/vayu_rmtfs.h>",
         "#include <sys/vayu_pas.h>\n#include <sys/vayu_cell27.h>\n#include <sys/vayu_rmtfs.h>"),
        ("rmtfs_prepare_f38", "vayu_i27_f38",
         "\tif (!PE_parse_boot_argn(\"vayu_rmtfs\", &level, sizeof(level)) || level < 2 || rmtfs_shared_ready) {\n"
         "\t\treturn;\n"
         "\t}",
         "\t{\n"
         "\t\tuint32_t f38 = 0;\n"
         "\t\tif (vayu_cell27_on() && PE_parse_boot_argn(\"vayu_i27_f38\", &f38, sizeof(f38)) && f38 != 0) level = 2;\n"
         "\t}\n"
         "\tPE_parse_boot_argn(\"vayu_rmtfs\", &level, sizeof(level));\n"
         "\tif (level < 2 || rmtfs_shared_ready) {\n"
         "\t\treturn;\n"
         "\t}"),
        ("rmtfs_start_f38", "if (rmtfs_level == 0) {\n\t\treturn;\n\t}",
         "\tif (!PE_parse_boot_argn(\"vayu_rmtfs\", &rmtfs_level, sizeof(rmtfs_level)) || rmtfs_level == 0) {\n"
         "\t\treturn;\n"
         "\t}",
         "\t{\n"
         "\t\tuint32_t f38 = 0;\n"
         "\t\tif (vayu_cell27_on() && PE_parse_boot_argn(\"vayu_i27_f38\", &f38, sizeof(f38)) && f38 != 0) rmtfs_level = 2;\n"
         "\t}\n"
         "\tPE_parse_boot_argn(\"vayu_rmtfs\", &rmtfs_level, sizeof(rmtfs_level));\n"
         "\tif (rmtfs_level == 0) {\n"
         "\t\treturn;\n"
         "\t}"),
    ])

    pas_path = p.resolve("bsd/dev/vayu_pas.c")
    if "n09-i27: glink_idle_backoff" in open(pas_path, "r", encoding="utf-8").read():
        print("  [SKIP] bsd/dev/vayu_pas.c (n09-i27 glink_idle_backoff with tx_seq already installed)")
        p.skipped += 2
    else:
        p.patch_file("bsd/dev/vayu_pas.c", [
            ("pas_inc_display", "vayu_display_power.h",
             "#include <sys/vayu_pas.h>",
             "#include <sys/vayu_pas.h>\n#include <sys/vayu_display_power.h>"),
            ("pas_glink_f37b_idle", "vayu_glink_idle_ms",
             "\tbzero(&last, sizeof(last));\n"
             "\ttheir_words(g->rp, &last);\n"
             "\twhile (g->thread_wanted) {\n"
             "\t\tsleep_us(1000);",
             "\tstatic int32_t glink_idle_ms_arg = -1;\n"
             "\tuint32_t idle_passes = 0;\n"
             "\tif (glink_idle_ms_arg < 0) {\n"
             "\t\tuint32_t v = 0, f38 = 0;\n"
             "\t\tif (PE_parse_boot_argn(\"vayu_i27_f38\", &f38, sizeof(f38)) && f38 != 0) v = 10;\n"
             "\t\tPE_parse_boot_argn(\"vayu_glink_idle_ms\", &v, sizeof(v));\n"
             "\t\tif (v > 50) v = 50;\n"
             "\t\tglink_idle_ms_arg = (int32_t)v;\n"
             "\t}\n"
             "\tbzero(&last, sizeof(last));\n"
             "\ttheir_words(g->rp, &last);\n"
             "\twhile (g->thread_wanted) {\n"
             "\t\tuint32_t us = 1000;\n"
             "\t\tif (glink_idle_ms_arg > 1 && idle_passes >= 100 && now_us() >= 90ULL * 1000000ULL) {\n"
             "\t\t\tuint32_t ms = (uint32_t)glink_idle_ms_arg;\n"
             "\t\t\tif (vayu_display_is_off() && ms < 25) ms = 25;\n"
             "\t\t\tus = ms * 1000u;\n"
             "\t\t}\n"
             "\t\tsleep_us(us);\n"
             "\t\tif (idle_passes < 1000) idle_passes++;"),
            ("pas_glink_idle_reset", "idle_passes = 0;\n\t\t\tif (from->input != NULL)",
             "\t\t\tif (packet == NULL) {\n"
             "\t\t\t\tbreak;\n"
             "\t\t\t}\n"
             "\t\t\tif (from->input != NULL) {",
             "\t\t\tif (packet == NULL) {\n"
             "\t\t\t\tbreak;\n"
             "\t\t\t}\n"
             "\t\t\tidle_passes = 0;\n"
             "\t\t\tif (from->input != NULL) {"),
        ])


def verify_bt_userland(uldir: str, cmdline: str):
    print("\n=== 5. Userland iOS 27 bluetoothd & cmdline audit ===")
    f33_dir = os.path.join(uldir, "f33")
    if os.path.isdir(f33_dir):
        sys.path.insert(0, f33_dir)
    import ios27_bluetoothd_f33 as bt_f33
    job = bt_f33.build_bluetoothd_plist(stdout="/dev/null", stderr="/dev/null")
    probs = bt_f33.verify_bluetoothd_plist(job)
    assert not probs, f"bluetoothd plist invalid: {probs}"
    risks = bt_f33.console_risk(job)
    assert not risks, f"unexpected console risk: {risks}"
    print(f"  [OK  ] bluetoothd plist verified (UserName={job['UserName']}, GroupName={job['GroupName']}, "
          f"stdio=/dev/null, MachServices={len(job['MachServices'])}, LaunchEvents absent)")
    if cmdline:
        total = len(cmdline) + 355
        print(f"  [OK  ] cmdline len={len(cmdline)} (+355={total}/3950, headroom={3950 - total} B)")
        assert total <= 3950, f"cmdline exceeds 3950 limit: {total}"


def main():
    ap = argparse.ArgumentParser(description="Apply Round f38 iOS 27 Net/USB/Wi-Fi/AWDL/BT/LTE patches")
    ap.add_argument("--kdir", required=True, help="Path to i27_k flat copy or XNU tree root")
    ap.add_argument("--mode", choices=["auto", "flat", "xnu"], default="auto")
    ap.add_argument("--uldir", default=None, help="Optional path to i27_ul/ for bluetoothd plist audit")
    ap.add_argument("--cmdline", default="", help="Optional cmdline string to verify budget (len+355 <= 3950)")
    args = ap.parse_args()

    p = Patcher(args.kdir, args.mode)
    print(f"Target: {p.kdir} (mode={p.mode})")
    patch_usb(p)
    patch_wifi_awdl(p)
    patch_bt_airdrop(p)
    patch_lte_cell27(p)
    if args.uldir:
        verify_bt_userland(args.uldir, args.cmdline)
    print(f"\n[DONE] applied={p.applied} created={p.created} skipped={p.skipped}")


if __name__ == "__main__":
    main()
