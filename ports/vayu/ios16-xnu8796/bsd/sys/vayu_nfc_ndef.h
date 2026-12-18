/*
 * vayu_nfc_ndef.h -- the NCI notification and NDEF decoders that bsd/dev/vayu_nfc.c and
 * iokit/Kernel/MiniAppleStockholm.cpp share, and that test_f31_nfc_ndef.c runs on the host.
 *
 * Why this file exists (round f31, track 2; the reference is GIT-LINCC/nx789j-hakios-ios26):
 *
 *   CORE_RESET_NTF  The NCI 2.0 layout of this notification has one octet more at its head than
 *                   the NCI 1.0 one, and both of our files were reading it as if the Status octet
 *                   were not there at all: vayu_nfc.c:1195-1210 took packet[3] as the trigger and
 *                   packet[5] as the NCI version, and MiniAppleStockholm.cpp:2297 injects exactly
 *                   that shape (60 00 05 00 00 10 00 00). The reference has the same defect;
 *                   reports/research-2026-12/04-camera-audio-haptics-sensors-nfc.md §3.6 reports it
 *                   as defect #2. The layouts (NFC Forum NCI 2.0 and NCI 1.0, CORE_RESET_NTF):
 *
 *                     NCI 1.0: [60 00 L][Status][NCI Version][Mfr ID][Mfr Info Len][Mfr Info n]
 *                     NCI 2.0: [60 00 L][Status][Trigger][Config Status][NCI Version][Mfr ID]
 *                              [Mfr Info Len][Mfr Info n]
 *
 *                   so the 1.0 payload is 4 + n bytes and the 2.0 one is 6 + n. Reading the 2.0
 *                   form the way the nx parser does yields nci_version = Config Status (01h),
 *                   mfr_id = 20h (the real NCI Version), mfr_len = 04h (the real Mfr ID) and a
 *                   manufacturer block one byte short. On this port the version decides both
 *                   CORE_INIT_CMD's shape (vayu_nfc.c:1227-1237) and the 2F 19 answer handed to
 *                   nfcd (MiniAppleStockholm.cpp:1704-1724), so it is not cosmetic.
 *
 *   RF_DISCOVER_NTF RF_DISCOVER_NTF is 61 03 -- the OID of RF_DISCOVER_CMD; 04h belongs to
 *                   RF_DISCOVER_SELECT (CMD/RSP only). The reference looked for 04h and therefore
 *                   never selected a tag and never saw a 61 05 at all (report §3.5; our own
 *                   hakios-sm8150/README.md:47 records the same symptom, "no 61 05 has arrived").
 *                   vayu_nfc.c:4468 and MiniAppleStockholm.cpp:2184 already test packet[1] == 03h,
 *                   and both parse 61 05 at packet[1] == 05h; vndef_parse_rf_*() below are the
 *                   strict, host-testable form of those two parsers, with every index checked.
 *
 *   NDEF            Type 2 Tag: the NDEF is TLV 03h inside the data area that starts at page 4;
 *                   the area's size comes from the capability container in page 3 (E1h, mapping
 *                   version 1.x, size/8, access). Type 4 Tag: the NDEF is a file (E104h by
 *                   default) selected over ISO-DEP, named by the CC file E103h; the APDUs are
 *                   built here. vayu_nfc.c already does all of this for vayu_nfc_tag_hce
 *                   (t2t_tlv_find(), t4t_cc_read(), ...) and the reference's userland does the
 *                   same in redwood_nfcd_bridge.c:588-960; this header is the shared pure-C form,
 *                   so the host test exercises the same bytes the driver does.
 *
 * How it is used: only behind boot-arg vayu_nfc_ndef=1 (default 0). With the argument absent
 * neither driver calls a function here, so their behaviour is byte for byte f30's; the parsers
 * are additive diagnostics and never change a packet, a pin or a chip register.
 *
 * Portability: pure C, no kernel headers and no libc -- no printf, no memcpy, no memset, no
 * errno, no allocation, no blocking. The only includes are <stdint.h> and <stddef.h>, and every
 * function is `static inline`, so a translation unit that uses three of them does not warn about
 * the other twenty (-Wall -Wextra -Werror clean as C89/C99/C11 and as C++).
 */

#ifndef _SYS_VAYU_NFC_NDEF_H_
#define _SYS_VAYU_NFC_NDEF_H_

#include <stdint.h>
#include <stddef.h>

#if defined(__cplusplus)
#define VNDEF_BEGIN_DECLS extern "C" {
#define VNDEF_END_DECLS }
#else
#define VNDEF_BEGIN_DECLS
#define VNDEF_END_DECLS
#endif

/*
 * static inline: no external linkage and no -Wunused-function for the ones a translation unit
 * leaves unused. gnu89 and older dialects know the spelling __inline__ only, so both are covered;
 * the kernel's build (-std=gnu99/-std=gnu11) and the host test (-O2, gnu17) take the first form.
 */
#if defined(__cplusplus)
#define VNDEF_FN static inline
#elif defined(__STDC_VERSION__) && (__STDC_VERSION__ >= 199901L)
#define VNDEF_FN static inline
#elif defined(__GNUC__) || defined(__clang__)
#define VNDEF_FN static __inline__
#else
#define VNDEF_FN static
#endif

VNDEF_BEGIN_DECLS

/* ---- limits ------------------------------------------------------------------------------------ */

#define VNDEF_NCI_HDR              3u       /* [MT|GID][OID][payload length] */
#define VNDEF_NCI_MAX_FRAME        258u     /* 3 + 255, the ceiling CORE_INIT_RSP announces */
#define VNDEF_MFR_INFO_MAX         32u      /* the manufacturer block kept; bytes past it dropped */
#define VNDEF_UID_MAX              10u      /* NFCID1: 4, 7 or 10 bytes */
#define VNDEF_ATS_MAX              32u      /* the ATS kept (ISO/IEC 14443-4 allows at most 20) */
#define VNDEF_NDEF_TEXT_MAX        120u     /* one line of text for the log */
#define VNDEF_NDEF_LANGUAGE_MAX    8u
#define VNDEF_T2T_CC_MIN           4u
#define VNDEF_T2T_PAGE             4u
#define VNDEF_T2T_FIRST_DATA_PAGE  4u
#define VNDEF_T2T_MAX_CAPACITY     2040u    /* 0xFF * 8: the largest a capability container names */
#define VNDEF_T4T_AID_LENGTH       7u       /* D2760000850101h (v2.0) or ...0100h (v1.0) */
#define VNDEF_T4T_FILE_CC          0xE103u
#define VNDEF_T4T_FILE_NDEF        0xE104u

/* NCI's message types and group ids (NCI 1.0/2.0). */
#define VNDEF_MT_DATA              0x00u
#define VNDEF_MT_RSP               0x40u
#define VNDEF_MT_NTF               0x60u
#define VNDEF_GID_CORE             0x00u
#define VNDEF_GID_RF               0x01u

/*
 * NCI's OIDs. RF_DISCOVER_NTF carries the OID of RF_DISCOVER_CMD (03h), not of
 * RF_DISCOVER_SELECT (04h) -- the reference's defect #1, report §3.5.
 */
#define VNDEF_OID_CORE_RESET         0x00u
#define VNDEF_OID_CORE_INIT          0x01u
#define VNDEF_OID_CORE_SET_CONFIG    0x02u
#define VNDEF_OID_CORE_GET_CONFIG    0x03u
#define VNDEF_OID_RF_DISCOVER        0x03u  /* CMD and NTF */
#define VNDEF_OID_RF_DISCOVER_NTF    0x03u  /* the same number, kept named for the reader */
#define VNDEF_OID_RF_DISCOVER_SELECT 0x04u  /* CMD and RSP only */
#define VNDEF_OID_RF_INTF_ACTIVATED  0x05u
#define VNDEF_OID_RF_DEACTIVATE      0x06u

/* CORE_RESET_NTF's shape, as the layout field of struct vndef_core_reset. */
#define VNDEF_LAYOUT_UNKNOWN       0u
#define VNDEF_LAYOUT_NCI1          1u
#define VNDEF_LAYOUT_NCI2          2u

/* RF protocols ("RF Protocol" of the two RF notifications). */
#define VNDEF_PROTO_T1T            0x01u
#define VNDEF_PROTO_T2T            0x02u
#define VNDEF_PROTO_T3T            0x03u
#define VNDEF_PROTO_ISO_DEP        0x04u
#define VNDEF_PROTO_NFC_DEP        0x05u
#define VNDEF_PROTO_T5T            0x06u
#define VNDEF_PROTO_MIFARE         0x80u

/* RF interfaces ("RF Interface" of RF_INTF_ACTIVATED_NTF). */
#define VNDEF_IF_FRAME             0x01u
#define VNDEF_IF_ISO_DEP           0x02u
#define VNDEF_IF_NFC_DEP           0x03u
#define VNDEF_IF_TAG_CMD           0x80u

/* RF technology and mode. */
#define VNDEF_TECH_A_POLL          0x00u
#define VNDEF_TECH_B_POLL          0x01u
#define VNDEF_TECH_F_POLL          0x02u
#define VNDEF_TECH_V_POLL          0x06u    /* ISO/IEC 15693 (T5T); NCI 2.0's value */
#define VNDEF_TECH_A_LISTEN        0x80u
#define VNDEF_TECH_B_LISTEN        0x81u
#define VNDEF_TECH_F_LISTEN        0x82u

/* RF_DISCOVER_NTF's "RF Discovery NTF Type". */
#define VNDEF_DISC_LAST            0x00u
#define VNDEF_DISC_MORE            0x01u
#define VNDEF_DISC_TYPE_UNKNOWN    0xFFu

/* One TLV walk's verdict (vndef_tlv_next()). */
#define VNDEF_TLV_ERROR            (-1)
#define VNDEF_TLV_END              0
#define VNDEF_TLV_OK               1

/* The TLVs a Type 2 data area may carry. */
#define VNDEF_TLV_NULL             0x00u
#define VNDEF_TLV_LOCK_CTRL        0x01u
#define VNDEF_TLV_MEMORY_CTRL      0x02u
#define VNDEF_TLV_NDEF             0x03u
#define VNDEF_TLV_PROPRIETARY      0xFDu
#define VNDEF_TLV_TERMINATOR       0xFEu

/* NDEF record flags and TNFs (NFC Forum NDEF 1.0). */
#define VNDEF_NDEF_MB              0x80u
#define VNDEF_NDEF_ME              0x40u
#define VNDEF_NDEF_CF              0x20u
#define VNDEF_NDEF_SR              0x10u
#define VNDEF_NDEF_IL              0x08u
#define VNDEF_NDEF_TNF_MASK        0x07u

#define VNDEF_NDEF_TNF_EMPTY       0x00u
#define VNDEF_NDEF_TNF_WELL_KNOWN  0x01u
#define VNDEF_NDEF_TNF_MIME        0x02u
#define VNDEF_NDEF_TNF_ABS_URI     0x03u
#define VNDEF_NDEF_TNF_EXTERNAL    0x04u
#define VNDEF_NDEF_TNF_UNKNOWN     0x05u
#define VNDEF_NDEF_TNF_UNCHANGED   0x06u
#define VNDEF_NDEF_TNF_RESERVED    0x07u

/* ISO 7816-4 status word and the APDU bytes the Type 4 helpers use. */
#define VNDEF_SW_OK                0x9000u
#define VNDEF_APDU_CLA_ISO         0x00u
#define VNDEF_APDU_INS_SELECT      0xA4u
#define VNDEF_APDU_INS_READ        0xB0u
#define VNDEF_APDU_INS_UPDATE      0xD6u

/* ---- the smallest helpers, so that this file needs no libc ------------------------------------- */

VNDEF_FN void
vndef_zero(void *buffer, unsigned length)
{
	uint8_t *bytes = (uint8_t *)buffer;
	unsigned i;

	for (i = 0; i < length; i++) {
		bytes[i] = 0;
	}
}

VNDEF_FN void
vndef_copy(uint8_t *to, const uint8_t *from, unsigned length)
{
	unsigned i;

	for (i = 0; i < length; i++) {
		to[i] = from[i];
	}
}

/* Big-endian 16-bit: the byte order of every two-byte NCI and Type 4 field. */
VNDEF_FN unsigned
vndef_be16(const uint8_t *bytes)
{
	return ((unsigned)bytes[0] << 8) | (unsigned)bytes[1];
}

/* ---- appending text to a caller's line --------------------------------------------------------- */

VNDEF_FN char *
vndef_put_str(char *at, unsigned *left, const char *text)
{
	while (*text != 0 && *left > 1) {
		*at++ = *text++;
		*left -= 1;
	}
	*at = 0;
	return at;
}

/* Two hex digits, the value of one octet. */
VNDEF_FN char *
vndef_put_hex8(char *at, unsigned *left, unsigned value)
{
	static const char digits[16] = {
		'0', '1', '2', '3', '4', '5', '6', '7', '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'
	};

	if (*left <= 2) {
		return at;
	}
	*at++ = digits[(value >> 4) & 0x0Fu];
	*at++ = digits[value & 0x0Fu];
	*at = 0;
	*left -= 2;
	return at;
}

/* An unsigned in decimal. */
VNDEF_FN char *
vndef_put_dec(char *at, unsigned *left, unsigned value)
{
	char reversed[12];
	unsigned count = 0;

	if (value == 0) {
		if (*left > 2) {
			*at++ = '0';
			*at = 0;
			*left -= 1;
		}
		return at;
	}
	while (value != 0 && count < (unsigned)sizeof(reversed)) {
		reversed[count++] = (char)('0' + (value % 10u));
		value /= 10u;
	}
	while (count > 0 && *left > 2) {
		*at++ = reversed[--count];
		*at = 0;
		*left -= 1;
	}
	return at;
}

/* ---- frame plumbing ---------------------------------------------------------------------------- */

/*
 * A frame is whole when the length octet matches the bytes received. Every parser below starts
 * here, so a truncated or over-long packet is refused instead of read past its end.
 */
VNDEF_FN int
vndef_frame_ok(const uint8_t *frame, unsigned length)
{
	if (frame == NULL || length < VNDEF_NCI_HDR || length > VNDEF_NCI_MAX_FRAME) {
		return 0;
	}
	return (unsigned)frame[2] + VNDEF_NCI_HDR == length;
}

VNDEF_FN unsigned
vndef_frame_mt(const uint8_t *frame)
{
	return (unsigned)frame[0] >> 5;
}

VNDEF_FN unsigned
vndef_frame_gid(const uint8_t *frame)
{
	return (unsigned)frame[0] & 0x0Fu;
}

VNDEF_FN unsigned
vndef_frame_oid(const uint8_t *frame)
{
	return (unsigned)frame[1] & 0x3Fu;
}

/* What kind of notification a frame is, for a dispatcher. */
#define VNDEF_NTF_OTHER            0
#define VNDEF_NTF_CORE_RESET       1
#define VNDEF_NTF_RF_DISCOVER      2
#define VNDEF_NTF_RF_ACTIVATED     3
#define VNDEF_NTF_RF_DEACTIVATE    4

VNDEF_FN int
vndef_ntf_kind(const uint8_t *frame, unsigned length)
{
	if (!vndef_frame_ok(frame, length) || vndef_frame_mt(frame) != 3u) {
		return VNDEF_NTF_OTHER;
	}
	if (vndef_frame_gid(frame) == VNDEF_GID_CORE &&
	    vndef_frame_oid(frame) == VNDEF_OID_CORE_RESET) {
		return VNDEF_NTF_CORE_RESET;
	}
	if (vndef_frame_gid(frame) != VNDEF_GID_RF) {
		return VNDEF_NTF_OTHER;
	}
	switch (vndef_frame_oid(frame)) {
	case VNDEF_OID_RF_DISCOVER:
		return VNDEF_NTF_RF_DISCOVER;
	case VNDEF_OID_RF_INTF_ACTIVATED:
		return VNDEF_NTF_RF_ACTIVATED;
	case VNDEF_OID_RF_DEACTIVATE:
		return VNDEF_NTF_RF_DEACTIVATE;
	default:
		return VNDEF_NTF_OTHER;
	}
}

/* ---- CORE_RESET_RSP and CORE_RESET_NTF --------------------------------------------------------- */

/*
 * CORE_RESET_RSP, both shapes:
 *   NCI 1.0: [40 00 03][Status][NCI Version][Configuration Status]  (the PN553's own answer)
 *   NCI 2.0: [40 00 01][Status]                                    (the NTF carries the rest)
 * The payload length is what tells them apart, and it is also the layout hint for the NTF that
 * follows: on this chip a three-octet RSP means the 1.0 NTF, a one-octet RSP the 2.0 one.
 */
struct vndef_core_reset_rsp {
	uint8_t valid;
	uint8_t layout;                 /* VNDEF_LAYOUT_NCI1 / _NCI2 */
	uint8_t status;
	uint8_t version;                /* NCI 1.0 only; 0 for the 2.0-style answer */
	uint8_t config;                 /* NCI 1.0 only */
};

VNDEF_FN int
vndef_parse_core_reset_rsp(const uint8_t *frame, unsigned length, struct vndef_core_reset_rsp *out)
{
	struct vndef_core_reset_rsp parsed;

	if (out == NULL) {
		return 0;
	}
	vndef_zero(&parsed, (unsigned)sizeof(parsed));
	if (!vndef_frame_ok(frame, length) || vndef_frame_mt(frame) != 2u ||
	    vndef_frame_gid(frame) != VNDEF_GID_CORE || vndef_frame_oid(frame) != VNDEF_OID_CORE_RESET) {
		return 0;
	}
	if (frame[2] == 3) {
		parsed.layout = VNDEF_LAYOUT_NCI1;
		parsed.status = frame[3];
		parsed.version = frame[4];
		parsed.config = frame[5];
	} else if (frame[2] == 1) {
		parsed.layout = VNDEF_LAYOUT_NCI2;
		parsed.status = frame[3];
	} else {
		return 0;               /* neither shape: not decoded, and no hint for the NTF */
	}
	parsed.valid = 1;
	*out = parsed;
	return 1;
}

/*
 * CORE_RESET_NTF. The layout comes from layout_hint when the caller has one (the RSP that
 * answered the same CORE_RESET_CMD always is); otherwise the payload decides:
 *   - six octets or more with a plausible NCI version at payload[3] (high nibble 1..3), a
 *     configuration status of 00h/01h and a trigger below 10h: the 2.0 form;
 *   - anything else: the 1.0 form.
 * A 1.0 notification whose manufacturer-info length happens to look like a version octet
 * (10h..3Fh) would be mistaken for the 2.0 form, which is why the hint exists and why the
 * parser refuses a version octet outside 1x/2x/3x in both layouts.
 */
struct vndef_core_reset {
	uint8_t layout;                 /* VNDEF_LAYOUT_NCI1 / _NCI2 */
	uint8_t status;
	uint8_t trigger;                /* NCI 2.0 only, 0 in the 1.0 form */
	uint8_t config;                 /* NCI 2.0's Configuration Status, 0 in the 1.0 form */
	uint8_t version;                /* NCI Version: 10h = NCI 1.0, 20h = NCI 2.0 */
	uint8_t manufacturer;
	uint8_t info_length;            /* octets kept in info[] */
	uint8_t info_announced;         /* the length octet as it arrived */
	uint8_t info_truncated;         /* 1 when the announcement was longer than what arrived */
	uint8_t info[VNDEF_MFR_INFO_MAX];
};

VNDEF_FN int
vndef_parse_core_reset_ntf(const uint8_t *frame, unsigned length, uint8_t layout_hint,
    struct vndef_core_reset *out)
{
	struct vndef_core_reset parsed;
	const uint8_t *payload;
	unsigned plen, header, announced, available, keep;
	uint8_t layout;

	if (out == NULL) {
		return 0;
	}
	vndef_zero(&parsed, (unsigned)sizeof(parsed));
	if (!vndef_frame_ok(frame, length) || vndef_frame_mt(frame) != 3u ||
	    vndef_frame_gid(frame) != VNDEF_GID_CORE || vndef_frame_oid(frame) != VNDEF_OID_CORE_RESET) {
		return 0;
	}
	payload = frame + VNDEF_NCI_HDR;
	plen = frame[2];

	if (layout_hint == VNDEF_LAYOUT_NCI2) {
		layout = VNDEF_LAYOUT_NCI2;
	} else if (layout_hint == VNDEF_LAYOUT_NCI1) {
		layout = VNDEF_LAYOUT_NCI1;
	} else if (plen >= 6 && (payload[3] >> 4) >= 1 && (payload[3] >> 4) <= 3 &&
	    payload[2] <= 0x01 && payload[1] <= 0x0Fu) {
		layout = VNDEF_LAYOUT_NCI2;
	} else {
		layout = VNDEF_LAYOUT_NCI1;
	}

	if (layout == VNDEF_LAYOUT_NCI2) {
		if (plen < 6) {
			return 0;       /* six fixed octets are the least a 2.0 NTF can carry */
		}
		parsed.status = payload[0];
		parsed.trigger = payload[1];
		parsed.config = payload[2];
		parsed.version = payload[3];
		parsed.manufacturer = payload[4];
		announced = payload[5];
		header = 6;
	} else {
		if (plen < 4) {
			return 0;       /* four fixed octets are the least a 1.0 NTF can carry */
		}
		parsed.status = payload[0];
		parsed.version = payload[1];
		parsed.manufacturer = payload[2];
		announced = payload[3];
		header = 4;
	}
	/* The version octet is 1xh, 2xh or 3xh; anything else is not a CORE_RESET_NTF. */
	if ((parsed.version >> 4) < 1 || (parsed.version >> 4) > 3) {
		return 0;
	}
	available = plen - header;
	keep = announced;
	if (keep > available) {
		keep = available;
		parsed.info_truncated = 1;
	}
	if (keep > VNDEF_MFR_INFO_MAX) {
		keep = VNDEF_MFR_INFO_MAX;
		parsed.info_truncated = 1;
	}
	parsed.layout = layout;
	parsed.info_announced = (uint8_t)announced;
	parsed.info_length = (uint8_t)keep;
	if (keep > 0) {
		vndef_copy(parsed.info, payload + header, keep);
	}
	*out = parsed;
	return 1;
}

/*
 * One CORE_RESET_NTF as a line, e.g.
 *   "NCI 2.0, status 0x00, trigger 0x00, configuration 0x01, version 0x20, mfr 0x04, info 3: 01 02 03"
 * The caller prints it; nothing here writes to a console.
 */
VNDEF_FN unsigned
vndef_format_core_reset(char *out, unsigned capacity, const struct vndef_core_reset *reset)
{
	char *at = out;
	unsigned left = capacity;
	unsigned i;

	if (out == NULL || capacity == 0 || reset == NULL) {
		return 0;
	}
	out[0] = 0;
	if (reset->layout == VNDEF_LAYOUT_NCI2) {
		at = vndef_put_str(at, &left, "NCI 2.0");
	} else if (reset->layout == VNDEF_LAYOUT_NCI1) {
		at = vndef_put_str(at, &left, "NCI 1.0");
	} else {
		at = vndef_put_str(at, &left, "unknown layout");
	}
	at = vndef_put_str(at, &left, ", status 0x");
	at = vndef_put_hex8(at, &left, reset->status);
	if (reset->layout == VNDEF_LAYOUT_NCI2) {
		at = vndef_put_str(at, &left, ", trigger 0x");
		at = vndef_put_hex8(at, &left, reset->trigger);
		at = vndef_put_str(at, &left, ", configuration 0x");
		at = vndef_put_hex8(at, &left, reset->config);
	}
	at = vndef_put_str(at, &left, ", version 0x");
	at = vndef_put_hex8(at, &left, reset->version);
	at = vndef_put_str(at, &left, ", mfr 0x");
	at = vndef_put_hex8(at, &left, reset->manufacturer);
	at = vndef_put_str(at, &left, ", info ");
	at = vndef_put_dec(at, &left, reset->info_length);
	at = vndef_put_str(at, &left, ":");
	for (i = 0; i < reset->info_length; i++) {
		at = vndef_put_str(at, &left, " ");
		at = vndef_put_hex8(at, &left, reset->info[i]);
	}
	if (reset->info_truncated != 0) {
		at = vndef_put_str(at, &left, " (truncated)");
	}
	return (unsigned)(at - out);
}

/* ---- names ------------------------------------------------------------------------------------- */

VNDEF_FN const char *
vndef_protocol_name(unsigned protocol)
{
	switch (protocol) {
	case VNDEF_PROTO_T1T:     return "T1T";
	case VNDEF_PROTO_T2T:     return "T2T";
	case VNDEF_PROTO_T3T:     return "T3T";
	case VNDEF_PROTO_ISO_DEP: return "ISO-DEP";
	case VNDEF_PROTO_NFC_DEP: return "NFC-DEP";
	case VNDEF_PROTO_T5T:     return "T5T";
	case VNDEF_PROTO_MIFARE:  return "MIFARE Classic";
	default:                  return "unknown";
	}
}

VNDEF_FN const char *
vndef_tech_name(unsigned tech_mode)
{
	switch (tech_mode) {
	case VNDEF_TECH_A_POLL:   return "NFC-A poll";
	case VNDEF_TECH_B_POLL:   return "NFC-B poll";
	case VNDEF_TECH_F_POLL:   return "NFC-F poll";
	case VNDEF_TECH_V_POLL:   return "NFC-V poll";
	case VNDEF_TECH_A_LISTEN: return "NFC-A listen";
	case VNDEF_TECH_B_LISTEN: return "NFC-B listen";
	case VNDEF_TECH_F_LISTEN: return "NFC-F listen";
	default:                  return "unknown";
	}
}

VNDEF_FN const char *
vndef_interface_name(unsigned rf_interface)
{
	switch (rf_interface) {
	case VNDEF_IF_FRAME:   return "Frame";
	case VNDEF_IF_ISO_DEP: return "ISO-DEP";
	case VNDEF_IF_NFC_DEP: return "NFC-DEP";
	case VNDEF_IF_TAG_CMD: return "TagCmd";
	default:               return "unknown";
	}
}

VNDEF_FN const char *
vndef_deactivate_name(unsigned type)
{
	switch (type) {
	case 0x00: return "idle";
	case 0x01: return "sleep";
	case 0x02: return "sleep-discovery";
	default:   return "unknown";
	}
}

/* ---- RF technology specific parameters --------------------------------------------------------- */

/*
 * What the technology parameters say about a tag: the UID (NFCID1/NFCID0/NFCID2, or the ISO 15693
 * UID), NFC-A's ATQA (SENS_RES) and SAK (SEL_RES), NFC-V's DSFID. The layouts are NCI 2.0's
 * tables for RF_INTF_ACTIVATED_NTF and RF_DISCOVER_NTF, the same ones vayu_nfc.c:1380-1458
 * decodes; every index is checked here.
 */
struct vndef_tag {
	uint8_t valid;
	uint8_t tech_mode;
	uint8_t uid[VNDEF_UID_MAX];
	uint8_t uid_length;
	uint8_t reverse_uid;            /* NFC-V prints its UID most significant byte first */
	uint8_t have_sak;
	uint8_t sak;
	uint8_t atqa[2];
	uint8_t dsfid;
};

VNDEF_FN int
vndef_decode_tech_params(uint8_t tech_mode, const uint8_t *params, unsigned length,
    struct vndef_tag *tag)
{
	struct vndef_tag parsed;

	if (tag == NULL) {
		return 0;
	}
	vndef_zero(&parsed, (unsigned)sizeof(parsed));
	parsed.tech_mode = tech_mode;
	if (params == NULL) {
		*tag = parsed;
		return 0;
	}
	switch (tech_mode) {
	case VNDEF_TECH_A_POLL: {
		/* SENS_RES (2), NFCID1 length (1), NFCID1 (n), SEL_RES length (1), SEL_RES (m). */
		unsigned id_length, offset, sel_length;

		if (length < 3) {
			break;
		}
		parsed.atqa[0] = params[0];
		parsed.atqa[1] = params[1];
		id_length = params[2];
		if (id_length == 0 || id_length > VNDEF_UID_MAX || 3 + id_length > length) {
			break;
		}
		parsed.uid_length = (uint8_t)id_length;
		vndef_copy(parsed.uid, params + 3, id_length);
		offset = 3 + id_length;
		if (offset < length) {
			sel_length = params[offset];
			if (sel_length >= 1 && offset + 1 < length) {
				parsed.have_sak = 1;
				parsed.sak = params[offset + 1];
			}
		}
		parsed.valid = 1;
		break;
	}
	case VNDEF_TECH_B_POLL: {
		/* SENSB_RES length (1), SENSB_RES: 50h, PUPI (4), ... */
		unsigned res_length;

		if (length < 1) {
			break;
		}
		res_length = params[0];
		if (res_length < 5 || 1 + res_length > length || params[1] != 0x50) {
			break;
		}
		parsed.uid_length = 4;
		vndef_copy(parsed.uid, params + 2, 4);
		parsed.valid = 1;
		break;
	}
	case VNDEF_TECH_F_POLL: {
		/* Bit rate (1), SENSF_RES length (1), SENSF_RES: 01h, NFCID2 (8), ... */
		unsigned res_length;

		if (length < 2) {
			break;
		}
		res_length = params[1];
		if (res_length < 9 || 2 + res_length > length || params[2] != 0x01) {
			break;
		}
		parsed.uid_length = 8;
		vndef_copy(parsed.uid, params + 3, 8);
		parsed.valid = 1;
		break;
	}
	case VNDEF_TECH_V_POLL:
		/* RES_FLAG (1), DSFID (1), UID (8). */
		if (length < 10) {
			break;
		}
		parsed.dsfid = params[1];
		parsed.uid_length = 8;
		vndef_copy(parsed.uid, params + 2, 8);
		parsed.reverse_uid = 1;
		parsed.valid = 1;
		break;
	default:
		break;
	}
	*tag = parsed;
	return parsed.valid != 0;
}

/* ---- RF_DISCOVER_NTF (61 03) -------------------------------------------------------------------- */

/*
 * NCI 2.0 RF_DISCOVER_NTF:
 *   [61 03 L][RF Discovery ID][RF Protocol][RF Technology and Mode]
 *   [RF Technology Specific Parameters Length][RF Technology Specific Parameters n]
 *   [RF Discovery NTF Type]
 * The payload is 5 + n octets. params points into the caller's frame: nothing is copied here
 * except the small tag struct.
 */
struct vndef_discover {
	uint8_t rf_disc_id;
	uint8_t rf_protocol;
	uint8_t tech_mode;
	uint8_t notification_type;      /* VNDEF_DISC_LAST/_MORE, or _TYPE_UNKNOWN when absent */
	const uint8_t *params;
	unsigned params_length;
	struct vndef_tag tag;
};

VNDEF_FN int
vndef_parse_rf_discover_ntf(const uint8_t *frame, unsigned length, struct vndef_discover *out)
{
	struct vndef_discover parsed;
	const uint8_t *payload;
	unsigned plen, params_length;

	if (out == NULL) {
		return 0;
	}
	vndef_zero(&parsed, (unsigned)sizeof(parsed));
	if (!vndef_frame_ok(frame, length) || vndef_frame_mt(frame) != 3u ||
	    vndef_frame_gid(frame) != VNDEF_GID_RF || vndef_frame_oid(frame) != VNDEF_OID_RF_DISCOVER_NTF) {
		return 0;               /* 61 04 is RF_DISCOVER_SELECT's RSP, not this */
	}
	payload = frame + VNDEF_NCI_HDR;
	plen = frame[2];
	if (plen < 5) {
		return 0;
	}
	params_length = payload[3];
	if (4 + params_length > plen) {
		return 0;
	}
	parsed.rf_disc_id = payload[0];
	parsed.rf_protocol = payload[1];
	parsed.tech_mode = payload[2];
	parsed.params = payload + 4;
	parsed.params_length = params_length;
	if (5 + params_length <= plen) {
		parsed.notification_type = payload[4 + params_length];
	} else {
		parsed.notification_type = VNDEF_DISC_TYPE_UNKNOWN;
	}
	(void)vndef_decode_tech_params(parsed.tech_mode, parsed.params, parsed.params_length,
	    &parsed.tag);
	*out = parsed;
	return 1;
}

/* ---- RF_INTF_ACTIVATED_NTF (61 05) -------------------------------------------------------------- */

/*
 * NCI 2.0 RF_INTF_ACTIVATED_NTF:
 *   [61 05 L][RF Discovery ID][RF Interface][RF Protocol][Activation RF Technology and Mode]
 *   [Max Data Packet Payload Size][Initial Number of Credits]
 *   [RF Technology Specific Parameters Length][RF Technology Specific Parameters n]
 *   [Data Exchange RF Technology and Mode][Data Exchange Transmit Bit Rate]
 *   [Data Exchange Receive Bit Rate][Activation Parameters Length][Activation Parameters m]
 * The payload is 7 + n + 3 + 1 + m octets; an ISO-DEP activation's activation parameters are the
 * ATS (RF Interface 02h). Everything past the technology parameters is optional and is only read
 * when the frame is long enough, so a chip that stops early still yields a decoded tag.
 */
struct vndef_activated {
	uint8_t rf_disc_id;
	uint8_t rf_interface;
	uint8_t rf_protocol;
	uint8_t tech_mode;
	uint8_t max_payload;
	uint8_t credits;
	const uint8_t *params;
	unsigned params_length;
	struct vndef_tag tag;
	uint8_t ats_length;
	uint8_t ats_truncated;
	uint8_t ats[VNDEF_ATS_MAX];
};

VNDEF_FN int
vndef_parse_rf_intf_activated_ntf(const uint8_t *frame, unsigned length,
    struct vndef_activated *out)
{
	struct vndef_activated parsed;
	const uint8_t *payload;
	unsigned plen, params_length, act_length_at, act_length, keep;

	if (out == NULL) {
		return 0;
	}
	vndef_zero(&parsed, (unsigned)sizeof(parsed));
	if (!vndef_frame_ok(frame, length) || vndef_frame_mt(frame) != 3u ||
	    vndef_frame_gid(frame) != VNDEF_GID_RF ||
	    vndef_frame_oid(frame) != VNDEF_OID_RF_INTF_ACTIVATED) {
		return 0;
	}
	payload = frame + VNDEF_NCI_HDR;
	plen = frame[2];
	if (plen < 7) {
		return 0;
	}
	params_length = payload[6];
	if (7 + params_length > plen) {
		return 0;
	}
	parsed.rf_disc_id = payload[0];
	parsed.rf_interface = payload[1];
	parsed.rf_protocol = payload[2];
	parsed.tech_mode = payload[3];
	parsed.max_payload = payload[4];
	parsed.credits = payload[5];
	parsed.params = payload + 7;
	parsed.params_length = params_length;
	(void)vndef_decode_tech_params(parsed.tech_mode, parsed.params, parsed.params_length,
	    &parsed.tag);
	/*
	 * 7 + n is Data Exchange RF Technology and Mode, then the two bit rates, then the activation
	 * parameters' length at 10 + n and their bytes at 11 + n.
	 */
	act_length_at = 10 + params_length;
	if (act_length_at < plen) {
		act_length = payload[act_length_at];
		if (act_length_at + 1 + act_length <= plen) {
			keep = act_length;
			if (keep > VNDEF_ATS_MAX) {
				keep = VNDEF_ATS_MAX;
				parsed.ats_truncated = 1;
			}
			if (keep > 0) {
				vndef_copy(parsed.ats, payload + act_length_at + 1, keep);
			}
			parsed.ats_length = (uint8_t)keep;
		}
	}
	*out = parsed;
	return 1;
}

/* ---- RF_DEACTIVATE_NTF (61 06) ------------------------------------------------------------------ */

struct vndef_deactivate {
	uint8_t type;                   /* 00h idle, 01h sleep, 02h sleep after discovery */
	uint8_t reason;                 /* NCI 2.0's deactivation reason */
};

VNDEF_FN int
vndef_parse_rf_deactivate_ntf(const uint8_t *frame, unsigned length, struct vndef_deactivate *out)
{
	if (out == NULL || !vndef_frame_ok(frame, length) || frame[2] < 1 ||
	    vndef_frame_mt(frame) != 3u || vndef_frame_gid(frame) != VNDEF_GID_RF ||
	    vndef_frame_oid(frame) != VNDEF_OID_RF_DEACTIVATE) {
		return 0;
	}
	out->type = frame[3];
	out->reason = frame[2] >= 2 ? frame[4] : 0;
	return 1;
}

/* ---- Type 2 Tag TLVs ---------------------------------------------------------------------------- */

/*
 * Walk one TLV. The cursor starts at 0 and is left at the first byte past the TLV's value; a NULL
 * TLV (00h) is skipped, and the terminator (FEh) or the end of the area ends the walk. A length
 * field of FFh is the three-octet form (FFh, then the length big-endian).
 */
VNDEF_FN int
vndef_tlv_next(const uint8_t *area, unsigned length, unsigned *cursor, uint8_t *type,
    const uint8_t **value, unsigned *value_length)
{
	unsigned at;

	if (area == NULL || cursor == NULL) {
		return VNDEF_TLV_ERROR;
	}
	at = *cursor;
	while (at < length && area[at] == VNDEF_TLV_NULL) {
		at++;
	}
	if (at >= length) {
		*cursor = at;
		return VNDEF_TLV_END;
	}
	if (area[at] == VNDEF_TLV_TERMINATOR) {
		*cursor = at + 1;
		return VNDEF_TLV_END;
	}
	{
		uint8_t tlv_type = area[at];
		unsigned tlv_length, tlv_at;

		at++;
		if (at >= length) {
			return VNDEF_TLV_ERROR;         /* a type with no length at all */
		}
		if (area[at] != 0xFF) {
			tlv_length = area[at];
			at++;
		} else {
			if (at + 3 > length) {
				return VNDEF_TLV_ERROR; /* FFh with fewer than two length bytes */
			}
			tlv_length = ((unsigned)area[at + 1] << 8) | (unsigned)area[at + 2];
			at += 3;
		}
		if (tlv_length > length - at) {
			return VNDEF_TLV_ERROR;         /* the value runs past the area */
		}
		tlv_at = at;
		if (type != NULL) {
			*type = tlv_type;
		}
		if (value != NULL) {
			*value = area + tlv_at;
		}
		if (value_length != NULL) {
			*value_length = tlv_length;
		}
		*cursor = tlv_at + tlv_length;
	}
	return VNDEF_TLV_OK;
}

/* The first TLV of this type: 1 found, 0 absent, VNDEF_TLV_ERROR a TLV that does not fit. */
VNDEF_FN int
vndef_tlv_find(const uint8_t *area, unsigned length, uint8_t wanted, const uint8_t **value,
    unsigned *value_length)
{
	unsigned cursor = 0;
	uint8_t type;
	const uint8_t *found = NULL;
	unsigned found_length = 0;
	int step;

	for (;;) {
		step = vndef_tlv_next(area, length, &cursor, &type, &found, &found_length);
		if (step != VNDEF_TLV_OK) {
			return step;
		}
		if (type == wanted) {
			if (value != NULL) {
				*value = found;
			}
			if (value_length != NULL) {
				*value_length = found_length;
			}
			return 1;
		}
	}
}

/* The NDEF TLV of a Type 2 data area: 1 with the message, 0 when the area carries none. */
VNDEF_FN int
vndef_t2t_find_ndef(const uint8_t *area, unsigned length, const uint8_t **message,
    unsigned *message_length)
{
	return vndef_tlv_find(area, length, VNDEF_TLV_NDEF, message, message_length) == 1 ? 1 : 0;
}

/* ---- Type 2 Tag capability container ------------------------------------------------------------ */

/*
 * The capability container of page 3: E1h, the mapping version (1.x), the data area's size in
 * units of eight octets, and the access byte. The low nibble of the access byte is the write
 * access; 0Fh means the area is read-only in the container's own terms.
 */
struct vndef_t2t_cc {
	uint8_t valid;
	uint8_t magic;
	uint8_t version;
	uint8_t size_field;
	uint8_t access;
	unsigned capacity;              /* size_field * 8 */
	uint8_t read_only;
};

VNDEF_FN int
vndef_t2t_cc_parse(const uint8_t *cc, unsigned length, struct vndef_t2t_cc *out)
{
	struct vndef_t2t_cc parsed;
	unsigned capacity;

	if (out == NULL) {
		return 0;
	}
	vndef_zero(&parsed, (unsigned)sizeof(parsed));
	if (cc == NULL || length < VNDEF_T2T_CC_MIN) {
		return 0;
	}
	parsed.magic = cc[0];
	parsed.version = cc[1];
	parsed.size_field = cc[2];
	parsed.access = cc[3];
	capacity = (unsigned)cc[2] * 8u;
	if (parsed.magic != 0xE1) {
		return 0;               /* not a Type 2 capability container */
	}
	if ((parsed.version >> 4) != 1) {
		return 0;               /* the mapping version is not 1.x */
	}
	if (capacity < 16 || capacity > VNDEF_T2T_MAX_CAPACITY) {
		return 0;
	}
	parsed.capacity = capacity;
	parsed.read_only = (parsed.access & 0x0Fu) == 0x0Fu ? 1 : 0;
	parsed.valid = 1;
	*out = parsed;
	return 1;
}

/* The same container inside the sixteen octets a READ of page 0 answers: page 3 is 12..15. */
VNDEF_FN int
vndef_t2t_cc_from_window(const uint8_t *window, unsigned length, struct vndef_t2t_cc *out)
{
	if (window == NULL || length < 16) {
		return 0;
	}
	return vndef_t2t_cc_parse(window + 12, length - 12, out);
}

/* ---- Type 4 Tag --------------------------------------------------------------------------------- */

/*
 * The capability container of a Type 4 tag (file E103h):
 *   CCLEN (2), mapping version (1), MLe (2), MLc (2), then TLVs. The NDEF File Control TLV (04h,
 *   six octets: file id, maximum NDEF size, read access, write access) is the one that matters;
 *   06h is its extended form with the same first six octets.
 */
struct vndef_t4t_cc {
	uint8_t valid;
	unsigned cclen;
	uint8_t mapping_version;
	unsigned mle;
	unsigned mlc;
	uint8_t have_file_tlv;
	unsigned file;
	unsigned max_ndef;
	uint8_t read_access;
	uint8_t write_access;
};

VNDEF_FN int
vndef_t4t_cc_parse(const uint8_t *cc, unsigned length, struct vndef_t4t_cc *out)
{
	struct vndef_t4t_cc parsed;
	unsigned cursor, tlv_length;
	const uint8_t *tlv_value;
	uint8_t type;
	int step;

	if (out == NULL) {
		return 0;
	}
	vndef_zero(&parsed, (unsigned)sizeof(parsed));
	if (cc == NULL || length < 7) {
		return 0;
	}
	parsed.cclen = vndef_be16(cc);
	if (parsed.cclen < 7 || parsed.cclen > length) {
		return 0;
	}
	parsed.mapping_version = cc[2];
	parsed.mle = vndef_be16(cc + 3);
	parsed.mlc = vndef_be16(cc + 5);
	cursor = 7;
	while (cursor < parsed.cclen) {
		tlv_value = NULL;
		tlv_length = 0;
		step = vndef_tlv_next(cc, parsed.cclen, &cursor, &type, &tlv_value, &tlv_length);
		if (step != VNDEF_TLV_OK) {
			break;
		}
		if ((type == 0x04 || type == 0x06) && tlv_length >= 6 && tlv_value != NULL) {
			parsed.file = vndef_be16(tlv_value);
			parsed.max_ndef = vndef_be16(tlv_value + 2);
			parsed.read_access = tlv_value[4];
			parsed.write_access = tlv_value[5];
			parsed.have_file_tlv = 1;
			break;
		}
	}
	parsed.valid = 1;
	*out = parsed;
	return 1;
}

/* The NLEN of the NDEF file: its first two octets, big-endian. */
VNDEF_FN int
vndef_t4t_ndef_length(const uint8_t *two_bytes, unsigned length, unsigned *nlen)
{
	if (two_bytes == NULL || length < 2 || nlen == NULL) {
		return 0;
	}
	*nlen = vndef_be16(two_bytes);
	return *nlen != 0;
}

/*
 * Command APDUs, short form only (Lc and Le one octet each: an offset is at most 7FFEh, a body at
 * most 255 octets). Each returns the command's length, 0 when the caller's buffer is too small or
 * a field does not fit. SELECT by name is case 4, so its last octet is Le = 00h.
 */
VNDEF_FN unsigned
vndef_t4t_apdu_select_ndef_app(uint8_t *out, unsigned capacity, int version1)
{
	static const uint8_t aid_version2[VNDEF_T4T_AID_LENGTH] = {
		0xD2, 0x76, 0x00, 0x00, 0x85, 0x01, 0x01
	};
	static const uint8_t aid_version1[VNDEF_T4T_AID_LENGTH] = {
		0xD2, 0x76, 0x00, 0x00, 0x85, 0x01, 0x00
	};
	const uint8_t *aid = version1 != 0 ? aid_version1 : aid_version2;
	unsigned i;

	if (out == NULL || capacity < 6 + VNDEF_T4T_AID_LENGTH) {
		return 0;
	}
	out[0] = VNDEF_APDU_CLA_ISO;
	out[1] = VNDEF_APDU_INS_SELECT;
	out[2] = 0x04;                  /* select by name */
	out[3] = 0x00;                  /* the first or only occurrence */
	out[4] = (uint8_t)VNDEF_T4T_AID_LENGTH;
	for (i = 0; i < VNDEF_T4T_AID_LENGTH; i++) {
		out[5 + i] = aid[i];
	}
	out[5 + VNDEF_T4T_AID_LENGTH] = 0x00;   /* Le: the FCI, when the tag carries one */
	return 6 + VNDEF_T4T_AID_LENGTH;
}

VNDEF_FN unsigned
vndef_t4t_apdu_select_file(uint8_t *out, unsigned capacity, unsigned file)
{
	if (out == NULL || capacity < 7 || file > 0xFFFF) {
		return 0;
	}
	out[0] = VNDEF_APDU_CLA_ISO;
	out[1] = VNDEF_APDU_INS_SELECT;
	out[2] = 0x00;                  /* select by file identifier */
	out[3] = 0x0C;                  /* no FCI */
	out[4] = 0x02;
	out[5] = (uint8_t)(file >> 8);
	out[6] = (uint8_t)file;
	return 7;
}

VNDEF_FN unsigned
vndef_t4t_apdu_read_binary(uint8_t *out, unsigned capacity, unsigned offset, unsigned count)
{
	if (out == NULL || capacity < 5 || offset > 0x7FFF || count == 0 || count > 255) {
		return 0;
	}
	out[0] = VNDEF_APDU_CLA_ISO;
	out[1] = VNDEF_APDU_INS_READ;
	out[2] = (uint8_t)(offset >> 8);
	out[3] = (uint8_t)offset;
	out[4] = (uint8_t)count;        /* Le */
	return 5;
}

VNDEF_FN unsigned
vndef_t4t_apdu_update_binary(uint8_t *out, unsigned capacity, unsigned offset,
    const uint8_t *data, unsigned length)
{
	unsigned i;

	if (out == NULL || data == NULL || length == 0 || length > 255 || offset > 0x7FFF ||
	    capacity < 5 + length) {
		return 0;
	}
	out[0] = VNDEF_APDU_CLA_ISO;
	out[1] = VNDEF_APDU_INS_UPDATE;
	out[2] = (uint8_t)(offset >> 8);
	out[3] = (uint8_t)offset;
	out[4] = (uint8_t)length;
	for (i = 0; i < length; i++) {
		out[5 + i] = data[i];
	}
	return 5 + length;
}

/* The status word of a response APDU: its last two octets, 0 when there are fewer than two. */
VNDEF_FN unsigned
vndef_apdu_sw(const uint8_t *response, unsigned length)
{
	if (response == NULL || length < 2) {
		return 0;
	}
	return vndef_be16(response + length - 2);
}

/* 9000h is the only "done": 61xx/6Cxx ask for a GET RESPONSE, which this port never sends. */
VNDEF_FN int
vndef_apdu_sw_ok(unsigned sw)
{
	return sw == VNDEF_SW_OK;
}

/* ---- NDEF messages ------------------------------------------------------------------------------ */

/*
 * One record's header and where its parts are; the pointers point into the caller's message. A
 * record set (chunked, CF = 1) is refused: no tag in this port's field has ever been chunked.
 */
struct vndef_ndef_record {
	uint8_t flags;
	uint8_t tnf;
	uint8_t message_begin;
	uint8_t message_end;
	uint8_t type_length;
	uint8_t id_length;
	const uint8_t *type;
	const uint8_t *id;
	const uint8_t *payload;
	unsigned payload_length;
	unsigned consumed;              /* the record's octets, header included */
};

VNDEF_FN int
vndef_ndef_first_record(const uint8_t *message, unsigned length, struct vndef_ndef_record *out)
{
	struct vndef_ndef_record parsed;
	unsigned at, payload_length, header;

	if (message == NULL || out == NULL || length < 3) {
		return 0;
	}
	vndef_zero(&parsed, (unsigned)sizeof(parsed));
	parsed.flags = message[0];
	parsed.tnf = (uint8_t)(message[0] & VNDEF_NDEF_TNF_MASK);
	parsed.message_begin = (message[0] & VNDEF_NDEF_MB) != 0 ? 1 : 0;
	parsed.message_end = (message[0] & VNDEF_NDEF_ME) != 0 ? 1 : 0;
	if ((message[0] & VNDEF_NDEF_CF) != 0 || parsed.tnf == VNDEF_NDEF_TNF_RESERVED) {
		return 0;
	}
	parsed.type_length = message[1];
	at = 2;
	if ((message[0] & VNDEF_NDEF_SR) != 0) {
		payload_length = message[at];
		at++;
	} else {
		if (at + 4 > length) {
			return 0;
		}
		payload_length = ((unsigned)message[at] << 24) | ((unsigned)message[at + 1] << 16) |
		    ((unsigned)message[at + 2] << 8) | (unsigned)message[at + 3];
		at += 4;
	}
	if ((message[0] & VNDEF_NDEF_IL) != 0) {
		if (at >= length) {
			return 0;
		}
		parsed.id_length = message[at];
		at++;
	}
	header = at;
	if ((unsigned)parsed.type_length > length - header) {
		return 0;
	}
	if ((unsigned)parsed.id_length > length - header - parsed.type_length) {
		return 0;
	}
	if (payload_length > length - header - parsed.type_length - parsed.id_length) {
		return 0;
	}
	parsed.type = message + header;
	parsed.id = message + header + parsed.type_length;
	parsed.payload = parsed.id + parsed.id_length;
	parsed.payload_length = payload_length;
	parsed.consumed = header + parsed.type_length + parsed.id_length + payload_length;
	*out = parsed;
	return 1;
}

/* Is this blob an NDEF message at all? The detector the bridge's Type 2 sniffer uses. */
VNDEF_FN int
vndef_ndef_message_ok(const uint8_t *message, unsigned length)
{
	struct vndef_ndef_record record;

	if (!vndef_ndef_first_record(message, length, &record)) {
		return 0;
	}
	return record.message_begin != 0;
}

/*
 * A Text record's payload (NFC Forum Text RTD): the status byte (bit 7 UTF-16, bits 5..0 the
 * language code's length), the language code, then the text. UTF-16 is degraded for the log line
 * -- a code unit below 20h becomes '.', one above 7Eh '?' -- because the console takes bytes.
 */
struct vndef_ndef_text {
	uint8_t valid;
	uint8_t utf16;
	char language[VNDEF_NDEF_LANGUAGE_MAX];
	unsigned language_length;
	char text[VNDEF_NDEF_TEXT_MAX];
	unsigned text_length;
};

VNDEF_FN unsigned
vndef_ndef_decode_text(const struct vndef_ndef_record *record, struct vndef_ndef_text *out)
{
	struct vndef_ndef_text parsed;
	unsigned language_length, at, i;

	if (out == NULL) {
		return 0;
	}
	vndef_zero(&parsed, (unsigned)sizeof(parsed));
	if (record == NULL || record->payload == NULL || record->payload_length < 1) {
		return 0;
	}
	parsed.utf16 = (record->payload[0] & 0x80) != 0 ? 1 : 0;
	language_length = record->payload[0] & 0x3Fu;
	if (1 + language_length > record->payload_length) {
		return 0;
	}
	parsed.language_length = language_length < VNDEF_NDEF_LANGUAGE_MAX - 1 ?
	    language_length : VNDEF_NDEF_LANGUAGE_MAX - 1;
	for (i = 0; i < parsed.language_length; i++) {
		parsed.language[i] = (char)record->payload[1 + i];
	}
	parsed.language[parsed.language_length] = 0;
	at = 1 + language_length;
	if (parsed.utf16 != 0) {
		unsigned units = (record->payload_length - at) / 2;

		for (i = 0; i < units && parsed.text_length < VNDEF_NDEF_TEXT_MAX - 1; i++) {
			unsigned unit = ((unsigned)record->payload[at + 2 * i] << 8) |
			    (unsigned)record->payload[at + 2 * i + 1];

			if (unit < 0x20) {
				parsed.text[parsed.text_length] = '.';
			} else if (unit < 0x7F) {
				parsed.text[parsed.text_length] = (char)unit;
			} else {
				parsed.text[parsed.text_length] = '?';
			}
			parsed.text_length++;
		}
	} else {
		unsigned remaining = record->payload_length - at;

		for (i = 0; i < remaining && parsed.text_length + 3 < VNDEF_NDEF_TEXT_MAX; i++) {
			uint8_t byte = record->payload[at + i];

			if (byte == '"' || byte == '\\') {
				parsed.text[parsed.text_length] = '\\';
				parsed.text_length++;
				parsed.text[parsed.text_length] = (char)byte;
				parsed.text_length++;
			} else if (byte >= 0x20 && byte < 0x7F) {
				parsed.text[parsed.text_length] = (char)byte;
				parsed.text_length++;
			} else if (byte >= 0x80) {
				parsed.text[parsed.text_length] = (char)byte;   /* UTF-8 as it came */
				parsed.text_length++;
			} else {
				parsed.text[parsed.text_length] = '.';
				parsed.text_length++;
			}
		}
	}
	parsed.text[parsed.text_length] = 0;
	parsed.valid = 1;
	*out = parsed;
	return 1;
}

/*
 * A URI record's payload (NFC Forum URI RTD): the identifier code, then the rest of the URI. The
 * table is the RTD's own, 36 entries; an unknown code is shown as "(code NN)" instead of guessed.
 */
VNDEF_FN unsigned
vndef_ndef_decode_uri(const struct vndef_ndef_record *record, char *out, unsigned capacity,
    unsigned *out_length)
{
	static const char *const prefixes[0x24] = {
		"", "http://www.", "https://www.", "http://", "https://", "tel:", "mailto:",
		"ftp://anonymous:anonymous@", "ftp://ftp.", "ftps://", "sftp://", "smb://", "nfs://",
		"ftp://", "dav://", "news:", "telnet://", "imap:", "rtsp://", "urn:", "pop:", "sip:",
		"sips:", "tftp:", "btspp://", "btl2cap://", "btgoep://", "tcpobex://", "irdaobex://",
		"file://", "urn:epc:id:", "urn:epc:tag:", "urn:epc:pat:", "urn:epc:raw:", "urn:epc:",
		"urn:nfc:"
	};
	char *at = out;
	unsigned left = capacity, i, remaining;
	uint8_t code;

	if (out == NULL || capacity == 0) {
		return 0;
	}
	out[0] = 0;
	if (out_length != NULL) {
		*out_length = 0;
	}
	if (record == NULL || record->payload == NULL || record->payload_length < 1) {
		return 0;
	}
	code = record->payload[0];
	if (code < 0x24) {
		at = vndef_put_str(at, &left, prefixes[code]);
	} else {
		static const char hex[16] = {
			'0', '1', '2', '3', '4', '5', '6', '7', '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'
		};

		at = vndef_put_str(at, &left, "(code ");
		if (left > 4) {
			*at++ = hex[(code >> 4) & 0x0F];
			*at++ = hex[code & 0x0F];
			*at = 0;
			left -= 2;
		}
		at = vndef_put_str(at, &left, ")");
	}
	remaining = record->payload_length - 1;
	for (i = 0; i < remaining && left > 1; i++) {
		uint8_t byte = record->payload[1 + i];

		if (byte >= 0x20 && byte < 0x7F) {
			*at++ = (char)byte;
		} else if (byte >= 0x80) {
			*at++ = (char)byte;
		} else {
			*at++ = '.';
		}
		left--;
		*at = 0;
	}
	if (out_length != NULL) {
		*out_length = (unsigned)(at - out);
	}
	return (unsigned)(at - out);
}

/* ---- formatting for the log --------------------------------------------------------------------- */

/* "04:a2:1b:3c:5d:6e:80", most significant first unless the UID says otherwise. */
VNDEF_FN unsigned
vndef_format_uid(char *out, unsigned capacity, const struct vndef_tag *tag)
{
	char *at = out;
	unsigned left = capacity;
	unsigned i;

	if (out == NULL || capacity == 0) {
		return 0;
	}
	out[0] = 0;
	if (tag == NULL || tag->uid_length == 0) {
		at = vndef_put_str(at, &left, "-");
		return (unsigned)(at - out);
	}
	for (i = 0; i < tag->uid_length && left > 3; i++) {
		unsigned index = tag->reverse_uid != 0 ? (unsigned)tag->uid_length - 1 - i : i;

		if (i != 0) {
			at = vndef_put_str(at, &left, ":");
		}
		at = vndef_put_hex8(at, &left, tag->uid[index]);
	}
	return (unsigned)(at - out);
}

/* A discovered tag as one line: id, protocol, technology, UID, SAK, ATQA, and the NTF type. */
VNDEF_FN unsigned
vndef_format_discover(char *out, unsigned capacity, const struct vndef_discover *discover)
{
	char *at = out;
	unsigned left = capacity;
	const struct vndef_tag *tag;
	char uid[3 * VNDEF_UID_MAX + 4];

	if (out == NULL || capacity == 0 || discover == NULL) {
		return 0;
	}
	out[0] = 0;
	tag = &discover->tag;
	at = vndef_put_str(at, &left, "id=");
	at = vndef_put_dec(at, &left, discover->rf_disc_id);
	at = vndef_put_str(at, &left, " protocol=");
	at = vndef_put_str(at, &left, vndef_protocol_name(discover->rf_protocol));
	at = vndef_put_str(at, &left, " tech=");
	at = vndef_put_str(at, &left, vndef_tech_name(discover->tech_mode));
	at = vndef_put_str(at, &left, " uid=");
	(void)vndef_format_uid(uid, (unsigned)sizeof(uid), tag);
	at = vndef_put_str(at, &left, uid);
	if (tag->have_sak != 0) {
		at = vndef_put_str(at, &left, " sak=0x");
		at = vndef_put_hex8(at, &left, tag->sak);
	}
	if (tag->uid_length != 0 && tag->tech_mode == VNDEF_TECH_A_POLL) {
		at = vndef_put_str(at, &left, " atqa=0x");
		at = vndef_put_hex8(at, &left, tag->atqa[0]);
		at = vndef_put_hex8(at, &left, tag->atqa[1]);
	}
	if (tag->tech_mode == VNDEF_TECH_V_POLL) {
		at = vndef_put_str(at, &left, " dsfid=0x");
		at = vndef_put_hex8(at, &left, tag->dsfid);
	}
	if (discover->notification_type == VNDEF_DISC_MORE) {
		at = vndef_put_str(at, &left, " more");
	} else if (discover->notification_type == VNDEF_DISC_LAST) {
		at = vndef_put_str(at, &left, " last");
	}
	return (unsigned)(at - out);
}

/* The same line for an activation: interface, payload ceiling, credits and the ATS when there is one. */
VNDEF_FN unsigned
vndef_format_tag(char *out, unsigned capacity, const struct vndef_activated *activated)
{
	char *at = out;
	unsigned left = capacity;
	const struct vndef_tag *tag;
	char uid[3 * VNDEF_UID_MAX + 4];
	unsigned i;

	if (out == NULL || capacity == 0 || activated == NULL) {
		return 0;
	}
	out[0] = 0;
	tag = &activated->tag;
	at = vndef_put_str(at, &left, "id=");
	at = vndef_put_dec(at, &left, activated->rf_disc_id);
	at = vndef_put_str(at, &left, " interface=");
	at = vndef_put_str(at, &left, vndef_interface_name(activated->rf_interface));
	at = vndef_put_str(at, &left, " protocol=");
	at = vndef_put_str(at, &left, vndef_protocol_name(activated->rf_protocol));
	at = vndef_put_str(at, &left, " tech=");
	at = vndef_put_str(at, &left, vndef_tech_name(activated->tech_mode));
	at = vndef_put_str(at, &left, " max=");
	at = vndef_put_dec(at, &left, activated->max_payload);
	at = vndef_put_str(at, &left, " credits=");
	at = vndef_put_dec(at, &left, activated->credits);
	at = vndef_put_str(at, &left, " uid=");
	(void)vndef_format_uid(uid, (unsigned)sizeof(uid), tag);
	at = vndef_put_str(at, &left, uid);
	if (tag->have_sak != 0) {
		at = vndef_put_str(at, &left, " sak=0x");
		at = vndef_put_hex8(at, &left, tag->sak);
	}
	if (tag->uid_length != 0 && tag->tech_mode == VNDEF_TECH_A_POLL) {
		at = vndef_put_str(at, &left, " atqa=0x");
		at = vndef_put_hex8(at, &left, tag->atqa[0]);
		at = vndef_put_hex8(at, &left, tag->atqa[1]);
	}
	if (tag->tech_mode == VNDEF_TECH_V_POLL) {
		at = vndef_put_str(at, &left, " dsfid=0x");
		at = vndef_put_hex8(at, &left, tag->dsfid);
	}
	if (activated->ats_length != 0) {
		at = vndef_put_str(at, &left, " ats=");
		for (i = 0; i < activated->ats_length; i++) {
			if (i != 0) {
				at = vndef_put_str(at, &left, ":");
			}
			at = vndef_put_hex8(at, &left, activated->ats[i]);
		}
	}
	return (unsigned)(at - out);
}

/*
 * An NDEF message as one line: text="..." for a Text record, uri="..." for a URI record, the MIME
 * type and size for a media record, a short description of anything else. The same shape as
 * vayu_nfc.c's ndef_describe(), so a host-test line reads like a phone line.
 */
VNDEF_FN unsigned
vndef_format_ndef(char *out, unsigned capacity, const uint8_t *message, unsigned length)
{
	char *at = out;
	unsigned left = capacity;
	struct vndef_ndef_record record;
	unsigned i;

	if (out == NULL || capacity == 0) {
		return 0;
	}
	out[0] = 0;
	if (!vndef_ndef_first_record(message, length, &record)) {
		at = vndef_put_str(at, &left, "bad record");
		return (unsigned)(at - out);
	}
	if (record.tnf == VNDEF_NDEF_TNF_WELL_KNOWN && record.type_length == 1 &&
	    record.type[0] == 'T') {
		struct vndef_ndef_text text;

		if (vndef_ndef_decode_text(&record, &text) != 0) {
			at = vndef_put_str(at, &left, "text=\"");
			at = vndef_put_str(at, &left, text.text);
			at = vndef_put_str(at, &left, "\" language=");
			at = vndef_put_str(at, &left, text.language[0] != 0 ? text.language : "-");
			if (text.utf16 != 0) {
				at = vndef_put_str(at, &left, " utf16");
			}
		} else {
			at = vndef_put_str(at, &left, "text record, payload too short");
		}
	} else if (record.tnf == VNDEF_NDEF_TNF_WELL_KNOWN && record.type_length == 1 &&
	    record.type[0] == 'U') {
		char uri[VNDEF_NDEF_TEXT_MAX];

		(void)vndef_ndef_decode_uri(&record, uri, (unsigned)sizeof(uri), NULL);
		at = vndef_put_str(at, &left, "uri=\"");
		at = vndef_put_str(at, &left, uri);
		at = vndef_put_str(at, &left, "\"");
	} else if (record.tnf == VNDEF_NDEF_TNF_MIME) {
		at = vndef_put_str(at, &left, "mime=\"");
		for (i = 0; i < record.type_length && left > 1; i++) {
			uint8_t byte = record.type[i];

			*at++ = (byte >= 0x20 && byte < 0x7F) ? (char)byte : '.';
			left--;
			*at = 0;
		}
		at = vndef_put_str(at, &left, "\" bytes=");
		at = vndef_put_dec(at, &left, record.payload_length);
	} else {
		at = vndef_put_str(at, &left, "tnf=");
		at = vndef_put_dec(at, &left, record.tnf);
		at = vndef_put_str(at, &left, " type=");
		at = vndef_put_dec(at, &left, record.type_length);
		at = vndef_put_str(at, &left, " bytes=");
		at = vndef_put_dec(at, &left, record.payload_length);
	}
	if (record.message_end != 0) {
		at = vndef_put_str(at, &left, " me");
	}
	return (unsigned)(at - out);
}

VNDEF_END_DECLS

#endif /* _SYS_VAYU_NFC_NDEF_H_ */
