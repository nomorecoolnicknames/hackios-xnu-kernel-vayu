/*
 * vayu_mac13_f42_logic.h — Pure C11 zero-float host-testable kernel logic for
 * F42-08 macOS 13.4 Real Aqua Desktop Handover, VFS MNT_UNION getdirentries64
 * EOF Fix, 64B Render-Target Row Alignment, Apple USB 05ac:12a8 Quiesce Reset,
 * and Cmdline Integrity (POCO X3 Pro / vayu / SM8150).
 *
 * ZERO DualSense / gamepad code. ZERO secrets. Strictly opt-in default=0.
 */

#ifndef VAYU_MAC13_F42_LOGIC_H
#define VAYU_MAC13_F42_LOGIC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* ============================================================================
 * 1. VFS MNT_UNION getdirentries_common() / getdirentries64() EOF Fix
 *
 * Root cause in mac-f12/tree/bsd/vfs/vfs_syscalls.c:10375-10483:
 *   When init's macos_bt_jobs() (macos_root.h:492) mounts a 1-file bindfs with
 *   MNT_UNION over /System/Library/LaunchDaemons (which already holds
 *   aqua-final/LaunchDaemons), macOS launchd calls getdirentries64() with an
 *   extended buffer (>= GETDIRENTRIES64_EXTENDED_BUFSIZE).
 *   On call #1, the upper layer returns com.apple.bluetoothd.plist and sets
 *   *eofflag = 1. Unlike getdirentriesattr() (:10718-10720), getdirentries_common()
 *   never cleared *eofflag = 0 for MNT_UNION mounts when entries were returned,
 *   so getdirentries64() emitted GETDIRENTRIES64_EOF immediately and libSystem
 *   readdir() closed the directory without ever issuing call #2 to trigger
 *   lookup_traverse_union() into aqua-final/LaunchDaemons!
 *   WindowServer, launchservicesd, loginwindow, coreservicesd were all hidden.
 * ============================================================================ */

#define VAYU_UNION_MAX_LAYERS 8u
#define VAYU_UNION_MAX_NAMES  64u

typedef struct {
	bool     is_union;
	uint32_t entry_count;
	const char *entries[VAYU_UNION_MAX_NAMES];
} vayu_union_layer_t;

typedef struct {
	uint32_t layer_count;          /* 0 = top (most recent mount), layer_count-1 = bottom */
	vayu_union_layer_t layers[VAYU_UNION_MAX_LAYERS];
	uint32_t cur_layer;
	uint32_t cur_offset;
	bool     fix_enabled;          /* opt-in vayu_union_eof_fix=1 / vayu_mac_f42=1 (default 0) */
	uint64_t stat_eof_clears;
	uint64_t stat_traversals;
} vayu_union_dir_ctx_t;

typedef struct {
	uint32_t returned_count;
	const char *returned[VAYU_UNION_MAX_NAMES];
	bool     eof_flag;             /* GETDIRENTRIES64_EOF delivered to libSystem readdir() */
} vayu_union_readdir_res_t;

static inline bool
vayu_union_eof_precedence(bool has_f42, uint32_t f42_val, bool has_fix, uint32_t fix_val)
{
	bool enabled = false;

	if (has_f42 && f42_val != 0u) {
		enabled = true;
	}
	if (has_fix) {
		enabled = (fix_val != 0u);
	}
	return enabled;
}

/*
 * Exact model of one getdirentries64() syscall over a stacked mount directory
 * (`vfs_syscalls.c:10355-10483`). `max_per_call` models buffer capacity in entries.
 */
static inline void
vayu_union_getdirentries64_step(vayu_union_dir_ctx_t *ctx, uint32_t max_per_call,
    vayu_union_readdir_res_t *out)
{
	int eofflag = 0;

	memset(out, 0, sizeof(*out));
	if (ctx == NULL || max_per_call == 0u || ctx->cur_layer >= ctx->layer_count) {
		out->eof_flag = true;
		return;
	}
	if (max_per_call > VAYU_UNION_MAX_NAMES) {
		max_per_call = VAYU_UNION_MAX_NAMES;
	}

unionread:
	{
		const vayu_union_layer_t *L = &ctx->layers[ctx->cur_layer];
		uint32_t got = 0u;

		while (ctx->cur_offset < L->entry_count && got < max_per_call) {
			out->returned[got++] = L->entries[ctx->cur_offset++];
		}
		out->returned_count = got;
		/* Underlying FS sets *eofflag = 1 once cur_offset reaches entry_count,
		 * and leaves *eofflag unchanged (0 if cleared, or stale 1 if NOT cleared!). */
		if (ctx->cur_offset >= L->entry_count) {
			eofflag = 1;
		}

		if (L->is_union) {
			if (got == 0u) {
				/* bufsize == uio_resid(auio): lookup_traverse_union() */
				if (ctx->cur_layer + 1u < ctx->layer_count) {
					ctx->cur_layer++;
					ctx->cur_offset = 0u;
					if (ctx->fix_enabled) {
						eofflag = 0; /* prevent stale EOF leaking to lower layer */
						ctx->stat_traversals++;
					}
					goto unionread;
				}
			} else if (ctx->fix_enabled && eofflag != 0) {
				/* Mirror getdirentriesattr() (:10718-10720): clear EOF on upper layer */
				eofflag = 0;
				ctx->stat_eof_clears++;
			}
		}
	}

	out->eof_flag = (eofflag != 0);
}

/* ============================================================================
 * 2. 64-Byte Row Stride Alignment & Display Mode Audit (MiniIOSurface + A6xx)
 *
 * Verified against mac-f12/tree:
 *   - iokit/Kernel/MiniIOSurface.cpp:82,767,809 (MINISURF_ROW_ALIGN = 64)
 *   - iokit/Kernel/hakios.gpu.cpp:1064-1094 (gpuSurfaceWords)
 *   - iokit/Kernel/MiniIOMobileFramebuffer.cpp:1103,1154-1215,1448-1476
 * ============================================================================ */

#define VAYU_MINISURF_ROW_ALIGN 64u
#define VAYU_PANEL_W_PX         1080u
#define VAYU_PANEL_H_PX         2400u
#define VAYU_PANEL_VTOTAL       2465u
#define VAYU_PANEL_W_MM         70u
#define VAYU_PANEL_H_MM         154u
#define VAYU_PANEL_HZ           120u

static inline uint32_t
vayu_align_up_u32(uint32_t value, uint32_t align)
{
	if (align == 0u) {
		return value;
	}
	return (uint32_t)(((uint64_t)value + (uint64_t)(align - 1u)) / (uint64_t)align * (uint64_t)align);
}

static inline uint32_t
vayu_fb_row_align64(uint32_t width_px, uint32_t bpe)
{
	uint64_t raw = (uint64_t)width_px * (uint64_t)bpe;
	if (raw > 0x7fffffffULL) {
		return 0u;
	}
	return vayu_align_up_u32((uint32_t)raw, VAYU_MINISURF_ROW_ALIGN);
}

typedef enum {
	VAYU_GPU_SURF_OK_RT      = 0,  /* 64B-aligned: valid both as texture AND A6xx RB_MRT render target */
	VAYU_GPU_SURF_OK_TEXONLY = 1,  /* 4B-aligned, non-64B: valid texture, NOT GMEM bin-writeback RT */
	VAYU_GPU_SURF_ERR_WORD   = -1, /* bytesPerRow==0 or not 4B-aligned or offset not 4B-aligned */
	VAYU_GPU_SURF_ERR_BOUNDS = -2, /* bytesPerRow < width*bpe or offset+rows > allocSize */
} vayu_gpu_surf_status_t;

static inline vayu_gpu_surf_status_t
vayu_gpu_surface_check(uint32_t width, uint32_t height, uint32_t bpe,
    uint32_t bytes_per_row, uint32_t offset, uint32_t alloc_size)
{
	uint64_t needed;

	if (bytes_per_row == 0u || (bytes_per_row & 3u) != 0u || (offset & 3u) != 0u) {
		return VAYU_GPU_SURF_ERR_WORD;
	}
	if (bpe != 0u && (uint64_t)bytes_per_row < (uint64_t)width * (uint64_t)bpe) {
		return VAYU_GPU_SURF_ERR_BOUNDS;
	}
	needed = (uint64_t)offset + (uint64_t)bytes_per_row * (uint64_t)height;
	if (needed > (uint64_t)alloc_size) {
		return VAYU_GPU_SURF_ERR_BOUNDS;
	}
	if ((bytes_per_row & 63u) != 0u) {
		return VAYU_GPU_SURF_OK_TEXONLY;
	}
	return VAYU_GPU_SURF_OK_RT;
}

typedef struct {
	uint32_t width_px;
	uint32_t height_px;
	uint32_t raw_panel_rowbytes;
	uint32_t auto_iosurface_rowbytes;
	uint32_t vtotal;
	uint32_t max_horiz_cm;
	uint32_t max_vert_cm;
	uint32_t dpi_x;
	uint32_t dpi_y;
	uint32_t refresh_hz;
	uint32_t refresh_inv32;
	bool     has_display_attrs_cm;
	bool     has_iomfb_display_refresh;
	bool     surface_fence_only;
} vayu_mac13_display_cfg_t;

static inline void
vayu_mac13_compute_display_cfg(bool panel_native, bool display_fix, bool fb_rf,
    bool surface_fence_only, vayu_mac13_display_cfg_t *out)
{
	memset(out, 0, sizeof(*out));
	out->width_px = panel_native ? VAYU_PANEL_W_PX : VAYU_PANEL_H_PX;
	out->height_px = panel_native ? VAYU_PANEL_H_PX : VAYU_PANEL_W_PX;
	out->raw_panel_rowbytes = out->width_px * 4u;
	out->auto_iosurface_rowbytes = vayu_fb_row_align64(out->width_px, 4u);
	out->vtotal = (display_fix && panel_native) ? VAYU_PANEL_VTOTAL : out->height_px;
	out->max_horiz_cm = display_fix ? ((VAYU_PANEL_W_MM + 5u) / 10u) : 0u;
	out->max_vert_cm = display_fix ? ((VAYU_PANEL_H_MM + 5u) / 10u) : 0u;
	/* dotsPerInch(px, mm) = (px * 254 + mm * 5) / (mm * 10) -> 392 / 396 */
	out->dpi_x = display_fix ? ((VAYU_PANEL_W_PX * 254u + VAYU_PANEL_W_MM * 5u) / (VAYU_PANEL_W_MM * 10u)) : 458u;
	out->dpi_y = display_fix ? ((VAYU_PANEL_H_PX * 254u + VAYU_PANEL_H_MM * 5u) / (VAYU_PANEL_H_MM * 10u)) : 458u;
	out->refresh_hz = VAYU_PANEL_HZ;
	out->refresh_inv32 = fb_rf ? (uint32_t)((1ULL << 32) / VAYU_PANEL_HZ) : 0u;
	out->has_display_attrs_cm = display_fix;
	out->has_iomfb_display_refresh = fb_rf;
	out->surface_fence_only = surface_fence_only;
}

/* ============================================================================
 * 3. Apple USB 05ac:12a8 USBMux Quiesce-Soft Reset State Machine
 *
 * Fixes gap in mac-f12/tree/bsd/dev/vayu_usbnet_ecm.c:2233 where
 * vayu_usbnet_ecm_quiesce_soft() omitted vayu_usbnet_mux_reset() (present in
 * i16-f12:2528), leaving mux_configured stale across usb_recovery_poll() CSFTRST.
 * ============================================================================ */

typedef struct {
	bool     mux_wanted;
	bool     apple_vid;
	bool     txfifo3_ok;
	bool     ep_rsc_ok;
	bool     ecm_configured;
	bool     mux_configured;
	uint32_t mux_resets;
} vayu_usb_quiesce_state_t;

static inline bool
vayu_usb_mux_fifo_ok(const vayu_usb_quiesce_state_t *st)
{
	return st->mux_wanted && st->ep_rsc_ok && st->txfifo3_ok;
}

static inline uint16_t
vayu_usb_active_vid(const vayu_usb_quiesce_state_t *st)
{
	return st->apple_vid ? 0x05acu : 0x18d1u;
}

static inline uint16_t
vayu_usb_active_pid(const vayu_usb_quiesce_state_t *st)
{
	return st->apple_vid ? 0x12a8u : 0xd00eu;
}

static inline void
vayu_usb_quiesce_soft(vayu_usb_quiesce_state_t *st, bool with_f42_fix)
{
	st->ecm_configured = false;
	if (with_f42_fix && st->mux_wanted) {
		st->mux_configured = false;
		st->mux_resets++;
	}
}

/* ============================================================================
 * 4. macOS 13.4 F42 Cmdline Validator (hard cap < 4095, safety cap <= 3950)
 * ============================================================================ */

#define VAYU_CMDLINE_LOADER_PREFIX_EST 355u
#define VAYU_CMDLINE_HARD_LIMIT        4095u
#define VAYU_CMDLINE_SAFE_LIMIT        3950u

typedef struct {
	size_t   payload_len;
	size_t   total_with_prefix;
	uint32_t token_count;
	uint32_t duplicate_keys;
	bool     within_hard_limit;
	bool     within_safe_limit;
	bool     has_required_f42_tokens;
	bool     has_forbidden_tokens;
} vayu_cmdline_audit_t;

static inline bool
vayu_cmdline_has_exact_token(const char *cmdline, const char *tok)
{
	size_t tlen = strlen(tok);
	const char *p = cmdline;

	if (cmdline == NULL || tok == NULL || tlen == 0u) {
		return false;
	}
	while (*p != '\0') {
		while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
			p++;
		}
		if (*p == '\0') {
			break;
		}
		const char *start = p;
		while (*p != '\0' && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') {
			p++;
		}
		size_t wlen = (size_t)(p - start);
		if (wlen == tlen && memcmp(start, tok, tlen) == 0) {
			return true;
		}
	}
	return false;
}

static inline bool
vayu_cmdline_audit(const char *cmdline, vayu_cmdline_audit_t *out)
{
	static const char *const required[] = {
		"gpu=1",
		"vayu_gpu=1",
		"macos_gpu=1",
		"macos_gpu_hw=1",
		"macos_accel_device=1",
		"macos_profile=aqua-final",
		"macos_panel_native=1",
		"macos_display_fix=1",
		"fb_rf=1",
		"fb_surface_fence_only=1",
		"qtn_proc=1",
		"fb_swap_fence_ms=2000",
		"macos_hid=1",
		"macos_hid_rot=270",
		"macos_hid_shmem=2",
		"macos_touch_ux=1",
		"vayu_mac_trackpad=1",
		"macos_ufs=1",
		"macos_ufs_cow=1",
		"macos_root=ufs_macos_sys",
		"macos_data=ufs_macos_data",
		"macos_bt_hci=2",
		"macos_bt_dt=1",
		"macos_bt_kc=1",
		"bcb_reboot=1",
		"vayu_usb_mux=1",
		"vayu_usb_apple_vid=1",
		"vayu_union_eof_fix=1",
		"vayu_mac_f42=1",
	};
	static const char *const forbidden[] = {
		"dualsense",
		"gamepad",
		"054c",
		"0ce6",
		"psk=",
		"pmk=",
		"iccid=",
		"imsi=",
	};
	const char *keys[256];
	size_t key_lens[256];
	uint32_t nkeys = 0u;
	const char *p;

	memset(out, 0, sizeof(*out));
	if (cmdline == NULL) {
		return false;
	}
	out->payload_len = strlen(cmdline);
	while (out->payload_len > 0u &&
	    (cmdline[out->payload_len - 1u] == '\n' || cmdline[out->payload_len - 1u] == '\r' ||
	    cmdline[out->payload_len - 1u] == ' ')) {
		out->payload_len--;
	}
	out->total_with_prefix = out->payload_len + VAYU_CMDLINE_LOADER_PREFIX_EST;
	out->within_hard_limit = (out->total_with_prefix < VAYU_CMDLINE_HARD_LIMIT);
	out->within_safe_limit = (out->total_with_prefix <= VAYU_CMDLINE_SAFE_LIMIT);

	p = cmdline;
	while (*p != '\0') {
		while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
			p++;
		}
		if (*p == '\0') {
			break;
		}
		const char *start = p;
		while (*p != '\0' && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') {
			p++;
		}
		size_t wlen = (size_t)(p - start);
		const char *eq = (const char *)memchr(start, '=', wlen);
		size_t klen = eq ? (size_t)(eq - start) : wlen;
		out->token_count++;

		for (uint32_t i = 0u; i < nkeys; i++) {
			if (key_lens[i] == klen && memcmp(keys[i], start, klen) == 0) {
				out->duplicate_keys++;
				break;
			}
		}
		if (nkeys < 256u) {
			keys[nkeys] = start;
			key_lens[nkeys] = klen;
			nkeys++;
		}
	}

	out->has_required_f42_tokens = true;
	for (size_t i = 0u; i < sizeof(required) / sizeof(required[0]); i++) {
		if (!vayu_cmdline_has_exact_token(cmdline, required[i])) {
			out->has_required_f42_tokens = false;
			break;
		}
	}

	out->has_forbidden_tokens = false;
	for (size_t i = 0u; i < sizeof(forbidden) / sizeof(forbidden[0]); i++) {
		if (strstr(cmdline, forbidden[i]) != NULL) {
			out->has_forbidden_tokens = true;
			break;
		}
	}

	return out->within_hard_limit && out->within_safe_limit &&
	    out->duplicate_keys == 0u && out->has_required_f42_tokens && !out->has_forbidden_tokens;
}

#endif /* VAYU_MAC13_F42_LOGIC_H */
