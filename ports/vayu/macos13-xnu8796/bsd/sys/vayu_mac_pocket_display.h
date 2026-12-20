/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * vayu_mac_pocket_display.h -- Safe Read-Only SM8150 DP Alt-Mode Probe,
 * Virtual External Display Presets (non-zero mm DPI guard), AirPlay/RAOP
 * mDNS Record Formatter, and f40 Opt-In Boot-Arg Resolver for macOS 13.4
 * "Pocket MacBook" on POCO X3 Pro (vayu, SM8150).
 *
 * CRITICAL SM8150 SAFETY:
 *   - Reading unclocked MMIO at 0x088e8000 (usb_1_qmpphy) or 0x0ae90000
 *     (mdss_dp) causes an asynchronous SError / hard hang on SM8150.
 *   - POCO X3 Pro (vayu) routes ONLY USB 2.0 HS to its Type-C receptacle
 *     (no SuperSpeed / DP Alt-Mode lanes wired on PCB: board_wired == 0).
 *   - Therefore vayu_dp_probe_safe() MUST check BOTH:
 *       1) cfg->board_wired == 1, AND
 *       2) DISPCC/GCC CBCR CLK_OFF bit 31 == 0 (clock active)
 *     BEFORE invoking any read-only MMIO callback. Otherwise it executes
 *     ZERO MMIO reads and returns a clean read-only diagnostic report.
 *
 * Pure C11, zero floats, zero secrets, strictly opt-in behind default-off
 * boot-args:
 *   - vayu_dp_altmode=1     (default 0)
 *   - vayu_mac_airplay=1    (default 0)
 *   - vayu_mac_trackpad=1   (default 0)
 *   - vayu_usb_mux=1        (default 0)
 */
#ifndef _VAYU_MAC_POCKET_DISPLAY_H_
#define _VAYU_MAC_POCKET_DISPLAY_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifndef KERNEL /* F41_08_MAC13_KERNEL_STDIO */
#include <stdio.h>
#endif
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ================================================================================================
 * 1. SM8150 DP Alt-Mode Safe Read-Only Probe (`vayu_dp_altmode=1`, default 0)
 * ================================================================================================ */

#define VAYU_SM8150_USB1_QMPPHY_PHYS    0x088e8000ULL   /* usb_1_qmpphy (NEVER read unclocked!) */
#define VAYU_SM8150_MDSS_DP_PHYS        0x0ae90000ULL   /* mdss_dp controller (NEVER read unclocked!) */
#define VAYU_DP_REG_HW_VERSION          0x0000u         /* 0x0ae90000 + 0x00 */
#define VAYU_DP_REG_HPD_INT_STATUS      0x0200u         /* 0x0ae90000 + 0x200 */

/* SM8150 DISPCC / GCC CBCR clock-off status bit: 1 = clock OFF (unsafe), 0 = clock ON */
#define VAYU_CBCR_CLK_OFF_BIT           (1u << 31)

/* Linux drivers/gpu/drm/msm/dp/dp_reg.h: DP_HPD_INT_STATUS bitfields */
#define VAYU_DP_HPD_PLUG_INT            (1u << 0)
#define VAYU_DP_HPD_IRQ_INT             (1u << 1)
#define VAYU_DP_HPD_REPLUG_INT          (1u << 2)
#define VAYU_DP_HPD_UNPLUG_INT          (1u << 3)
#define VAYU_DP_HPD_STATE_SHIFT         29u
#define VAYU_DP_HPD_STATE_MASK          0x7u
#define VAYU_DP_HPD_STATE_CONNECTED     2u

typedef uint32_t (*vayu_dp_mmio_rd32_fn)(void *ctx, uint64_t phys_addr);

typedef struct {
	bool                 enabled;           /* boot-arg vayu_dp_altmode=1 (default false) */
	uint8_t              board_wired;       /* 0 on POCO X3 Pro vayu (USB 2.0 HS only); 1 on DP-wired board */
	uint8_t              clk_off_bit;       /* explicit CLK_OFF override (1 = clock off, 0 = inspect CBCRs) */
	uint32_t             dispcc_dp_cbcr;    /* DISPCC DP CBCR register value (bit 31 = CLK_OFF) */
	uint32_t             gcc_qmp_cbcr;      /* GCC USB3/QMP PHY CBCR register value (bit 31 = CLK_OFF) */
	vayu_dp_mmio_rd32_fn mmio_read32;       /* read-only MMIO callback; NEVER called unless wired && clocked */
	void                *mmio_ctx;
} vayu_dp_probe_cfg_t;

typedef struct {
	uint8_t  enabled;
	uint8_t  hw_present;        /* 1 on SM8150 (mdss_dp silicon exists on die) */
	uint8_t  board_wired;       /* 0 on vayu (USB 2.0 HS only), 1 if DP lanes wired */
	uint8_t  clocked;           /* 1 iff board_wired==1 && DISPCC/GCC CLK_OFF==0 */
	uint8_t  probed;            /* 1 iff safe read-only MMIO reads executed */
	uint8_t  hpd;               /* 1 iff sink connected */
	uint8_t  hpd_state;         /* raw DP_HPD_INT_STATUS[31:29] */
	uint8_t  hpd_irq;           /* DP_HPD_INT_STATUS bit 1 */
	uint8_t  hpd_replug;        /* DP_HPD_INT_STATUS bit 2 */
	uint8_t  hpd_unplug;        /* DP_HPD_INT_STATUS bit 3 */
	uint32_t mmio_reads;        /* exact count of MMIO reads executed (0 when unsafe!) */
	uint32_t hw_version_raw;
	uint32_t hpd_status_raw;
	uint32_t ver_major;
	uint32_t ver_minor;
	uint32_t ver_step;
	char     diag[192];
} vayu_dp_probe_result_t;

static inline void
vayu_dp_probe_safe(const vayu_dp_probe_cfg_t *cfg, vayu_dp_probe_result_t *res)
{
	if (res == NULL) {
		return;
	}
	memset(res, 0, sizeof(*res));

	if (cfg == NULL || !cfg->enabled) {
		snprintf(res->diag, sizeof(res->diag),
		    "dp-altmode: disabled (vayu_dp_altmode=0); 0 MMIO reads");
		return;
	}

	res->enabled = 1u;
	res->hw_present = 1u;   /* SM8150 SoC contains mdss_dp + usb_1_qmpphy silicon */
	res->board_wired = (cfg->board_wired == 1u) ? 1u : 0u;

	bool dispcc_off = (cfg->dispcc_dp_cbcr & VAYU_CBCR_CLK_OFF_BIT) != 0u;
	bool gcc_off    = (cfg->gcc_qmp_cbcr & VAYU_CBCR_CLK_OFF_BIT) != 0u;
	bool clk_off    = (cfg->clk_off_bit != 0u) || dispcc_off || gcc_off;

	/* STRICT SM8150 SError GUARD: check board_wired AND CLK_OFF==0 BEFORE any MMIO read! */
	if (res->board_wired == 0u) {
		res->clocked = 0u;
		res->hpd = 0u;
		res->mmio_reads = 0u;
		snprintf(res->diag, sizeof(res->diag),
		    "dp-altmode: hw_present=1 board_wired=0 clocked=0 hpd=0 "
		    "(vayu Type-C is USB 2.0 HS only; MMIO skipped safely)");
		return;
	}

	if (clk_off) {
		res->clocked = 0u;
		res->hpd = 0u;
		res->mmio_reads = 0u;
		snprintf(res->diag, sizeof(res->diag),
		    "dp-altmode: hw_present=1 board_wired=1 clocked=0 hpd=0 "
		    "(DISPCC/GCC CLK_OFF=1; unclocked MMIO blocked safely)");
		return;
	}

	if (cfg->mmio_read32 == NULL) {
		res->clocked = 1u;
		res->hpd = 0u;
		res->mmio_reads = 0u;
		snprintf(res->diag, sizeof(res->diag),
		    "dp-altmode: hw_present=1 board_wired=1 clocked=1 hpd=0 (no MMIO reader bound)");
		return;
	}

	/* Safe read-only MMIO probe (strictly 2 reads, ZERO writes) */
	uint32_t ver = cfg->mmio_read32(cfg->mmio_ctx, VAYU_SM8150_MDSS_DP_PHYS + VAYU_DP_REG_HW_VERSION);
	uint32_t hpd_reg = cfg->mmio_read32(cfg->mmio_ctx, VAYU_SM8150_MDSS_DP_PHYS + VAYU_DP_REG_HPD_INT_STATUS);

	res->clocked = 1u;
	res->probed = 1u;
	res->mmio_reads = 2u;
	res->hw_version_raw = ver;
	res->hpd_status_raw = hpd_reg;
	res->ver_major = (ver >> 28) & 0xfu;
	res->ver_minor = (ver >> 16) & 0xfffu;
	res->ver_step  = ver & 0xffffu;

	res->hpd_state  = (uint8_t)((hpd_reg >> VAYU_DP_HPD_STATE_SHIFT) & VAYU_DP_HPD_STATE_MASK);
	res->hpd_irq    = (hpd_reg & VAYU_DP_HPD_IRQ_INT) ? 1u : 0u;
	res->hpd_replug = (hpd_reg & VAYU_DP_HPD_REPLUG_INT) ? 1u : 0u;
	res->hpd_unplug = (hpd_reg & VAYU_DP_HPD_UNPLUG_INT) ? 1u : 0u;

	bool plug_int = (hpd_reg & VAYU_DP_HPD_PLUG_INT) != 0u;
	res->hpd = (res->hpd_state == VAYU_DP_HPD_STATE_CONNECTED ||
	            (plug_int && res->hpd_unplug == 0u)) ? 1u : 0u;

	snprintf(res->diag, sizeof(res->diag),
	    "dp-altmode: hw_present=1 board_wired=1 clocked=1 ver=%u.%u.%u hpd=%u state=%u raw=0x%08x",
	    res->ver_major, res->ver_minor, res->ver_step, res->hpd, res->hpd_state, res->hpd_status_raw);
}

/* ================================================================================================
 * 2. Virtual External Display Presets (non-zero mm dimensions prevent ControlCenter INT_MAX DPI)
 * ================================================================================================ */

typedef enum {
	VAYU_DISP_PRESET_720P        = 0,   /* 1280x720@60  (1x),  300x170 mm */
	VAYU_DISP_PRESET_1080P       = 1,   /* 1920x1080@60 (1x),  300x170 mm */
	VAYU_DISP_PRESET_1600X720_2X = 2,   /* 1600x720@60  (2x),  155x70 mm  */
	VAYU_DISP_PRESET_1200X540_2X = 3,   /* 1200x540@60  (2x),  155x70 mm (native 2400x1080 HiDPI) */
	VAYU_DISP_PRESET_COUNT       = 4,
} vayu_display_preset_id_t;

typedef struct {
	const char *name;
	uint32_t    logical_w;
	uint32_t    logical_h;
	uint32_t    scale;          /* 1 = standard, 2 = Retina HiDPI 2x */
	uint32_t    backing_w;      /* logical_w * scale */
	uint32_t    backing_h;      /* logical_h * scale */
	uint32_t    refresh_hz;
	uint32_t    width_mm;       /* MUST be > 0 (prevents ControlCenter INT_MAX DPI bug) */
	uint32_t    height_mm;      /* MUST be > 0 */
	bool        hidpi;
} vayu_display_preset_t;

static inline const vayu_display_preset_t *
vayu_display_get_preset(vayu_display_preset_id_t id)
{
	static const vayu_display_preset_t kPresets[VAYU_DISP_PRESET_COUNT] = {
		{
			.name = "1280x720@60",
			.logical_w = 1280u, .logical_h = 720u,
			.scale = 1u, .backing_w = 1280u, .backing_h = 720u,
			.refresh_hz = 60u,
			.width_mm = 300u, .height_mm = 170u,
			.hidpi = false,
		},
		{
			.name = "1920x1080@60",
			.logical_w = 1920u, .logical_h = 1080u,
			.scale = 1u, .backing_w = 1920u, .backing_h = 1080u,
			.refresh_hz = 60u,
			.width_mm = 300u, .height_mm = 170u,
			.hidpi = false,
		},
		{
			.name = "1600x720@60-HiDPI2x",
			.logical_w = 1600u, .logical_h = 720u,
			.scale = 2u, .backing_w = 3200u, .backing_h = 1440u,
			.refresh_hz = 60u,
			.width_mm = 155u, .height_mm = 70u,
			.hidpi = true,
		},
		{
			.name = "1200x540@2x",
			.logical_w = 1200u, .logical_h = 540u,
			.scale = 2u, .backing_w = 2400u, .backing_h = 1080u,
			.refresh_hz = 60u,
			.width_mm = 155u, .height_mm = 70u,
			.hidpi = true,
		},
	};
	if ((uint32_t)id >= (uint32_t)VAYU_DISP_PRESET_COUNT) {
		return NULL;
	}
	return &kPresets[id];
}

/*
 * Compute rounded integer DPI (pixels per 25.4 mm) safely without floats or div-by-zero.
 * Returns false if width_mm == 0 or height_mm == 0 (the exact condition that triggers
 * macOS ControlCenter / CoreDisplay INT_MAX DPI traps).
 */
static inline bool
vayu_display_compute_dpi(const vayu_display_preset_t *p, uint32_t *dpi_x_out, uint32_t *dpi_y_out)
{
	if (p == NULL || p->width_mm == 0u || p->height_mm == 0u ||
	    p->backing_w == 0u || p->backing_h == 0u) {
		return false;
	}
	uint64_t dx = ((uint64_t)p->backing_w * 254ULL + (uint64_t)p->width_mm * 5ULL) /
	              ((uint64_t)p->width_mm * 10ULL);
	uint64_t dy = ((uint64_t)p->backing_h * 254ULL + (uint64_t)p->height_mm * 5ULL) /
	              ((uint64_t)p->height_mm * 10ULL);
	if (dx == 0u || dy == 0u || dx > 2000u || dy > 2000u) {
		return false;
	}
	if (dpi_x_out != NULL) *dpi_x_out = (uint32_t)dx;
	if (dpi_y_out != NULL) *dpi_y_out = (uint32_t)dy;
	return true;
}

static inline bool
vayu_display_preset_valid(const vayu_display_preset_t *p)
{
	uint32_t dx = 0u, dy = 0u;
	if (p == NULL || p->name == NULL || p->name[0] == '\0') {
		return false;
	}
	if (p->logical_w == 0u || p->logical_h == 0u || p->scale < 1u || p->scale > 2u) {
		return false;
	}
	if (p->backing_w != p->logical_w * p->scale || p->backing_h != p->logical_h * p->scale) {
		return false;
	}
	if (p->refresh_hz < 30u || p->refresh_hz > 120u) {
		return false;
	}
	if (p->width_mm == 0u || p->height_mm == 0u) {
		return false;
	}
	if (!vayu_display_compute_dpi(p, &dx, &dy)) {
		return false;
	}
	return dx >= 50u && dx <= 800u && dy >= 50u && dy <= 800u;
}

/* ================================================================================================
 * 3. AirPlay / RAOP mDNS Record Formatter (`vayu_mac_airplay=1`, default 0)
 * ================================================================================================ */

#define VAYU_AIRPLAY_SERVICE            "_airplay._tcp"
#define VAYU_AIRPLAY_PORT               7000u
#define VAYU_RAOP_SERVICE               "_raop._tcp"
#define VAYU_RAOP_PORT                  5000u

typedef struct {
	bool        enabled;            /* boot-arg vayu_mac_airplay=1 (default false) */
	const char *friendly_name;      /* default "Pocket MacBook (vayu)" */
	const char *model;              /* default "MacBookPro18,1" */
	uint8_t     mac[6];             /* non-secret locally-administered MAC */
	uint16_t    airplay_port;       /* default 7000 */
	uint16_t    raop_port;          /* default 5000 */
} vayu_airplay_cfg_t;

static inline void
vayu_airplay_default_cfg(vayu_airplay_cfg_t *cfg)
{
	if (cfg == NULL) {
		return;
	}
	memset(cfg, 0, sizeof(*cfg));
	cfg->enabled = false;           /* strictly opt-in behind vayu_mac_airplay=1 */
	cfg->friendly_name = "Pocket-MacBook-vayu";
	cfg->model = "MacBookPro18,1";
	/* Synthetic locally-administered MAC (no hardware secret) */
	cfg->mac[0] = 0x02u; cfg->mac[1] = 0xa0u; cfg->mac[2] = 0xb0u;
	cfg->mac[3] = 0xc0u; cfg->mac[4] = 0xd0u; cfg->mac[5] = 0x02u;
	cfg->airplay_port = VAYU_AIRPLAY_PORT;
	cfg->raop_port = VAYU_RAOP_PORT;
}

static inline void
vayu_airplay_format_mac_colon(const uint8_t mac[6], char out[18])
{
	snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X",
	    mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

static inline void
vayu_airplay_format_mac_compact(const uint8_t mac[6], char out[13])
{
	snprintf(out, 13, "%02X%02X%02X%02X%02X%02X",
	    mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

/* Format `_airplay._tcp` (:7000) mDNS registration record. Returns 0 when disabled or on error. */
static inline size_t
vayu_airplay_format_mdns_airplay(const vayu_airplay_cfg_t *cfg, char *buf, size_t cap)
{
	if (cfg == NULL || !cfg->enabled || buf == NULL || cap == 0u) {
		if (buf != NULL && cap > 0u) buf[0] = '\0';
		return 0u;
	}
	char mac_str[18];
	vayu_airplay_format_mac_colon(cfg->mac, mac_str);
	const char *name = (cfg->friendly_name != NULL && cfg->friendly_name[0] != '\0')
	    ? cfg->friendly_name : "Pocket-MacBook-vayu";
	const char *model = (cfg->model != NULL && cfg->model[0] != '\0')
	    ? cfg->model : "MacBookPro18,1";
	uint16_t port = cfg->airplay_port ? cfg->airplay_port : VAYU_AIRPLAY_PORT;

	int n = snprintf(buf, cap,
	    "service=%s port=%u name=%s "
	    "txt=[deviceid=%s features=0x5A7FFFF7,0x1E flags=0x4 model=%s "
	    "pi=2e388006-13ba-4041-9a67-25dd4a43d536 srcvers=220.68 vv=2]",
	    VAYU_AIRPLAY_SERVICE, (unsigned)port, name, mac_str, model);
	if (n < 0 || (size_t)n >= cap) {
		buf[0] = '\0';
		return 0u;
	}
	return (size_t)n;
}

/* Format `_raop._tcp` (:5000) mDNS registration record. Returns 0 when disabled or on error. */
static inline size_t
vayu_airplay_format_mdns_raop(const vayu_airplay_cfg_t *cfg, char *buf, size_t cap)
{
	if (cfg == NULL || !cfg->enabled || buf == NULL || cap == 0u) {
		if (buf != NULL && cap > 0u) buf[0] = '\0';
		return 0u;
	}
	char mac_hex[13];
	vayu_airplay_format_mac_compact(cfg->mac, mac_hex);
	const char *name = (cfg->friendly_name != NULL && cfg->friendly_name[0] != '\0')
	    ? cfg->friendly_name : "Pocket-MacBook-vayu";
	const char *model = (cfg->model != NULL && cfg->model[0] != '\0')
	    ? cfg->model : "MacBookPro18,1";
	uint16_t port = cfg->raop_port ? cfg->raop_port : VAYU_RAOP_PORT;

	int n = snprintf(buf, cap,
	    "service=%s port=%u name=%s@%s "
	    "txt=[am=%s ch=2 cn=0,1,2,3 da=true et=0,3,5 md=0,1,2 pw=false "
	    "sf=0x4 sr=44100 ss=16 tp=UDP vn=65537 vs=220.68]",
	    VAYU_RAOP_SERVICE, (unsigned)port, mac_hex, name, model);
	if (n < 0 || (size_t)n >= cap) {
		buf[0] = '\0';
		return 0u;
	}
	return (size_t)n;
}

/* Append one RFC 6763 length-prefixed TXT string to a wire buffer. */
static inline bool
vayu_mdns_txt_append(uint8_t *wire, size_t cap, size_t *pos, const char *kv)
{
	if (wire == NULL || pos == NULL || kv == NULL) {
		return false;
	}
	size_t len = strlen(kv);
	if (len == 0u || len > 255u || *pos + 1u + len > cap) {
		return false;
	}
	wire[*pos] = (uint8_t)len;
	memcpy(wire + *pos + 1u, kv, len);
	*pos += 1u + len;
	return true;
}

/* Build RFC 6763 wire TXT payload for `_airplay._tcp` (returns 0 if disabled or buffer too small). */
static inline size_t
vayu_airplay_build_wire_txt(const vayu_airplay_cfg_t *cfg, uint8_t *wire, size_t cap)
{
	if (cfg == NULL || !cfg->enabled || wire == NULL || cap == 0u) {
		return 0u;
	}
	char mac_str[18];
	char kv_dev[32];
	char kv_model[64];
	const char *model = (cfg->model != NULL && cfg->model[0] != '\0')
	    ? cfg->model : "MacBookPro18,1";

	vayu_airplay_format_mac_colon(cfg->mac, mac_str);
	snprintf(kv_dev, sizeof(kv_dev), "deviceid=%s", mac_str);
	snprintf(kv_model, sizeof(kv_model), "model=%s", model);

	size_t pos = 0u;
	if (!vayu_mdns_txt_append(wire, cap, &pos, kv_dev) ||
	    !vayu_mdns_txt_append(wire, cap, &pos, "features=0x5A7FFFF7,0x1E") ||
	    !vayu_mdns_txt_append(wire, cap, &pos, "flags=0x4") ||
	    !vayu_mdns_txt_append(wire, cap, &pos, kv_model) ||
	    !vayu_mdns_txt_append(wire, cap, &pos, "srcvers=220.68") ||
	    !vayu_mdns_txt_append(wire, cap, &pos, "vv=2")) {
		return 0u;
	}
	return pos;
}

/* ================================================================================================
 * 4. Round f40 Opt-In Boot-Arg Resolver (all 4 features strictly default 0)
 * ================================================================================================ */

typedef struct {
	uint32_t usb_mux;           /* vayu_usb_mux=1 */
	uint32_t usb_apple_vid;     /* vayu_usb_apple_vid=1 */
	uint32_t mac_trackpad;      /* vayu_mac_trackpad=1 */
	uint32_t trackpad_natural;  /* vayu_mac_trackpad_natural=1 (default 1 when trackpad enabled) */
	uint32_t dp_altmode;        /* vayu_dp_altmode=1 */
	uint32_t mac_airplay;       /* vayu_mac_airplay=1 */
} vayu_mac_f40_cfg_t;

static inline bool
vayu_f40_parse_u32(const char *bootargs, const char *key, uint32_t *out)
{
	if (bootargs == NULL || key == NULL || key[0] == '\0' || out == NULL) {
		return false;
	}
	size_t klen = strlen(key);
	bool found = false;
	uint32_t val = 0u;
	const char *p = bootargs;

	while (*p != '\0') {
		while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
			p++;
		}
		if (*p == '\0') {
			break;
		}
		const char *tok = p;
		while (*p != '\0' && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') {
			p++;
		}
		size_t tlen = (size_t)(p - tok);
		if (tlen > klen + 1u && memcmp(tok, key, klen) == 0 && tok[klen] == '=') {
			const char *v = tok + klen + 1u;
			size_t vlen = tlen - (klen + 1u);
			uint64_t acc = 0u;
			bool ok = (vlen > 0u);
			for (size_t i = 0u; i < vlen; i++) {
				if (v[i] < '0' || v[i] > '9') {
					ok = false;
					break;
				}
				acc = acc * 10u + (uint64_t)(v[i] - '0');
				if (acc > 0xffffffffULL) acc = 0xffffffffULL;
			}
			if (ok) {
				val = (uint32_t)acc;
				found = true;
			}
		}
	}
	if (found) {
		*out = val;
	}
	return found;
}

static inline void
vayu_mac_f40_resolve(const char *bootargs, vayu_mac_f40_cfg_t *cfg)
{
	uint32_t v = 0u;

	if (cfg == NULL) {
		return;
	}
	memset(cfg, 0, sizeof(*cfg));
	cfg->trackpad_natural = 1u;

	if (vayu_f40_parse_u32(bootargs, "vayu_usb_mux", &v)) {
		cfg->usb_mux = (v == 1u) ? 1u : 0u;
	}
	if (vayu_f40_parse_u32(bootargs, "vayu_usb_apple_vid", &v)) {
		cfg->usb_apple_vid = (v == 1u) ? 1u : 0u;
	}
	if (vayu_f40_parse_u32(bootargs, "vayu_mac_trackpad", &v)) {
		cfg->mac_trackpad = (v != 0u) ? 1u : 0u;
	}
	if (vayu_f40_parse_u32(bootargs, "vayu_mac_trackpad_natural", &v)) {
		cfg->trackpad_natural = (v != 0u) ? 1u : 0u;
	}
	if (vayu_f40_parse_u32(bootargs, "vayu_dp_altmode", &v)) {
		cfg->dp_altmode = (v != 0u) ? 1u : 0u;
	}
	if (vayu_f40_parse_u32(bootargs, "vayu_mac_airplay", &v)) {
		cfg->mac_airplay = (v != 0u) ? 1u : 0u;
	}
}

#ifdef __cplusplus
}
#endif

#endif /* _VAYU_MAC_POCKET_DISPLAY_H_ */
