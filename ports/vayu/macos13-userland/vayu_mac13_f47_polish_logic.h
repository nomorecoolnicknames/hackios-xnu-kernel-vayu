/*
 * vayu_mac13_f47_polish_logic.h -- Pure freestanding C11/C++17 shared logic for
 * Round F47-08 macOS 13.4 Polish on POCO X3 Pro (vayu, SM8150):
 *   1. ControlCenter 5.65 s restart-loop guard & LaunchAgent plist validator
 *      (opt-in behind `macos_f47_polish=1`, default 0; preserves SystemUIServer & Dock).
 *   2. Standards-compliant JPEG APP1 EXIF 2.31 writer (Make="Apple"/"POCO",
 *      Model="vayu HakiOS", Orientation=1, Flash tag 0x9209 fired/off, DateTime,
 *      DateTimeOriginal, ExifVersion="0231", ColorSpace=sRGB).
 *   3. Widened fixed-point Q8.8 AWB gain clamp ([0.5x, 3.0x] = [128, 768] under
 *      `macos_f47_polish=1` vs legacy [0.75x, 2.0x] = [192, 512]).
 *   4. CMIO DAL (`HakiosCamera.plugin`) `'420v'` BT.601 / Rec.709 colorimetry policy.
 *   5. macOS 13.4 AirDrop LaunchAgent (`sharingd`/`rapportd`) opt-in gate & slot bound guard
 *      (strictly < 16,383 x 4K blocks so HKLAYOUT at sda35@3686399 is never touched).
 *
 * Design invariants:
 *   - Pure freestanding C11/C++17: only <stdbool.h>, <stddef.h>, <stdint.h> (zero libc/floats).
 *   - Compiles cleanly under GCC & Clang `-std=c11 -Wall -Wextra -Werror -Wpedantic`,
 *     XNU kernel C/C++, libmini (`init.c` / `macos_root.h`), and macOS 13.4 userland.
 *   - Strictly opt-in behind `macos_f47_polish=1` (default 0 = zero behavior change).
 *   - Zero external controller code, zero secrets.
 */
#ifndef VAYU_MAC13_F47_POLISH_LOGIC_H
#define VAYU_MAC13_F47_POLISH_LOGIC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- 0. Slot geometry constants (strictly < HKLAYOUT at sda35@3686399) ----------------------- */

#define VAYU_F47_SLOT_BLOCK_BYTES             4096ULL
#define VAYU_F47_SLOT_MACOS_LBA               3670016ULL
#define VAYU_F47_SLOT_MACOS_MAX_PAYLOAD_BLKS  16382ULL  /* payload strictly < 16383 */
#define VAYU_F47_SLOT_MACOS_MAX_TOTAL_BLKS    16383ULL  /* 1 header + 16382 payload */
#define VAYU_F47_HKLAYOUT_LBA                 3686399ULL

static inline bool
vayu_f47_slot_blocks_valid(uint64_t slot_bytes, uint64_t *out_total_blks,
    uint64_t *out_payload_blks, uint64_t *out_last_lba)
{
	if (slot_bytes < VAYU_F47_SLOT_BLOCK_BYTES * 2ULL) {
		return false;
	}
	if ((slot_bytes % VAYU_F47_SLOT_BLOCK_BYTES) != 0ULL) {
		return false;
	}
	uint64_t total_blks = slot_bytes / VAYU_F47_SLOT_BLOCK_BYTES;
	uint64_t payload_blks = total_blks - 1ULL;
	uint64_t last_lba = VAYU_F47_SLOT_MACOS_LBA + total_blks - 1ULL;

	if (out_total_blks != NULL) {
		*out_total_blks = total_blks;
	}
	if (out_payload_blks != NULL) {
		*out_payload_blks = payload_blks;
	}
	if (out_last_lba != NULL) {
		*out_last_lba = last_lba;
	}
	return (payload_blks <= VAYU_F47_SLOT_MACOS_MAX_PAYLOAD_BLKS) &&
	       (total_blks <= VAYU_F47_SLOT_MACOS_MAX_TOTAL_BLKS) &&
	       (last_lba < VAYU_F47_HKLAYOUT_LBA);
}

/* ---- 1. Freestanding string & whole-token boot-arg helpers ----------------------------------- */

static inline size_t
vayu_f47_strlen(const char *s)
{
	size_t n = 0u;
	if (s == NULL) {
		return 0u;
	}
	while (s[n] != '\0') {
		n++;
	}
	return n;
}

static inline bool
vayu_f47_memeq(const char *a, const char *b, size_t n)
{
	for (size_t i = 0u; i < n; i++) {
		if (a[i] != b[i]) {
			return false;
		}
	}
	return true;
}

static inline bool
vayu_f47_contains(const char *hay, size_t hay_len, const char *needle)
{
	if (hay == NULL || needle == NULL) {
		return false;
	}
	size_t nlen = vayu_f47_strlen(needle);
	if (nlen == 0u) {
		return true;
	}
	if (hay_len < nlen) {
		return false;
	}
	for (size_t i = 0u; i + nlen <= hay_len; i++) {
		if (vayu_f47_memeq(hay + i, needle, nlen)) {
			return true;
		}
	}
	return false;
}

/*
 * Whole-token boot-arg unsigned 32-bit parser (last occurrence wins).
 * Bare `name` (without `=`) parses as value 1; `name=NNN` parses strict decimal uint32.
 */
static inline bool
vayu_f47_bootarg_u32(const char *bootargs, const char *name, uint32_t *out)
{
	if (bootargs == NULL || name == NULL || name[0] == '\0') {
		return false;
	}
	size_t nlen = vayu_f47_strlen(name);
	const char *p = bootargs;
	bool found = false;
	uint32_t val = 0u;

	while (*p != '\0') {
		while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
			p++;
		}
		if (*p == '\0') {
			break;
		}
		const char *tok = p;
		while (*p != '\0' && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') {
			p++;
		}
		size_t tlen = (size_t)(p - tok);
		if (tlen == nlen && vayu_f47_memeq(tok, name, nlen)) {
			val = 1u;
			found = true;
			continue;
		}
		if (tlen <= nlen + 1u || tok[nlen] != '=' || !vayu_f47_memeq(tok, name, nlen)) {
			continue;
		}
		const char *vp = tok + nlen + 1u;
		size_t vlen = tlen - nlen - 1u;
		if (vlen == 0u || vlen > 10u) {
			continue;
		}
		uint64_t acc = 0u;
		bool ok = true;
		for (size_t i = 0u; i < vlen; i++) {
			if (vp[i] < '0' || vp[i] > '9') {
				ok = false;
				break;
			}
			acc = acc * 10u + (uint64_t)(vp[i] - '0');
			if (acc > 0xffffffffULL) {
				ok = false;
				break;
			}
		}
		if (ok) {
			val = (uint32_t)acc;
			found = true;
		}
	}
	if (found && out != NULL) {
		*out = val;
	}
	return found;
}

/* Master F47-08 opt-in level: 0 = OFF (default), 1 = standard polish, >= 2 = strict quiet CC. */
static inline uint32_t
vayu_f47_polish_level(const char *bootargs)
{
	uint32_t v = 0u;
	if (!vayu_f47_bootarg_u32(bootargs, "macos_f47_polish", &v)) {
		return 0u;
	}
	return v;
}

static inline bool
vayu_f47_polish_enabled(const char *bootargs)
{
	return vayu_f47_polish_level(bootargs) != 0u;
}

/* AirDrop LaunchAgents (`sharingd` + `rapportd`) overlay gate (opt-in on both flags). */
static inline bool
vayu_f47_airdrop_launchagents_enabled(const char *bootargs)
{
	uint32_t ad = 0u;
	if (!vayu_f47_polish_enabled(bootargs)) {
		return false;
	}
	return vayu_f47_bootarg_u32(bootargs, "vayu_mac_airdrop", &ad) && (ad != 0u);
}

/* ---- 2. ControlCenter 5.65 s Restart-Loop Guard & Plist Validator ---------------------------- */

#define VAYU_F47_CC_THROTTLE_MIN_SEC      60u
#define VAYU_F47_CC_THROTTLE_DEFAULT_SEC  300u

enum vayu_f47_cc_mode {
	VAYU_F47_CC_STOCK     = 0, /* macos_f47_polish=0: stock plist untouched */
	VAYU_F47_CC_THROTTLED = 1, /* macos_f47_polish=1: ThrottleInterval=300, no KeepAlive, no auto-term */
	VAYU_F47_CC_DISABLED  = 2, /* macos_f47_polish>=2: Disabled=true (SystemUIServer & Dock untouched) */
};

static inline enum vayu_f47_cc_mode
vayu_f47_cc_select_mode(const char *bootargs)
{
	uint32_t lvl = vayu_f47_polish_level(bootargs);
	if (lvl == 0u) {
		return VAYU_F47_CC_STOCK;
	}
	if (lvl == 1u) {
		return VAYU_F47_CC_THROTTLED;
	}
	return VAYU_F47_CC_DISABLED;
}

static inline bool
vayu_f47_cc_should_overlay(const char *bootargs, bool overlay_dir_exists)
{
	return overlay_dir_exists && (vayu_f47_cc_select_mode(bootargs) != VAYU_F47_CC_STOCK);
}

/* Parse `<key>ThrottleInterval</key>` integer value from an XML plist buffer. */
static inline bool
vayu_f47_plist_extract_throttle(const char *xml, size_t xml_len, uint32_t *out_sec)
{
	static const char kKey[] = "<key>ThrottleInterval</key>";
	static const char kIntOpen[] = "<integer>";
	static const char kIntClose[] = "</integer>";
	size_t klen = sizeof(kKey) - 1u;
	size_t olen = sizeof(kIntOpen) - 1u;
	size_t clen = sizeof(kIntClose) - 1u;

	if (xml == NULL || xml_len < klen + olen + clen) {
		return false;
	}
	for (size_t i = 0u; i + klen <= xml_len; i++) {
		if (!vayu_f47_memeq(xml + i, kKey, klen)) {
			continue;
		}
		size_t j = i + klen;
		while (j < xml_len && (xml[j] == ' ' || xml[j] == '\t' || xml[j] == '\n' || xml[j] == '\r')) {
			j++;
		}
		if (j + olen > xml_len || !vayu_f47_memeq(xml + j, kIntOpen, olen)) {
			return false;
		}
		j += olen;
		uint64_t acc = 0u;
		size_t digits = 0u;
		while (j < xml_len && xml[j] >= '0' && xml[j] <= '9') {
			acc = acc * 10u + (uint64_t)(xml[j] - '0');
			if (acc > 0xffffffffULL) {
				return false;
			}
			digits++;
			j++;
		}
		if (digits == 0u || j + clen > xml_len || !vayu_f47_memeq(xml + j, kIntClose, clen)) {
			return false;
		}
		if (out_sec != NULL) {
			*out_sec = (uint32_t)acc;
		}
		return true;
	}
	return false;
}

/*
 * Validate an F47-08 ControlCenter LaunchAgent plist XML document.
 * Guarantees:
 *   - Targets ONLY `com.apple.controlcenter` (never Dock or SystemUIServer).
 *   - No `<key>KeepAlive</key>` (breaks immediate respawn-on-exit loop).
 *   - No `GameController` `LaunchEvents` trigger.
 *   - `ThrottleInterval >= 60` s (default 300 s, far above 5.5 s ControlCenter init duration).
 *   - In `VAYU_F47_CC_THROTTLED`: keeps `MachServices`, disables AppKit automatic termination
 *     (`-NSDisableAutomaticTermination` + `YES`), and does NOT set `<key>Disabled</key>`.
 *   - In `VAYU_F47_CC_DISABLED`: explicitly sets `<key>Disabled</key>` + `<true/>`.
 */
static inline bool
vayu_f47_cc_validate_plist(const char *xml, size_t xml_len, enum vayu_f47_cc_mode mode)
{
	if (xml == NULL || xml_len == 0u || mode == VAYU_F47_CC_STOCK) {
		return false;
	}
	if (!vayu_f47_contains(xml, xml_len, "<string>com.apple.controlcenter</string>")) {
		return false;
	}
	if (!vayu_f47_contains(xml, xml_len,
	    "/System/Library/CoreServices/ControlCenter.app/Contents/MacOS/ControlCenter")) {
		return false;
	}
	/* Must NEVER affect Dock or SystemUIServer */
	if (vayu_f47_contains(xml, xml_len, "com.apple.Dock") ||
	    vayu_f47_contains(xml, xml_len, "com.apple.SystemUIServer")) {
		return false;
	}
	/* Must NOT retain KeepAlive or GameController LaunchEvents */
	if (vayu_f47_contains(xml, xml_len, "<key>KeepAlive</key>") ||
	    vayu_f47_contains(xml, xml_len, "GameController")) {
		return false;
	}
	uint32_t throttle = 0u;
	if (!vayu_f47_plist_extract_throttle(xml, xml_len, &throttle) ||
	    throttle < VAYU_F47_CC_THROTTLE_MIN_SEC) {
		return false;
	}
	if (mode == VAYU_F47_CC_THROTTLED) {
		if (vayu_f47_contains(xml, xml_len, "<key>Disabled</key>")) {
			return false;
		}
		if (!vayu_f47_contains(xml, xml_len, "<key>MachServices</key>") ||
		    !vayu_f47_contains(xml, xml_len, "-NSDisableAutomaticTermination")) {
			return false;
		}
		return true;
	}
	if (mode == VAYU_F47_CC_DISABLED) {
		return vayu_f47_contains(xml, xml_len, "<key>Disabled</key>") &&
		       vayu_f47_contains(xml, xml_len, "<true/>");
	}
	return false;
}

/* ---- 3. Wider Q8.8 Fixed-Point AWB Gain Clamp ([0.5x, 3.0x] vs legacy [0.75x, 2.0x]) --------- */

#define VAYU_F47_AWB_Q8_ONE          256u
#define VAYU_F47_AWB_LEGACY_MIN_Q8   192u  /* 0.75 * 256 */
#define VAYU_F47_AWB_LEGACY_MAX_Q8   512u  /* 2.00 * 256 */
#define VAYU_F47_AWB_WIDE_MIN_Q8     128u  /* 0.50 * 256 */
#define VAYU_F47_AWB_WIDE_MAX_Q8     768u  /* 3.00 * 256 */

static inline uint32_t
vayu_f47_awb_clamp_q8(uint64_t raw_q8, bool wide_mode)
{
	uint64_t lo = wide_mode ? (uint64_t)VAYU_F47_AWB_WIDE_MIN_Q8 : (uint64_t)VAYU_F47_AWB_LEGACY_MIN_Q8;
	uint64_t hi = wide_mode ? (uint64_t)VAYU_F47_AWB_WIDE_MAX_Q8 : (uint64_t)VAYU_F47_AWB_LEGACY_MAX_Q8;
	if (raw_q8 < lo) {
		return (uint32_t)lo;
	}
	if (raw_q8 > hi) {
		return (uint32_t)hi;
	}
	return (uint32_t)raw_q8;
}

/*
 * Bounded gray-world AWB gain in Q8.8 fixed point for a red or blue channel relative to green.
 * Safe against zero samples, dark frames, and uint64 multiplication overflow.
 */
static inline uint32_t
vayu_f47_awb_compute_gain_q8(uint64_t sum_g, uint64_t sum_ch, uint64_t samples, bool wide_mode)
{
	if (samples == 0u || sum_g <= samples * 4u || sum_ch <= samples * 2u) {
		return VAYU_F47_AWB_Q8_ONE;
	}
	uint64_t ratio;
	if (sum_g > (UINT64_MAX / 256u)) {
		ratio = (sum_g / sum_ch) * 256u;
	} else {
		ratio = (sum_g * 256u) / sum_ch;
	}
	return vayu_f47_awb_clamp_q8(ratio, wide_mode);
}

/* ---- 4. Minimal Valid JPEG APP1 EXIF 2.31 Writer (Big-Endian TIFF "MM\0*") ------------------- */

#define VAYU_F47_EXIF_FLASH_FIRED      0x0009u /* EXIF 2.31: Flash fired, compulsory flash mode */
#define VAYU_F47_EXIF_FLASH_OFF        0x0010u /* EXIF 2.31: Flash did not fire, compulsory suppression */
#define VAYU_F47_EXIF_ORIENTATION_NORM 1u      /* EXIF 2.31: Top-left (normal upright) */
#define VAYU_F47_EXIF_MAX_APP1_BYTES   512u

typedef struct {
	const char *make;        /* Default "POCO" (or "Apple") */
	const char *model;       /* Default "vayu HakiOS" */
	const char *datetime;    /* "YYYY:MM:DD HH:MM:SS" (19 chars), fallback if NULL/invalid */
	uint16_t    orientation; /* 1..8 (0 defaults to 1) */
	bool        flash_fired; /* true -> 0x0009, false -> 0x0010 */
} vayu_f47_exif_info_t;

static inline bool
vayu_f47_is_digit(char c)
{
	return (c >= '0' && c <= '9');
}

/* Validate strict EXIF 2.31 ASCII DateTime format: "YYYY:MM:DD HH:MM:SS" (19 chars). */
static inline bool
vayu_f47_exif_datetime_valid(const char *dt)
{
	if (dt == NULL || vayu_f47_strlen(dt) != 19u) {
		return false;
	}
	return vayu_f47_is_digit(dt[0]) && vayu_f47_is_digit(dt[1]) &&
	       vayu_f47_is_digit(dt[2]) && vayu_f47_is_digit(dt[3]) &&
	       dt[4] == ':' &&
	       vayu_f47_is_digit(dt[5]) && vayu_f47_is_digit(dt[6]) &&
	       dt[7] == ':' &&
	       vayu_f47_is_digit(dt[8]) && vayu_f47_is_digit(dt[9]) &&
	       dt[10] == ' ' &&
	       vayu_f47_is_digit(dt[11]) && vayu_f47_is_digit(dt[12]) &&
	       dt[13] == ':' &&
	       vayu_f47_is_digit(dt[14]) && vayu_f47_is_digit(dt[15]) &&
	       dt[16] == ':' &&
	       vayu_f47_is_digit(dt[17]) && vayu_f47_is_digit(dt[18]);
}

static inline void
vayu_f47_put_be16(uint8_t *dst, uint16_t v)
{
	dst[0] = (uint8_t)((v >> 8) & 0xffu);
	dst[1] = (uint8_t)(v & 0xffu);
}

static inline void
vayu_f47_put_be32(uint8_t *dst, uint32_t v)
{
	dst[0] = (uint8_t)((v >> 24) & 0xffu);
	dst[1] = (uint8_t)((v >> 16) & 0xffu);
	dst[2] = (uint8_t)((v >> 8) & 0xffu);
	dst[3] = (uint8_t)(v & 0xffu);
}

static inline void
vayu_f47_write_ifd_entry(uint8_t *e, uint16_t tag, uint16_t type, uint32_t count,
    const uint8_t val4[4])
{
	vayu_f47_put_be16(e + 0u, tag);
	vayu_f47_put_be16(e + 2u, type);
	vayu_f47_put_be32(e + 4u, count);
	e[8] = val4[0];
	e[9] = val4[1];
	e[10] = val4[2];
	e[11] = val4[3];
}

static inline void
vayu_f47_write_ifd_short(uint8_t *e, uint16_t tag, uint16_t val)
{
	uint8_t v4[4];
	/* TIFF 6.0 big-endian SHORT (count=1) is left-justified in the 4-byte value field */
	v4[0] = (uint8_t)((val >> 8) & 0xffu);
	v4[1] = (uint8_t)(val & 0xffu);
	v4[2] = 0u;
	v4[3] = 0u;
	vayu_f47_write_ifd_entry(e, tag, 3u /* SHORT */, 1u, v4);
}

static inline void
vayu_f47_write_ifd_long(uint8_t *e, uint16_t tag, uint32_t val)
{
	uint8_t v4[4];
	vayu_f47_put_be32(v4, val);
	vayu_f47_write_ifd_entry(e, tag, 4u /* LONG */, 1u, v4);
}

/*
 * Build a complete JPEG APP1 EXIF 2.31 segment (`FF E1 [len] "Exif\0\0" [TIFF MM]`).
 * Layout (TIFF-relative offsets, strictly ascending tags per TIFF 6.0 / EXIF 2.31):
 *   - 0..7   : TIFF header ("MM", 0x002A, IFD0 offset = 8)
 *   - 8..73  : IFD0 (5 entries: 0x010F Make, 0x0110 Model, 0x0112 Orientation,
 *              0x0132 DateTime, 0x8769 ExifIFDPointer; next_ifd = 0) -> 66 bytes
 *   - 74..127: Exif SubIFD (4 entries: 0x9000 ExifVersion="0231", 0x9003 DateTimeOriginal,
 *              0x9209 Flash=0x0009|0x0010, 0xA001 ColorSpace=1; next_ifd = 0) -> 54 bytes
 *   - 128..  : 2-byte aligned NUL-terminated ASCII data area for values > 4 bytes.
 *
 * Returns true on success and stores total segment byte count in *out_len.
 */
static inline bool
vayu_f47_build_exif_app1(const vayu_f47_exif_info_t *info, uint8_t *out, size_t out_cap,
    size_t *out_len)
{
	static const char kDefMake[]     = "POCO";
	static const char kDefModel[]    = "vayu HakiOS";
	static const char kDefDateTime[] = "2026:12:23 00:00:00";

	if (out == NULL || out_len == NULL) {
		return false;
	}

	const char *make = (info != NULL && info->make != NULL && info->make[0] != '\0')
	    ? info->make : kDefMake;
	const char *model = (info != NULL && info->model != NULL && info->model[0] != '\0')
	    ? info->model : kDefModel;
	const char *dt = (info != NULL && vayu_f47_exif_datetime_valid(info->datetime))
	    ? info->datetime : kDefDateTime;
	uint16_t orient = (info != NULL && info->orientation >= 1u && info->orientation <= 8u)
	    ? info->orientation : VAYU_F47_EXIF_ORIENTATION_NORM;
	uint16_t flash_val = (info != NULL && info->flash_fired)
	    ? VAYU_F47_EXIF_FLASH_FIRED : VAYU_F47_EXIF_FLASH_OFF;

	size_t make_len = vayu_f47_strlen(make);
	size_t model_len = vayu_f47_strlen(model);
	if (make_len > 63u) {
		make_len = 63u;
	}
	if (model_len > 63u) {
		model_len = 63u;
	}
	size_t make_cnt = make_len + 1u;   /* includes NUL per TIFF ASCII */
	size_t model_cnt = model_len + 1u;
	size_t dt_cnt = 20u;               /* 19 ASCII + NUL */

	/* Fixed TIFF structure sizes */
	const size_t tiff_hdr_sz  = 8u;
	const size_t ifd0_entries = 5u;
	const size_t ifd0_sz      = 2u + ifd0_entries * 12u + 4u; /* 66 B */
	const size_t exif_off     = tiff_hdr_sz + ifd0_sz;        /* 74 */
	const size_t exif_entries = 4u;
	const size_t exif_sz      = 2u + exif_entries * 12u + 4u; /* 54 B */
	const size_t data_start   = exif_off + exif_sz;           /* 128 (even) */

	size_t cur_off = data_start;
	size_t make_off = 0u;
	size_t model_off = 0u;
	size_t dt_off = 0u;

	if (make_cnt > 4u) {
		make_off = cur_off;
		cur_off += (make_cnt + 1u) & ~(size_t)1u;
	}
	if (model_cnt > 4u) {
		model_off = cur_off;
		cur_off += (model_cnt + 1u) & ~(size_t)1u;
	}
	dt_off = cur_off;
	cur_off += dt_cnt; /* 20 is already even */

	size_t tiff_sz = cur_off;
	size_t payload_sz = 6u + tiff_sz;   /* "Exif\0\0" + TIFF */
	size_t app1_len_field = 2u + payload_sz;
	size_t total_sz = 2u + app1_len_field;

	if (app1_len_field > 0xffffu || total_sz > out_cap) {
		return false;
	}

	/* Zero-initialize target region for deterministic padding */
	for (size_t i = 0u; i < total_sz; i++) {
		out[i] = 0u;
	}

	/* APP1 marker + length + "Exif\0\0" */
	out[0] = 0xffu;
	out[1] = 0xe1u;
	vayu_f47_put_be16(out + 2u, (uint16_t)app1_len_field);
	out[4] = 'E';
	out[5] = 'x';
	out[6] = 'i';
	out[7] = 'f';
	out[8] = 0x00u;
	out[9] = 0x00u;

	uint8_t *tiff = out + 10u;

	/* TIFF Header: big-endian ("MM"), magic 42 (0x002A), IFD0 at offset 8 */
	tiff[0] = 'M';
	tiff[1] = 'M';
	vayu_f47_put_be16(tiff + 2u, 0x002au);
	vayu_f47_put_be32(tiff + 4u, 8u);

	/* IFD0 (5 entries, strictly ascending tags: 0x010F, 0x0110, 0x0112, 0x0132, 0x8769) */
	uint8_t *ifd0 = tiff + tiff_hdr_sz;
	vayu_f47_put_be16(ifd0, (uint16_t)ifd0_entries);

	/* Entry 0: 0x010F Make (ASCII) */
	{
		uint8_t v4[4] = { 0u, 0u, 0u, 0u };
		if (make_cnt <= 4u) {
			for (size_t i = 0u; i < make_len; i++) {
				v4[i] = (uint8_t)make[i];
			}
		} else {
			vayu_f47_put_be32(v4, (uint32_t)make_off);
			for (size_t i = 0u; i < make_len; i++) {
				tiff[make_off + i] = (uint8_t)make[i];
			}
			tiff[make_off + make_len] = 0u;
		}
		vayu_f47_write_ifd_entry(ifd0 + 2u + 0u * 12u, 0x010fu, 2u /* ASCII */,
		    (uint32_t)make_cnt, v4);
	}

	/* Entry 1: 0x0110 Model (ASCII) */
	{
		uint8_t v4[4] = { 0u, 0u, 0u, 0u };
		if (model_cnt <= 4u) {
			for (size_t i = 0u; i < model_len; i++) {
				v4[i] = (uint8_t)model[i];
			}
		} else {
			vayu_f47_put_be32(v4, (uint32_t)model_off);
			for (size_t i = 0u; i < model_len; i++) {
				tiff[model_off + i] = (uint8_t)model[i];
			}
			tiff[model_off + model_len] = 0u;
		}
		vayu_f47_write_ifd_entry(ifd0 + 2u + 1u * 12u, 0x0110u, 2u /* ASCII */,
		    (uint32_t)model_cnt, v4);
	}

	/* Entry 2: 0x0112 Orientation (SHORT = 1) */
	vayu_f47_write_ifd_short(ifd0 + 2u + 2u * 12u, 0x0112u, orient);

	/* Entry 3: 0x0132 DateTime (ASCII, 20 bytes) */
	{
		uint8_t v4[4];
		vayu_f47_put_be32(v4, (uint32_t)dt_off);
		for (size_t i = 0u; i < 19u; i++) {
			tiff[dt_off + i] = (uint8_t)dt[i];
		}
		tiff[dt_off + 19u] = 0u;
		vayu_f47_write_ifd_entry(ifd0 + 2u + 3u * 12u, 0x0132u, 2u /* ASCII */,
		    (uint32_t)dt_cnt, v4);
	}

	/* Entry 4: 0x8769 ExifIFDPointer (LONG) */
	vayu_f47_write_ifd_long(ifd0 + 2u + 4u * 12u, 0x8769u, (uint32_t)exif_off);

	/* IFD0 next IFD offset = 0 */
	vayu_f47_put_be32(ifd0 + 2u + ifd0_entries * 12u, 0u);

	/* Exif SubIFD (4 entries, ascending tags: 0x9000, 0x9003, 0x9209, 0xA001) */
	uint8_t *exif = tiff + exif_off;
	vayu_f47_put_be16(exif, (uint16_t)exif_entries);

	/* Entry 0: 0x9000 ExifVersion (UNDEFINED, 4 bytes "0231") */
	{
		static const uint8_t kVer[4] = { '0', '2', '3', '1' };
		vayu_f47_write_ifd_entry(exif + 2u + 0u * 12u, 0x9000u, 7u /* UNDEFINED */, 4u, kVer);
	}

	/* Entry 1: 0x9003 DateTimeOriginal (ASCII, 20 bytes) */
	{
		uint8_t v4[4];
		vayu_f47_put_be32(v4, (uint32_t)dt_off);
		vayu_f47_write_ifd_entry(exif + 2u + 1u * 12u, 0x9003u, 2u /* ASCII */,
		    (uint32_t)dt_cnt, v4);
	}

	/* Entry 2: 0x9209 Flash (SHORT: 0x0009 fired / 0x0010 off) */
	vayu_f47_write_ifd_short(exif + 2u + 2u * 12u, 0x9209u, flash_val);

	/* Entry 3: 0xA001 ColorSpace (SHORT: 1 = sRGB) */
	vayu_f47_write_ifd_short(exif + 2u + 3u * 12u, 0xa001u, 1u);

	/* Exif SubIFD next IFD offset = 0 */
	vayu_f47_put_be32(exif + 2u + exif_entries * 12u, 0u);

	*out_len = total_sz;
	return true;
}

/* ---- 5. CMIO DAL (`HakiosCamera.plugin`) `'420v'` BT.601 Colorimetry Policy ------------------ */

#define VAYU_F47_PIXFMT_420V  0x34323076u /* kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange */
#define VAYU_F47_PIXFMT_BGRA  0x42475241u /* kCVPixelFormatType_32BGRA */

/*
 * Returns true iff HakiosCamera.plugin should attach explicit Rec.709 primaries/transfer +
 * BT.601 YCbCr matrix attachments to the CVPixelBuffer / CMVideoFormatDescription.
 * Never attaches YCbCr matrix metadata to RGB/BGRA buffers or when `macos_f47_polish=0`.
 */
static inline bool
vayu_f47_cmio_needs_bt601_attachments(uint32_t pix_fmt, bool f47_polish)
{
	return f47_polish && (pix_fmt == VAYU_F47_PIXFMT_420V);
}

#ifdef __cplusplus
}
#endif

#endif /* VAYU_MAC13_F47_POLISH_LOGIC_H */
