/*
 * test_f31_nfc_ndef.c -- the host test of sys/vayu_nfc_ndef.h (round f31, track 2).
 *
 * Build and run:
 *   gcc -Wall -Wextra -Werror -O2 -I. -o test_f31_nfc_ndef test_f31_nfc_ndef.c
 *   ./test_f31_nfc_ndef
 *
 * What it proves, packet by packet:
 *   1. CORE_RESET_RSP/NTF in both NCI layouts, including the Status octet the nx reference lost
 *      (report §3.6) and the version/manufacturer fields that decide CORE_INIT and the 2F 19
 *      answer. The hint-versus-heuristic case is tested on purpose.
 *   2. RF_DISCOVER_NTF is 61 03 and 61 04 is refused (§3.5); NFC-A/B/F/V technology parameters;
 *      a notification with no NTF-type octet.
 *   3. RF_INTF_ACTIVATED_NTF 61 05 for a MIFARE Ultralight (T2T, Frame interface) and an ISO-DEP
 *      T4T tag with an ATS, plus the deactivate 61 06.
 *   4. Type 2 TLV walking (NULL TLVs, the three-octet length, a terminator, an overrun), the
 *      capability container, the NDEF TLV of a real Ultralight area.
 *   5. Type 4: the CC file, the NDEF file control TLV, SELECT by name/file, READ BINARY,
 *      UPDATE BINARY, status words.
 *   6. NDEF records: Text (UTF-8 and UTF-16), URI (with the RTD prefix table), a non-short
 *      record, and the four malformed shapes that must be refused.
 *   7. The log formatters, including buffers of 1..8 bytes (no overrun, always terminated).
 *   8. A truncation sweep over every valid frame and a deterministic pseudo-random fuzz
 *      (200 000 frames) through every parser and formatter, with canaries around each output
 *      buffer: no crash, no read past a frame, no write past a buffer.
 *
 * Exit status 0 when every check passed, 1 otherwise.
 */

#include <stdio.h>
#include <string.h>

#include "vayu_nfc_ndef.h"

static int checks;
static int failures;

static void
check(int ok, const char *name)
{
	checks++;
	if (!ok) {
		failures++;
		printf("FAIL %s\n", name);
	}
}

static void
check_uint(unsigned got, unsigned want, const char *name)
{
	checks++;
	if (got != want) {
		failures++;
		printf("FAIL %s: got %u (0x%x), want %u (0x%x)\n", name, got, got, want, want);
	}
}

static void
check_int(int got, int want, const char *name)
{
	checks++;
	if (got != want) {
		failures++;
		printf("FAIL %s: got %d, want %d\n", name, got, want);
	}
}

static void
check_str(const char *got, const char *want, const char *name)
{
	checks++;
	if (strcmp(got, want) != 0) {
		failures++;
		printf("FAIL %s:\n  got  \"%s\"\n  want \"%s\"\n", name, got, want);
	}
}

static void
check_bytes(const uint8_t *got, const uint8_t *want, unsigned length, const char *name)
{
	checks++;
	if (memcmp(got, want, length) != 0) {
		unsigned i;

		failures++;
		printf("FAIL %s:\n  got ", name);
		for (i = 0; i < length; i++) {
			printf("%02x ", got[i]);
		}
		printf("\n  want ");
		for (i = 0; i < length; i++) {
			printf("%02x ", want[i]);
		}
		printf("\n");
	}
}

/* ---- real frames ------------------------------------------------------------------------------- */

/*
 * CORE_RESET_NTF, NCI 1.0, as the PN553 sends it after 20 00 01 00 (keep configuration):
 *   payload [Status 00][NCI Version 10][Mfr 04 (NXP)][Mfr Info Len 03][01 02 03]
 */
static const uint8_t reset_ntf_nci1[] = {
	0x60, 0x00, 0x07, 0x00, 0x10, 0x04, 0x03, 0x01, 0x02, 0x03
};

/* The same notification in NCI 2.0's layout: Status, Trigger, Configuration Status, Version, Mfr, Len, Info. */
static const uint8_t reset_ntf_nci2[] = {
	0x60, 0x00, 0x09, 0x00, 0x00, 0x01, 0x20, 0x04, 0x03, 0x01, 0x02, 0x03
};

/* No manufacturer information at all, both layouts. */
static const uint8_t reset_ntf_nci1_empty[] = { 0x60, 0x00, 0x04, 0x00, 0x10, 0x04, 0x00 };
static const uint8_t reset_ntf_nci2_empty[] = {
	0x60, 0x00, 0x06, 0x00, 0x00, 0x01, 0x20, 0x04, 0x00
};

/*
 * MIFARE Ultralight / NTAG under NFC-A: ATQA 4400, NFCID1 04 a2 1b 3c 5d 6e 80, SEL_RES 00.
 * RF_DISCOVER_NTF payload: [id 01][proto 02 (T2T)][tech 00 (NFC-A poll)][tlen 0c][params][00 last]
 */
static const uint8_t discover_t2t[] = {
	0x61, 0x03, 0x11, 0x01, 0x02, 0x00, 0x0c,
	0x44, 0x00, 0x07, 0x04, 0xa2, 0x1b, 0x3c, 0x5d, 0x6e, 0x80, 0x01, 0x00,
	0x00
};

/* The same tag activated in the Frame interface: id, if 01, proto 02, tech 00, max 20, credits 01. */
static const uint8_t activated_t2t[] = {
	0x61, 0x05, 0x17, 0x01, 0x01, 0x02, 0x00, 0x20, 0x01, 0x0c,
	0x44, 0x00, 0x07, 0x04, 0xa2, 0x1b, 0x3c, 0x5d, 0x6e, 0x80, 0x01, 0x00,
	0x00, 0x00, 0x00, 0x00
};

/*
 * An ISO-DEP Type 4 tag: SAK 20h (the ISO-DEP bit), activation parameters = ATS 05 78 80 71 00.
 * RF_INTF_ACTIVATED_NTF: [id 01][if 02 ISO-DEP][proto 04][tech 00][max 27][credits 01][tlen 0c]
 * [params][03 data exchange][00 tx][00 rx][05 act len][ats]
 */
static const uint8_t activated_t4t[] = {
	0x61, 0x05, 0x1c, 0x01, 0x02, 0x04, 0x00, 0x27, 0x01, 0x0c,
	0x44, 0x00, 0x07, 0x04, 0xa2, 0x1b, 0x3c, 0x5d, 0x6e, 0x80, 0x01, 0x20,
	0x03, 0x00, 0x00, 0x05, 0x05, 0x78, 0x80, 0x71, 0x00
};

static const uint8_t deactivated[] = { 0x61, 0x06, 0x02, 0x01, 0x08 };

/* An NFC-B tag: SENSB_RES length 0d, SENSB_RES 50 01 02 03 04 then zeros, NTF type 00. */
static const uint8_t discover_b[] = {
	0x61, 0x03, 0x13, 0x02, 0x01, 0x01, 0x0e,
	0x0d, 0x50, 0x01, 0x02, 0x03, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00
};

/* An NFC-F (FeliCa) tag: bit rate 00, SENSF_RES length 0f, 01, NFCID2 01..08, then zeros. */
static const uint8_t discover_f[] = {
	0x61, 0x03, 0x16, 0x03, 0x03, 0x02, 0x11,
	0x00, 0x0f, 0x01, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00,
	0x00
};

/* An NFC-V (ISO 15693) tag: RES_FLAG 00, DSFID ab, UID 01..08. */
static const uint8_t discover_v[] = {
	0x61, 0x03, 0x0f, 0x04, 0x06, 0x06, 0x0a,
	0x00, 0xab, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
	0x00
};

/*
 * A Type 2 tag's data area (page 4 on): the NDEF TLV 03h, its length, the message, the terminator.
 * The message is one short Text record: D1 01 08 "T" 02 "en" "Hello".
 */
static const uint8_t t2t_text_area[] = {
	0x03, 0x0c,
	0xd1, 0x01, 0x08, 0x54, 0x02, 0x65, 0x6e, 0x48, 0x65, 0x6c, 0x6c, 0x6f,
	0xfe
};

/* The same area with a URI record: D1 01 0f "U" 04 "example.com/x". */
static const uint8_t t2t_uri_area[] = {
	0x00, 0x00,                                 /* two NULL TLVs before the NDEF TLV */
	0x03, 0x12,
	0xd1, 0x01, 0x0e, 0x55, 0x04, 0x65, 0x78, 0x61, 0x6d, 0x70, 0x6c, 0x65,
	0x2e, 0x63, 0x6f, 0x6d, 0x2f, 0x78,
	0xfe
};

/* Capability container of page 3: E1h, mapping version 1.0, 18h * 8 = 192 bytes, access 00h. */
static const uint8_t t2t_cc[] = { 0xE1, 0x10, 0x18, 0x00 };

/* The sixteen bytes a READ of page 0 answers: UID, lock bytes, then the container at 12..15. */
static const uint8_t t2t_window0[] = {
	0x04, 0xa2, 0x1b, 0x3c, 0x5d, 0x6e, 0x80, 0x00,
	0x00, 0x00, 0x00, 0x00, 0xe1, 0x10, 0x18, 0x00
};

/* A Type 4 capability container: CCLEN 000f, v2.0, MLe 003b, MLc 0034, TLV 04 06 E104 03e8 00 00. */
static const uint8_t t4t_cc[] = {
	0x00, 0x0f, 0x20, 0x00, 0x3b, 0x00, 0x34,
	0x04, 0x06, 0xe1, 0x04, 0x03, 0xe8, 0x00, 0x00
};

static void
test_frame_helpers(void)
{
	uint8_t long_frame[VNDEF_NCI_MAX_FRAME];

	check_int(vndef_frame_ok(reset_ntf_nci1, sizeof(reset_ntf_nci1)), 1, "frame_ok ntf nci1");
	check_int(vndef_frame_ok(reset_ntf_nci1, sizeof(reset_ntf_nci1) - 1), 0,
	    "frame_ok refuses a short frame");
	check_int(vndef_frame_ok(reset_ntf_nci1, sizeof(reset_ntf_nci1) + 1), 0,
	    "frame_ok refuses a long frame");
	check_int(vndef_frame_ok(NULL, 4), 0, "frame_ok refuses NULL");
	check_int(vndef_frame_ok(reset_ntf_nci1, 2), 0, "frame_ok refuses a header alone");
	memset(long_frame, 0, sizeof(long_frame));
	long_frame[2] = 0xff;
	check_int(vndef_frame_ok(long_frame, VNDEF_NCI_MAX_FRAME), 1, "frame_ok takes 3 + 255");
	check_int(vndef_frame_ok(long_frame, VNDEF_NCI_MAX_FRAME + 1), 0, "frame_ok refuses 259");

	check_uint(vndef_frame_mt(reset_ntf_nci1), 3, "frame_mt of 60");
	check_uint(vndef_frame_gid(reset_ntf_nci1), 0, "frame_gid of 60");
	check_uint(vndef_frame_oid(reset_ntf_nci1), 0, "frame_oid of 60 00");
	check_uint(vndef_frame_gid(activated_t2t), 1, "frame_gid of 61");
	check_uint(vndef_frame_oid(activated_t2t), 5, "frame_oid of 61 05");
	check_uint(vndef_frame_oid(discover_t2t), 3, "frame_oid of 61 03");

	check_int(vndef_ntf_kind(reset_ntf_nci2, sizeof(reset_ntf_nci2)), VNDEF_NTF_CORE_RESET,
	    "ntf_kind core reset");
	check_int(vndef_ntf_kind(discover_t2t, sizeof(discover_t2t)), VNDEF_NTF_RF_DISCOVER,
	    "ntf_kind discover (OID 03)");
	check_int(vndef_ntf_kind(activated_t2t, sizeof(activated_t2t)), VNDEF_NTF_RF_ACTIVATED,
	    "ntf_kind activated");
	check_int(vndef_ntf_kind(deactivated, sizeof(deactivated)), VNDEF_NTF_RF_DEACTIVATE,
	    "ntf_kind deactivate");
}

static void
test_core_reset_rsp(void)
{
	/* 40 00 03 00 10 00: the PN553's own NCI 1.0 answer to 20 00 01 00. */
	static const uint8_t rsp_nci1[] = { 0x40, 0x00, 0x03, 0x00, 0x10, 0x00 };
	/* 40 00 01 00: the 1-octet answer that only an NCI 2.0 chip gives. */
	static const uint8_t rsp_nci2[] = { 0x40, 0x00, 0x01, 0x00 };
	static const uint8_t rsp_odd[] = { 0x40, 0x00, 0x02, 0x00, 0x10 };
	struct vndef_core_reset_rsp rsp;

	memset(&rsp, 0, sizeof(rsp));
	check_int(vndef_parse_core_reset_rsp(rsp_nci1, sizeof(rsp_nci1), &rsp), 1, "reset_rsp 1.0");
	check_uint(rsp.layout, VNDEF_LAYOUT_NCI1, "reset_rsp 1.0 layout");
	check_uint(rsp.status, 0x00, "reset_rsp 1.0 status");
	check_uint(rsp.version, 0x10, "reset_rsp 1.0 version");
	check_uint(rsp.config, 0x00, "reset_rsp 1.0 configuration");

	check_int(vndef_parse_core_reset_rsp(rsp_nci2, sizeof(rsp_nci2), &rsp), 1, "reset_rsp 2.0");
	check_uint(rsp.layout, VNDEF_LAYOUT_NCI2, "reset_rsp 2.0 layout");
	check_uint(rsp.version, 0x00, "reset_rsp 2.0 has no version yet");
	check_uint(rsp.status, 0x00, "reset_rsp 2.0 status");

	check_int(vndef_parse_core_reset_rsp(rsp_odd, sizeof(rsp_odd), &rsp), 0,
	    "reset_rsp refuses a 2-octet payload");
	check_int(vndef_parse_core_reset_rsp(reset_ntf_nci1, sizeof(reset_ntf_nci1), &rsp), 0,
	    "reset_rsp refuses a notification");
	check_int(vndef_parse_core_reset_rsp(NULL, 6, &rsp), 0, "reset_rsp refuses NULL");
}

static void
test_core_reset_ntf(void)
{
	struct vndef_core_reset reset;
	char line[256];

	memset(&reset, 0, sizeof(reset));
	/* NCI 1.0, with the hint the RSP before it gives. */
	check_int(vndef_parse_core_reset_ntf(reset_ntf_nci1, sizeof(reset_ntf_nci1),
	    VNDEF_LAYOUT_NCI1, &reset), 1, "reset_ntf 1.0 with hint");
	check_uint(reset.layout, VNDEF_LAYOUT_NCI1, "reset_ntf 1.0 layout");
	check_uint(reset.status, 0x00, "reset_ntf 1.0 status");
	check_uint(reset.version, 0x10, "reset_ntf 1.0 version");
	check_uint(reset.manufacturer, 0x04, "reset_ntf 1.0 manufacturer (NXP)");
	check_uint(reset.info_length, 3, "reset_ntf 1.0 info length");
	check_uint(reset.info_announced, 3, "reset_ntf 1.0 announced length");
	check_uint(reset.info_truncated, 0, "reset_ntf 1.0 not truncated");
	{
		static const uint8_t info[3] = { 0x01, 0x02, 0x03 };

		check_bytes(reset.info, info, 3, "reset_ntf 1.0 info bytes");
	}
	(void)vndef_format_core_reset(line, sizeof(line), &reset);
	check_str(line, "NCI 1.0, status 0x00, version 0x10, mfr 0x04, info 3: 01 02 03",
	    "format_core_reset 1.0");

	/* The same frame with no hint: the 1.0 form is recognised from the payload itself. */
	check_int(vndef_parse_core_reset_ntf(reset_ntf_nci1, sizeof(reset_ntf_nci1),
	    VNDEF_LAYOUT_UNKNOWN, &reset), 1, "reset_ntf 1.0 auto-detected");
	check_uint(reset.layout, VNDEF_LAYOUT_NCI1, "reset_ntf 1.0 auto layout");

	/* NCI 2.0, with and without the hint, and the fields the nx parser got wrong. */
	check_int(vndef_parse_core_reset_ntf(reset_ntf_nci2, sizeof(reset_ntf_nci2),
	    VNDEF_LAYOUT_NCI2, &reset), 1, "reset_ntf 2.0 with hint");
	check_uint(reset.layout, VNDEF_LAYOUT_NCI2, "reset_ntf 2.0 layout");
	check_uint(reset.status, 0x00, "reset_ntf 2.0 status");
	check_uint(reset.trigger, 0x00, "reset_ntf 2.0 trigger");
	check_uint(reset.config, 0x01, "reset_ntf 2.0 configuration status");
	check_uint(reset.version, 0x20, "reset_ntf 2.0 version");
	check_uint(reset.manufacturer, 0x04, "reset_ntf 2.0 manufacturer");
	check_uint(reset.info_length, 3, "reset_ntf 2.0 info length");
	check_bytes(reset.info, reset_ntf_nci1 + 7, 3, "reset_ntf 2.0 info bytes");

	check_int(vndef_parse_core_reset_ntf(reset_ntf_nci2, sizeof(reset_ntf_nci2),
	    VNDEF_LAYOUT_UNKNOWN, &reset), 1, "reset_ntf 2.0 auto-detected");
	check_uint(reset.layout, VNDEF_LAYOUT_NCI2, "reset_ntf 2.0 auto layout");
	check_uint(reset.version, 0x20, "reset_ntf 2.0 auto version");
	(void)vndef_format_core_reset(line, sizeof(line), &reset);
	check_str(line,
	    "NCI 2.0, status 0x00, trigger 0x00, configuration 0x01, version 0x20, mfr 0x04, "
	    "info 3: 01 02 03", "format_core_reset 2.0");

	/*
	 * The defect as it was: reading the 2.0 form the nx way gives frame[5] as the version (that
	 * is the Configuration Status octet, 01h) and frame[6] as the manufacturer (that is the NCI
	 * Version, 20h). The parser above must not agree with that.
	 */
	check_uint(reset_ntf_nci2[5], 0x01, "the old reading of frame[5] is the config status");
	check_uint(reset_ntf_nci2[6], 0x20, "the old reading of frame[6] is the NCI version");
	check(reset.version != reset_ntf_nci2[5], "the parser does not use frame[5] as the version");

	/* Both layouts without manufacturer information. */
	check_int(vndef_parse_core_reset_ntf(reset_ntf_nci1_empty, sizeof(reset_ntf_nci1_empty),
	    VNDEF_LAYOUT_NCI1, &reset), 1, "reset_ntf 1.0 empty");
	check_uint(reset.info_length, 0, "reset_ntf 1.0 empty info");
	check_int(vndef_parse_core_reset_ntf(reset_ntf_nci2_empty, sizeof(reset_ntf_nci2_empty),
	    VNDEF_LAYOUT_NCI2, &reset), 1, "reset_ntf 2.0 empty");
	check_uint(reset.info_length, 0, "reset_ntf 2.0 empty info");
	check_uint(reset.version, 0x20, "reset_ntf 2.0 empty version");

	/*
	 * The documented hazard of the heuristic: a 1.0 notification whose manufacturer-info length
	 * is 10h looks like the 2.0 form, so the auto-detect reads it as 2.0 -- and the hint from the
	 * RSP is what saves it. Both outcomes are checked, because both are the contract.
	 */
	{
		uint8_t hazard[3 + 4 + 16];

		hazard[0] = 0x60;
		hazard[1] = 0x00;
		hazard[2] = 4 + 16;
		hazard[3] = 0x00;               /* status */
		hazard[4] = 0x10;               /* NCI version */
		hazard[5] = 0x04;               /* manufacturer */
		hazard[6] = 0x10;               /* info length 16 */
		memset(hazard + 7, 0xAB, 16);
		check_int(vndef_parse_core_reset_ntf(hazard, sizeof(hazard), VNDEF_LAYOUT_NCI1,
		    &reset), 1, "reset_ntf 1.0 with a 16-byte info field");
		check_uint(reset.layout, VNDEF_LAYOUT_NCI1, "the hint keeps the 1.0 layout");
		check_uint(reset.info_length, 16, "the 1.0 info field is read whole");
		check_uint(reset.version, 0x10, "the 1.0 version survives the 16-byte info field");
	}

	/* Broken shapes: each must return 0, not read past the frame. */
	check_int(vndef_parse_core_reset_ntf(reset_ntf_nci1, sizeof(reset_ntf_nci1) - 1,
	    VNDEF_LAYOUT_UNKNOWN, &reset), 0, "reset_ntf refuses a truncated frame");
	check_int(vndef_parse_core_reset_ntf(reset_ntf_nci2, 9, VNDEF_LAYOUT_UNKNOWN, &reset), 0,
	    "reset_ntf refuses a short 2.0 frame");
	check_int(vndef_parse_core_reset_ntf(NULL, 10, VNDEF_LAYOUT_UNKNOWN, &reset), 0,
	    "reset_ntf refuses NULL");
	check_int(vndef_parse_core_reset_ntf(activated_t2t, sizeof(activated_t2t),
	    VNDEF_LAYOUT_UNKNOWN, &reset), 0, "reset_ntf refuses a 61 05");
	{
		/* A version octet of 0x00 is no NCI version at all: the notification is refused. */
		static const uint8_t bad_version[] = { 0x60, 0x00, 0x04, 0x00, 0x00, 0x04, 0x00 };

		check_int(vndef_parse_core_reset_ntf(bad_version, sizeof(bad_version),
		    VNDEF_LAYOUT_NCI1, &reset), 0, "reset_ntf refuses version 0x00");
	}
	{
		/* An announcement longer than the payload: clamped, and flagged. */
		static const uint8_t overlong[] = {
			0x60, 0x00, 0x06, 0x00, 0x10, 0x04, 0x20, 0x00, 0x00
		};

		check_int(vndef_parse_core_reset_ntf(overlong, sizeof(overlong), VNDEF_LAYOUT_NCI1,
		    &reset), 1, "reset_ntf clamps an overlong info field");
		check_uint(reset.info_length, 2, "reset_ntf keeps what arrived");
		check_uint(reset.info_announced, 0x20, "reset_ntf remembers the announcement");
		check_uint(reset.info_truncated, 1, "reset_ntf flags the truncation");
	}
}

static void
test_rf_discover(void)
{
	struct vndef_discover discover;
	char line[256];

	memset(&discover, 0, sizeof(discover));
	check_int(vndef_parse_rf_discover_ntf(discover_t2t, sizeof(discover_t2t), &discover), 1,
	    "discover T2T");
	check_uint(discover.rf_disc_id, 0x01, "discover T2T id");
	check_uint(discover.rf_protocol, VNDEF_PROTO_T2T, "discover T2T protocol");
	check_uint(discover.tech_mode, VNDEF_TECH_A_POLL, "discover T2T tech");
	check_uint(discover.params_length, 12, "discover T2T parameter length");
	check_uint(discover.notification_type, VNDEF_DISC_LAST, "discover T2T is the last one");
	check_uint(discover.tag.valid, 1, "discover T2T tag valid");
	check_uint(discover.tag.uid_length, 7, "discover T2T uid length");
	{
		static const uint8_t uid[7] = { 0x04, 0xa2, 0x1b, 0x3c, 0x5d, 0x6e, 0x80 };

		check_bytes(discover.tag.uid, uid, 7, "discover T2T uid");
	}
	check_uint(discover.tag.atqa[0], 0x44, "discover T2T atqa high");
	check_uint(discover.tag.atqa[1], 0x00, "discover T2T atqa low");
	check_uint(discover.tag.have_sak, 1, "discover T2T has a SAK");
	check_uint(discover.tag.sak, 0x00, "discover T2T sak");
	(void)vndef_format_discover(line, sizeof(line), &discover);
	check_str(line, "id=1 protocol=T2T tech=NFC-A poll uid=04:a2:1b:3c:5d:6e:80 sak=0x00 "
	    "atqa=0x4400 last", "format_discover T2T");

	/* NFC-B: the PUPI is the UID. */
	check_int(vndef_parse_rf_discover_ntf(discover_b, sizeof(discover_b), &discover), 1,
	    "discover NFC-B");
	check_uint(discover.tech_mode, VNDEF_TECH_B_POLL, "discover NFC-B tech");
	check_uint(discover.tag.uid_length, 4, "discover NFC-B uid length");
	{
		static const uint8_t pupi[4] = { 0x01, 0x02, 0x03, 0x04 };

		check_bytes(discover.tag.uid, pupi, 4, "discover NFC-B pupi");
	}

	/* NFC-F: NFCID2 is eight bytes. */
	check_int(vndef_parse_rf_discover_ntf(discover_f, sizeof(discover_f), &discover), 1,
	    "discover NFC-F");
	check_uint(discover.tech_mode, VNDEF_TECH_F_POLL, "discover NFC-F tech");
	check_uint(discover.tag.uid_length, 8, "discover NFC-F uid length");
	check_uint(discover.tag.uid[0], 0x01, "discover NFC-F uid[0]");
	check_uint(discover.tag.uid[7], 0x08, "discover NFC-F uid[7]");

	/* NFC-V: eight bytes, printed most significant first. */
	check_int(vndef_parse_rf_discover_ntf(discover_v, sizeof(discover_v), &discover), 1,
	    "discover NFC-V");
	check_uint(discover.tech_mode, VNDEF_TECH_V_POLL, "discover NFC-V tech");
	check_uint(discover.tag.uid_length, 8, "discover NFC-V uid length");
	check_uint(discover.tag.reverse_uid, 1, "discover NFC-V reverses its uid");
	check_uint(discover.tag.dsfid, 0xab, "discover NFC-V dsfid");
	(void)vndef_format_discover(line, sizeof(line), &discover);
	check_str(line, "id=4 protocol=T5T tech=NFC-V poll uid=08:07:06:05:04:03:02:01 "
	    "dsfid=0xab last", "format_discover NFC-V");

	/*
	 * 61 04 is RF_DISCOVER_SELECT's RSP, the shape the nx reference waited for: it must be
	 * refused, which is exactly the defect this file pins down.
	 */
	{
		uint8_t select_rsp[sizeof(discover_t2t)];

		memcpy(select_rsp, discover_t2t, sizeof(select_rsp));
		select_rsp[1] = 0x04;
		check_int(vndef_parse_rf_discover_ntf(select_rsp, sizeof(select_rsp), &discover), 0,
		    "discover refuses 61 04 (the nx OID defect)");
	}

	/* No technology parameters at all: a valid notification about nothing yet. */
	{
		static const uint8_t no_params[] = { 0x61, 0x03, 0x05, 0x01, 0x02, 0x00, 0x00, 0x00 };

		check_int(vndef_parse_rf_discover_ntf(no_params, sizeof(no_params), &discover), 1,
		    "discover with no parameters");
		check_uint(discover.params_length, 0, "discover with no parameters length");
		check_uint(discover.tag.valid, 0, "discover with no parameters has no tag");
	}

	/* The NTF-type octet missing: still decoded, the type marked unknown. */
	{
		static const uint8_t no_type[] = {
			0x61, 0x03, 0x10, 0x01, 0x02, 0x00, 0x0c,
			0x44, 0x00, 0x07, 0x04, 0xa2, 0x1b, 0x3c, 0x5d, 0x6e, 0x80, 0x01, 0x00
		};

		check_int(vndef_parse_rf_discover_ntf(no_type, sizeof(no_type), &discover), 1,
		    "discover without the NTF type octet");
		check_uint(discover.notification_type, VNDEF_DISC_TYPE_UNKNOWN,
		    "discover without the NTF type octet is marked unknown");
		check_uint(discover.tag.uid_length, 7, "discover without the type still has the uid");
	}

	/* Broken: the parameter block runs past the payload; the frame is short; NULL. */
	{
		static const uint8_t overrun[] = {
			0x61, 0x03, 0x08, 0x01, 0x02, 0x00, 0x0c, 0x44, 0x00, 0x07, 0x04
		};

		check_int(vndef_parse_rf_discover_ntf(overrun, sizeof(overrun), &discover), 0,
		    "discover refuses parameters past the payload");
		check_int(vndef_parse_rf_discover_ntf(discover_t2t, 6, &discover), 0,
		    "discover refuses a 6-byte frame");
		check_int(vndef_parse_rf_discover_ntf(NULL, 10, &discover), 0, "discover refuses NULL");
	}
}

static void
test_rf_activated(void)
{
	struct vndef_activated activated;
	struct vndef_deactivate deactivate;
	char line[256];

	memset(&activated, 0, sizeof(activated));
	memset(&deactivate, 0, sizeof(deactivate));
	check_int(vndef_parse_rf_intf_activated_ntf(activated_t2t, sizeof(activated_t2t),
	    &activated), 1, "activated T2T");
	check_uint(activated.rf_disc_id, 0x01, "activated T2T id");
	check_uint(activated.rf_interface, VNDEF_IF_FRAME, "activated T2T interface");
	check_uint(activated.rf_protocol, VNDEF_PROTO_T2T, "activated T2T protocol");
	check_uint(activated.tech_mode, VNDEF_TECH_A_POLL, "activated T2T tech");
	check_uint(activated.max_payload, 0x20, "activated T2T max payload");
	check_uint(activated.credits, 0x01, "activated T2T credits");
	check_uint(activated.params_length, 12, "activated T2T parameter length");
	check_uint(activated.tag.uid_length, 7, "activated T2T uid length");
	check_uint(activated.tag.sak, 0x00, "activated T2T sak");
	check_uint(activated.tag.atqa[0], 0x44, "activated T2T atqa");
	check_uint(activated.ats_length, 0, "activated T2T has no ATS");
	(void)vndef_format_tag(line, sizeof(line), &activated);
	check_str(line, "id=1 interface=Frame protocol=T2T tech=NFC-A poll max=32 credits=1 "
	    "uid=04:a2:1b:3c:5d:6e:80 sak=0x00 atqa=0x4400", "format_tag T2T");

	/* ISO-DEP: the ATS arrives in the activation parameters. */
	check_int(vndef_parse_rf_intf_activated_ntf(activated_t4t, sizeof(activated_t4t),
	    &activated), 1, "activated T4T");
	check_uint(activated.rf_interface, VNDEF_IF_ISO_DEP, "activated T4T interface");
	check_uint(activated.rf_protocol, VNDEF_PROTO_ISO_DEP, "activated T4T protocol");
	check_uint(activated.max_payload, 0x27, "activated T4T max payload");
	check_uint(activated.tag.sak, 0x20, "activated T4T sak has the ISO-DEP bit");
	check_uint(activated.ats_length, 5, "activated T4T ATS length");
	{
		static const uint8_t ats[5] = { 0x05, 0x78, 0x80, 0x71, 0x00 };

		check_bytes(activated.ats, ats, 5, "activated T4T ATS");
	}
	(void)vndef_format_tag(line, sizeof(line), &activated);
	check_str(line, "id=1 interface=ISO-DEP protocol=ISO-DEP tech=NFC-A poll max=39 credits=1 "
	    "uid=04:a2:1b:3c:5d:6e:80 sak=0x20 atqa=0x4400 ats=05:78:80:71:00", "format_tag T4T");

	/*
	 * A chip that stops right after the technology parameters: no data exchange bytes, no
	 * activation parameters. The tag is still decoded.
	 */
	{
		static const uint8_t short_form[] = {
			0x61, 0x05, 0x13, 0x01, 0x01, 0x02, 0x00, 0x20, 0x01, 0x0c,
			0x44, 0x00, 0x07, 0x04, 0xa2, 0x1b, 0x3c, 0x5d, 0x6e, 0x80, 0x01, 0x00
		};

		check_int(vndef_parse_rf_intf_activated_ntf(short_form, sizeof(short_form),
		    &activated), 1, "activated without the trailing octets");
		check_uint(activated.tag.uid_length, 7, "activated without trailing octets has the uid");
		check_uint(activated.ats_length, 0, "activated without trailing octets has no ATS");
	}

	/* A ten-byte UID (the double-size NFCID1). */
	{
		static const uint8_t long_uid[] = {
			0x61, 0x05, 0x19, 0x01, 0x01, 0x02, 0x00, 0x20, 0x01, 0x0f,
			0x44, 0x00, 0x0a, 0x04, 0xa2, 0x1b, 0x3c, 0x5d, 0x6e, 0x80, 0x11, 0x22,
			0x33, 0x01, 0x00,
			0x00, 0x00, 0x00
		};

		check_int(vndef_parse_rf_intf_activated_ntf(long_uid, sizeof(long_uid), &activated),
		    1, "activated with a 10-byte uid");
		check_uint(activated.tag.uid_length, 10, "activated 10-byte uid length");
		check_uint(activated.tag.uid[9], 0x33, "activated 10-byte uid last octet");
		check_uint(activated.tag.sak, 0x00, "activated 10-byte uid sak");
	}

	/* An ATS longer than the 32 bytes kept: flagged and clamped. */
	{
		uint8_t big[3 + 7 + 12 + 3 + 1 + 40];
		struct vndef_activated padded;

		memset(&padded, 0, sizeof(padded));
		memset(big, 0, sizeof(big));
		big[0] = 0x61;
		big[1] = 0x05;
		big[2] = (uint8_t)(sizeof(big) - 3);
		big[3] = 0x01;                  /* RF discovery id */
		big[4] = 0x02;                  /* ISO-DEP interface */
		big[5] = 0x04;                  /* ISO-DEP protocol */
		big[6] = 0x00;                  /* NFC-A poll */
		big[7] = 0x27;                  /* max payload */
		big[8] = 0x01;                  /* credits */
		big[9] = 0x0c;                  /* twelve parameter octets */
		big[10] = 0x44;                 /* ATQA */
		big[11] = 0x00;
		big[12] = 0x07;                 /* NFCID1 length */
		big[13] = 0x04;                 /* NFCID1 */
		big[14] = 0xa2;
		big[15] = 0x1b;
		big[16] = 0x3c;
		big[17] = 0x5d;
		big[18] = 0x6e;
		big[19] = 0x80;
		big[20] = 0x01;                 /* SEL_RES length */
		big[21] = 0x20;                 /* SAK: ISO-DEP */
		big[22] = 0x03;                 /* data exchange: ISO-DEP */
		big[23] = 0x00;                 /* transmit bit rate */
		big[24] = 0x00;                 /* receive bit rate */
		big[25] = 40;                   /* activation parameters length */
		check_int(vndef_parse_rf_intf_activated_ntf(big, sizeof(big), &padded), 1,
		    "activated with a 40-byte ATS");
		check_uint(padded.ats_length, VNDEF_ATS_MAX, "activated clamps the ATS");
		check_uint(padded.ats_truncated, 1, "activated flags the ATS truncation");
	}

	/* Broken shapes. */
	check_int(vndef_parse_rf_intf_activated_ntf(activated_t2t, 8, &activated), 0,
	    "activated refuses an 8-byte frame");
	check_int(vndef_parse_rf_intf_activated_ntf(activated_t2t, sizeof(activated_t2t) - 1,
	    &activated), 0, "activated refuses a truncated frame");
	check_int(vndef_parse_rf_intf_activated_ntf(discover_t2t, sizeof(discover_t2t),
	    &activated), 0, "activated refuses a 61 03");
	check_int(vndef_parse_rf_intf_activated_ntf(NULL, 20, &activated), 0,
	    "activated refuses NULL");
	{
		static const uint8_t overrun[] = {
			0x61, 0x05, 0x08, 0x01, 0x01, 0x02, 0x00, 0x20, 0x01, 0x0c, 0x44
		};

		check_int(vndef_parse_rf_intf_activated_ntf(overrun, sizeof(overrun), &activated), 0,
		    "activated refuses parameters past the payload");
	}

	/* 61 06 RF_DEACTIVATE_NTF. */
	check_int(vndef_parse_rf_deactivate_ntf(deactivated, sizeof(deactivated), &deactivate), 1,
	    "deactivate");
	check_uint(deactivate.type, 0x01, "deactivate type");
	check_uint(deactivate.reason, 0x08, "deactivate reason");
	check_int(vndef_parse_rf_deactivate_ntf(activated_t2t, sizeof(activated_t2t),
	    &deactivate), 0, "deactivate refuses a 61 05");
	check_int(vndef_parse_rf_deactivate_ntf(deactivated, 3, &deactivate), 0,
	    "deactivate refuses an empty payload");
}

static void
test_tech_params(void)
{
	struct vndef_tag tag;

	/* A short NFC-A block. */
	check_int(vndef_decode_tech_params(VNDEF_TECH_A_POLL, discover_t2t + 7, 2, &tag), 0,
	    "tech A refuses two bytes");
	check_uint(tag.valid, 0, "tech A refused sets valid 0");
	/* An NFCID1 length past the block. */
	{
		static const uint8_t bad[] = { 0x44, 0x00, 0x0a, 0x04, 0xa2, 0x1b };

		check_int(vndef_decode_tech_params(VNDEF_TECH_A_POLL, bad, sizeof(bad), &tag), 0,
		    "tech A refuses a uid past the block");
	}
	/* NFC-B with a SENSB_RES that does not start with 50h. */
	{
		static const uint8_t bad[] = { 0x0d, 0x51, 0x01, 0x02, 0x03, 0x04, 0, 0, 0, 0, 0, 0, 0, 0 };

		check_int(vndef_decode_tech_params(VNDEF_TECH_B_POLL, bad, sizeof(bad), &tag), 0,
		    "tech B refuses a SENSB_RES that is not 50h");
	}
	/* NFC-A with no SEL_RES at all: the UID is there, the SAK is not. */
	{
		static const uint8_t no_sel[] = { 0x44, 0x00, 0x04, 0x01, 0x02, 0x03, 0x04 };

		check_int(vndef_decode_tech_params(VNDEF_TECH_A_POLL, no_sel, sizeof(no_sel), &tag),
		    1, "tech A without SEL_RES");
		check_uint(tag.uid_length, 4, "tech A without SEL_RES uid length");
		check_uint(tag.have_sak, 0, "tech A without SEL_RES has no SAK");
	}
	/* An unknown technology and a NULL block. */
	{
		static const uint8_t any[] = { 0x00, 0x00 };

		check_int(vndef_decode_tech_params(0x40, any, sizeof(any), &tag), 0,
		    "tech unknown is refused");
		check_int(vndef_decode_tech_params(VNDEF_TECH_A_POLL, NULL, 4, &tag), 0,
		    "tech refuses NULL parameters");
		check_int(vndef_decode_tech_params(VNDEF_TECH_A_POLL, any, sizeof(any), NULL), 0,
		    "tech refuses a NULL tag");
	}
}

static void
test_tlv(void)
{
	const uint8_t *value = NULL;
	unsigned length = 0, cursor = 0;
	uint8_t type = 0;
	int step;

	check_int(vndef_tlv_find(t2t_text_area, sizeof(t2t_text_area), VNDEF_TLV_NDEF, &value,
	    &length), 1, "tlv finds the NDEF TLV");
	check_uint(length, 12, "tlv NDEF length");
	check_uint(value[0], 0xd1, "tlv NDEF starts at the message's first octet");
	check_int(vndef_t2t_find_ndef(t2t_uri_area, sizeof(t2t_uri_area), &value, &length), 1,
	    "t2t finds the NDEF TLV behind two NULL TLVs");
	check_uint(length, 18, "t2t URI NDEF length");
	check_uint(value[0], 0xd1, "t2t URI NDEF first octet");

	/* The walk, step by step, on the URI area: NULL, NULL, NDEF, terminator. */
	step = vndef_tlv_next(t2t_uri_area, sizeof(t2t_uri_area), &cursor, &type, &value, &length);
	check_int(step, VNDEF_TLV_OK, "tlv walk step 1");
	check_uint(type, VNDEF_TLV_NDEF, "tlv walk skipped the NULL TLVs");
	check_uint(cursor, 4 + 18, "tlv walk cursor past the value");
	step = vndef_tlv_next(t2t_uri_area, sizeof(t2t_uri_area), &cursor, &type, &value, &length);
	check_int(step, VNDEF_TLV_END, "tlv walk stops at the terminator");

	/* The three-octet length form: FFh, then the length big-endian. */
	{
		static const uint8_t area[] = { 0x03, 0xff, 0x00, 0x02, 0xaa, 0xbb, 0xfe };

		check_int(vndef_tlv_find(area, sizeof(area), VNDEF_TLV_NDEF, &value, &length), 1,
		    "tlv finds the three-octet length form");
		check_uint(length, 2, "tlv three-octet length");
		check_uint(value[0], 0xaa, "tlv three-octet value");
	}

	/* A lock-control TLV before the NDEF one is skipped, not mistaken for it. */
	{
		static const uint8_t area[] = { 0x01, 0x03, 0x00, 0x00, 0x00, 0x03, 0x01, 0x99, 0xfe };

		check_int(vndef_tlv_find(area, sizeof(area), VNDEF_TLV_NDEF, &value, &length), 1,
		    "tlv skips a lock-control TLV");
		check_uint(value[0], 0x99, "tlv lock-control skipped value");
	}

	/* No NDEF TLV: the terminator comes first, or the area simply ends. */
	{
		static const uint8_t empty_area[] = { 0xfe, 0x00, 0x00, 0x00 };
		static const uint8_t only_null[] = { 0x00, 0x00, 0x00 };

		check_int(vndef_t2t_find_ndef(empty_area, sizeof(empty_area), &value, &length), 0,
		    "t2t reports no NDEF behind a terminator");
		check_int(vndef_t2t_find_ndef(only_null, sizeof(only_null), &value, &length), 0,
		    "t2t reports no NDEF in NULL TLVs only");
		check_int(vndef_t2t_find_ndef(t2t_text_area, 0, &value, &length), 0,
		    "t2t reports no NDEF in an empty area");
		check_int(vndef_tlv_next(t2t_text_area, 0, &cursor, &type, &value, &length),
		    VNDEF_TLV_END, "tlv end of an empty area");
	}

	/* Overruns: a value past the area, a length field cut short, a type with no length. */
	{
		static const uint8_t overrun[] = { 0x03, 0x10, 0xd1, 0x01 };
		static const uint8_t cut_length[] = { 0x03, 0xff, 0x00 };
		static const uint8_t no_length[] = { 0x03 };

		cursor = 0;
		check_int(vndef_tlv_next(overrun, sizeof(overrun), &cursor, &type, &value, &length),
		    VNDEF_TLV_ERROR, "tlv refuses a value past the area");
		cursor = 0;
		check_int(vndef_tlv_next(cut_length, sizeof(cut_length), &cursor, &type, &value,
		    &length), VNDEF_TLV_ERROR, "tlv refuses a cut three-octet length");
		cursor = 0;
		check_int(vndef_tlv_next(no_length, sizeof(no_length), &cursor, &type, &value,
		    &length), VNDEF_TLV_ERROR, "tlv refuses a type with no length");
		check_int(vndef_t2t_find_ndef(overrun, sizeof(overrun), &value, &length), 0,
		    "t2t reports an overrun as no NDEF");
	}
	check_int(vndef_tlv_next(NULL, 4, &cursor, &type, &value, &length), VNDEF_TLV_ERROR,
	    "tlv refuses NULL area");
	check_int(vndef_tlv_next(t2t_text_area, sizeof(t2t_text_area), NULL, &type, &value, &length),
	    VNDEF_TLV_ERROR, "tlv refuses a NULL cursor");
}

static void
test_t2t_cc(void)
{
	struct vndef_t2t_cc cc;

	check_int(vndef_t2t_cc_parse(t2t_cc, sizeof(t2t_cc), &cc), 1, "t2t cc");
	check_uint(cc.capacity, 192, "t2t cc capacity");
	check_uint(cc.version, 0x10, "t2t cc version");
	check_uint(cc.read_only, 0, "t2t cc is writable");
	check_int(vndef_t2t_cc_from_window(t2t_window0, sizeof(t2t_window0), &cc), 1,
	    "t2t cc from the page-0 window");
	check_uint(cc.capacity, 192, "t2t cc from the window capacity");
	{
		static const uint8_t read_only[] = { 0xE1, 0x10, 0x18, 0x0F };
		static const uint8_t bad_magic[] = { 0xE2, 0x10, 0x18, 0x00 };
		static const uint8_t bad_version[] = { 0xE1, 0x20, 0x18, 0x00 };
		static const uint8_t too_small[] = { 0xE1, 0x10, 0x01, 0x00 };
		static const uint8_t short_cc[] = { 0xE1, 0x10, 0x18 };

		check_int(vndef_t2t_cc_parse(read_only, sizeof(read_only), &cc), 1,
		    "t2t cc read-only");
		check_uint(cc.read_only, 1, "t2t cc read-only flag");
		check_int(vndef_t2t_cc_parse(bad_magic, sizeof(bad_magic), &cc), 0,
		    "t2t cc refuses a wrong magic");
		check_int(vndef_t2t_cc_parse(bad_version, sizeof(bad_version), &cc), 0,
		    "t2t cc refuses version 2.x");
		check_int(vndef_t2t_cc_parse(too_small, sizeof(too_small), &cc), 0,
		    "t2t cc refuses an 8-byte area");
		check_int(vndef_t2t_cc_parse(short_cc, sizeof(short_cc), &cc), 0,
		    "t2t cc refuses three octets");
		check_int(vndef_t2t_cc_from_window(t2t_window0, 15, &cc), 0,
		    "t2t cc refuses a 15-byte window");
	}
}

static void
test_t4t(void)
{
	struct vndef_t4t_cc cc;
	uint8_t apdu[32];
	unsigned length, nlen = 0;
	static const uint8_t select_app[13] = {
		0x00, 0xa4, 0x04, 0x00, 0x07, 0xd2, 0x76, 0x00, 0x00, 0x85, 0x01, 0x01, 0x00
	};
	static const uint8_t select_app_v1[13] = {
		0x00, 0xa4, 0x04, 0x00, 0x07, 0xd2, 0x76, 0x00, 0x00, 0x85, 0x01, 0x00, 0x00
	};
	static const uint8_t select_cc[7] = { 0x00, 0xa4, 0x00, 0x0c, 0x02, 0xe1, 0x03 };
	static const uint8_t read_binary[5] = { 0x00, 0xb0, 0x00, 0x02, 0x0f };
	static const uint8_t update[8] = { 0x00, 0xd6, 0x00, 0x02, 0x03, 0xaa, 0xbb, 0xcc };

	check_int(vndef_t4t_cc_parse(t4t_cc, sizeof(t4t_cc), &cc), 1, "t4t cc");
	check_uint(cc.cclen, 15, "t4t cc cclen");
	check_uint(cc.mapping_version, 0x20, "t4t cc mapping version");
	check_uint(cc.mle, 0x3b, "t4t cc mle");
	check_uint(cc.mlc, 0x34, "t4t cc mlc");
	check_uint(cc.have_file_tlv, 1, "t4t cc has the NDEF file control TLV");
	check_uint(cc.file, VNDEF_T4T_FILE_NDEF, "t4t cc ndef file");
	check_uint(cc.max_ndef, 1000, "t4t cc largest ndef");
	check_uint(cc.read_access, 0x00, "t4t cc read access");
	check_uint(cc.write_access, 0x00, "t4t cc write access");

	/* The extended form 06h, with its two extra octets. */
	{
		static const uint8_t extended[] = {
			0x00, 0x11, 0x20, 0x00, 0x3b, 0x00, 0x34,
			0x06, 0x08, 0xe1, 0x04, 0x03, 0xe8, 0x00, 0x00, 0x00, 0x00
		};

		check_int(vndef_t4t_cc_parse(extended, sizeof(extended), &cc), 1,
		    "t4t cc extended form");
		check_uint(cc.file, VNDEF_T4T_FILE_NDEF, "t4t cc extended file");
	}
	/* Broken containers. */
	{
		static const uint8_t no_tlv[] = { 0x00, 0x07, 0x20, 0x00, 0x3b, 0x00, 0x34 };
		static const uint8_t short_cclen[] = { 0x00, 0x06, 0x20, 0x00, 0x3b, 0x00, 0x34 };
		static const uint8_t too_long[] = { 0x00, 0xff, 0x20, 0x00, 0x3b, 0x00, 0x34 };

		check_int(vndef_t4t_cc_parse(no_tlv, sizeof(no_tlv), &cc), 1,
		    "t4t cc without a TLV parses");
		check_uint(cc.have_file_tlv, 0, "t4t cc without a TLV has no file");
		check_int(vndef_t4t_cc_parse(short_cclen, sizeof(short_cclen), &cc), 0,
		    "t4t cc refuses cclen 6");
		check_int(vndef_t4t_cc_parse(too_long, sizeof(too_long), &cc), 0,
		    "t4t cc refuses a cclen past the buffer");
		check_int(vndef_t4t_cc_parse(t4t_cc, 6, &cc), 0, "t4t cc refuses six octets");
	}

	/* The APDUs. */
	length = vndef_t4t_apdu_select_ndef_app(apdu, sizeof(apdu), 0);
	check_uint(length, sizeof(select_app), "apdu select app length");
	check_bytes(apdu, select_app, sizeof(select_app), "apdu select app");
	length = vndef_t4t_apdu_select_ndef_app(apdu, sizeof(apdu), 1);
	check_bytes(apdu, select_app_v1, sizeof(select_app_v1), "apdu select app v1");
	length = vndef_t4t_apdu_select_file(apdu, sizeof(apdu), VNDEF_T4T_FILE_CC);
	check_uint(length, sizeof(select_cc), "apdu select file length");
	check_bytes(apdu, select_cc, sizeof(select_cc), "apdu select file");
	length = vndef_t4t_apdu_read_binary(apdu, sizeof(apdu), 2, 15);
	check_uint(length, sizeof(read_binary), "apdu read binary length");
	check_bytes(apdu, read_binary, sizeof(read_binary), "apdu read binary");
	length = vndef_t4t_apdu_update_binary(apdu, sizeof(apdu), 2, update + 5, 3);
	check_uint(length, sizeof(update), "apdu update binary length");
	check_bytes(apdu, update, sizeof(update), "apdu update binary");

	/* Refusals: a buffer too small, a count of 0, an offset past the short form's range. */
	check_uint(vndef_t4t_apdu_select_ndef_app(apdu, 12, 0), 0, "apdu refuses a 12-byte buffer");
	check_uint(vndef_t4t_apdu_select_file(apdu, 6, 0xE103), 0, "apdu refuses a 6-byte buffer");
	check_uint(vndef_t4t_apdu_read_binary(apdu, sizeof(apdu), 0, 0), 0, "apdu refuses count 0");
	check_uint(vndef_t4t_apdu_read_binary(apdu, sizeof(apdu), 0x8000, 4), 0,
	    "apdu refuses offset 8000h");
	check_uint(vndef_t4t_apdu_read_binary(apdu, sizeof(apdu), 0, 256), 0,
	    "apdu refuses 256 octets");
	check_uint(vndef_t4t_apdu_update_binary(apdu, sizeof(apdu), 0, update + 5, 0), 0,
	    "apdu refuses an empty update");
	check_uint(vndef_t4t_apdu_update_binary(apdu, 7, 0, update + 5, 3), 0,
	    "apdu refuses a buffer that cannot hold the body");

	/* Status words and the NLEN. */
	{
		static const uint8_t ok[] = { 0xd1, 0x01, 0x90, 0x00 };
		static const uint8_t not_found[] = { 0x6a, 0x82 };

		check_uint(vndef_apdu_sw(ok, sizeof(ok)), VNDEF_SW_OK, "apdu sw 9000");
		check_int(vndef_apdu_sw_ok(VNDEF_SW_OK), 1, "apdu sw 9000 is ok");
		check_int(vndef_apdu_sw_ok(vndef_apdu_sw(not_found, sizeof(not_found))), 0,
		    "apdu sw 6a82 is not ok");
		check_uint(vndef_apdu_sw(not_found, 1), 0, "apdu sw of one octet is 0");
		check_uint(vndef_apdu_sw(NULL, 4), 0, "apdu sw of NULL is 0");
	}
	{
		static const uint8_t nlen_be[2] = { 0x00, 0x2a };

		check_int(vndef_t4t_ndef_length(nlen_be, sizeof(nlen_be), &nlen), 1,
		    "t4t nlen");
		check_uint(nlen, 42, "t4t nlen value");
		check_int(vndef_t4t_ndef_length(nlen_be, 1, &nlen), 0, "t4t nlen of one octet");
	}
}

static void
test_ndef(void)
{
	struct vndef_ndef_record record;
	struct vndef_ndef_text text;
	char line[256];
	char uri[VNDEF_NDEF_TEXT_MAX];

	/* The Text record of the Ultralight area. */
	check_int(vndef_ndef_first_record(t2t_text_area + 2, 12, &record), 1, "ndef text record");
	check_uint(record.tnf, VNDEF_NDEF_TNF_WELL_KNOWN, "ndef text tnf");
	check_uint(record.message_begin, 1, "ndef text MB");
	check_uint(record.message_end, 1, "ndef text ME");
	check_uint(record.type_length, 1, "ndef text type length");
	check_uint(record.type[0], 'T', "ndef text type");
	check_uint(record.payload_length, 8, "ndef text payload length");
	check_uint(record.consumed, 12, "ndef text consumed");
	check_int(vndef_ndef_decode_text(&record, &text), 1, "ndef text decode");
	check_str(text.text, "Hello", "ndef text value");
	check_str(text.language, "en", "ndef text language");
	check_uint(text.utf16, 0, "ndef text is not UTF-16");
	(void)vndef_format_ndef(line, sizeof(line), t2t_text_area + 2, 12);
	check_str(line, "text=\"Hello\" language=en me", "format_ndef text");

	/* The URI record. */
	check_int(vndef_ndef_first_record(t2t_uri_area + 4, 18, &record), 1, "ndef uri record");
	check_uint(record.type[0], 'U', "ndef uri type");
	(void)vndef_ndef_decode_uri(&record, uri, sizeof(uri), NULL);
	check_str(uri, "https://example.com/x", "ndef uri value");
	(void)vndef_format_ndef(line, sizeof(line), t2t_uri_area + 4, 18);
	check_str(line, "uri=\"https://example.com/x\" me", "format_ndef uri");

	/* Every URI identifier code, including the unknown one. */
	{
		uint8_t payload[8];
		struct vndef_ndef_record fake;
		static const struct vndef_ndef_record zero;

		fake = zero;
		fake.tnf = VNDEF_NDEF_TNF_WELL_KNOWN;
		fake.type = (const uint8_t *)"U";
		fake.type_length = 1;
		fake.payload = payload;
		payload[1] = 'x';
		payload[0] = 0x01;
		fake.payload_length = 2;
		(void)vndef_ndef_decode_uri(&fake, uri, sizeof(uri), NULL);
		check_str(uri, "http://www.x", "ndef uri code 01");
		payload[0] = 0x23;
		(void)vndef_ndef_decode_uri(&fake, uri, sizeof(uri), NULL);
		check_str(uri, "urn:nfc:x", "ndef uri code 23");
		payload[0] = 0x30;
		(void)vndef_ndef_decode_uri(&fake, uri, sizeof(uri), NULL);
		check_str(uri, "(code 30)x", "ndef uri code 30 is not in the table");
		payload[0] = 0x00;
		(void)vndef_ndef_decode_uri(&fake, uri, sizeof(uri), NULL);
		check_str(uri, "x", "ndef uri code 00 is nothing");
	}

	/* A UTF-16 Text record, degraded for the console. */
	{
		static const uint8_t utf16[] = {
			0xd1, 0x01, 0x07, 0x54, 0x82, 0x65, 0x6e, 0x00, 0x48, 0x00, 0x69
		};

		check_int(vndef_ndef_first_record(utf16, sizeof(utf16), &record), 1,
		    "ndef utf-16 record");
		check_int(vndef_ndef_decode_text(&record, &text), 1, "ndef utf-16 decode");
		check_uint(text.utf16, 1, "ndef utf-16 flag");
		check_str(text.text, "Hi", "ndef utf-16 text");
		check_str(text.language, "en", "ndef utf-16 language");
	}

	/* A non-short record: the payload length takes four octets. */
	{
		static const uint8_t long_record[] = {
			0xc1, 0x01, 0x00, 0x00, 0x00, 0x08, 0x54, 0x02, 0x65, 0x6e,
			0x48, 0x65, 0x6c, 0x6c, 0x6f
		};

		check_int(vndef_ndef_first_record(long_record, sizeof(long_record), &record), 1,
		    "ndef long record");
		check_uint(record.payload_length, 8, "ndef long record payload length");
		check_int(vndef_ndef_decode_text(&record, &text), 1, "ndef long record decode");
		check_str(text.text, "Hello", "ndef long record text");
	}

	/* A record with an ID field (IL). */
	{
		static const uint8_t with_id[] = {
			0xd9, 0x01, 0x03, 0x02, 0x54, 0xaa, 0xbb, 0x02, 0x65, 0x6e
		};

		check_int(vndef_ndef_first_record(with_id, sizeof(with_id), &record), 1,
		    "ndef record with an id");
		check_uint(record.id_length, 2, "ndef record id length");
		check_uint(record.payload_length, 3, "ndef record payload length");
		check_uint(record.type[0], 'T', "ndef record type behind the id");
	}

	/* A MIME record: the type is its MIME string. */
	{
		static const uint8_t mime[] = {
			0xd2, 0x0a, 0x02, 't', 'e', 'x', 't', '/', 'p', 'l', 'a', 'i', 'n', 'h', 'i'
		};

		check_int(vndef_ndef_first_record(mime, sizeof(mime), &record), 1, "ndef mime record");
		(void)vndef_format_ndef(line, sizeof(line), mime, sizeof(mime));
		check_str(line, "mime=\"text/plain\" bytes=2 me", "format_ndef mime");
	}

	/* The malformed shapes: chunked, reserved TNF, a payload past the message, a type past it. */
	{
		static const uint8_t chunked[] = { 0xb1, 0x01, 0x08, 0x54, 0x02, 0x65, 0x6e, 0x48 };
		static const uint8_t reserved[] = { 0xd7, 0x01, 0x01, 0x54, 0x00 };
		static const uint8_t payload_over[] = { 0xd1, 0x01, 0x20, 0x54, 0x02 };
		static const uint8_t type_over[] = { 0xd1, 0x09, 0x01, 0x54 };
		static const uint8_t empty[] = { 0xd0, 0x00, 0x00 };

		check_int(vndef_ndef_first_record(chunked, sizeof(chunked), &record), 0,
		    "ndef refuses a chunked record");
		check_int(vndef_ndef_first_record(reserved, sizeof(reserved), &record), 0,
		    "ndef refuses the reserved TNF");
		check_int(vndef_ndef_first_record(payload_over, sizeof(payload_over), &record), 0,
		    "ndef refuses a payload past the message");
		check_int(vndef_ndef_first_record(type_over, sizeof(type_over), &record), 0,
		    "ndef refuses a type past the message");
		check_int(vndef_ndef_first_record(empty, sizeof(empty), &record), 1,
		    "ndef takes an empty message");
		check_uint(record.tnf, VNDEF_NDEF_TNF_EMPTY, "ndef empty tnf");
		check_int(vndef_ndef_message_ok(empty, sizeof(empty)), 1, "ndef empty message is ok");
		check_int(vndef_ndef_first_record(NULL, 4, &record), 0, "ndef refuses NULL");
		check_int(vndef_ndef_first_record(t2t_text_area, 2, &record), 0,
		    "ndef refuses two octets");
	}

	/* The detector the bridge's Type 2 sniffer uses. */
	check_int(vndef_ndef_message_ok(t2t_text_area + 2, 12), 1, "ndef message detector: text");
	check_int(vndef_ndef_message_ok(t2t_text_area, sizeof(t2t_text_area)), 0,
	    "ndef message detector refuses a TLV area");
	check_int(vndef_ndef_message_ok(NULL, 12), 0, "ndef message detector refuses NULL");
	check_int(vndef_ndef_decode_text(NULL, &text), 0, "ndef text decode refuses NULL record");
	{
		struct vndef_ndef_record fake;
		static const struct vndef_ndef_record zero;

		fake = zero;
		check_int(vndef_ndef_decode_text(&fake, &text), 0,
		    "ndef text decode refuses a record with no payload");
		fake.payload = (const uint8_t *)"\x05" "en";
		fake.payload_length = 1;
		check_int(vndef_ndef_decode_text(&fake, &text), 0,
		    "ndef text decode refuses a language longer than the payload");
	}
}

static void
test_formatting(void)
{
	struct vndef_activated activated;
	struct vndef_core_reset reset;
	struct vndef_discover discover;
	char small[9];

	memset(&activated, 0, sizeof(activated));
	memset(&reset, 0, sizeof(reset));
	memset(&discover, 0, sizeof(discover));
	/* Every formatter into 1..8 bytes: no overrun, always terminated. */
	{
		unsigned capacity;
		int ok = 1;

		for (capacity = 1; capacity <= sizeof(small); capacity++) {
			unsigned beyond;

			/* Each formatter must terminate inside `capacity` and touch nothing past it. */
			memset(small, 0x55, sizeof(small));
			(void)vndef_format_uid(small, capacity, NULL);
			if (memchr(small, 0, capacity) == NULL) {
				ok = 0;
			}
			for (beyond = capacity; beyond < sizeof(small); beyond++) {
				if (small[beyond] != 0x55) {
					ok = 0;
				}
			}
			memset(small, 0x55, sizeof(small));
			(void)vndef_parse_rf_intf_activated_ntf(activated_t2t, sizeof(activated_t2t),
			    &activated);
			(void)vndef_format_tag(small, capacity, &activated);
			if (memchr(small, 0, capacity) == NULL) {
				ok = 0;
			}
			for (beyond = capacity; beyond < sizeof(small); beyond++) {
				if (small[beyond] != 0x55) {
					ok = 0;
				}
			}
			memset(small, 0x55, sizeof(small));
			(void)vndef_format_ndef(small, capacity, t2t_text_area + 2, 12);
			if (memchr(small, 0, capacity) == NULL) {
				ok = 0;
			}
			for (beyond = capacity; beyond < sizeof(small); beyond++) {
				if (small[beyond] != 0x55) {
					ok = 0;
				}
			}
			memset(small, 0x55, sizeof(small));
			(void)vndef_parse_core_reset_ntf(reset_ntf_nci2, sizeof(reset_ntf_nci2),
			    VNDEF_LAYOUT_NCI2, &reset);
			(void)vndef_format_core_reset(small, capacity, &reset);
			if (memchr(small, 0, capacity) == NULL) {
				ok = 0;
			}
			for (beyond = capacity; beyond < sizeof(small); beyond++) {
				if (small[beyond] != 0x55) {
					ok = 0;
				}
			}
			memset(small, 0x55, sizeof(small));
			(void)vndef_parse_rf_discover_ntf(discover_t2t, sizeof(discover_t2t),
			    &discover);
			(void)vndef_format_discover(small, capacity, &discover);
			if (memchr(small, 0, capacity) == NULL) {
				ok = 0;
			}
			for (beyond = capacity; beyond < sizeof(small); beyond++) {
				if (small[beyond] != 0x55) {
					ok = 0;
				}
			}
		}
		check(ok, "formatters terminate inside 1..8 bytes");
	}

	/* NULL and capacity 0 are refused without writing. */
	{
		char one = 'x';

		check_uint(vndef_format_tag(&one, 0, NULL), 0, "format_tag refuses capacity 0");
		check_uint(vndef_format_ndef(&one, 0, NULL, 0), 0, "format_ndef refuses capacity 0");
		check_uint(vndef_format_core_reset(&one, 0, NULL), 0,
		    "format_core_reset refuses capacity 0");
		check_uint(vndef_format_discover(&one, 0, NULL), 0,
		    "format_discover refuses capacity 0");
		check(one == 'x', "a refused format writes nothing");
		check_uint(vndef_format_tag(NULL, 8, NULL), 0, "format_tag refuses NULL");
		check_uint(vndef_format_uid(NULL, 8, NULL), 0, "format_uid refuses NULL");
	}

	/* A UID that is not there, and the NFC-V order. */
	{
		struct vndef_tag tag;

		memset(&tag, 0, sizeof(tag));
		(void)vndef_format_uid(small, sizeof(small), &tag);
		check_str(small, "-", "format_uid of an empty tag");
		(void)vndef_decode_tech_params(VNDEF_TECH_V_POLL, discover_v + 7, 10, &tag);
		(void)vndef_format_uid(small, sizeof(small), &tag);
		check_str(small, "08:07:06", "format_uid fills a nine-byte buffer");
	}

	/* A bad record in the NDEF formatter. */
	{
		char line[64];
		static const uint8_t bad[] = { 0xd1, 0x01, 0x20, 0x54 };

		(void)vndef_format_ndef(line, sizeof(line), bad, sizeof(bad));
		check_str(line, "bad record", "format_ndef of a bad record");
	}
}

/* ---- truncation and fuzz ----------------------------------------------------------------------- */

/*
 * Every prefix of every valid frame through its parser: a prefix either parses (and then all its
 * fields are inside their arrays) or is refused; nothing reads past the prefix, and the formatters
 * stay inside their buffer with a canary on either side.
 */
static void
truncation_sweep(void)
{
	static const struct {
		const uint8_t *frame;
		int kind;
	} cases[] = {
		{ reset_ntf_nci1, VNDEF_NTF_CORE_RESET },
		{ reset_ntf_nci2, VNDEF_NTF_CORE_RESET },
		{ reset_ntf_nci1_empty, VNDEF_NTF_CORE_RESET },
		{ reset_ntf_nci2_empty, VNDEF_NTF_CORE_RESET },
		{ discover_t2t, VNDEF_NTF_RF_DISCOVER },
		{ discover_b, VNDEF_NTF_RF_DISCOVER },
		{ discover_f, VNDEF_NTF_RF_DISCOVER },
		{ discover_v, VNDEF_NTF_RF_DISCOVER },
		{ activated_t2t, VNDEF_NTF_RF_ACTIVATED },
		{ activated_t4t, VNDEF_NTF_RF_ACTIVATED },
		{ deactivated, VNDEF_NTF_RF_DEACTIVATE }
	};
	static const unsigned lengths[] = {
		sizeof(reset_ntf_nci1), sizeof(reset_ntf_nci2), sizeof(reset_ntf_nci1_empty),
		sizeof(reset_ntf_nci2_empty), sizeof(discover_t2t), sizeof(discover_b),
		sizeof(discover_f), sizeof(discover_v), sizeof(activated_t2t), sizeof(activated_t4t),
		sizeof(deactivated)
	};
	unsigned c, length;
	int ok = 1;

	for (c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
		for (length = 0; length <= lengths[c]; length++) {
			struct vndef_core_reset reset;
			struct vndef_discover discover;
			struct vndef_activated activated;
			struct vndef_deactivate deactivate;
			uint8_t guarded[64 + 2];
			char *line = (char *)guarded + 1;

			memset(guarded, 0x7e, sizeof(guarded));
			memset(&reset, 0, sizeof(reset));
			memset(&discover, 0, sizeof(discover));
			memset(&activated, 0, sizeof(activated));
			memset(&deactivate, 0, sizeof(deactivate));
			switch (cases[c].kind) {
			case VNDEF_NTF_CORE_RESET:
				if (vndef_parse_core_reset_ntf(cases[c].frame, length,
				    VNDEF_LAYOUT_UNKNOWN, &reset) &&
				    (reset.info_length > VNDEF_MFR_INFO_MAX ||
				    (reset.version >> 4) < 1 || (reset.version >> 4) > 3)) {
					ok = 0;
				}
				(void)vndef_format_core_reset(line, 64, &reset);
				break;
			case VNDEF_NTF_RF_DISCOVER:
				if (vndef_parse_rf_discover_ntf(cases[c].frame, length, &discover) &&
				    (discover.tag.uid_length > VNDEF_UID_MAX ||
				    discover.params_length > length)) {
					ok = 0;
				}
				(void)vndef_format_discover(line, 64, &discover);
				break;
			case VNDEF_NTF_RF_ACTIVATED:
				if (vndef_parse_rf_intf_activated_ntf(cases[c].frame, length,
				    &activated) && (activated.tag.uid_length > VNDEF_UID_MAX ||
				    activated.ats_length > VNDEF_ATS_MAX ||
				    activated.params_length > length)) {
					ok = 0;
				}
				(void)vndef_format_tag(line, 64, &activated);
				break;
			default:
				(void)vndef_parse_rf_deactivate_ntf(cases[c].frame, length,
				    &deactivate);
				break;
			}
			if (guarded[0] != 0x7e || guarded[65] != 0x7e) {
				ok = 0;
			}
		}
	}
	check(ok, "truncation sweep: no overrun, no over-long field");
}

/* A deterministic pseudo-random generator: the same frames on every run and every machine. */
static uint32_t fuzz_state = 0x31f31u;

static uint32_t
next_random(void)
{
	fuzz_state = fuzz_state * 1103515245u + 12345u;
	return fuzz_state >> 8;
}

static void
fuzz_frames(void)
{
	unsigned round;
	int ok = 1;

	for (round = 0; round < 200000 && ok; round++) {
		uint8_t frame[VNDEF_NCI_MAX_FRAME];
		unsigned length = 3 + next_random() % 40;
		unsigned i;

		for (i = 0; i < length; i++) {
			frame[i] = (uint8_t)next_random();
		}
		/* Half the frames claim to be the two notifications this driver cares about. */
		if ((next_random() & 1) != 0) {
			frame[0] = (round & 1) != 0 ? 0x60 : 0x61;
			frame[1] = (round & 1) != 0 ? 0x00 : (uint8_t)(next_random() % 8);
			frame[2] = (uint8_t)((next_random() & 1) != 0 ? length - 3 :
			    next_random() % 250);
		}
		{
			struct vndef_core_reset reset;
			struct vndef_core_reset_rsp rsp;
			struct vndef_discover discover;
			struct vndef_activated activated;
			struct vndef_deactivate deactivate;
			struct vndef_tag tag;
			struct vndef_ndef_record record;
			struct vndef_ndef_text text;
			struct vndef_t2t_cc t2t_cc;
			struct vndef_t4t_cc t4t_cc;
			uint8_t guarded[80 + 2];
			char *line = (char *)guarded + 1;
			uint8_t apdu[32];
			unsigned payload_length = 0;

			memset(guarded, 0x5a, sizeof(guarded));
			memset(&reset, 0, sizeof(reset));
			memset(&rsp, 0, sizeof(rsp));
			memset(&discover, 0, sizeof(discover));
			memset(&activated, 0, sizeof(activated));
			memset(&deactivate, 0, sizeof(deactivate));
			memset(&tag, 0, sizeof(tag));
			memset(&record, 0, sizeof(record));
			memset(&text, 0, sizeof(text));
			memset(&t2t_cc, 0, sizeof(t2t_cc));
			memset(&t4t_cc, 0, sizeof(t4t_cc));
			(void)vndef_ntf_kind(frame, length);
			(void)vndef_parse_core_reset_rsp(frame, length, &rsp);
			if (vndef_parse_core_reset_ntf(frame, length, VNDEF_LAYOUT_UNKNOWN, &reset) &&
			    (reset.info_length > VNDEF_MFR_INFO_MAX ||
			    (reset.version >> 4) < 1 || (reset.version >> 4) > 3)) {
				ok = 0;
			}
			(void)vndef_format_core_reset(line, 80, &reset);
			if (vndef_parse_rf_discover_ntf(frame, length, &discover)) {
				if (discover.tag.uid_length > VNDEF_UID_MAX ||
				    discover.params_length > length) {
					ok = 0;
				}
				(void)vndef_decode_tech_params(discover.tech_mode, discover.params,
				    discover.params_length, &tag);
			}
			(void)vndef_format_discover(line, 80, &discover);
			if (vndef_parse_rf_intf_activated_ntf(frame, length, &activated)) {
				if (activated.tag.uid_length > VNDEF_UID_MAX ||
				    activated.ats_length > VNDEF_ATS_MAX ||
				    activated.params_length > length) {
					ok = 0;
				}
				(void)vndef_decode_tech_params(activated.tech_mode, activated.params,
				    activated.params_length, &tag);
			}
			(void)vndef_format_tag(line, 80, &activated);
			(void)vndef_parse_rf_deactivate_ntf(frame, length, &deactivate);

			/* The NDEF side over the same bytes. */
			(void)vndef_ndef_message_ok(frame, length);
			if (vndef_ndef_first_record(frame, length, &record)) {
				if (record.consumed > length ||
				    (unsigned)record.type_length + (unsigned)record.id_length +
				    record.payload_length > length) {
					ok = 0;
				}
				(void)vndef_ndef_decode_text(&record, &text);
				(void)vndef_ndef_decode_uri(&record, line, 80, NULL);
			}
			(void)vndef_format_ndef(line, 80, frame, length);
			(void)vndef_tlv_find(frame, length, VNDEF_TLV_NDEF, NULL, NULL);
			(void)vndef_t2t_find_ndef(frame, length, NULL, &payload_length);
			(void)vndef_t2t_cc_parse(frame, length, &t2t_cc);
			(void)vndef_t2t_cc_from_window(frame, length, &t2t_cc);
			(void)vndef_t4t_cc_parse(frame, length, &t4t_cc);
			(void)vndef_t4t_apdu_select_ndef_app(apdu, sizeof(apdu), 0);
			(void)vndef_t4t_apdu_read_binary(apdu, sizeof(apdu), next_random() & 0xffff,
			    next_random() & 0x1ff);
			(void)vndef_t4t_apdu_update_binary(apdu, sizeof(apdu),
			    next_random() & 0xffff, frame, next_random() % 40);
			(void)vndef_apdu_sw(frame, length);
			if (guarded[0] != 0x5a || guarded[81] != 0x5a) {
				ok = 0;
			}
		}
	}
	check(ok, "fuzz: 200000 frames, no overrun and no over-long field");
	printf("  fuzz rounds: %u\n", round);
}

int
main(void)
{
	printf("test_f31_nfc_ndef: sys/vayu_nfc_ndef.h\n");
	test_frame_helpers();
	test_core_reset_rsp();
	test_core_reset_ntf();
	test_rf_discover();
	test_rf_activated();
	test_tech_params();
	test_tlv();
	test_t2t_cc();
	test_t4t();
	test_ndef();
	test_formatting();
	truncation_sweep();
	fuzz_frames();
	printf("%d checks, %d failed\n", checks, failures);
	return failures == 0 ? 0 : 1;
}
