/*
 * s2: WCN3990 SoftAP Part 2 -- peer table, 802.11 management responder, HTT data hooks (vdev 1).
 * 802.11 frame layouts: IEEE 802.11-2016 9.3 (management), 9.4.2 (elements), 802.11i 8.5 (4-way).
 * WMI layouts: ref/wmi-tlv.h (wmi_tlv_peer_assoc_cmd, wmi_tlv_peer_create_cmd,
 * wmi_peer_set_param_cmd, wmi_tlv_mgmt_tx_cmd) cross-checked against what this driver already
 * sends for the station in bsd/dev/vayu_wifi_sta.c.
 *
 * Every entry point returns at once while ap.up is false, and vayu_wifi_ap==0 keeps ap.up false
 * for the whole run: the station (vdev 0, en0) shares no state with this file.
 */
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <vm/memory_types.h>
#include <vm/vm_kern.h>
#include <sys/errno.h>
#include <sys/vayu_wifi.h>
#include <sys/vayu_wifi_ap.h>
#include <sys/vayu_wifi_ap_vdev.h>
#include <sys/vayu_wifi_ap_rsn.h>
#include <sys/vayu_wifi_rsn_wmi.h>
#include <sys/vayu_wifi_net.h>
#include <sys/vayu_wifi_smmu.h>
#include <sys/vayu_i16_net_f39_logic.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>

extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern uint64_t kvtophys(vm_offset_t va);
extern void FlushPoC_DcacheRegion(vm_offset_t va, size_t length);

/* ---- WMI: ids, tags, sizes (every citation in the report's §2) -------------------------------- */
#define EV_VDEV_START_RESP      0x5001U
#define EV_VDEV_STOPPED         0x5002U
#define EV_PEER_STA_KICKOUT     0x6001U
#define EV_PEER_DELETE_RESP     0x6007U
#define EV_MGMT_RX              0x7001U
#define EV_MGMT_TX_COMPL        0x7006U
#define CMD_PEER_CREATE         0x6001U
#define CMD_PEER_DELETE         0x6002U
#define CMD_PEER_SET_PARAM      0x6004U
#define CMD_PEER_ASSOC          0x6005U
#define CMD_MGMT_TX_SEND        0x7008U
#define TAG_ARRAY_BYTE          0x11U
#define TAG_MGMT_RX_HDR         0x2cU
#define TAG_PEER_KICKOUT        0x2bU
#define TAG_PEER_DELETE_RESP    0x63U
#define TAG_PEER_CREATE         0x61U
#define TAG_PEER_DELETE         0x62U
#define TAG_PEER_SET_PARAM      0x64U
#define TAG_PEER_ASSOC          0x65U
#define TAG_VHT_RATE_SET        0x66U
#define TAG_MGMT_TX             0x1a6U

/* wmi_peer_flags (ref/wmi.h:6421) -- the TLV firmware uses this same map (ref/wmi-tlv.c:4622) */
#define PEER_FLAG_AUTH          0x00000001U
#define PEER_FLAG_QOS           0x00000002U
#define PEER_FLAG_NEED_PTK4     0x00000004U
#define PEER_FLAG_HT            0x00001000U
/* wmi_peer_param (ref/wmi.h:6326) */
#define PEER_PARAM_AUTHORIZE    0x3U
/* wmi_rate_caps (ref/wmi.h:6485) */
#define RC_HT_FLAG              0x08U
#define RC_SGI_FLAG             0x04U
/* enum wmi_phy_mode (ref/wmi.h:1973) */
#define PHY_11G                 1U
#define PHY_11NG_HT20           5U
/* WMI_TLV_PEER_TYPE_DEFAULT (ref/wmi-tlv.h) */
#define PEER_TYPE_DEFAULT       0U

/* ---- 802.11 constants ------------------------------------------------------------------------- */
#define FC_ASSOC_REQ            0x00U
#define FC_ASSOC_RESP           0x10U
#define FC_REASSOC_REQ          0x20U
#define FC_REASSOC_RESP         0x30U
#define FC_PROBE_REQ            0x40U
#define FC_PROBE_RESP           0x50U
#define FC_DISASSOC             0xa0U
#define FC_AUTH                 0xb0U
#define FC_DEAUTH               0xc0U
#define IE_SSID                 0U
#define IE_SUPP_RATES           1U
#define IE_DS                   3U
#define IE_ERP                  42U
#define IE_HT_CAP               45U
#define IE_RSN                  48U
#define IE_EXT_RATES            50U
#define IE_VENDOR               221U
#define HT_CAP_LEN              26U
#define CAP_ESS                 0x0001U
#define CAP_HT                  0x0020U
#define CAP_PRIVACY             0x0010U
#define CAP_QOS                 0x0200U
#define CAP_SHORT_SLOT          0x0400U
#define CAP_ERP                 0x0080U
#define STATUS_OK               0U
#define STATUS_NO_AUTH_ALG      13U     /* "does not support the specified authentication algorithm" */
#define STATUS_ASSOC_UNHANDLED  17U     /* "AP unable to handle the STA" */
#define STATUS_RATES            18U     /* "does not support all of the basic rates" */
#define REASON_INACTIVITY       4U
#define REASON_4WAY_TIMEOUT     15U

#define MGMT_FRAME_MAX          64U     /* WMI_TLV_MGMT_TX_FRAME_MAX_LEN */
#define MGMT_SLOT               512U
#define MGMT_SLOTS              8U
#define MGMT_POOL_LIMIT         ((uint64_t)32 << 30)
#define CREDIT_WAIT_MS          1000U
#define AP_RESET_MS             200U
#define AP_RSN_MS               8000U
#define AP_IDLE_SECS_DEFAULT    600U
#define ETH_TYPE_EAPOL          0x888eU
#define ETH_HLEN                14U
#define LLC_LEN                 8U

enum {
	AP_PEER_FREE = 0,
	AP_PEER_CREATED,
	AP_PEER_ASSOCED,
	AP_PEER_AUTHORIZED,
	AP_PEER_RESETTING,
};

/* What we keep of a parsed (re)association request, so that the deferred recreate does not have to
 * keep a pointer into the WMI buffer, which the next event reuses. */
struct ap_assoc {
	bool valid, reassoc, rsn, qos, ht;
	uint16_t capab, listen;
	uint16_t ht_cap;                        /* HT Capabilities info word, host order */
	uint8_t ampdu;                          /* HT A-MPDU parameters byte */
	uint8_t density;                        /* HT A-MPDU density, 3 bits */
	uint8_t rates[16];
	uint32_t nrates;
	uint8_t mcs[4];
	uint32_t nss;
};

struct ap_peer {
	bool used;
	uint8_t mac[6];
	uint16_t aid;
	uint32_t state;
	bool rsn, qos, ht;
	bool keyed;                             /* the pairwise key is installed (s3 said so) */
	struct ap_assoc want;                   /* pending, for AP_PEER_RESETTING */
	uint64_t last_ms, state_ms;
	uint32_t rx_frames, tx_frames;
	uint32_t eapol_tx, eapol_rx;
	uint32_t peer_id;                       /* the firmware's, as last seen on RX */
};

static struct {
	bool on;                                /* vayu_wifi_ap != 0 */
	bool up;                                /* VDEV_UP accepted: frames may be served */
	bool prb_host;
	bool open;
	bool f39_hotspot_fix;                   /* f39 M08: vayu_hotspot_fix / vayu_f39_net / vayu_f38 */
	uint32_t idle_secs;
	uint8_t bssid[6], ssid[VAYU_AP_SSID_MAX + 1];
	uint32_t ssid_len;
	uint8_t rsn_ie[VAYU_AP_RSN_MAX];
	uint32_t rsn_len;
	uint32_t freq, chan;
	bool ht;
	/* mgmt tx */
	uint64_t mgmt_pa;
	vm_offset_t mgmt_va;
	uint32_t desc;
	/* counters */
	uint32_t frames, probe_req, auth_req, assoc_req, deauth_rx, disassoc_rx, bad;
	uint32_t assoc_ok, assoc_refused, peers_created, peers_deleted, prb_sent, auth_sent, assoc_sent;
	uint32_t timeouts, authorized, tx_frames, tx_drop, rx_frames, rx_noauth, rx_drop_big, tx_intra;
	int (*log)(const char *format, ...) __printflike(1, 2);
} ap;

static struct ap_peer ap_peers[VAYU_AP_PEERS];
static struct vayu_ap_ops ap_ops;
static const struct vayu_scan_ops *ap_scan_ops;
static bool ap_rsn_armed;
static LCK_GRP_DECLARE(ap_req_lck_grp, "vayu-wifi-ap-req");
static LCK_MTX_DECLARE(ap_req_lock, &ap_req_lck_grp);
static struct {
	uint32_t kind;          /* 0 none, 1 start, 2 stop */
	struct vayu_ap_start_req start;
	bool done;
	int result;
} ap_req;
static LCK_GRP_DECLARE(ap_lck_grp, "vayu-wifi-ap");
static LCK_MTX_DECLARE(ap_lock, &ap_lck_grp);
static LCK_GRP_DECLARE(ap_mgmt_lck_grp, "vayu-wifi-ap-mgmt");
static LCK_MTX_DECLARE(ap_mgmt_lock, &ap_mgmt_lck_grp);

static void vayu_ap_poll_finish(struct ap_peer *peer);

/* ---- small helpers (this file owns its own; vayu_wifi_sta.c's are static there) --------------- */

static uint32_t
ap_rd16(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8;
}

static uint32_t
ap_rd32(const uint8_t *p)
{
	return ap_rd16(p) | ap_rd16(p + 2) << 16;
}

static uint8_t *
ap_put16(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	return p + 2;
}

static uint8_t *
ap_put32(uint8_t *p, uint32_t v)
{
	return ap_put16(ap_put16(p, v), v >> 16);
}

static uint8_t *
ap_put_tlv(uint8_t *p, uint32_t tag, uint32_t len)
{
	return ap_put16(ap_put16(p, len), tag);
}

static void
ap_put_mac(uint8_t *p, const uint8_t *mac)
{
	for (uint32_t i = 0; i < 6; i++) {
		p[i] = mac[i];
	}
}

static bool
ap_same6(const uint8_t *a, const uint8_t *b)
{
	for (uint32_t i = 0; i < 6; i++) {
		if (a[i] != b[i]) {
			return false;
		}
	}
	return true;
}

static bool
ap_group(const uint8_t *mac)
{
	return (mac[0] & 0x01) != 0;
}

static uint64_t
ap_now_ms(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000000ULL;
}

/* the first information element with that id, or NULL; the walk is bounded by len and never trusts
 * a length field */
static const uint8_t *
ap_ie(const uint8_t *ies, uint32_t len, uint8_t id)
{
	uint32_t o;

	for (o = 0; o + 2 <= len; o += 2 + ies[o + 1]) {
		if (o + 2 + ies[o + 1] > len) {
			return NULL;
		}
		if (ies[o] == id) {
			return ies + o;
		}
	}
	return NULL;
}

/* WMM/WME: vendor 00:50:f2 type 2 (this is what sets WMI_PEER_QOS and the assoc response's QoS) */
static bool
ap_ie_wmm(const uint8_t *ies, uint32_t len)
{
	uint32_t o = 0;

	while (o + 2 <= len) {
		uint32_t n = ies[o + 1];

		if (o + 2 + n > len) {
			return false;
		}
		if (ies[o] == IE_VENDOR && n >= 6 && ies[o + 2] == 0x00 && ies[o + 3] == 0x50 &&
		    ies[o + 4] == 0xf2 && ies[o + 5] == 0x02) {
			return true;
		}
		o += 2 + n;
	}
	return false;
}

/* ---- the peer table --------------------------------------------------------------------------- */

static struct ap_peer *
ap_peer_slot_locked(uint32_t slot)
{
	return slot < VAYU_AP_PEERS && ap_peers[slot].used ? &ap_peers[slot] : NULL;
}

static struct ap_peer *
ap_peer_find_locked(const uint8_t *mac)
{
	for (uint32_t i = 0; i < VAYU_AP_PEERS; i++) {
		if (ap_peers[i].used && ap_same6(ap_peers[i].mac, mac)) {
			return &ap_peers[i];
		}
	}
	return NULL;
}

static uint32_t
ap_peer_slot(const struct ap_peer *peer)
{
	return (uint32_t)(peer - ap_peers);
}

static uint16_t
ap_aid_alloc_locked(void)
{
	for (uint16_t aid = 1; aid <= VAYU_AP_PEERS; aid++) {
		bool taken = false;

		for (uint32_t i = 0; i < VAYU_AP_PEERS; i++) {
			if (ap_peers[i].used && ap_peers[i].aid == aid) {
				taken = true;
			}
		}
		if (!taken) {
			return aid;
		}
	}
	return 0;
}

unsigned
vayu_ap_clients(void)
{
	unsigned n = 0;

	if (!ap.up) {
		return 0;
	}
	lck_mtx_lock(&ap_lock);
	for (uint32_t i = 0; i < VAYU_AP_PEERS; i++) {
		if (ap_peers[i].used && ap_peers[i].state == AP_PEER_AUTHORIZED) {
			n++;
		}
	}
	lck_mtx_unlock(&ap_lock);
	return n;
}

bool
vayu_ap_peer_by_mac(const uint8_t *mac, struct vayu_ap_peer_info *out)
{
	bool found = false;

	if (!ap.up || mac == NULL) {
		return false;
	}
	lck_mtx_lock(&ap_lock);
	{
		struct ap_peer *p = ap_peer_find_locked(mac);

		if (p != NULL) {
			if (out != NULL) {
				memset(out, 0, sizeof(*out));
				out->used = true;
				out->authorized = p->state == AP_PEER_AUTHORIZED;
				out->rsn = p->rsn;
				memcpy(out->mac, p->mac, 6);
				out->aid = p->aid;
				out->state = p->state;
				out->last_ms = p->last_ms;
				out->rx_frames = p->rx_frames;
				out->tx_frames = p->tx_frames;
			}
			found = true;
		}
	}
	lck_mtx_unlock(&ap_lock);
	return found;
}

static void
ap_clients_changed(void)
{
	/* What iOS shows as "clients" and what s4 tells misd; nothing in this file depends on it. */
	ap.log("vayu-wifi: AP clients: %u associated\n", vayu_ap_clients());
}

/* ---- management TX (WMI_MGMT_TX_SEND on vdev 1) ----------------------------------------------- */

/*
 * The station's mgmt_pool()/mgmt_tx() (vayu_wifi_sta.c:822-905) cannot be reused: it hardcodes
 * vdev 0 and refuses any frame whose addr1 is not the AP's BSSID.  This is the same message with
 * the AP's vdev and no addr1 rule.
 */
static bool
ap_mgmt_pool(void)
{
	vm_offset_t kva = 0;
	kern_return_t kr;
	uint64_t pa;

	if (ap.mgmt_va != 0) {
		return true;
	}
	kr = kmem_alloc_contig(kernel_map, &kva, PAGE_SIZE, PAGE_MASK,
	    (ppnum_t)((MGMT_POOL_LIMIT >> PAGE_SHIFT) - 1), 0,
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT);
	if (kr != KERN_SUCCESS || kva == 0) {
		ap.log("vayu-wifi: AP mgmt: ERROR no page below 32 GiB (%d)\n", kr);
		return false;
	}
	FlushPoC_DcacheRegion(kva, PAGE_SIZE);
	__asm__ volatile("dsb sy" ::: "memory");
	pa = kvtophys(kva) & ~((uint64_t)PAGE_MASK);
	if (pa == 0 || pa + PAGE_SIZE > MGMT_POOL_LIMIT ||
	    !vayu_wifi_smmu_map_dma(pa, PAGE_SIZE, "s2 ap mgmt") ||
	    !vayu_wifi_smmu_check_range(pa, PAGE_SIZE, "s2 ap mgmt")) {
		ap.log("vayu-wifi: AP mgmt: ERROR PA %#llx unusable\n", (unsigned long long)pa);
		kmem_free(kernel_map, kva, PAGE_SIZE);
		return false;
	}
	ap.mgmt_va = ml_io_map_unmappable((vm_offset_t)pa, PAGE_SIZE, VM_WIMG_WCOMB);
	if (ap.mgmt_va == 0) {
		ap.log("vayu-wifi: AP mgmt: ERROR PA %#llx not mappable\n", (unsigned long long)pa);
		kmem_free(kernel_map, kva, PAGE_SIZE);
		return false;
	}
	ap.mgmt_pa = pa;
	return true;
}

/* wmi_tlv_mgmt_tx_cmd (28 B) + ARRAY_BYTE(frame, 4-byte padded), vdev 1. */
static int
ap_mgmt_tx_locked(const uint8_t *f, uint32_t len, const char *what)
{
	static uint8_t m[4 + 4 + 28 + 4 + MGMT_FRAME_MAX];
	uint32_t buf = ((len < MGMT_FRAME_MAX ? len : MGMT_FRAME_MAX) + 3) & ~3U, i, slot;
	volatile uint8_t *d;
	uint64_t pa;
	uint8_t *p;
	int rc;

	if (ap_ops.wmi_send == NULL || len < 24 || len > MGMT_SLOT - 4) {
		ap.bad++;
		return -1;
	}
	if (!ap_mgmt_pool()) {
		return -1;
	}
	ap.desc++;
	slot = ap.desc % MGMT_SLOTS;
	d = (volatile uint8_t *)(ap.mgmt_va + slot * MGMT_SLOT);
	for (i = 0; i < MGMT_SLOT; i++) {
		d[i] = i < len ? f[i] : 0;
	}
	__asm__ volatile("dsb sy" ::: "memory");
	memset(m, 0, sizeof(m));
	(void)ap_put32(m, CMD_MGMT_TX_SEND);
	p = ap_put_tlv(m + 4, TAG_MGMT_TX, 28);
	p = ap_put32(p, VAYU_AP_VDEV);          /* vdev_id -- the whole point of this copy */
	p = ap_put32(p, vayu_f39_ap_tag_desc_id(ap.desc, ap.f39_hotspot_fix)); /* desc_id, echoed by MGMT_TX_COMPLETION */
	p = ap_put32(p, 0);                     /* chanfreq: the vdev's own */
	pa = ap.mgmt_pa + (uint64_t)slot * MGMT_SLOT;
	p = ap_put32(p, (uint32_t)pa);
	p = ap_put32(p, (uint32_t)(pa >> 32));
	p = ap_put32(p, len);
	p = ap_put32(p, buf);
	p = ap_put_tlv(p, TAG_ARRAY_BYTE, buf);
	for (i = 0; i < buf; i++) {
		p[i] = i < len ? f[i] : 0;
	}
	rc = ap_ops.wmi_send(m, 4 + 4 + 28 + 4 + buf, CREDIT_WAIT_MS);
	if (rc != 0) {
		ap.log("vayu-wifi: AP mgmt: ERROR %s NOT sent\n", what);
		return -1;
	}
	return 0;
}

static int
ap_mgmt_tx(const uint8_t *f, uint32_t len, const char *what)
{
	int rc;

	lck_mtx_lock(&ap_mgmt_lock);
	rc = ap_mgmt_tx_locked(f, len, what);
	lck_mtx_unlock(&ap_mgmt_lock);
	return rc;
}

/* 24-byte management header: addr1 = da, addr2 = addr3 = our BSSID, seq 0 (the firmware assigns) */
static uint8_t *
ap_mgmt_hdr(uint8_t *f, uint8_t fc, const uint8_t *da)
{
	memset(f, 0, 24);
	f[0] = fc;
	f[1] = 0;
	ap_put_mac(f + 4, da);
	ap_put_mac(f + 10, ap.bssid);
	ap_put_mac(f + 16, ap.bssid);
	return f + 24;
}

/* ---- the management frames we build ----------------------------------------------------------- */

static uint8_t *
ap_put_rates(uint8_t *p)
{
	static const uint8_t basic[4] = { 0x82, 0x84, 0x8b, 0x96 };    /* 1, 2, 5.5, 11 (basic) */
	static const uint8_t ofdm[4] = { 0x0c, 0x12, 0x18, 0x24 };     /* 6, 9, 12, 18 */
	static const uint8_t ext[4] = { 0x30, 0x48, 0x60, 0x6c };      /* 24, 36, 48, 54 */

	*p++ = IE_SUPP_RATES;
	*p++ = 8;
	memcpy(p, basic, 4);
	memcpy(p + 4, ofdm, 4);
	p += 8;
	*p++ = IE_EXT_RATES;
	*p++ = 4;
	memcpy(p, ext, 4);
	p += 4;
	return p;
}

/*
 * HT Capabilities as the AP advertises them: 20 MHz only, SGI20, no LDPC, MCS 0-15 (2 streams),
 * A-MPDU factor 0 (65535 B), density 0.  26 bytes, IEEE 802.11-2016 9.4.2.56.
 */
static uint8_t *
ap_put_ht_cap(uint8_t *p)
{
	*p++ = IE_HT_CAP;
	*p++ = HT_CAP_LEN;
	p = ap_put16(p, 0x002c);                /* bit1 20 MHz only, bit5 SGI20, bit7 DSSS/CCK */
	*p++ = 0x00;                            /* A-MPDU params: factor 0, density 0 */
	memset(p, 0, 16);                       /* MCS set */
	p[0] = 0xff;                            /* MCS 0-7  */
	p[1] = 0xff;                            /* MCS 8-15 */
	p += 16;
	p = ap_put16(p, 0x0000);                /* extended HT capabilities */
	p = ap_put32(p, 0x00000000);            /* TX beamforming */
	*p++ = 0x00;                            /* ASEL capabilities (byte 25) */
	return p;
}

/* Probe Response: only with vayu_wifi_ap_prb_host=1 (the firmware answers from PRB_TMPL) */
static int
ap_send_probe_resp(const uint8_t *da)
{
	uint8_t f[24 + 12 + 2 + 32 + 24 + 40];
	uint8_t *p = ap_mgmt_hdr(f, FC_PROBE_RESP, da);
	uint32_t n;
	uint16_t capab = CAP_ESS | CAP_SHORT_SLOT | (ap.rsn_len != 0 ? CAP_PRIVACY : 0);

	if (ap.ht) {
		capab |= CAP_HT;
	}
	memset(p, 0, 8);                        /* timestamp */
	p += 8;
	p = ap_put16(p, 100);                   /* beacon interval, 100 TU */
	p = ap_put16(p, capab);
	*p++ = IE_SSID;
	*p++ = (uint8_t)ap.ssid_len;
	memcpy(p, ap.ssid, ap.ssid_len);
	p += ap.ssid_len;
	p = ap_put_rates(p);
	*p++ = IE_DS;
	*p++ = 1;
	*p++ = (uint8_t)ap.chan;
	*p++ = IE_ERP;
	*p++ = 1;
	*p++ = 0x04;                            /* no 40 MHz, no HT-greenfield */
	if (ap.rsn_len != 0) {
		*p++ = IE_RSN;
		*p++ = (uint8_t)ap.rsn_len;
		memcpy(p, ap.rsn_ie, ap.rsn_len);
		p += ap.rsn_len;
	}
	if (ap.ht) {
		p = ap_put_ht_cap(p);
	}
	n = (uint32_t)(p - f);
	ap.prb_sent++;
	return ap_mgmt_tx(f, n, "PROBE_RESP");
}

static int
ap_send_auth(const uint8_t *da, uint16_t alg, uint16_t status)
{
	uint8_t f[30];
	uint8_t *p = ap_mgmt_hdr(f, FC_AUTH, da);

	p = ap_put16(p, alg);
	p = ap_put16(p, 2);
	p = ap_put16(p, status);
	ap.auth_sent++;
	return ap_mgmt_tx(f, (uint32_t)(p - f), "AUTH");
}

static int
ap_send_assoc_resp(const uint8_t *da, bool reassoc, uint16_t status, uint16_t aid, uint16_t capab)
{
	uint8_t f[24 + 6 + 2 + 32 + 24 + 40];
	uint8_t *p = ap_mgmt_hdr(f, reassoc ? FC_REASSOC_RESP : FC_ASSOC_RESP, da);

	p = ap_put16(p, capab);
	p = ap_put16(p, status);
	p = ap_put16(p, aid);
	if (status == STATUS_OK) {
		p = ap_put_rates(p);
		if (capab & CAP_HT) {
			p = ap_put_ht_cap(p);
		}
	}
	ap.assoc_sent++;
	return ap_mgmt_tx(f, (uint32_t)(p - f), reassoc ? "REASSOC_RESP" : "ASSOC_RESP");
}

static int
ap_send_deauth(const uint8_t *da, uint16_t reason)
{
	uint8_t f[26];
	uint8_t *p = ap_mgmt_hdr(f, FC_DEAUTH, da);

	p = ap_put16(p, reason);
	return ap_mgmt_tx(f, (uint32_t)(p - f), "DEAUTH");
}

/* ---- peer WMI --------------------------------------------------------------------------------- */

static int
ap_peer_create_locked(struct ap_peer *peer, const uint8_t *mac, uint16_t aid)
{
	uint8_t m[4 + 4 + 16];
	uint8_t *p;

	memset(m, 0, sizeof(m));
	(void)ap_put32(m, CMD_PEER_CREATE);
	p = ap_put_tlv(m + 4, TAG_PEER_CREATE, 16);
	p = ap_put32(p, VAYU_AP_VDEV);
	ap_put_mac(p, mac);
	p += 8;                                 /* struct wmi_mac_addr is 8 bytes */
	(void)ap_put32(p, PEER_TYPE_DEFAULT);
	peer->aid = aid;
	peer->state = AP_PEER_CREATED;
	peer->state_ms = ap_now_ms();
	ap.peers_created++;
	return ap_ops.wmi_send(m, sizeof(m), CREDIT_WAIT_MS);
}

static int
ap_peer_delete_locked(const uint8_t *mac)
{
	uint8_t m[4 + 4 + 12];
	uint8_t *p;

	memset(m, 0, sizeof(m));
	(void)ap_put32(m, CMD_PEER_DELETE);
	p = ap_put_tlv(m + 4, TAG_PEER_DELETE, 12);
	p = ap_put32(p, VAYU_AP_VDEV);
	ap_put_mac(p, mac);
	ap.peers_deleted++;
	return ap_ops.wmi_send(m, sizeof(m), CREDIT_WAIT_MS);
}

/* wmi_peer_set_param_cmd: use s3's 98/98 unit-tested 28B builder (4 cmd + 4 tlv + 20 body). */
static int
ap_peer_set_param(const uint8_t *mac, uint32_t param, uint32_t value)
{
	uint8_t m[32];
	uint32_t n = vayu_rsn_wmi_build_peer_set_param(m, sizeof(m), VAYU_AP_VDEV, mac, param, value);

	return n == 0 ? -1 : ap_ops.wmi_send(m, n, CREDIT_WAIT_MS);
}

/* ath10k_parse_mpdudensity (ref/mac.c:631): 802.11n D2.0 -> WMI's 0/1/2/4/8/16 us */
static uint8_t
ap_mpdu_density(uint8_t d)
{
	switch (d & 0x07U) {
	case 1:
	case 2:
	case 3:
		return 1;
	case 4:
		return 2;
	case 5:
		return 4;
	case 6:
		return 8;
	case 7:
		return 16;
	default:
		return 0;
	}
}

/*
 * wmi_tlv_peer_assoc_cmd, 74 bytes, exactly as ref/wmi-tlv.h lays it out and as
 * ath10k_wmi_tlv_op_gen_peer_assoc fills it (ref/wmi-tlv.c:2672-2780):
 * mac[6] | vdev | new_assoc | aid | flags | caps | listen | ht_caps | max_mpdu | density |
 * rate_caps | nss | vht_caps | phy_mode | ht_info[2] | n_legacy | n_ht
 * then ARRAY_BYTE(legacy, pad4) ARRAY_BYTE(ht, pad4) STRUCT_VHT_RATE_SET(16).
 */
static int
ap_peer_assoc_locked(struct ap_peer *peer)
{
	uint8_t m[4 + 4 + 76 + 4 + 16 + 4 + 8 + 4 + 16];
	const struct ap_assoc *a = &peer->want;
	uint32_t flags = PEER_FLAG_AUTH, rc = 0, nss = 0, i, rl, hrl;
	uint32_t max_mpdu = 0;
	uint8_t *p, *r;
	uint8_t ht_rates[4] = { 0, 0, 0, 0 };

	if (peer->rsn) {
		flags |= PEER_FLAG_NEED_PTK4;
	}
	if (peer->qos) {
		flags |= PEER_FLAG_QOS;
	}
	if (peer->ht) {
		uint32_t factor = (a->ampdu >> 2) & 0x03U;

		flags |= PEER_FLAG_HT;
		max_mpdu = (1U << (16U + factor)) - 1U;         /* ref/mac.c:2357 */
		rc |= RC_HT_FLAG;
		if ((a->ht_cap & 0x0020U) != 0) {               /* SGI 20 MHz */
			rc |= RC_SGI_FLAG;
		}
	}
	/* the STA's MCS set, one byte per stream as this firmware reads it; ath10k's workaround
	 * when a client advertises none (ref/mac.c:2411-2426): MCS 0..7, one stream. */
	for (i = 0; i < 4; i++) {
		if (a->mcs[i] != 0) {
			nss = i + 1;
		}
	}
	if (peer->ht && nss == 0) {
		ht_rates[0] = 0xff;
		nss = 1;
	} else {
		for (i = 0; i < nss && i < 4; i++) {
			ht_rates[i] = a->mcs[i];
		}
	}
	if (nss == 0) {
		nss = 1;
	}
	rl = ((a->nrates < 16 ? a->nrates : 16) + 3U) & ~3U;
	hrl = peer->ht ? ((nss + 3U) & ~3U) : 0;

	memset(m, 0, sizeof(m));
	(void)ap_put32(m, CMD_PEER_ASSOC);
	p = ap_put_tlv(m + 4, TAG_PEER_ASSOC, 76);
	ap_put_mac(p, peer->mac);
	p += 8;                                 /* struct wmi_mac_addr is 8 bytes (matches vayu_wifi_sta.c) */
	p = ap_put32(p, VAYU_AP_VDEV);
	p = ap_put32(p, a->reassoc ? 0 : 1);            /* new_assoc (ref/wmi-tlv.c:2696) */
	p = ap_put32(p, peer->aid);                     /* plain AID, never |0xC000 */
	p = ap_put32(p, flags);
	p = ap_put32(p, a->capab);
	p = ap_put32(p, a->listen != 0 ? a->listen : 10);
	p = ap_put32(p, peer->ht ? a->ht_cap : 0);
	p = ap_put32(p, max_mpdu);
	p = ap_put32(p, peer->ht ? ap_mpdu_density(a->density) : 0);
	p = ap_put32(p, rc);
	p = ap_put32(p, nss);
	p = ap_put32(p, 0);                             /* vht_caps: none on 2.4 GHz */
	p = ap_put32(p, peer->ht ? PHY_11NG_HT20 : PHY_11G);
	p += 8;                                         /* ht_info[2]: ath10k leaves them 0 */
	p = ap_put32(p, a->nrates < 16 ? a->nrates : 16);
	p = ap_put32(p, peer->ht ? nss : 0);
	r = ap_put_tlv(p, TAG_ARRAY_BYTE, rl);
	for (i = 0; i < rl; i++) {
		r[i] = 0;
	}
	for (i = 0; i < a->nrates && i < 16; i++) {
		uint8_t v = a->rates[i] & 0x7fU;

		r[i] = (v == 2 || v == 4 || v == 11 || v == 22) ? (uint8_t)(v | 0x80U) : v;
	}
	p = r + rl;
	r = ap_put_tlv(p, TAG_ARRAY_BYTE, hrl);
	for (i = 0; i < hrl; i++) {
		r[i] = i < 4 ? ht_rates[i] : 0;
	}
	p = r + hrl;
	/* the VHT TLV is not optional: the firmware reads it unconditionally (W25e crashed with a
	 * header-only TLV), and ath10k always appends it, zeros included. */
	p = ap_put_tlv(p, TAG_VHT_RATE_SET, 16);
	p = ap_put32(p, 0);
	p = ap_put32(p, 0);
	p = ap_put32(p, 0);
	p = ap_put32(p, 0);                     /* MUST advance p so all 16 bytes of VHT TLV are sent! */
	peer->state = AP_PEER_ASSOCED;
	peer->state_ms = ap_now_ms();
	return ap_ops.wmi_send(m, (uint32_t)(p - m), CREDIT_WAIT_MS);
}

/* the port opens: WMI_PEER_SET_PARAM(WMI_PEER_AUTHORIZE=3, 1)  (ref/mac.c:6705-6710) */
static void
ap_peer_authorize_slot(uint32_t slot, const uint8_t expect[6])
{
	struct ap_peer *peer;
	uint8_t mac[6];
	bool already_keyed;

	if (!ap.up) {
		return;
	}
	lck_mtx_lock(&ap_lock);
	peer = ap_peer_slot_locked(slot);
	if (peer == NULL || (expect != NULL && !ap_same6(peer->mac, expect))) {
		lck_mtx_unlock(&ap_lock);
		return;
	}
	already_keyed = peer->keyed;
	peer->keyed = true;
	memcpy(mac, peer->mac, 6);
	peer->state_ms = ap_now_ms();
	lck_mtx_unlock(&ap_lock);

	if (!already_keyed && ap_peer_set_param(mac, PEER_PARAM_AUTHORIZE, 1) != 0) {
		ap.log("vayu-wifi: AP peer: ERROR AUTHORIZE refused\n");
		return;
	}
	lck_mtx_lock(&ap_lock);
	peer = ap_peer_find_locked(mac);
	if (peer != NULL) {
		peer->state = AP_PEER_AUTHORIZED;
		peer->last_ms = ap_now_ms();
		ap.authorized++;
	}
	lck_mtx_unlock(&ap_lock);
	ap_clients_changed();
}

/* tear one peer down: s3 first (keys), then the firmware, then the slot */
static void
ap_peer_teardown_mac(const uint8_t mac_in[6], bool report)
{
	uint8_t mac[6];
	struct ap_peer *peer;

	lck_mtx_lock(&ap_lock);
	peer = ap_peer_find_locked(mac_in);
	if (peer == NULL) {
		lck_mtx_unlock(&ap_lock);
		return;
	}
	memcpy(mac, peer->mac, 6);
	peer->state = AP_PEER_FREE;
	peer->used = false;
	peer->keyed = false;
	peer->rsn = peer->qos = peer->ht = false;
	memset(&peer->want, 0, sizeof(peer->want));
	lck_mtx_unlock(&ap_lock);

	if (ap_rsn_armed) {
		vayu_ap_rsn_peer_del(mac);
	}
	hakios_apple80211_ap_sta_event(false, mac);
	(void)ap_peer_delete_locked(mac);
	if (report) {
		ap_clients_changed();
	}
}

static void
ap_peer_teardown(struct ap_peer *peer, bool report)
{
	uint8_t mac[6];

	if (peer == NULL) {
		return;
	}
	lck_mtx_lock(&ap_lock);
	if (!peer->used) {
		lck_mtx_unlock(&ap_lock);
		return;
	}
	memcpy(mac, peer->mac, 6);
	lck_mtx_unlock(&ap_lock);
	ap_peer_teardown_mac(mac, report);
}

static void
ap_stop_peers(void)
{
	if (!ap.on) {
		return;
	}
	ap.up = false;                          /* nothing new is accepted from here on */
	for (uint32_t i = 0; i < VAYU_AP_PEERS; i++) {
		uint8_t mac[6];
		bool used;
		lck_mtx_lock(&ap_lock);
		used = ap_peers[i].used;
		if (used) memcpy(mac, ap_peers[i].mac, 6);
		lck_mtx_unlock(&ap_lock);
		if (used) {
			ap_peer_teardown_mac(mac, false);
		}
	}
	vayu_net_ap_down();                     /* B04: keep ap1 attached across stop */
	ap.log("vayu-wifi: AP: stopped: %u frames, %u auth, %u assoc (%u refused), %u probe req, "
	    "%u deauth/%u disassoc, %u timeouts, %u clients authorised; data tx %u (%u dropped, %u "
	    "intra-BSS), rx %u (%u unauthorised)\n", ap.frames, ap.auth_req, ap.assoc_ok,
	    ap.assoc_refused, ap.probe_req, ap.deauth_rx, ap.disassoc_rx, ap.timeouts, ap.authorized,
	    ap.tx_frames, ap.tx_drop, ap.tx_intra, ap.rx_frames, ap.rx_noauth);
}

/* ---- (re)association parsing ------------------------------------------------------------------ */

/*
 * The RSN IE of an association request (802.11-2016 9.4.2.24 / 802.11i):
 *   version(2) group(4) n_pairwise(2) pairwise[n](4) n_akm(2) akm[n](4) caps(2) [pmkid...]
 * Accept only: version 1, group CCMP (00-0f-ac:4), a pairwise CCMP, a PSK AKM (00-0f-ac:2).
 * Anything else is "we cannot do this client", which the caller refuses with status 17.
 */
static bool
ap_rsn_ok(const uint8_t *ie)
{
	const uint8_t *p = ie + 2;
	uint32_t len = ie[1], n, i;
	bool ccmp = false, psk = false;

	if (len < 2 + 4 + 2 + 4 + 2 + 4) {
		return false;
	}
	if (ap_rd16(p) != 1) {
		return false;                   /* RSN version 1 */
	}
	if (p[2] != 0x00 || p[3] != 0x0f || p[4] != 0xac || p[5] != 0x04) {
		return false;                   /* group cipher must be CCMP */
	}
	p += 6;
	n = ap_rd16(p);
	p += 2;
	for (i = 0; i < n && (uint32_t)(p - (ie + 2)) + 4 <= len; i++, p += 4) {
		if (p[0] == 0x00 && p[1] == 0x0f && p[2] == 0xac && p[3] == 0x04) {
			ccmp = true;
		}
	}
	if ((uint32_t)(p - (ie + 2)) + 2 > len) {
		return false;
	}
	n = ap_rd16(p);
	p += 2;
	for (i = 0; i < n && (uint32_t)(p - (ie + 2)) + 4 <= len; i++, p += 4) {
		if (p[0] == 0x00 && p[1] == 0x0f && p[2] == 0xac && p[3] == 0x02) {
			psk = true;
		}
	}
	return ccmp && psk;
}

static void
ap_parse_assoc(const uint8_t *f, uint32_t flen, bool reassoc, struct ap_assoc *a)
{
	const uint8_t *ies, *ie;
	uint32_t o, ielen, i;

	memset(a, 0, sizeof(*a));
	a->reassoc = reassoc;
	if (flen < 24 + 4) {
		return;
	}
	a->capab = (uint16_t)ap_rd16(f + 24);
	a->listen = (uint16_t)ap_rd16(f + 26);
	o = reassoc ? 24 + 10 : 24 + 4;         /* reassoc carries the current AP's address */
	if (flen < o) {
		return;
	}
	ies = f + o;
	ielen = flen - o;

	ie = ap_ie(ies, ielen, IE_SSID);
	if (ie == NULL || ie[1] != ap.ssid_len || memcmp(ie + 2, ap.ssid, ie[1]) != 0) {
		return;                         /* wrong SSID: not ours */
	}
	a->qos = ap_ie_wmm(ies, ielen);
	a->ht = (ie = ap_ie(ies, ielen, IE_HT_CAP)) != NULL && ie[1] >= 2;
	if (a->ht) {
		a->ht_cap = (uint16_t)ap_rd16(ie + 2);
		if (ie[1] >= 3) {
			a->ampdu = ie[4];
		}
		if (ie[1] >= 4) {
			a->density = (uint8_t)(ie[5] & 0x07U);
		}
		if (ie[1] >= 4 + 16) {
			memcpy(a->mcs, ie + 6, 4);
		}
	}
	/* rates: supported, then extended (a rate is a 0.5 Mbit/s unit, bit 7 = basic) */
	for (uint32_t k = 0; k < 2; k++) {
		ie = ap_ie(ies, ielen, k == 0 ? IE_SUPP_RATES : IE_EXT_RATES);
		for (i = 0; ie != NULL && i < ie[1] && a->nrates < 16; i++) {
			a->rates[a->nrates++] = ie[2 + i];
		}
	}
	if (ap.rsn_len != 0) {
		ie = ap_ie(ies, ielen, IE_RSN);
		a->rsn = ie != NULL && ap_rsn_ok(ie);
		if (!a->rsn) {
			return;
		}
	}
	a->valid = true;
}

/* ---- the responder ---------------------------------------------------------------------------- */

static void
ap_probe_req(const uint8_t *f, uint32_t flen)
{
	const uint8_t *ies = f + 24, *ie;
	uint32_t ielen = flen > 24 ? flen - 24 : 0;

	ap.probe_req++;
	if (!ap.prb_host) {
		return;                         /* the firmware answers from PRB_TMPL (Part 1) */
	}
	if (!ap_group(f + 4) && !ap_same6(f + 4, ap.bssid)) {
		return;                         /* not for us */
	}
	ie = ap_ie(ies, ielen, IE_SSID);
	if (ie != NULL && ie[1] != 0) {
		if (ie[1] != ap.ssid_len || memcmp(ie + 2, ap.ssid, ie[1]) != 0) {
			return;                 /* a probe for another network */
		}
	}
	(void)ap_send_probe_resp(f + 10);
}

static void
ap_auth_req(const uint8_t *f, uint32_t flen)
{
	uint32_t alg, seq;
	struct ap_peer *peer;
	uint8_t mac[6];

	if (flen < 24 + 6) {
		ap.bad++;
		return;
	}
	if (!ap_same6(f + 4, ap.bssid)) {
		return;                         /* not addressed to our BSS */
	}
	ap.auth_req++;
	memcpy(mac, f + 10, 6);
	alg = ap_rd16(f + 24);
	seq = ap_rd16(f + 26);
	if (alg != 0) {
		(void)ap_send_auth(mac, (uint16_t)alg, STATUS_NO_AUTH_ALG);
		ap.log("vayu-wifi: AP auth: refused algorithm %u (status 13)\n", alg);
		return;                         /* clean rejection, no peer state */
	}
	if (seq != 1) {
		return;                         /* a retransmitted reply: the client re-auths */
	}
	/* an already-associated client starting over: the firmware peer must go first (a second
	 * PEER_CREATE for a live mac is what makes WCN3990 assert) */
	{
		bool present;
		lck_mtx_lock(&ap_lock);
		present = ap_peer_find_locked(mac) != NULL;
		lck_mtx_unlock(&ap_lock);
		if (present) {
			ap.log("vayu-wifi: AP auth: a known client re-authenticates; its peer goes first\n");
			ap_peer_teardown_mac(mac, true);
		}
	}
	(void)ap_send_auth(mac, 0, STATUS_OK);
}

static void
ap_assoc_req(const uint8_t *f, uint32_t flen, bool reassoc)
{
	struct ap_assoc a;
	struct ap_peer *peer;
	uint8_t mac[6];
	uint16_t aid, capab;
	bool fresh = false;

	if (flen < 24 + 4 || !ap_same6(f + 4, ap.bssid) || !ap_same6(f + 16, ap.bssid)) {
		return;
	}
	memcpy(mac, f + 10, 6);
	if (ap_group(mac) || ap_same6(mac, ap.bssid)) {
		return;
	}
	ap.assoc_req++;
	ap_parse_assoc(f, flen, reassoc, &a);
	if (!a.valid) {
		ap.assoc_refused++;
		(void)ap_send_assoc_resp(mac, reassoc, STATUS_ASSOC_UNHANDLED, 0,
		    (uint16_t)(CAP_ESS | (ap.rsn_len != 0 ? CAP_PRIVACY : 0)));
		ap.log("vayu-wifi: AP assoc: refused (ssid or RSN)\n");
		return;
	}
	if (a.nrates == 0) {
		ap.assoc_refused++;
		(void)ap_send_assoc_resp(mac, reassoc, STATUS_RATES, 0, CAP_ESS);
		return;
	}
	lck_mtx_lock(&ap_lock);
	peer = ap_peer_find_locked(mac);
	if (peer != NULL) {
		/* the same client, again: remember what it asked for, delete the old peer, and let
		 * PEER_DELETE_RESP (or AP_RESET_MS) finish the job.  Never CREATE over a live peer. */
		peer->want = a;
		peer->state = AP_PEER_RESETTING;
		peer->state_ms = ap_now_ms();
		lck_mtx_unlock(&ap_lock);
		(void)ap_peer_delete_locked(mac);
		ap.log("vayu-wifi: AP assoc: a known client re-associates; peer deleted first, "
		    "recreating on the response\n");
		return;
	}
	aid = ap_aid_alloc_locked();
	for (uint32_t i = 0; peer == NULL && i < VAYU_AP_PEERS; i++) {
		if (!ap_peers[i].used) {
			peer = &ap_peers[i];
			memset(peer, 0, sizeof(*peer));
			peer->used = true;
			memcpy(peer->mac, mac, 6);
			fresh = true;
		}
	}
	if (peer == NULL || aid == 0) {
		lck_mtx_unlock(&ap_lock);
		ap.assoc_refused++;
		(void)ap_send_assoc_resp(mac, reassoc, STATUS_ASSOC_UNHANDLED, 0, CAP_ESS);
		ap.log("vayu-wifi: AP assoc: refused, %u client(s) already\n", (unsigned)VAYU_AP_PEERS);
		return;
	}
	peer->want = a;
	peer->rsn = a.rsn;
	peer->qos = a.qos;
	peer->ht = a.ht;
	peer->last_ms = ap_now_ms();
	if (ap_peer_create_locked(peer, mac, aid) != 0) {
		peer->used = false;
		lck_mtx_unlock(&ap_lock);
		ap.assoc_refused++;
		(void)ap_send_assoc_resp(mac, reassoc, STATUS_ASSOC_UNHANDLED, 0, CAP_ESS);
		ap.log("vayu-wifi: AP assoc: ERROR PEER_CREATE refused\n");
		return;
	}
	if (ap_peer_assoc_locked(peer) != 0) {
		peer->used = false;
		lck_mtx_unlock(&ap_lock);
		(void)ap_peer_delete_locked(mac);
		ap.assoc_refused++;
		(void)ap_send_assoc_resp(mac, reassoc, STATUS_ASSOC_UNHANDLED, 0, CAP_ESS);
		ap.log("vayu-wifi: AP assoc: ERROR PEER_ASSOC refused, peer deleted\n");
		return;
	}
	aid = peer->aid;
	capab = (uint16_t)(CAP_ESS | (ap.rsn_len != 0 ? CAP_PRIVACY : 0));
	if (peer->ht) {
		capab |= CAP_HT;
	}
	if (peer->qos) {
		capab |= CAP_QOS;
	}
	peer->rx_frames = peer->tx_frames = 0;
	peer->eapol_tx = peer->eapol_rx = 0;
	lck_mtx_unlock(&ap_lock);

	ap.log("vayu-wifi: AP assoc: OK aid %u %s%s%s%s, %u rate(s)\n", aid,
	    peer->rsn ? "WPA2" : "open", peer->qos ? " +QoS" : "", peer->ht ? " +HT20" : "",
	    fresh ? " (new)" : "", a.nrates);
	vayu_ap_poll_finish(peer);
}

/* the half that follows a successful PEER_ASSOC: the response, then the 4-way or the open port */
static void
vayu_ap_poll_finish(struct ap_peer *peer)
{
	uint8_t mac[6];
	uint16_t aid, capab;
	uint32_t slot;
	bool rsn, qos, reassoc;

	if (peer == NULL || !peer->used) {
		return;
	}
	lck_mtx_lock(&ap_lock);
	memcpy(mac, peer->mac, 6);
	aid = peer->aid;
	slot = ap_peer_slot(peer);
	rsn = peer->rsn;
	qos = peer->qos;
	reassoc = peer->want.reassoc;
	capab = (uint16_t)(CAP_ESS | (ap.rsn_len != 0 ? CAP_PRIVACY : 0));
	if (peer->ht) {
		capab |= CAP_HT;
	}
	if (peer->qos) {
		capab |= CAP_QOS;
	}
	lck_mtx_unlock(&ap_lock);

	(void)ap_send_assoc_resp(mac, reassoc, STATUS_OK, (uint16_t)(aid | 0xc000), capab);
	ap.assoc_ok++;
	(void)slot;
	(void)qos;
	if (rsn) {
		if (ap_rsn_armed) {
			if (vayu_ap_rsn_peer_add(mac) != 0) {
				ap.log("vayu-wifi: AP assoc: ERROR the 4-way did not start\n");
			}
		} else {
			ap.log("vayu-wifi: AP assoc: ERROR no WPA2 authenticator; the client will "
			    "time out (vayu_wifi_ap_open=1 forces open mode)\n");
		}
	} else {
		vayu_ap_peer_authorized_mac(mac);  /* open mode: the port opens at once */
	}
}

static void
ap_deauth_rx(const uint8_t *f, uint32_t flen, bool disassoc)
{
	struct ap_peer *peer;

	if (flen < 26) {
		return;
	}
	if (disassoc) {
		ap.disassoc_rx++;
	} else {
		ap.deauth_rx++;
	}
	{
		uint8_t mac[6];
		bool present;
		memcpy(mac, f + 10, 6);
		lck_mtx_lock(&ap_lock);
		present = ap_peer_find_locked(mac) != NULL;
		lck_mtx_unlock(&ap_lock);
		if (!present) {
			return;
		}
		ap.log("vayu-wifi: AP %s: a client left, reason %u\n", disassoc ? "disassoc" : "deauth",
		    ap_rd16(f + 24));
		ap_peer_teardown_mac(mac, true);
	}
}

/* one MGMT_RX body: tag 0x2c (WMI_TLV_MGMT_RX_HDR) + tag 0x11 (the frame) */
static bool
ap_mgmt_rx(const uint8_t *t, uint32_t len)
{
	const uint8_t *hdr = NULL, *f = NULL;
	uint32_t o, l, tag, hlen = 0, flen = 0, fc, vdev = 0;
	bool ours;

	for (o = 0; o + 4 <= len; o += 4 + l) {
		l = ap_rd16(t + o);
		tag = ap_rd16(t + o + 2);
		if (o + 4 + l > len) {
			break;
		}
		if (tag == TAG_MGMT_RX_HDR && l >= 24 && hdr == NULL) {
			hdr = t + o + 4;
			hlen = l;
		} else if (tag == TAG_ARRAY_BYTE && f == NULL) {
			f = t + o + 4;
			flen = l;
		}
	}
	if (hdr == NULL || f == NULL) {
		return false;
	}
	if (ap_rd32(hdr + 16) < flen) {
		flen = ap_rd32(hdr + 16);
	}
	if (hlen >= 28) {
		vdev = ap_rd32(hdr + 24);
		if (vdev > 1) {
			vdev = 0;
		}
	}
	if (flen < 24 || (f[0] & 0x0cU) != 0) {
		return false;
	}
	fc = f[0] & 0xfcU;
	ours = (vdev == VAYU_AP_VDEV) || ap_same6(f + 4, ap.bssid) || ap_same6(f + 16, ap.bssid) ||
	    (fc == FC_PROBE_REQ && ap.prb_host);
	if (!ours) {
		return false;                           /* leave STA scan beacons/probes for en0! */
	}
	ap.frames++;
	switch (fc) {
	case FC_PROBE_REQ:
		ap_probe_req(f, flen);
		return true;
	case FC_AUTH:
		ap_auth_req(f, flen);
		return true;
	case FC_ASSOC_REQ:
		ap_assoc_req(f, flen, false);
		return true;
	case FC_REASSOC_REQ:
		ap_assoc_req(f, flen, true);
		return true;
	case FC_DEAUTH:
		ap_deauth_rx(f, flen, false);
		return true;
	case FC_DISASSOC:
		ap_deauth_rx(f, flen, true);
		return true;
	default:
		return false;
	}
}

/* ---- WMI entry point -------------------------------------------------------------------------- */

/* 1 = the AP consumed the event (the caller skips its own one-line log) */
int
vayu_ap_wmi_rx(uint32_t id, const uint8_t *p, uint32_t len)
{
	if (!ap.on) {
		return 0;
	}
	if (vayu_ap_vdev_wmi_rx(id, p, len)) {
		return 1;
	}
	switch (id) {
	case EV_MGMT_RX:
		if (!ap.up) {
			return 0;
		}
		return ap_mgmt_rx(p, len) ? 1 : 0;
	case EV_PEER_DELETE_RESP: {
		uint8_t mac[6] = { 0 };
		struct ap_peer *peer;

		/* the firmware has used both a TLV body (tag 0x63, vdev_id, mac) and a bare
		 * { vdev_id, mac } for this event; accept whichever arrived. */
		if (len >= 4 + 4 + 10 && ap_rd16(p + 2) == TAG_PEER_DELETE_RESP) {
			memcpy(mac, p + 4 + 4, 6);
		} else if (len >= 10) {
			memcpy(mac, p + 4, 6);
		}
		lck_mtx_lock(&ap_lock);
		peer = ap_peer_find_locked(mac);
		if (peer != NULL && peer->state == AP_PEER_RESETTING) {
			struct ap_assoc want = peer->want;
			uint16_t aid = ap_aid_alloc_locked();
			bool ok;

			memset(peer, 0, sizeof(*peer));
			peer->used = true;
			memcpy(peer->mac, mac, 6);
			peer->want = want;
			peer->rsn = want.rsn;
			peer->qos = want.qos;
			peer->ht = want.ht;
			peer->last_ms = ap_now_ms();
			/* the deferred half of a re-association: the same steps as a new one */
			ok = aid != 0 && ap_peer_create_locked(peer, mac, aid) == 0 &&
			    ap_peer_assoc_locked(peer) == 0;
			if (!ok) {
				peer->used = false;
			}
			lck_mtx_unlock(&ap_lock);
			if (!ok) {
				(void)ap_peer_delete_locked(mac);
				ap.assoc_refused++;
				return 1;
			}
			vayu_ap_poll_finish(peer);
			return 1;
		}
		lck_mtx_unlock(&ap_lock);
		return 1;
	}
	case EV_PEER_STA_KICKOUT: {
		uint8_t mac[6] = { 0 };
		struct ap_peer *peer;

		if (len >= 4 + 4 + 6 && ap_rd16(p + 2) == TAG_PEER_KICKOUT) {
			memcpy(mac, p + 4 + 4, 6);
		} else if (len >= 6) {
			memcpy(mac, p + 4, 6);
		}
		{
			bool present;
			lck_mtx_lock(&ap_lock);
			present = ap_peer_find_locked(mac) != NULL;
			lck_mtx_unlock(&ap_lock);
			if (present) {
				ap.log("vayu-wifi: AP: the firmware kicked a client out\n");
				ap_peer_teardown_mac(mac, true);
			}
		}
		return 1;
	}
	case EV_MGMT_TX_COMPL:
		/* f39 M08 Fix 2: consume only AP's 0x41000000U desc_id; leave awdl0 & en0 completions */
		return vayu_f39_ap_should_consume_mgmt_compl(p, len, ap.f39_hotspot_fix);
	default:
		return 0;
	}
}

/* ---- the 100 ms tick -------------------------------------------------------------------------- */

static void
ap_poll_peers(void)
{
	uint64_t now;

	if (!ap.up) {
		return;
	}
	now = ap_now_ms();
	for (uint32_t i = 0; i < VAYU_AP_PEERS; i++) {
		struct ap_peer *peer = &ap_peers[i];
		uint32_t state;
		uint64_t at, last_ms;
		uint8_t pmac[6];

		lck_mtx_lock(&ap_lock);
		if (!peer->used) {
			lck_mtx_unlock(&ap_lock);
			continue;
		}
		state = peer->state;
		at = peer->state_ms;
		last_ms = peer->last_ms;
		memcpy(pmac, peer->mac, 6);
		lck_mtx_unlock(&ap_lock);

		if (state == AP_PEER_ASSOCED && now - at >= AP_RSN_MS) {
			ap.log("vayu-wifi: AP: a client did not finish its handshake in %u ms\n",
			    (unsigned)AP_RSN_MS);
			(void)ap_send_deauth(pmac, REASON_4WAY_TIMEOUT);
			ap.timeouts++;
			ap_peer_teardown_mac(pmac, true);
		} else if (state == AP_PEER_RESETTING && now - at >= AP_RESET_MS) {
			/* no DELETE_RESP: the firmware dropped it silently.  CREATE anyway -- a delete
			 * for a peer that is already gone is a no-op in the firmware. */
			uint8_t mac[6];
			uint16_t aid;
			bool ok;

			lck_mtx_lock(&ap_lock);
			memcpy(mac, peer->mac, 6);
			aid = ap_aid_alloc_locked();
			{
				struct ap_assoc want = peer->want;

				memset(peer, 0, sizeof(*peer));
				peer->used = true;
				memcpy(peer->mac, mac, 6);
				peer->want = want;
				peer->rsn = want.rsn;
				peer->qos = want.qos;
				peer->ht = want.ht;
			}
			ok = aid != 0 && ap_peer_create_locked(peer, mac, aid) == 0 &&
			    ap_peer_assoc_locked(peer) == 0;
			if (!ok) {
				peer->used = false;
			}
			lck_mtx_unlock(&ap_lock);
			if (ok) {
				vayu_ap_poll_finish(peer);
			} else {
				(void)ap_peer_delete_locked(mac);
			}
		} else if (state == AP_PEER_AUTHORIZED && ap.idle_secs != 0 &&
		    now - last_ms >= (uint64_t)ap.idle_secs * 1000U) {
			ap.log("vayu-wifi: AP: a client was idle for %u s\n", ap.idle_secs);
			(void)ap_send_deauth(pmac, REASON_INACTIVITY);
			ap_peer_teardown_mac(pmac, true);
		}
	}
}

/* ---- data path: called from vayu_wifi_net.c / vayu_wifi_scan.c -------------------------------- */

/* the peer a firmware peer id belongs to (0 when it is not one of ours) */
static struct ap_peer *
ap_peer_by_id(uint32_t peer_id)
{
	for (uint32_t i = 0; i < VAYU_AP_PEERS; i++) {
		if (ap_peers[i].used && ap_peers[i].peer_id == peer_id) {
			return &ap_peers[i];
		}
	}
	return NULL;
}

static void __unused
vayu_ap_eapol_slot_unused(uint32_t slot, const uint8_t *eapol, uint32_t len)
{
	struct ap_peer *peer;

	if (!ap.up || eapol == NULL || len < 4) {
		return;
	}
	lck_mtx_lock(&ap_lock);
	peer = ap_peer_slot_locked(slot);
	if (peer == NULL) {
		lck_mtx_unlock(&ap_lock);
		return;
	}
	peer->eapol_rx++;
	peer->last_ms = ap_now_ms();
	lck_mtx_unlock(&ap_lock);
	(void)slot;
	(void)eapol;
	(void)len;
}

/* Direct native-wifi EAPOL frame from htt_rx_msdu() on vdev 1 -> s3 authenticator. */
void
vayu_ap_eapol_rx_frame(const uint8_t *frame, uint32_t hdr, uint32_t eo, uint32_t len, uint32_t peer_id)
{
	struct ap_peer *peer = NULL;
	const uint8_t *sa = NULL;

	if (!ap.up || frame == NULL || len <= eo) {
		return;
	}
	if (hdr >= 16) {
		sa = frame + 10; /* 802.11 ToDS A2 = STA MAC */
	} else if (hdr == 14) {
		sa = frame + 6;  /* Ethernet SA */
	}
	lck_mtx_lock(&ap_lock);
	if (sa != NULL) {
		peer = ap_peer_find_locked(sa);
	}
	if (peer == NULL) {
		peer = ap_peer_by_id(peer_id);
	}
	if (peer != NULL) {
		peer->peer_id = peer_id;
		peer->eapol_rx++;
		peer->last_ms = ap_now_ms();
	}
	lck_mtx_unlock(&ap_lock);
	if (ap_rsn_armed) {
		vayu_ap_rsn_eapol_rx(frame, hdr, eo, len);
	}
}

static int __unused
ap_tx_eapol_unused(uint32_t slot, const uint8_t *eapol, uint32_t len)
{
	uint8_t f[24 + LLC_LEN + 256];
	struct ap_peer *peer;
	uint8_t mac[6];
	uint8_t *p;
	int rc;

	if (!ap.up || ap_ops.tx80211 == NULL || len == 0 || len > 256) {
		return -1;
	}
	lck_mtx_lock(&ap_lock);
	peer = ap_peer_slot_locked(slot);
	if (peer == NULL) {
		lck_mtx_unlock(&ap_lock);
		return -1;
	}
	memcpy(mac, peer->mac, 6);
	peer->eapol_tx++;
	lck_mtx_unlock(&ap_lock);

	/* FromDS data frame to the client, EAPOL in the clear: no Protected bit, NO_ENCRYPT set */
	p = ap_mgmt_hdr(f, 0x08, mac);          /* addr1 = the client, addr2/3 = BSSID */
	f[1] = 0x02;
	p[0] = 0xaa;
	p[1] = 0xaa;
	p[2] = 0x03;
	p[3] = 0x00;
	p[4] = 0x00;
	p[5] = 0x00;
	p[6] = (uint8_t)(ETH_TYPE_EAPOL >> 8);
	p[7] = (uint8_t)ETH_TYPE_EAPOL;
	p += LLC_LEN;
	memcpy(p, eapol, len);
	p += len;
	rc = ap_ops.tx80211(f, (uint32_t)(p - f), true, VAYU_AP_VDEV);
	if (rc == 0) {
		ap.tx_frames++;
	} else if (rc != -2) {
		ap.tx_drop++;
	}
	return rc;
}

/* Ethernet -> native wifi for the AP vdev; da may be a group address (the peer is then unused) */
static int
ap_build_tx(const uint8_t *eth, uint32_t len, const uint8_t *da, bool protected_bit)
{
	uint8_t f[1600];
	uint32_t flen;

	if (len < ETH_HLEN || len - ETH_HLEN + 32 > sizeof(f)) {
		return -1;
	}
	memset(f, 0, 24);
	f[0] = 0x08;
	f[1] = (uint8_t)(0x02 | (protected_bit ? 0x40 : 0));    /* FromDS (+Protected) */
	ap_put_mac(f + 4, da);                                  /* A1 = DA */
	ap_put_mac(f + 10, ap.bssid);                           /* A2 = BSSID */
	ap_put_mac(f + 16, eth + 6);                            /* A3 = SA */
	f[24] = 0xaa;
	f[25] = 0xaa;
	f[26] = 0x03;
	f[27] = 0x00;
	f[28] = 0x00;
	f[29] = 0x00;
	f[30] = eth[12];
	f[31] = eth[13];
	memcpy(f + 32, eth + ETH_HLEN, len - ETH_HLEN);
	flen = len - ETH_HLEN + 32;
	return ap_ops.tx80211(f, flen, !protected_bit, VAYU_AP_VDEV);
}

int
vayu_ap_tx_eth(const uint8_t *eth, uint32_t len)
{
	struct ap_peer *peer;
	uint8_t da[6];
	bool auth;
	int rc;

	if (!ap.up || ap_ops.tx80211 == NULL || len < ETH_HLEN) {
		return -1;
	}
	memcpy(da, eth, 6);
	if (eth[12] == 0x88 && eth[13] == 0x8e) {
		return -1;              /* EAPOL belongs to s3; drop cleanly (never requeue as -2) */
	}
	if (ap_group(da)) {
		rc = ap_build_tx(eth, len, da, ap.rsn_len != 0);
	} else {
		lck_mtx_lock(&ap_lock);
		peer = ap_peer_find_locked(da);
		auth = peer != NULL && peer->state == AP_PEER_AUTHORIZED;
		if (auth) {
			peer->tx_frames++;
		}
		lck_mtx_unlock(&ap_lock);
		if (!auth) {
			ap.tx_drop++;
			return -1;      /* a unicast DA that is not an authorised client */
		}
		rc = ap_build_tx(eth, len, da, ap.rsn_len != 0);
	}
	if (rc == 0) {
		ap.tx_frames++;
	} else if (rc != -2) {
		ap.tx_drop++;
	}
	return rc;
}

int
vayu_ap_tx_intra_bss(const uint8_t *eth, uint32_t len, const uint8_t *dst)
{
	int rc = vayu_ap_tx_eth(eth, len);      /* dst is eth[0..5]; the parameter documents it */

	if (rc == 0) {
		ap.tx_intra++;
	}
	return rc;
}

/* A data MSDU from a client on vdev 1: native wifi, raw or already Ethernet. */
void
vayu_ap_rx_data(const uint8_t *f, uint32_t len, uint32_t decap, uint32_t hdr, uint32_t peer_id)
{
	static uint8_t eth[1600];
	const uint8_t *sa;
	uint32_t elen, h, etype;
	struct ap_peer *peer;
	struct vayu_ap_peer_info info;

	if (!ap.up || len < 16) {
		return;
	}
	if (decap == 2 || decap == 3) {
		if (len > sizeof(eth)) {
			ap.rx_drop_big++;
			return;
		}
		memcpy(eth, f, len);
		elen = len;
		sa = eth + 6;
	} else {
		/* f39 M08 Fix 1: rx_eapol_off() already added +6 (4-addr) & +2 (DECAP_RAW QoS) into hdr */
		h = vayu_f39_ap_rx_hdr_offset(f, len, decap, hdr, ap.f39_hotspot_fix);
		if (h == 0U) {
			return;
		}
		if (f[h] != 0xaa || f[h + 1] != 0xaa || f[h + 2] != 0x03 ||
		    f[h + 3] != 0x00 || f[h + 4] != 0x00 || f[h + 5] != 0x00) {
			return;         /* not LLC/SNAP */
		}
		if ((f[1] & 0x02U) != 0) {
			return;         /* FromDS on the AP's own vdev: it would loop */
		}
		sa = f + 10;            /* ToDS: addr2 is the source, addr3 the destination */
		if (len - h - LLC_LEN > sizeof(eth) - ETH_HLEN) {
			return;
		}
		memcpy(eth, f + 16, 6);
		memcpy(eth + 6, sa, 6);
		eth[12] = f[h + 6];
		eth[13] = f[h + 7];
		memcpy(eth + ETH_HLEN, f + h + LLC_LEN, len - h - LLC_LEN);
		elen = len - h - LLC_LEN + ETH_HLEN;
	}
	ap.rx_frames++;
	etype = (uint32_t)eth[12] << 8 | eth[13];
	if (etype == ETH_TYPE_EAPOL) {
		vayu_ap_eapol_rx_frame(eth, ETH_HLEN, ETH_HLEN, elen, peer_id);
		return;
	}
	if (!vayu_ap_peer_by_mac(eth + 6, &info) || !info.authorized) {
		ap.rx_noauth++;         /* non-EAPOL from an unauthorized (or unknown) peer: dropped */
		return;
	}
	lck_mtx_lock(&ap_lock);
	peer = ap_peer_find_locked(eth + 6);
	if (peer != NULL) {
		peer->last_ms = ap_now_ms();
		peer->rx_frames++;
		peer->peer_id = peer_id;
	}
	lck_mtx_unlock(&ap_lock);

	if (!ap_group(eth) && vayu_ap_peer_by_mac(eth, NULL)) {
		/* to another client of this BSS: forward directly, not through bridge100 */
		(void)vayu_ap_tx_intra_bss(eth, elen, eth);
		return;
	}
	vayu_net_ap_rx_eth(eth, elen, sa, true);        /* the stack, bridge100, pf */
	if (ap_group(eth)) {
		/* multicast/broadcast: to the stack above, and to every authorised client except
		 * the sender (802.11 does not echo a group frame to its sender) */
		for (uint32_t i = 0; i < VAYU_AP_PEERS; i++) {
			uint8_t mac[6];
			bool ok;

			lck_mtx_lock(&ap_lock);
			ok = ap_peers[i].used && ap_peers[i].state == AP_PEER_AUTHORIZED &&
			    !ap_same6(ap_peers[i].mac, eth + 6);
			if (ok) {
				memcpy(mac, ap_peers[i].mac, 6);
			}
			lck_mtx_unlock(&ap_lock);
			if (ok) {
				(void)ap_build_tx(eth, elen, mac, ap.rsn_len != 0);
			}
		}
	}
}

/* ---- init ------------------------------------------------------------------------------------- */

void
vayu_ap_reset(int (*log)(const char *format, ...) __printflike(1, 2))
{
	uint32_t v = 0;

	memset(&ap, 0, sizeof(ap));
	memset(ap_peers, 0, sizeof(ap_peers));
	memset(&ap_ops, 0, sizeof(ap_ops));
	ap_rsn_armed = false;
	ap.log = log != NULL ? log : printf;
	/* F41_09_AP_HOTSPOT_GATE: vayu_hotspot=1 / vayu_f39_net=1 / vayu_f41_conn=1 also arm ap1 unless vayu_wifi_ap=0 */
	{
		uint32_t f38 = 0, f39 = 0, f41 = 0, hs = 0, hf = 0;
		(void)PE_parse_boot_argn("vayu_f38", &f38, sizeof(f38));
		(void)PE_parse_boot_argn("vayu_f39_net", &f39, sizeof(f39));
		(void)PE_parse_boot_argn("vayu_f41_conn", &f41, sizeof(f41));
		(void)PE_parse_boot_argn("vayu_hotspot", &hs, sizeof(hs));
		hf = (f38 != 0 || f39 != 0 || f41 != 0 || hs != 0) ? 1u : 0u;
		(void)PE_parse_boot_argn("vayu_hotspot_fix", &hf, sizeof(hf));
		if (hf != 0 || hs != 0) v = 1;
	}
	PE_parse_boot_argn("vayu_wifi_ap", &v, sizeof(v));
	ap.on = v != 0;
	if (!ap.on) {
		return;
	}
	v = 0;
	PE_parse_boot_argn("vayu_wifi_ap_prb_host", &v, sizeof(v));
	ap.prb_host = v != 0;
	ap.idle_secs = AP_IDLE_SECS_DEFAULT;
	v = 0;
	if (PE_parse_boot_argn("vayu_wifi_ap_idle_secs", &v, sizeof(v))) {
		ap.idle_secs = v;
	}
	v = 0;
	PE_parse_boot_argn("vayu_wifi_ap_open", &v, sizeof(v));
	ap.open = v != 0;
	{
		uint32_t f38 = 0, f39 = 0, hf = 0;
		bool has_hf;
		PE_parse_boot_argn("vayu_f38", &f38, sizeof(f38));
		PE_parse_boot_argn("vayu_f39_net", &f39, sizeof(f39));
		has_hf = PE_parse_boot_argn("vayu_hotspot_fix", &hf, sizeof(hf));
		ap.f39_hotspot_fix = vayu_f39_resolve_flag(f38, f39, 0U, has_hf, hf) != 0U;
		if (ap.f39_hotspot_fix) {
			ap.log("vayu-wifi: AP: f39 hotspot_fix=1 (single-offset RX hdr + 0x41000000 mgmt compl)\n");
		}
	}
	ap.log("vayu-wifi: AP: on, %u peers, probe responses by the %s, idle %u s%s\n",
	    (unsigned)VAYU_AP_PEERS, ap.prb_host ? "host" : "firmware", ap.idle_secs,
	    ap.open ? ", forced open" : "");
}

void
vayu_ap_set_ops(const struct vayu_ap_ops *ops)
{
	if (ops != NULL) {
		ap_ops = *ops;
	}
}


bool
vayu_ap_is_up(void)
{
	return ap.on && ap.up;
}

const uint8_t *
vayu_ap_bssid(void)
{
	return ap.bssid;
}

/* Called by Part 1 once VDEV_UP was accepted. */
static void
ap_peers_up(const struct vayu_ap_cfg *cfg)
{
	if (!ap.on || cfg == NULL || cfg->ssid == NULL || cfg->ssid_len == 0 ||
	    cfg->ssid_len > VAYU_AP_SSID_MAX || cfg->bssid == NULL) {
		return;
	}
	memcpy(ap.bssid, cfg->bssid, 6);
	ap.ssid_len = cfg->ssid_len;
	memcpy(ap.ssid, cfg->ssid, cfg->ssid_len);
	ap.ssid[ap.ssid_len] = 0;
	ap.freq = cfg->freq;
	ap.chan = cfg->chan;
	ap.ht = cfg->ht;
	ap.rsn_len = 0;
	if (cfg->rsn_ie != NULL && cfg->rsn_ie_len != 0 && cfg->rsn_ie_len <= VAYU_AP_RSN_MAX &&
	    !ap.open) {
		memcpy(ap.rsn_ie, cfg->rsn_ie, cfg->rsn_ie_len);
		ap.rsn_len = cfg->rsn_ie_len;
	}
	ap.up = true;
	if (!vayu_net_ap_attach(cfg)) {
		ap.up = false;
		ap.log("vayu-wifi: AP: ERROR ap1 was not attached\n");
		return;
	}
	(void)vayu_net_ap_up();
	ap.log("vayu-wifi: AP: vdev %u up on channel %u, %s, %u peer slot(s)\n",
	    (unsigned)VAYU_AP_VDEV, cfg->chan, ap.rsn_len != 0 ? "WPA2-PSK/CCMP" : "open",
	    (unsigned)VAYU_AP_PEERS);
}

static void __unused
ap_peers_down(void)
{
	ap.up = false;
}

/* ================================================================================================
 * Unified Control-Plane Bridge: s1 (WMI AP vdev) + s2 (Peers/Mgmt/Data) + s3 (WPA2-PSK) + s4 (ap1)
 * ============================================================================================== */

extern bool HakiosWLANHostAPStart(const char *interface, const uint8_t *address);
extern void HakiosWLANHostAPStop(void);

static int
ap_rsn_tx_eapol_cb(const uint8_t *frame, uint32_t len, uint32_t vdev_id)
{
	if (ap_ops.tx80211 == NULL) {
		return -1;
	}
	return ap_ops.tx80211(frame, len, true, vdev_id);
}

static int
ap_rsn_deauth_cb(const uint8_t *sta, uint16_t reason)
{
	struct ap_peer *peer;

	if (sta == NULL) {
		return -1;
	}
	(void)ap_send_deauth(sta, reason);
	{
		uint8_t mac[6];
		memcpy(mac, sta, 6);
		ap_peer_teardown_mac(mac, true);
	}
	return 0;
}

void
vayu_ap_peer_authorized_mac(const uint8_t sta[6])
{
	struct ap_peer *peer;
	uint32_t slot = VAYU_AP_PEERS;

	if (sta == NULL) {
		return;
	}
	lck_mtx_lock(&ap_lock);
	peer = ap_peer_find_locked(sta);
	if (peer != NULL) {
		slot = ap_peer_slot(peer);
	}
	lck_mtx_unlock(&ap_lock);
	if (slot < VAYU_AP_PEERS) {
		uint8_t mac[6];
		memcpy(mac, sta, 6);
		ap_peer_authorize_slot(slot, mac);
		hakios_apple80211_ap_sta_event(true, mac);
	}
}

void
vayu_ap_set_scan_ops(const struct vayu_scan_ops *ops)
{
	struct vayu_ap_ops o;

	ap_scan_ops = ops;
	if (ops == NULL) {
		return;
	}
	memset(&o, 0, sizeof(o));
	o.log = ops->log;
	o.wmi_send = ops->wmi_send;
	o.tx80211 = vayu_scan_tx_frame_vdev;
	vayu_ap_set_ops(&o);
	if (ops->mac != NULL) {
		vayu_ap_vdev_derive_bssid(ops->mac, ap.bssid);
	}
}

bool
vayu_ap_enabled(void)
{
	return ap.on;
}

/* Called on HTC poll thread (from vayu_ap_poll) to bring vdev 1 + RSN + ap1 up. */
static int
ap_do_start_on_thread(const struct vayu_scan_ops *o, const struct vayu_ap_start_req *r)
{
	struct vayu_ap_vdev_cfg vcfg;
	struct vayu_ap_cfg pcfg;
	struct vayu_ap_rsn_ops rops;
	bool wpa2;
	int err;

	if (!ap.on || o == NULL || r == NULL || r->ssid_len == 0 || r->ssid_len > VAYU_AP_SSID_MAX) {
		return EINVAL;
	}
	if (ap.up) {
		/* Clean restart */
		ap_stop_peers();
		vayu_ap_rsn_stop();
		ap_rsn_armed = false;
		(void)vayu_ap_vdev_stop(o);
	}
	wpa2 = r->wpa2 && !ap.open;
	if (wpa2) {
		bool ok = false;
		if (r->pmk_valid) {
			ok = vayu_ap_rsn_set_pmk(r->pmk, sizeof(r->pmk));
		} else if (r->passphrase_len >= 8 && r->passphrase_len <= 63) {
			ok = vayu_ap_rsn_set_passphrase(r->passphrase, r->passphrase_len,
			    r->ssid, r->ssid_len);
		}
		if (!ok) {
			ap.log("vayu-wifi: AP: ERROR WPA2 key setup failed (pmk=%u pass_len=%u)\n",
			    r->pmk_valid ? 1 : 0, r->passphrase_len);
			return EINVAL;
		}
	}
	memset(&vcfg, 0, sizeof(vcfg));
	vcfg.ssid = r->ssid;
	vcfg.ssid_len = r->ssid_len;
	vcfg.channel = (uint16_t)((r->channel >= 1 && r->channel <= 14) ? r->channel : 6);
	vcfg.bcn_interval = VAYU_AP_BCN_INTERVAL;
	vcfg.dtim_period = VAYU_AP_DTIM_PERIOD;
	vcfg.hidden = r->hidden;
	if (wpa2) {
		vcfg.rsn_ie = vayu_ap_rsn_ie_wpa2_psk_ccmp;
		vcfg.rsn_ie_len = sizeof(vayu_ap_rsn_ie_wpa2_psk_ccmp);
	}
	err = vayu_ap_vdev_start(o, &vcfg);
	if (err != 0) {
		ap.log("vayu-wifi: AP: ERROR vayu_ap_vdev_start failed: %d\n", err);
		vayu_ap_rsn_forget();
		return err;
	}
	memset(&pcfg, 0, sizeof(pcfg));
	pcfg.ssid = r->ssid;
	pcfg.ssid_len = r->ssid_len;
	pcfg.bssid = vayu_ap_vdev_bssid();
	pcfg.rsn_ie = vcfg.rsn_ie;
	pcfg.rsn_ie_len = vcfg.rsn_ie_len;
	pcfg.freq = vayu_ap_vdev_freq();
	pcfg.chan = vcfg.channel;
	pcfg.ht = true;
	ap_peers_up(&pcfg);
	if (!ap.up) {
		(void)vayu_ap_vdev_stop(o);
		vayu_ap_rsn_forget();
		return EIO;
	}
	if (wpa2) {
		memset(&rops, 0, sizeof(rops));
		rops.log = o->log;
		rops.wmi_send = o->wmi_send;
		rops.tx_eapol = ap_rsn_tx_eapol_cb;
		rops.deauth = ap_rsn_deauth_cb;
		rops.on_authorized = vayu_ap_peer_authorized_mac;
		rops.bssid = vayu_ap_vdev_bssid();
		rops.vdev_id = VAYU_AP_VDEV;
		rops.rsn_ie = vayu_ap_rsn_ie_wpa2_psk_ccmp;
		rops.rsn_ie_len = sizeof(vayu_ap_rsn_ie_wpa2_psk_ccmp);
		if (vayu_ap_rsn_start(&rops) != 0) {
			ap.log("vayu-wifi: AP: ERROR vayu_ap_rsn_start failed (GTK install)\n");
			ap_stop_peers();
			(void)vayu_ap_vdev_stop(o);
			vayu_ap_rsn_forget();
			return EIO;
		}
		ap_rsn_armed = true;
	} else {
		ap_rsn_armed = false;
	}
	return 0;
}

static void
ap_do_stop_on_thread(const struct vayu_scan_ops *o)
{
	ap_stop_peers();
	if (ap_rsn_armed) {
		vayu_ap_rsn_stop();
		ap_rsn_armed = false;
	}
	if (o != NULL && vayu_ap_vdev_is_up()) {
		(void)vayu_ap_vdev_stop(o);
	}
	vayu_net_ap_down();
}

void
vayu_ap_poll(const struct vayu_scan_ops *o)
{
	uint32_t kind = 0;
	struct vayu_ap_start_req sreq;

	if (!ap.on) {
		return;
	}
	lck_mtx_lock(&ap_req_lock);
	kind = ap_req.kind;
	if (kind == 1) {
		sreq = ap_req.start;
		memset_s(&ap_req.start, sizeof(ap_req.start), 0, sizeof(ap_req.start));
	}
	ap_req.kind = 0;
	lck_mtx_unlock(&ap_req_lock);

	if (kind == 1) {
		int rc = ap_do_start_on_thread(o, &sreq);
		memset_s(&sreq, sizeof(sreq), 0, sizeof(sreq));
		lck_mtx_lock(&ap_req_lock);
		ap_req.result = rc;
		ap_req.done = true;
		lck_mtx_unlock(&ap_req_lock);
		thread_wakeup((event_t)&ap_req);
	} else if (kind == 2) {
		ap_do_stop_on_thread(o);
		lck_mtx_lock(&ap_req_lock);
		ap_req.result = 0;
		ap_req.done = true;
		lck_mtx_unlock(&ap_req_lock);
		thread_wakeup((event_t)&ap_req);
	}

	if (ap.up) {
		ap_poll_peers();
		if (ap_rsn_armed) {
			vayu_ap_rsn_tick();
		}
	}
}

void
vayu_ap_stop(const struct vayu_scan_ops *o)
{
	if (!ap.on) {
		return;
	}
	ap_do_stop_on_thread(o);
	vayu_ap_vdev_summary();
	if (ap_rsn_armed) {
		vayu_ap_rsn_summary();
	}
}

/* ---- Control-plane API (callable from Apple80211 ioctl / sysctl threads) ---------------------- */

int
vayu_ap_iface_create(uint8_t out_bssid[6])
{
	struct vayu_ap_cfg cfg;
	uint8_t mac[6];

	if (!ap.on) {
		return EOPNOTSUPP;
	}
	if (ap.bssid[0] == 0 && ap.bssid[1] == 0 && ap.bssid[2] == 0 &&
	    ap_scan_ops != NULL && ap_scan_ops->mac != NULL) {
		vayu_ap_vdev_derive_bssid(ap_scan_ops->mac, ap.bssid);
	}
	memcpy(mac, ap.bssid, 6);
	if (mac[0] == 0 && mac[1] == 0 && mac[2] == 0) {
		/* Fallback locally administered MAC before radio MAC arrives */
		mac[0] = 0x02; mac[1] = 0xaa; mac[2] = 0xbb;
		mac[3] = 0xcc; mac[4] = 0xdd; mac[5] = 0x01;
		memcpy(ap.bssid, mac, 6);
	}
	memset(&cfg, 0, sizeof(cfg));
	cfg.bssid = mac;
	if (!HakiosWLANHostAPStart("ap1", mac)) {
		return ENODEV;
	}
	if (!vayu_net_ap_attach(&cfg)) {
		HakiosWLANHostAPStop();
		return ENOMEM;
	}
	if (out_bssid != NULL) {
		memcpy(out_bssid, mac, 6);
	}
	return 0;
}

void
vayu_ap_iface_delete(void)
{
	if (!ap.on) {
		return;
	}
	(void)vayu_ap_request_stop();
	vayu_net_ap_down();
	vayu_net_ap_detach();
	HakiosWLANHostAPStop();
}

int
vayu_ap_request_start(const struct vayu_ap_start_req *req)
{
	uint64_t deadline;
	int rc;

	if (!ap.on || req == NULL || req->ssid_len == 0 || req->ssid_len > VAYU_AP_SSID_MAX) {
		return EINVAL;
	}
	if (ap_scan_ops == NULL) {
		return EBUSY;
	}
	/* Ensure ap1 + IO80211 service exist before bringing the vdev up. */
	{
		int create_err = vayu_ap_iface_create(NULL);
		if (create_err != 0) {
			return create_err;
		}
	}

	lck_mtx_lock(&ap_req_lock);
	ap_req.start = *req;
	ap_req.done = false;
	ap_req.result = ETIMEDOUT;
	ap_req.kind = 1;
	lck_mtx_unlock(&ap_req_lock);

	clock_interval_to_deadline(3000, NSEC_PER_MSEC, &deadline);
	lck_mtx_lock(&ap_req_lock);
	while (!ap_req.done) {
		wait_result_t wr = lck_mtx_sleep_deadline(&ap_req_lock, LCK_SLEEP_DEFAULT,
		    (event_t)&ap_req, THREAD_ABORTSAFE, deadline);
		if (wr == THREAD_TIMED_OUT || wr == THREAD_INTERRUPTED) {
			break;
		}
	}
	rc = ap_req.done ? ap_req.result : ETIMEDOUT;
	lck_mtx_unlock(&ap_req_lock);
	return rc;
}

int
vayu_ap_request_stop(void)
{
	uint64_t deadline;
	int rc;

	if (!ap.on) {
		return 0;
	}
	if (!ap.up && !vayu_ap_vdev_is_up()) {
		return 0;
	}
	lck_mtx_lock(&ap_req_lock);
	ap_req.done = false;
	ap_req.result = 0;
	ap_req.kind = 2;
	lck_mtx_unlock(&ap_req_lock);

	clock_interval_to_deadline(2000, NSEC_PER_MSEC, &deadline);
	lck_mtx_lock(&ap_req_lock);
	while (!ap_req.done) {
		wait_result_t wr = lck_mtx_sleep_deadline(&ap_req_lock, LCK_SLEEP_DEFAULT,
		    (event_t)&ap_req, THREAD_ABORTSAFE, deadline);
		if (wr == THREAD_TIMED_OUT || wr == THREAD_INTERRUPTED) {
			break;
		}
	}
	rc = ap_req.done ? ap_req.result : ETIMEDOUT;
	lck_mtx_unlock(&ap_req_lock);
	return rc;
}

void
vayu_ap_get_status(struct vayu_ap_status *out)
{
	if (out == NULL) {
		return;
	}
	memset(out, 0, sizeof(*out));
	lck_mtx_lock(&ap_lock);
	out->enabled = ap.on;
	out->up = ap.up;
	out->ssid_len = ap.ssid_len;
	if (ap.ssid_len <= sizeof(out->ssid)) {
		memcpy(out->ssid, ap.ssid, ap.ssid_len);
	}
	memcpy(out->bssid, ap.bssid, 6);
	out->chan = ap.chan;
	out->freq = ap.freq;
	for (uint32_t i = 0; i < VAYU_AP_PEERS; i++) {
		if (ap_peers[i].used && ap_peers[i].state == AP_PEER_AUTHORIZED) {
			memcpy(out->client_macs[out->client_count++], ap_peers[i].mac, 6);
		}
	}
	lck_mtx_unlock(&ap_lock);
}
