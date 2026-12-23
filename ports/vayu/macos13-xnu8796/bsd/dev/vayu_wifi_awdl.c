/*
 * Software Apple Wireless Direct Link (AWDL) virtual interface (`awdl0`) & sync/election engine
 * for HakiOS on POCO X3 Pro (vayu, WCN3990).
 *
 * Inspired by Hackintosh ForbiddenItlwm & seemoo-lab/owl:
 *  - Creates virtual BSD interface `awdl0` (IFNET_FAMILY_ETHERNET, IFNET_SUBFAMILY_WIFI, MTU 1484,
 *    auto link-local IPv6 fe80:: via XNU stack) and publishes IO80211P2PInterface (role "AWDL").
 *  - Builds and parses real Apple AWDL 802.11 Vendor-Specific Action Frames (Category 0x7f,
 *    OUI 00:17:f2, type 0x08: PSF subtype 0x00 and MIF subtype 0x03) with Synchronization,
 *    Election, Channel Sequence (social ch 6/44/149), Data Path State, Version, and ARPA TLVs.
 *  - Runs a real AWDL Master Election state machine over observed peers (up to 16) and transmits
 *    PSF/MIF frames over WCN3990 WMI_MGMT_TX_SEND_CMDID (0x7008).
 *  - Encapsulates/decapsulates IPv6 data frames on `awdl0` with Apple AWDL LLC/SNAP
 *    (aa:aa:03:00:17:f2:08:00 + 8-byte AWDL Data header) and BSSID 00:25:00:ff:94:73.
 *  - Exposes live diagnostics via sysctl `kern.awdl_ctl` (zero secrets, zero fake peers/TX).
 *
 * Strictly gated behind `vayu_wifi_awdl=1` (default 0).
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
#include <kern/thread_call.h>
#include <sys/vayu_mac13_net_sweetd_f44_logic.h> /* F44_07_MAC13_NET_SWEETD */
#include <libkern/libkern.h>
#include <vm/memory_types.h>
#include <vm/vm_kern.h>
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
#include <netinet6/in6_var.h>
#include <netinet6/in6_ifattach.h>
#include <sys/vayu_wifi_awdl.h>
#include <sys/vayu_wifi_awdl_proto.h>
#include <sys/vayu_awdl_f47_logic.h> /* F47_03_AWDL_5GHZ_AWDL_C */
#include <sys/vayu_wifi_ap.h>
#include <sys/vayu_wifi_sta.h>
#include <sys/vayu_mac13_wifi_persist_f46_logic.h> /* F46_04_MAC13_WIFI_PERSIST */
#include <sys/vayu_wifi_scan.h>
#include <sys/vayu_wifi_smmu.h>
#include <sys/hakios.net.h>

extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern uint64_t kvtophys(vm_offset_t va);
extern void FlushPoC_DcacheRegion(vm_offset_t va, size_t length);

/* WMI TLV constants matching WCN3990 firmware (vayu_wifi_ap.c) */
#define AWDL_EV_MGMT_RX         0x7001U
#define AWDL_EV_MGMT_TX_COMPL   0x7006U
#define AWDL_CMD_MGMT_TX_SEND   0x7008U
#define AWDL_TAG_ARRAY_BYTE     0x11U
#define AWDL_TAG_MGMT_RX_HDR    0x2cU
#define AWDL_TAG_MGMT_TX        0x1a6U
#define AWDL_DESC_TAG_MASK      0xff000000U
#define AWDL_DESC_TAG_MAGIC     0x5a000000U

#define AWDL_MGMT_SLOTS         8U
#define AWDL_MGMT_SLOT_SZ       512U
#define AWDL_MGMT_FRAME_MAX     64U     /* WMI_TLV_MGMT_TX_FRAME_MAX_LEN on WCN3990 */
#define AWDL_MGMT_POOL_LIMIT    (32ULL << 30)

/* Apple AWDL wire constants (seemoo-lab/owl / Apple 802.11 AWDL spec) */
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
static LCK_GRP_DECLARE(awdl_tx_lck_grp, "vayu-wifi-awdl-tx");
static LCK_MTX_DECLARE(awdl_tx_lock, &awdl_tx_lck_grp);
static uint8_t awdl_eth_tx_buf[VAYU_AWDL_MTU + ETHER_HDR_LEN + 16];
static uint8_t awdl_80211_tx_buf[40 + VAYU_AWDL_MTU + 16];
static int32_t awdl_tx_gate = -1;
static bool awdl_ipv6_ready;
static uint32_t awdl_mgmt_tx_ok;
static uint32_t awdl_mgmt_tx_fail;
static struct awdl_proto_state awdl_proto;
static bool awdl_f47_checked;
static struct vayu_awdl_f47_cfg awdl_f47_cfg;
static struct vayu_awdl_f47_tx_tracker awdl_f47_tx;
static struct vayu_awdl_f47_dwell_sched awdl_f47_dwell;
static uint32_t awdl_f47_other_action_rx;
static bool awdl_f47_manual_chan;
static volatile bool awdl_f47_dwell_wait_foreign;
static volatile bool awdl_f47_dwell_wait_done;
static volatile uint16_t awdl_f47_dwell_tx_freq;

static void
awdl_f47_ensure_cfg(void)
{
	if (!awdl_f47_checked) {
		uint32_t f47 = 0, f38 = 0, f39 = 0, f41 = 0, macad = 0, wawdl = 0, atx = 0, achan = 0, adwell = 0;
		bool has_wawdl, has_atx, has_achan, has_adwell;
		(void)PE_parse_boot_argn("vayu_airdrop_f47", &f47, sizeof(f47));
		(void)PE_parse_boot_argn("vayu_airdrop_f38", &f38, sizeof(f38));
		(void)PE_parse_boot_argn("vayu_f39_net", &f39, sizeof(f39));
		(void)PE_parse_boot_argn("vayu_f41_conn", &f41, sizeof(f41));
		(void)PE_parse_boot_argn("vayu_mac_airdrop", &macad, sizeof(macad));
		has_wawdl = PE_parse_boot_argn("vayu_wifi_awdl", &wawdl, sizeof(wawdl));
		has_atx = PE_parse_boot_argn("vayu_awdl_tx", &atx, sizeof(atx));
		has_achan = PE_parse_boot_argn("vayu_awdl_chan", &achan, sizeof(achan));
		has_adwell = PE_parse_boot_argn("vayu_awdl_dwell_ms", &adwell, sizeof(adwell));
		vayu_awdl_f47_resolve_cfg(f47, f38, f39, f41, macad,
		    has_wawdl, wawdl, has_atx, atx, has_achan, achan, has_adwell, adwell,
		    &awdl_f47_cfg);
		awdl_f47_checked = true;
	}
}

bool
vayu_awdl_f47_enabled(void)
{
	awdl_f47_ensure_cfg();
	return awdl_f47_cfg.f47_enabled;
}

static bool
awdl_tx_enabled(void)
{
	if (awdl_tx_gate < 0) {
		awdl_f47_ensure_cfg();
		awdl_tx_gate = awdl_f47_cfg.awdl_tx_on ? 1 : 0;
	}
	return awdl_tx_gate > 0;
}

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
	int      boot_checked;          /* -1 unset, 0 off, >=1 on */
	bool     on;
	bool     up;
	bool     attached;
	bool     is_master;
	uint8_t  chan;                  /* social channel: 6, 44, or 149 */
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
	bool     ops_ready;
	bool     airdrop_hb_enabled;
	thread_call_t hb_call;
	vayu_awdl_hb_state_t hb;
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

static void awdl_hb_start(void);
static void awdl_hb_stop(void);

static bool
awdl_wifi_persist_enabled(void) /* F46_04_MAC13_WIFI_PERSIST */
{
	static int cached = -1;
	if (cached < 0) {
		uint32_t v = 0;
		cached = (PE_parse_boot_argn("vayu_wifi_persist", &v, sizeof(v)) && v != 0) ? 1 : 0;
	}
	return cached != 0;
}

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
	/* Legacy AWDL channel encoding (2 bytes): flags (2.4GHz=0x0010/5GHz=0x0020) + channel */
	if (ch <= 14) {
		return (uint16_t)(((uint16_t)ch << 8) | 0x0010U);
	}
	return (uint16_t)(((uint16_t)ch << 8) | 0x0020U);
}

bool
vayu_awdl_enabled(void)
{
	if (awdl.boot_checked < 0) { /* F41_08_MAC13_AWDL_AIRDROP: align with vayu_bt.c */
		awdl_f47_ensure_cfg();
		if (awdl_f47_cfg.f47_enabled) {
			uint32_t ad_hb = 0;
			(void)PE_parse_boot_argn("vayu_mac_airdrop", &ad_hb, sizeof(ad_hb));
			awdl.airdrop_hb_enabled = (ad_hb != 0 && awdl_f47_cfg.awdl_on);
			awdl.boot_checked = awdl_f47_cfg.awdl_on ? 1 : 0;
			return awdl.boot_checked != 0;
		}
		uint32_t v = 0, ad = 0;
		int en = 0;
		if (PE_parse_boot_argn("vayu_mac_airdrop", &ad, sizeof(ad)) && ad != 0) {
			en = 1;
		}
		if (PE_parse_boot_argn("vayu_wifi_awdl", &v, sizeof(v))) {
			en = (v != 0) ? (int)v : 0;
		}
		awdl.airdrop_hb_enabled = (ad != 0 && en != 0);
		awdl.boot_checked = en;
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
		awdl.mac[5] ^= 0x02U;   /* distinct from en0 and ap1 (^0x01) */
	} else if ((awdl.mac[0] | awdl.mac[1] | awdl.mac[2] | awdl.mac[3] | awdl.mac[4] | awdl.mac[5]) == 0) {
		awdl.mac[0] = 0x02; awdl.mac[1] = 0xaa; awdl.mac[2] = 0xbb;
		awdl.mac[3] = 0xcc; awdl.mac[4] = 0xdd; awdl.mac[5] = 0x02;
	}
}

void
vayu_awdl_reset(int (*log)(const char *fmt, ...))
{
	awdl_hb_stop();
	lck_mtx_lock(&awdl_lock);
	awdl.log = log;
	awdl.on = vayu_awdl_enabled();
	vayu_awdl_hb_init(&awdl.hb, awdl.airdrop_hb_enabled, VAYU_AWDL_HB_DEFAULT_PERIOD_MS);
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
	memset(&awdl_proto, 0, sizeof(awdl_proto));
	awdl_mgmt_tx_ok = 0;
	awdl_mgmt_tx_fail = 0;
	awdl_f47_ensure_cfg();
	vayu_awdl_f47_tx_tracker_reset(&awdl_f47_tx);
	vayu_awdl_f47_dwell_init(&awdl_f47_dwell, awdl_f47_cfg.f47_enabled,
	    awdl_f47_cfg.dwell_ms, awdl_f47_cfg.chan_override);
	awdl_f47_other_action_rx = 0;
	awdl_f47_manual_chan = (awdl_f47_cfg.chan_override != 0U);
	awdl_f47_dwell_wait_foreign = false;
	awdl_f47_dwell_wait_done = false;
	awdl_f47_dwell_tx_freq = 0;
	if (awdl_f47_cfg.f47_enabled) {
		uint8_t init_ch = vayu_awdl_f47_select_social_chan(0U, awdl_f47_cfg.chan_override,
		    true, true, true);
		awdl.chan = init_ch;
		awdl.freq = vayu_awdl_f47_chan_to_freq(init_ch);
	}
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
	uint32_t preview = len < AWDL_MGMT_FRAME_MAX ? len : AWDL_MGMT_FRAME_MAX;
	uint32_t desc_id;
	buf_len = (preview + 3U) & ~3U;
	awdl.desc++;
	desc_id = vayu_awdl_f47_enabled() ? vayu_awdl_f47_make_awdl_desc_id(awdl.desc) :
	    (awdl_tx_enabled() ? (AWDL_DESC_TAG_MAGIC | (awdl.desc & 0x00ffffffU)) : awdl.desc);
	slot = awdl.desc % AWDL_MGMT_SLOTS;
	d = (volatile uint8_t *)(awdl.mgmt_va + slot * AWDL_MGMT_SLOT_SZ);
	for (i = 0; i < AWDL_MGMT_SLOT_SZ; i++) {
		d[i] = i < len ? f[i] : 0;
	}
	__asm__ volatile("dsb sy" ::: "memory");
	pa = awdl.mgmt_pa + slot * AWDL_MGMT_SLOT_SZ;

	p = m;
	p = awdl_put32(p, AWDL_CMD_MGMT_TX_SEND);
	p = awdl_put32(p, (AWDL_TAG_MGMT_TX << 16) | 28U);
	p = awdl_put32(p, 0U);                  /* vdev 0 (shared radio STA vdev) */
	p = awdl_put32(p, desc_id);             /* tagged desc_id for 0x7006 matching */
	p = awdl_put32(p, chanfreq);            /* social channel frequency (MHz) or 0 */
	p = awdl_put32(p, (uint32_t)pa);
	p = awdl_put32(p, (uint32_t)(pa >> 32));
	p = awdl_put32(p, len);
	p = awdl_put32(p, buf_len);             /* 4-byte padded inline preview <= 64B */
	p = awdl_put32(p, (AWDL_TAG_ARRAY_BYTE << 16) | buf_len);
	memset(p, 0, buf_len);
	memcpy(p, f, preview);
	p += buf_len;

	if (vayu_awdl_f47_enabled()) {
		lck_mtx_lock(&awdl_lock);
		vayu_awdl_f47_tx_tracker_submit(&awdl_f47_tx, desc_id);
		lck_mtx_unlock(&awdl_lock);
	}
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

/*
 * Build an Apple AWDL 802.11 Vendor-Specific Action Frame (PSF or MIF):
 *  - 24B 802.11 Action header (fc=0x00d0, DA=ff:ff:ff:ff:ff:ff, SA=awdl_mac, BSSID=00:25:00:ff:94:73)
 *  - 4B Action Vendor header: 7f 00 17 f2
 *  - 12B AWDL Fixed Header: type(0x08), version(0x10), subtype(0=PSF/3=MIF), rsvd(0), phy_tx(4), target_tx(4)
 *  - TLVs: Sync Params (0x04), Election (0x05), Channel Sequence (0x07), Data Path (0x0c), Version (0x15)
 */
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

	if (awdl_tx_enabled()) {
		uint32_t n;
		lck_mtx_lock(&awdl_lock);
		memcpy(awdl_proto.mac, awdl.mac, 6);
		memcpy(awdl_proto.master_addr, awdl.master_addr, 6);
		memcpy(awdl_proto.sync_addr, awdl.is_master ? awdl.mac : awdl.master_addr, 6);
		awdl_proto.chan = awdl.chan;
		awdl_proto.freq = awdl.freq;
		awdl_proto.is_master = awdl.is_master;
		awdl_proto.self_metric = awdl.self_metric;
		awdl_proto.master_metric = awdl.master_metric;
		awdl_proto.self_counter = awdl.self_counter;
		awdl_proto.master_counter = awdl.master_counter;
		awdl_proto.distance = awdl.distance;
		awdl_proto.election_id = awdl.election_id;
		awdl_proto.aw_seq = (uint16_t)(aw_seq - 1U);
		n = awdl_proto_build_af(&awdl_proto, buf, cap, subtype, awdl_now_tu());
		awdl.aw_seq = awdl_proto.aw_seq;
		lck_mtx_unlock(&awdl_lock);
		return n;
	}
	if (cap < 256) {
		return 0;
	}
	memset(buf, 0, cap);

	/* 802.11 Management Action header (24 bytes) */
	p[0] = 0xd0; p[1] = 0x00;               /* Type=Mgmt(0), Subtype=Action(13) */
	memcpy(p + 4, awdl_bcast_const, 6);     /* addr1 = broadcast */
	memcpy(p + 10, mac, 6);                 /* addr2 = our awdl0 MAC */
	memcpy(p + 16, awdl_bssid_const, 6);    /* addr3 = 00:25:00:ff:94:73 */
	p += 24;

	/* Vendor Action OUI + AWDL fixed header */
	*p++ = AWDL_ACTION_VENDOR;
	memcpy(p, awdl_oui_const, 3);
	p += 3;
	now_tu = awdl_now_tu();
	*p++ = AWDL_TYPE;
	*p++ = AWDL_VERSION_1_0;
	*p++ = subtype;
	*p++ = 0x00;
	p = awdl_put32(p, now_tu);              /* phy_tx_time */
	p = awdl_put32(p, now_tu);              /* target_tx_time */

	/* TLV 0x04: Synchronization Parameters (64 bytes, owl/wire.h layout) */
	{
		uint8_t sync[64];
		memset(sync, 0, sizeof(sync));
		sync[0] = chan;                         /* next_aw_channel */
		sync[1] = 16; sync[2] = 0;              /* tx_down_counter = 16 (LE16: 10 00) */
		sync[3] = chan;                         /* master_channel */
		sync[4] = 0;                            /* guard_time */
		sync[5] = 16; sync[6] = 0;              /* aw_period = 16 TU */
		sync[7] = 110; sync[8] = 0;             /* af_period = 110 TU */
		sync[9] = 0x00; sync[10] = 0x18;        /* awdl_flags */
		sync[11] = 16; sync[12] = 0;            /* aw_ext_len */
		sync[13] = 16; sync[14] = 0;            /* aw_com_len */
		sync[15] = 16; sync[16] = 0;            /* remaining_aw_len */
		sync[17] = 3; sync[18] = 3; sync[19] = 3; sync[20] = 3; /* min/max ext */
		memcpy(sync + 21, master, 6);           /* master_addr */
		sync[27] = 4;                           /* presence_mode = 4 */
		sync[28] = 0;                           /* reserved */
		sync[29] = (uint8_t)aw_seq;
		sync[30] = (uint8_t)(aw_seq >> 8);
		/* 16-slot channel sequence embedded at offset 32..63 */
		ch_enc = awdl_chan_encode_legacy(chan);
		for (unsigned s = 0; s < 16; s++) {
			uint16_t slot_val = (s == 0 || s == 1 || s == 8 || s == 9) ? ch_enc : 0;
			sync[32 + s * 2] = (uint8_t)slot_val;
			sync[32 + s * 2 + 1] = (uint8_t)(slot_val >> 8);
		}
		p = awdl_put_tlv(p, end, AWDL_TLV_SYNC_PARAMS, sync, sizeof(sync));
	}

	/* TLV 0x05: Election Parameters (35 bytes) */
	{
		uint8_t elec[35];
		uint8_t *q = elec;
		memset(elec, 0, sizeof(elec));
		*q++ = 0;                               /* flags */
		q = awdl_put16(q, (uint16_t)eid);       /* id */
		*q++ = (uint8_t)dist;                   /* distance to master */
		*q++ = 0;                               /* unknown */
		memcpy(q, master, 6); q += 6;           /* top_master_addr */
		q = awdl_put32(q, master_metric);
		q = awdl_put32(q, self_metric);
		q = awdl_put16(q, 0);                   /* pad */
		q = awdl_put32(q, master_cnt);
		q = awdl_put32(q, self_cnt);
		p = awdl_put_tlv(p, end, AWDL_TLV_ELECTION, elec, sizeof(elec));
	}

	/* TLV 0x07: Channel Sequence (6 + 32 = 38 bytes) */
	{
		uint8_t cseq[38];
		memset(cseq, 0, sizeof(cseq));
		cseq[0] = 15;                           /* count - 1 = 15 (16 slots) */
		cseq[1] = 0;                            /* encoding = legacy (2B/slot) */
		cseq[2] = 0;                            /* duplicate count */
		cseq[3] = 3;                            /* step count */
		cseq[4] = 0xff; cseq[5] = 0xff;         /* fill channel = repeat */
		ch_enc = awdl_chan_encode_legacy(chan);
		for (unsigned s = 0; s < 16; s++) {
			uint16_t slot_val = (s < 4 || (s >= 8 && s < 12)) ? ch_enc : 0;
			cseq[6 + s * 2] = (uint8_t)slot_val;
			cseq[6 + s * 2 + 1] = (uint8_t)(slot_val >> 8);
		}
		p = awdl_put_tlv(p, end, AWDL_TLV_CHANSEQ, cseq, sizeof(cseq));
	}

	/* TLV 0x0c: Data Path State (16 bytes) */
	{
		uint8_t dp[16];
		memset(dp, 0, sizeof(dp));
		dp[0] = 0x03; dp[1] = 0x80;             /* flags: country + social channels */
		dp[2] = 'U'; dp[3] = 'S'; dp[4] = 0x04;
		dp[5] = (chan == 6) ? 0x01 : (chan == 44 ? 0x02 : 0x04);
		dp[6] = 0x00;
		memcpy(dp + 8, mac, 6);
		p = awdl_put_tlv(p, end, AWDL_TLV_DATAPATH, dp, sizeof(dp));
	}

	/* TLV 0x15: Version (2 bytes: v1.0, device_class=iOS/iPhone 0x02) */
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

/* Re-run Apple AWDL master election across active peers (caller holds awdl_lock). */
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

/* Parse an incoming Apple AWDL Action Frame (body starts at 802.11 frame). */
static bool
awdl_parse_action_frame(const uint8_t *f, uint32_t flen, int16_t rssi)
{
	const uint8_t *sa, *body, *end;
	uint8_t peer_master[6], peer_chan = 6, peer_ver = 0, peer_cls = 0;
	uint32_t peer_mmetric = 0, peer_smetric = 0, peer_dist = 0;
	uint64_t now;
	int slot = -1;

	/* 24B 802.11 header + 4B vendor OUI + 12B AWDL fixed header = 40B minimum */
	if (flen < 40) return false;
	if (awdl_tx_enabled()) {
		struct awdl_proto_parsed_af paf;
		if (!awdl_proto_parse_af(f, flen, awdl.chan, &paf)) return false;
		now = awdl_now_ms();
		lck_mtx_lock(&awdl_lock);
		awdl.af_rx++;
		memcpy(awdl_proto.mac, awdl.mac, 6);
		awdl_proto.self_metric = awdl.self_metric;
		awdl_proto.self_counter = awdl.self_counter;
		uint32_t act_peers = 0;
		bool is_new = awdl_proto_peer_update(&awdl_proto, &paf, rssi, now, &act_peers);
		memcpy(awdl.master_addr, awdl_proto.master_addr, 6);
		awdl.master_metric = awdl_proto.master_metric;
		awdl.master_counter = awdl_proto.master_counter;
		awdl.distance = awdl_proto.distance;
		awdl.is_master = awdl_proto.is_master;
		for (unsigned i = 0; i < VAYU_AWDL_MAX_PEERS; i++) {
			awdl.peers[i].used = awdl_proto.peers[i].used;
			memcpy(awdl.peers[i].mac, awdl_proto.peers[i].mac, 6);
			memcpy(awdl.peers[i].master_addr, awdl_proto.peers[i].master_addr, 6);
			awdl.peers[i].master_metric = awdl_proto.peers[i].master_metric;
			awdl.peers[i].self_metric = awdl_proto.peers[i].self_metric;
			awdl.peers[i].master_counter = awdl_proto.peers[i].master_counter;
			awdl.peers[i].distance = awdl_proto.peers[i].distance;
			awdl.peers[i].rssi = awdl_proto.peers[i].rssi;
			awdl.peers[i].channel = awdl_proto.peers[i].channel;
			awdl.peers[i].version = awdl_proto.peers[i].version;
			awdl.peers[i].device_class = awdl_proto.peers[i].device_class;
			awdl.peers[i].last_ms = awdl_proto.peers[i].last_ms;
		}
		if (is_new && awdl.log != NULL) {
			awdl.log("vayu-wifi: awdl: peer discovered xx:xx:xx:xx:%02x:%02x ch=%u rssi=%d metric=%u v2=%u (peers=%u)\n",
			    paf.sa[4], paf.sa[5], paf.channel, (int)rssi, paf.master_metric,
			    paf.has_elec_v2 ? 1u : 0u, act_peers);
		}
		lck_mtx_unlock(&awdl_lock);
		return true;
	}
	if ((f[0] & 0xfc) != 0xd0) return false;            /* Mgmt Action */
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
vayu_awdl_mgmt_tx_compl(uint32_t desc_id, uint32_t status)
{
	bool matched;

	if (!awdl.on || !vayu_awdl_f47_enabled()) {
		return 0;
	}
	lck_mtx_lock(&awdl_lock);
	matched = vayu_awdl_f47_tx_tracker_complete(&awdl_f47_tx, desc_id, status, 0U);
	if (matched) {
		awdl_mgmt_tx_ok = awdl_f47_tx.tx_ok;
		awdl_mgmt_tx_fail = awdl_f47_tx.tx_fail;
	}
	lck_mtx_unlock(&awdl_lock);
	return matched ? 1 : 0;
}

int
vayu_awdl_rx_action(const uint8_t *f, uint32_t flen, int16_t rssi, uint8_t rx_chan)
{
	enum vayu_awdl_f47_rx_kind kind;
	uint8_t subtype = 0;

	if (!awdl.on || f == NULL || flen < 25U) {
		return 0;
	}
	kind = vayu_awdl_f47_classify_action(f, flen, &subtype);
	if (kind == VAYU_AWDL_F47_RX_AWDL_AF) {
		(void)rx_chan;
		return awdl_parse_action_frame(f, flen, rssi) ? 1 : 0;
	}
	if (kind == VAYU_AWDL_F47_RX_OTHER_ACTION) {
		awdl_f47_other_action_rx++;
	}
	return 0;
}

int
vayu_awdl_scan_event(uint32_t ev, uint32_t reason, uint32_t freq, uint32_t scan_id)
{
	bool handled;
	uint16_t tx_freq = 0U;
	uint64_t now;

	if (!awdl.on || !vayu_awdl_f47_enabled()) {
		return 0;
	}
	now = awdl_now_ms();
	lck_mtx_lock(&awdl_lock);
	handled = vayu_awdl_f47_dwell_on_scan_event(&awdl_f47_dwell,
	    ev, reason, freq, scan_id, now, &tx_freq);
	if (handled) {
		if (tx_freq != 0U) {
			awdl_f47_dwell_tx_freq = tx_freq;
			awdl_f47_dwell_wait_foreign = true;
		}
		if (!awdl_f47_dwell.in_flight) {
			awdl_f47_dwell_wait_done = true;
		}
	}
	lck_mtx_unlock(&awdl_lock);
	return handled ? 1 : 0;
}

int
vayu_awdl_wmi_rx(uint32_t event_id, const uint8_t *p, uint32_t len)
{
	const uint8_t *hdr = NULL, *f = NULL;
	uint32_t o, l, tag, hlen = 0, flen = 0;
	int16_t rssi = -60;

	if (!awdl.on || p == NULL || len < 8) {
		return 0;
	}
	if (event_id == AWDL_EV_MGMT_TX_COMPL && vayu_awdl_f47_enabled()) {
		struct vayu_awdl_f47_tx_compl tc;
		if (vayu_awdl_f47_parse_mgmt_tx_compl(p, len, &tc)) {
			return vayu_awdl_mgmt_tx_compl(tc.desc_id, tc.status);
		}
		return 0;
	}
	if (event_id != AWDL_EV_MGMT_RX) {
		return 0;
	}
	if (vayu_awdl_f47_enabled()) {
		struct vayu_awdl_f47_mgmt_rx mrx;
		if (!vayu_awdl_f47_parse_mgmt_rx(p, len, &mrx)) {
			return 0;
		}
		return vayu_awdl_rx_action(mrx.frame, mrx.frame_len, mrx.rssi, (uint8_t)mrx.chan);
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
		/* WMI_TLV_MGMT_RX_HDR: channel, snr (offset 4) */
		rssi = (int16_t)((int32_t)awdl_rd32(hdr + 4) - 95);
	}
	return awdl_parse_action_frame(f, flen, rssi) ? 1 : 0;
}

/* ---- BSD ifnet `awdl0` (IPv6 link-local + Apple AWDL LLC/SNAP data path) ---------------------- */

static errno_t
awdl_ifnet_output(ifnet_t ifp, mbuf_t m)
{
	size_t len;
	uint32_t flen;
	bool is_mcast, has_peer;
	int rc;

	if (m == NULL) return 0;
	len = mbuf_pkthdr_len(m);
	if (!awdl.on || !awdl.up || len <= ETHER_HDR_LEN || len > VAYU_AWDL_MTU + ETHER_HDR_LEN) {
		awdl.data_drop++;
		mbuf_freem(m);
		return 0;
	}
	bpf_tap_out(ifp, DLT_EN10MB, m, NULL, 0);
	lck_mtx_lock(&awdl_tx_lock);
	if (mbuf_copydata(m, 0, len, awdl_eth_tx_buf) != 0) {
		lck_mtx_unlock(&awdl_tx_lock);
		awdl.data_drop++;
		mbuf_freem(m);
		return 0;
	}
	is_mcast = (awdl_eth_tx_buf[0] & 0x01U) != 0;
	lck_mtx_lock(&awdl_lock);
	has_peer = false;
	for (unsigned i = 0; i < VAYU_AWDL_MAX_PEERS; i++) {
		if (awdl.peers[i].used) { has_peer = true; break; }
	}
	memcpy(awdl_proto.mac, awdl.mac, 6);
	awdl_proto.data_seq = awdl.data_seq;
	flen = awdl_proto_encap_eth(&awdl_proto, awdl_eth_tx_buf, (uint32_t)len,
	    awdl_80211_tx_buf, (uint32_t)sizeof(awdl_80211_tx_buf));
	awdl.data_seq = awdl_proto.data_seq;
	lck_mtx_unlock(&awdl_lock);
	if (flen == 0 || !awdl_tx_enabled()) {
		lck_mtx_unlock(&awdl_tx_lock);
		awdl.data_drop++;
		mbuf_freem(m);
		return 0;
	}
	if (!has_peer && !is_mcast) {
		lck_mtx_unlock(&awdl_tx_lock);
		awdl.data_drop++;
		mbuf_freem(m);
		return 0;
	}
	rc = vayu_scan_tx_frame_vdev(awdl_80211_tx_buf, flen, true, 0);
	lck_mtx_unlock(&awdl_tx_lock);
	mbuf_freem(m);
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
	static uint8_t rx_eth[ETHER_HDR_LEN + VAYU_AWDL_MTU + 16];
	uint32_t elen, blen;
	uint16_t etype = 0, dseq = 0;
	mbuf_t m = NULL;
	uint8_t *out;
	struct ifnet_stat_increment_param stats;

	if (!awdl.on || !awdl.attached || awdl.ifp == NULL || f == NULL) {
		return 0;
	}
	/* Accept DECAP_RAW (0), DECAP_NATIVE_WIFI (1 -- WCN3990 default!), and DECAP_8023 (3). */
	elen = awdl_proto_decap_80211(f, len, decap, hdr, rx_eth, (uint32_t)sizeof(rx_eth), &etype, &dseq);
	if (elen <= ETHER_HDR_LEN) {
		return 0;
	}
	blen = elen - ETHER_HDR_LEN;
	if (mbuf_allocpacket(MBUF_DONTWAIT, elen, NULL, &m) != 0 || m == NULL) {
		awdl.data_drop++;
		return 1;
	}
	out = mbuf_data(m);
	memcpy(out, rx_eth, elen);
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

/* Opt-in periodic AWDL PSF/MIF presence heartbeat timer (vayu_mac_airdrop=1). */
static void
awdl_hb_cb(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	uint8_t frame[320];
	uint32_t flen = 0, gen = 0, next_ms = VAYU_AWDL_HB_DEFAULT_PERIOD_MS;
	uint16_t freq = 2437;
	uint64_t now = awdl_now_ms();
	bool did_tx = false, tx_ok = false, rearm = false, log_trans = false;
	vayu_awdl_hb_action_t act;
	uint8_t subtype = AWDL_SUBTYPE_PSF;
	thread_call_t tc = NULL;

	lck_mtx_lock(&awdl_lock);
	awdl_run_election_locked(now);
	act = vayu_awdl_hb_decide(&awdl.hb, awdl.on, awdl.up, awdl.attached,
	    awdl.ops_ready, awdl.sync_enabled, awdl.is_master, now,
	    &awdl.last_psf_ms, &awdl.tick_count, &gen);
	freq = awdl.freq;
	lck_mtx_unlock(&awdl_lock);

	if (act == VAYU_AWDL_HB_ACT_STOP) {
		return;
	}
	if (act == VAYU_AWDL_HB_ACT_TX_PSF || act == VAYU_AWDL_HB_ACT_TX_MIF) {
		uint16_t hb_tx_freq = vayu_awdl_f47_enabled() ?
		    vayu_awdl_f47_mgmt_tx_freq(vayu_sta_current_chan(), awdl.chan,
		        awdl_f47_dwell.foreign_active, awdl_f47_dwell.foreign_freq, true) : freq;
		if (hb_tx_freq != VAYU_AWDL_F47_TX_DEFER) {
			subtype = (act == VAYU_AWDL_HB_ACT_TX_MIF) ? AWDL_SUBTYPE_MIF : AWDL_SUBTYPE_PSF;
			flen = awdl_build_action_frame(frame, sizeof(frame), subtype);
			if (flen != 0) {
				did_tx = true;
				tx_ok = (awdl_mgmt_tx(frame, flen, hb_tx_freq) == 0);
			}
		}
	}

	lck_mtx_lock(&awdl_lock);
	if (did_tx && tx_ok) {
		if (subtype == AWDL_SUBTYPE_MIF) {
			awdl.mif_tx++;
		} else {
			awdl.psf_tx++;
		}
	}
	rearm = vayu_awdl_hb_finish_tx(&awdl.hb, gen, did_tx, tx_ok,
	    awdl.on, awdl.up, awdl.attached, awdl.ops_ready, &next_ms, &log_trans);
	tc = awdl.hb_call;
	lck_mtx_unlock(&awdl_lock);

	if (log_trans && awdl.log != NULL) {
		awdl.log("vayu-wifi: awdl0: heartbeat %s (next=%u ms, psf_tx=%u, mif_tx=%u, err=%u)\n",
		    tx_ok ? "tx recovered" : "tx backoff", next_ms, awdl.psf_tx, awdl.mif_tx, awdl.mgmt_tx_err);
	}
	if (rearm && tc != NULL) {
		uint64_t deadline = 0;
		clock_interval_to_deadline(next_ms, NSEC_PER_MSEC, &deadline);
		thread_call_enter_delayed(tc, deadline);
	}
}

static void
awdl_hb_start(void)
{
	uint32_t delay_ms = VAYU_AWDL_HB_DEFAULT_PERIOD_MS;
	bool should_arm;
	thread_call_t tc;

	lck_mtx_lock(&awdl_lock);
	if (!awdl.airdrop_hb_enabled) {
		lck_mtx_unlock(&awdl_lock);
		return;
	}
	tc = awdl.hb_call;
	lck_mtx_unlock(&awdl_lock);

	if (tc == NULL) {
		thread_call_t fresh = thread_call_allocate(awdl_hb_cb, NULL);
		lck_mtx_lock(&awdl_lock);
		if (awdl.hb_call == NULL) {
			awdl.hb_call = fresh;
			fresh = NULL;
		}
		tc = awdl.hb_call;
		lck_mtx_unlock(&awdl_lock);
		if (fresh != NULL) {
			thread_call_free(fresh);
		}
	}
	if (tc == NULL) {
		return;
	}

	lck_mtx_lock(&awdl_lock);
	should_arm = vayu_awdl_hb_start(&awdl.hb, awdl.on, awdl.up, awdl.attached,
	    awdl.ops_ready, NULL, &delay_ms);
	lck_mtx_unlock(&awdl_lock);

	if (should_arm) {
		uint64_t deadline = 0;
		clock_interval_to_deadline(delay_ms, NSEC_PER_MSEC, &deadline);
		thread_call_enter_delayed(tc, deadline);
		if (awdl.log != NULL) {
			awdl.log("vayu-wifi: awdl0: AirDrop presence heartbeat started (period=%u ms)\n",
			    delay_ms);
		}
	}
}

static void
awdl_hb_stop(void)
{
	thread_call_t tc;
	bool was_running;

	lck_mtx_lock(&awdl_lock);
	was_running = awdl.hb.running;
	vayu_awdl_hb_stop(&awdl.hb);
	tc = awdl.hb_call;
	lck_mtx_unlock(&awdl_lock);

	if (tc != NULL) {
		(void)thread_call_cancel(tc);
	}
	if (was_running && awdl.log != NULL) {
		awdl.log("vayu-wifi: awdl0: AirDrop presence heartbeat stopped\n");
	}
}

static errno_t
awdl_ifnet_ioctl(ifnet_t ifp, unsigned long cmd, void *data)
{
	switch (cmd) {
	case SIOCSIFADDR:
	case SIOCSIFFLAGS:
		if ((ifnet_flags(ifp) & IFF_UP) != 0) {
			ifnet_set_flags(ifp, IFF_RUNNING, IFF_RUNNING);
			lck_mtx_lock(&awdl_lock);
			awdl.up = true;
			lck_mtx_unlock(&awdl_lock);
			awdl_hb_start();
		} else {
			ifnet_set_flags(ifp, 0, IFF_RUNNING);
			lck_mtx_lock(&awdl_lock);
			awdl.up = false;
			lck_mtx_unlock(&awdl_lock);
			awdl_hb_stop();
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
		bool rearm = vayu_f46_awdl_reattach_needs_rearm(awdl_wifi_persist_enabled(), true, awdl.up); /* F46_04_MAC13_WIFI_PERSIST */
		ifnet_t existing = awdl.ifp;
		if (rearm) {
			awdl.up = true;
		}
		lck_mtx_unlock(&awdl_lock);
		if (rearm) {
			ifnet_set_flags(existing, IFF_UP | IFF_RUNNING, IFF_UP | IFF_RUNNING);
			awdl_hb_start();
			if (awdl.log != NULL) {
				awdl.log("vayu-wifi: awdl0: re-armed after recovery (vayu_wifi_persist=1)\n");
			}
		}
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
	if (awdl_tx_enabled()) {
		/* Native AWDL eflag + ensure IPv6 fe80:: link-local is enabled */
		(void)ifnet_set_eflags(ifp, IFEF_AWDL, IFEF_AWDL | IFEF_IPV6_DISABLED | IFEF_NOAUTOIPV6LL);
	}

	err = ifnet_attach(ifp, NULL);
	if (err != 0) {
		ifnet_release(ifp);
		return err;
	}
	bpfattach(ifp, DLT_EN10MB, ETHER_HDR_LEN);
	if (awdl_tx_enabled()) {
		errno_t v6err = in6_domifattach(ifp);
		awdl_ipv6_ready = (v6err == 0 || v6err == EEXIST);
		if (awdl.log != NULL) {
			awdl.log("vayu-wifi: awdl0: IFEF_AWDL + PF_INET6 (fe80::) attach: %d (%s)\n",
			    v6err, awdl_ipv6_ready ? "ready" : "err");
		}
	}
	lck_mtx_lock(&awdl_lock);
	awdl.ifp = ifp;
	awdl.attached = true;
	awdl.up = true;
	lck_mtx_unlock(&awdl_lock);

	{
		bool iokit_ok = HakiosWLANAWDLStart("awdl0", awdl.mac);
		lck_mtx_lock(&awdl_lock);
		awdl.hb.iokit_published = iokit_ok;
		lck_mtx_unlock(&awdl_lock);
		if (awdl.log != NULL) {
			awdl.log("vayu-wifi: awdl0: attached (MTU %u, MAC xx:xx:xx:xx:%02x:%02x, social ch %u, "
			    "iokit=%s, airdrop_hb=%s)\n",
			    VAYU_AWDL_MTU, awdl.mac[4], awdl.mac[5], awdl.chan,
			    vayu_awdl_iokit_status_str(iokit_ok),
			    awdl.airdrop_hb_enabled ? "on" : "off");
		}
	}
	awdl_hb_start();
	return 0;
}

void
vayu_awdl_iface_delete(void)
{
	ifnet_t ifp;

	if (!awdl.attached) {
		return;
	}
	if (!vayu_f46_awdl_should_allow_delete(awdl_wifi_persist_enabled(), false)) { /* F46_04_MAC13_WIFI_PERSIST */
		if (awdl.log != NULL) {
			awdl.log("vayu-wifi: awdl0: ignoring VIRTUAL_IF_DELETE (vayu_wifi_persist=1)\n");
		}
		return;
	}
	awdl_hb_stop();
	lck_mtx_lock(&awdl_lock);
	ifp = awdl.ifp;
	awdl.ifp = NULL;
	awdl.attached = false;
	awdl.up = false;
	awdl.hb.iokit_published = false;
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
	lck_mtx_lock(&awdl_mgmt_lock);
	awdl.ops = ops;
	lck_mtx_unlock(&awdl_mgmt_lock);
	lck_mtx_lock(&awdl_lock);
	awdl.ops_ready = (ops != NULL);
	if (ops != NULL) {
		awdl.log = ops->log;
		awdl_derive_mac(ops->mac);
		memcpy(awdl.master_addr, awdl.mac, 6);
	}
	lck_mtx_unlock(&awdl_lock);
	if (ops != NULL) {
		/* Pre-attach awdl0 on radio bring-up (Hackintosh ForbiddenItlwm model) so
		 * mDNSResponder / sharingd / WiFiPeerToPeer see awdl0 immediately. */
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
	if (ops != NULL && awdl.ops == NULL) {
		awdl.ops = ops;
	}
	now = awdl_now_ms();
	if (vayu_awdl_f47_enabled()) {
		uint8_t sta_ch = vayu_sta_current_chan();
		bool allow_149 = vayu_scan_freq_allowed(VAYU_AWDL_F47_FREQ_149);
		bool allow_44 = vayu_scan_freq_allowed(VAYU_AWDL_F47_FREQ_44);
		uint8_t want_ch, cur_ch;
		uint16_t tx_freq;
		uint16_t dwell_freqs[VAYU_AWDL_F47_DWELL_MAX_CHANS];
		uint32_t dwell_n = 0U;
		bool do_dwell = false;
		uint32_t dwell_ms = 0U;

		lck_mtx_lock(&awdl_lock);
		awdl_run_election_locked(now);
		want_ch = vayu_awdl_f47_select_social_chan(sta_ch,
		    awdl_f47_manual_chan ? awdl.chan : awdl_f47_cfg.chan_override,
		    allow_149, allow_44, true);
		if (awdl.chan != want_ch) {
			awdl.chan = want_ch;
			awdl.freq = vayu_awdl_f47_chan_to_freq(want_ch);
			if (awdl.log != NULL) {
				awdl.log("vayu-wifi: awdl: f47 social channel -> ch %u (%u MHz, opclass %#06x, sta ch %u)\n",
				    awdl.chan, awdl.freq, vayu_awdl_f47_chan_to_opclass(awdl.chan), sta_ch);
			}
		}
		cur_ch = awdl.chan;
		tx_freq = vayu_awdl_f47_mgmt_tx_freq(sta_ch, cur_ch,
		    awdl_f47_dwell.foreign_active, awdl_f47_dwell.foreign_freq, true);
		if (tx_freq == VAYU_AWDL_F47_TX_DEFER && ops != NULL && ops->wmi_send != NULL &&
		    ops->wait != NULL && awdl_tx_enabled()) {
			do_dwell = vayu_awdl_f47_dwell_should_start(&awdl_f47_dwell, now, sta_ch,
			    vayu_sta_is_joining(), vayu_scan_in_progress(), vayu_ap_is_up(),
			    false,
			    vayu_scan_sta_tx_consec_fail_count(), cur_ch, allow_149, allow_44,
			    dwell_freqs, &dwell_n);
			dwell_ms = awdl_f47_dwell.dwell_ms;
		}
		lck_mtx_unlock(&awdl_lock);

		if (do_dwell && dwell_n != 0U) {
			uint8_t scmd[256];
			uint32_t slen = vayu_awdl_f47_build_dwell_scan_cmd(scmd, sizeof(scmd),
			    0U, dwell_freqs, dwell_n, dwell_ms);
			awdl_f47_dwell_wait_foreign = false;
			awdl_f47_dwell_wait_done = false;
			awdl_f47_dwell_tx_freq = 0U;
			if (slen != 0U && ops->wmi_send(scmd, slen, 250) == 0) {
				uint32_t step = 0U;
				uint32_t budget = dwell_ms * dwell_n + 80U;
				while (step < budget && !awdl_f47_dwell_wait_foreign && !awdl_f47_dwell_wait_done) {
					if (ops->wait(NULL, 5) < 0) break;
					step += 5U;
				}
				if (awdl_f47_dwell_wait_foreign && awdl_f47_dwell_tx_freq != 0U) {
					uint16_t ftx = awdl_f47_dwell_tx_freq;
					lck_mtx_lock(&awdl_lock);
					awdl.last_psf_ms = awdl_now_ms();
					awdl.tick_count++;
					subtype = (awdl.is_master && (awdl.tick_count % AWDL_MIF_EVERY) == 0) ?
					    AWDL_SUBTYPE_MIF : AWDL_SUBTYPE_PSF;
					lck_mtx_unlock(&awdl_lock);
					flen = awdl_build_action_frame(frame, sizeof(frame), subtype);
					if (flen != 0 && awdl_mgmt_tx(frame, flen, ftx) == 0) {
						if (subtype == AWDL_SUBTYPE_MIF) awdl.mif_tx++;
						else awdl.psf_tx++;
					}
				}
				while (step < budget && !awdl_f47_dwell_wait_done) {
					if (ops->wait(NULL, 5) < 0) break;
					step += 5U;
				}
			} else {
				lck_mtx_lock(&awdl_lock);
				vayu_awdl_f47_dwell_abort_send_fail(&awdl_f47_dwell, awdl_now_ms());
				lck_mtx_unlock(&awdl_lock);
			}
			return;
		}
		if (tx_freq == VAYU_AWDL_F47_TX_DEFER) {
			return;
		}
		lck_mtx_lock(&awdl_lock);
		if (awdl.last_psf_ms != 0 && now - awdl.last_psf_ms < AWDL_PSF_PERIOD_MS) {
			lck_mtx_unlock(&awdl_lock);
			return;
		}
		awdl.last_psf_ms = now;
		awdl.tick_count++;
		subtype = (awdl.is_master && (awdl.tick_count % AWDL_MIF_EVERY) == 0) ?
		    AWDL_SUBTYPE_MIF : AWDL_SUBTYPE_PSF;
		lck_mtx_unlock(&awdl_lock);
		if (!awdl_tx_enabled()) return;
		flen = awdl_build_action_frame(frame, sizeof(frame), subtype);
		if (flen != 0 && awdl_mgmt_tx(frame, flen, tx_freq) == 0) {
			if (subtype == AWDL_SUBTYPE_MIF) awdl.mif_tx++;
			else awdl.psf_tx++;
		}
		return;
	}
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
	awdl_hb_stop();
	lck_mtx_lock(&awdl_lock);
	awdl.up = false;
	awdl.ops_ready = false;
	lck_mtx_unlock(&awdl_lock);
	lck_mtx_lock(&awdl_mgmt_lock);
	awdl.ops = NULL;
	lck_mtx_unlock(&awdl_mgmt_lock);
}

/* ---- Apple80211 control helpers --------------------------------------------------------------- */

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
	awdl_f47_manual_chan = true;
	awdl_f47_dwell.pinned_chan = ch;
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

/* ---- Diagnostic sysctl kern.awdl_ctl ---------------------------------------------------------- */

static int
awdl_ctl_sysctl SYSCTL_HANDLER_ARGS
{
	char buf[320];
	struct vayu_awdl_status st;
	int err;

	(void)oidp; (void)arg1; (void)arg2;
	if (req->newptr == USER_ADDR_NULL) {
		bool iokit_ok, hb_run;
		uint32_t hb_ticks, last_st, d_ok, d_req, oc_tx, act_rx;
		vayu_awdl_get_status(&st);
		lck_mtx_lock(&awdl_lock);
		iokit_ok = awdl.hb.iokit_published;
		hb_run = awdl.hb.running;
		hb_ticks = awdl.hb.hb_ticks;
		last_st = awdl_f47_tx.last_tx_status;
		d_ok = awdl_f47_dwell.dwells_ok;
		d_req = awdl_f47_dwell.dwells_req;
		oc_tx = awdl_f47_dwell.offchan_tx_triggers;
		act_rx = awdl_f47_other_action_rx;
		lck_mtx_unlock(&awdl_lock);
		if (vayu_awdl_f47_enabled()) {
			snprintf(buf, sizeof(buf),
			    "on=%u up=%u txen=%u v6=%u f47=1 ch=%u freq=%u opc=%#06x role=%s peers=%u psf=%u mif=%u tx_ok=%u tx_fail=%u last_st=%u dwell=%u/%u oc_tx=%u af_rx=%u act_rx=%u tx=%u rx=%u drop=%u iokit=%u hb=%u hbt=%u mac=..%02x:%02x",
			    st.enabled ? 1 : 0, st.up ? 1 : 0, awdl_tx_enabled() ? 1 : 0, awdl_ipv6_ready ? 1 : 0,
			    st.chan, st.freq, vayu_awdl_f47_chan_to_opclass(st.chan),
			    st.is_master ? "master" : "slave",
			    st.peer_count, st.psf_tx, st.mif_tx, awdl_mgmt_tx_ok, awdl_mgmt_tx_fail,
			    last_st, d_ok, d_req, oc_tx, st.af_rx, act_rx,
			    st.data_tx, st.data_rx, st.data_drop,
			    iokit_ok ? 1U : 0U, hb_run ? 1U : 0U, hb_ticks,
			    st.mac[4], st.mac[5]);
		} else {
			snprintf(buf, sizeof(buf),
			    "on=%u up=%u ch=%u role=%s peers=%u psf_tx=%u mif_tx=%u af_rx=%u tx=%u rx=%u drop=%u err=%u iokit=%u hb=%u hbt=%u mac=..%02x:%02x",
			    st.enabled ? 1 : 0, st.up ? 1 : 0, st.chan,
			    st.is_master ? "master" : "slave",
			    st.peer_count, st.psf_tx, st.mif_tx, st.af_rx,
			    st.data_tx, st.data_rx, st.data_drop, st.mgmt_tx_err,
			    iokit_ok ? 1U : 0U, hb_run ? 1U : 0U, hb_ticks,
			    st.mac[4], st.mac[5]);
		}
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
			awdl_hb_start();
		}
		return err;
	}
	if (strncmp(buf, "down", 4) == 0) {
		lck_mtx_lock(&awdl_lock);
		awdl.up = false;
		lck_mtx_unlock(&awdl_lock);
		awdl_hb_stop();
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
