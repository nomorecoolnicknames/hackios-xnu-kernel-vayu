/*
 * vayu_prefs27_logic.h -- the decisions of libhakios-prefs27, in plain C.
 *
 * Everything the shim decides is here, so a host test can check it without Apple's SDK: the
 * boot-argument gate, the table of MobileGestalt answers that may be given when the real one is
 * missing, the list of keys that must never be answered here, and the "say it once per key"
 * bookkeeping that keeps a failed lookup from filling the log.
 *
 * The gate.  `prefs27_fix=1` in the kernel's boot arguments turns the shim on; with the argument
 * absent, zero, or spelled in any other way, the dylib is a passthrough: it resolves nothing, opens
 * no log and returns exactly what the system would have returned (vayu_ios27_tune.py's gate_on()
 * implements the same rule for the offline side, and tests/bootarg_cases.txt is the shared list of
 * cases both are checked against).
 *
 * The fallback table.  A NULL answer from MGCopyAnswer is ordinary for a key the device tree does
 * not provide, but Preferences reads several of them as booleans (`(BOOL)MGCopyAnswer(...)`), and a
 * nil dereference there is the trap that takes the pane down.  For the keys in the table below --
 * capabilities this phone genuinely does not have -- the answer `false` is both true and safe, so
 * the shim gives it and logs that it did.  Nothing else is answered: identity keys (serial, MLB,
 * UDID, chip id, model number, IMEI, addresses) are the booter's to provide, and an invented value
 * would be worse than a missing one, so they are only logged.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef VAYU_PREFS27_LOGIC_H
#define VAYU_PREFS27_LOGIC_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VP27_SEEN_MAX 64    /* keys remembered per process */
#define VP27_KEY_MAX 64     /* the longest key name kept */

/* What the shim may answer for a key whose real answer is missing. */
enum vp27_answer {
	VP27_ANSWER_NONE = 0,   /* pass the missing answer through (and log it) */
	VP27_ANSWER_FALSE = 1,  /* kCFBooleanFalse: a capability this phone does not have */
	VP27_ANSWER_TRUE = 2    /* kCFBooleanTrue: PN553/nfcd present from f18/f19 */
};

/*
 * The value of `key=N` in a boot-args string: 1 when found and copied, 0 when not.  A word starts
 * at the first character or after a space or a tab; `key` must be followed by `=`, so
 * `xprefs27_fix=1` and `prefs27_fix` (no value) are not it.
 */
static inline int
vp27_arg(const char *args, const char *key, char *value, size_t size)
{
	size_t key_length;

	if (args == NULL || key == NULL || value == NULL || size == 0 || *key == '\0') {
		return 0;
	}
	key_length = strlen(key);
	for (const char *at = args; (at = strstr(at, key)) != NULL; at += key_length) {
		const char *number;
		size_t take = 0;

		if (at != args && at[-1] != ' ' && at[-1] != '\t') {
			continue;
		}
		if (at[key_length] != '=') {
			continue;
		}
		number = at + key_length + 1;
		while (number[take] != '\0' && number[take] != ' ' && number[take] != '\t') {
			take++;
		}
		if (take >= size) {
			take = size - 1;
		}
		memcpy(value, number, take);
		value[take] = '\0';
		return 1;
	}
	return 0;
}

/* 1 when the boot asked for the shim: `prefs27_fix` with a non-zero decimal value. */
static inline int
vp27_gate(const char *args)
{
	char value[32];
	char *end = NULL;
	long asked;

	if (!vp27_arg(args, "prefs27_fix", value, sizeof(value)) || value[0] == '\0') {
		return 0;
	}
	asked = strtol(value, &end, 10);
	if (end == value || *end != '\0') {
		return 0;
	}
	return asked != 0;
}

/*
 * The keys whose absent answer may be reported as false, and why that answer is true here.
 * Only a capability this hardware does not have belongs in this table: answering false for
 * something the phone can do would take a Settings row away for no reason.
 *
 * Evidence: F = the reference states it for this class of phone, I = inferred from the hardware
 * this port presents.  A name the guest does not ask for costs nothing: the entry is never hit.
 */
struct vp27_fallback {
	const char *key;
	enum vp27_answer answer;
	const char *why;
};

static const struct vp27_fallback vp27_fallbacks[] = {
	{"AppleIntelligenceAvailable", VP27_ANSWER_FALSE, "no Apple Intelligence hardware on SM8150"},
	{"DeviceSupportsAlwaysOnDisplay", VP27_ANSWER_FALSE, "the panel has no always-on mode here"},
	{"DeviceSupportsAppleIntelligence", VP27_ANSWER_FALSE, "no Apple Intelligence hardware on SM8150"},
	{"DeviceSupportsBatteryInformation", VP27_ANSWER_FALSE, "no Apple battery auth gas gauge IC on SM8150"},
	{"DeviceSupportsCrashDetection", VP27_ANSWER_FALSE, "no crash-detection hardware here"},
	{"DeviceSupportsFaceID", VP27_ANSWER_FALSE, "no Face ID hardware on this phone"},
	{"DeviceSupportsHDR", VP27_ANSWER_FALSE, "SDR IPS LCD panel on this phone"},
	{"DeviceSupportsSatellite", VP27_ANSWER_FALSE, "no satellite radio in this port"},
	{"HasAppleNeuralEngine", VP27_ANSWER_FALSE, "no Apple Neural Engine on SM8150"},
	{"HasBaseband", VP27_ANSWER_FALSE, "no modem: the booter leaves the baseband node out"},
	{"HasDualSIM", VP27_ANSWER_FALSE, "single SIM path in this port"},
	{"HasExtendedColorDisplay", VP27_ANSWER_FALSE, "sRGB IPS LCD panel on this phone"},
	{"HasNFC", VP27_ANSWER_TRUE, "NFC enabled via PN553 and MiniAppleStockholm"},
	{"HasNearField", VP27_ANSWER_TRUE, "NFC enabled via PN553 and MiniAppleStockholm"},
	{"HasPearl", VP27_ANSWER_FALSE, "no Face ID / TrueDepth camera on this phone"},
	{"HasSE", VP27_ANSWER_FALSE, "no Secure Enclave: the key store is in software"},
	{"HasSecureEnclave", VP27_ANSWER_FALSE, "no Secure Enclave: the key store is in software"},
	{"HasWirelessCharging", VP27_ANSWER_FALSE, "wired charging only on this phone"},
	{"SupportsActionButton", VP27_ANSWER_FALSE, "no Action button on this phone"},
	{"SupportsAlwaysOnDisplay", VP27_ANSWER_FALSE, "the panel has no always-on mode here"},
	{"SupportsCameraButton", VP27_ANSWER_FALSE, "no camera button on this phone"},
	{"SupportsCrashDetection", VP27_ANSWER_FALSE, "no crash-detection hardware here"},
	{"SupportsDynamicIsland", VP27_ANSWER_FALSE, "no Dynamic Island on this panel"},
	{"SupportsESIM", VP27_ANSWER_FALSE, "no eSIM hardware in this port"},
	{"SupportsGenerativeModelSystems", VP27_ANSWER_FALSE, "no generative model hardware on SM8150"},
	{"SupportsMagSafe", VP27_ANSWER_FALSE, "no magnet ring: no MagSafe accessory path"},
	{"SupportsUWB", VP27_ANSWER_FALSE, "no ultra-wideband radio in this port"},
	{"SupportsWirelessCharging", VP27_ANSWER_FALSE, "wired charging only on this phone"},
};

/*
 * f25: opt-in MGGetBoolAnswer overrides behind `vayu_about27_fix=1` (default 0).
 * PSGAboutDataSource.loadSpecifiers (0xb6e0..0xb73c) checks MGGetBoolAnswer("cellular-data"),
 * then indexes [[PSSimStatusCache sharedInstance] subscriptionContexts][0] unconditionally when
 * mobileEquipmentInfoLength <= 1, throwing NSRangeException on empty @[] when vayu_cell27=0 and
 * leaving Settings -> General -> About blank white.
 * Returns 1 when key should be overridden (*out_bool set to 0 or 1), 0 for normal pass-through.
 */
static inline int
vp27_about_fix_on(const char *args)
{
	char val[32];
	char *end = NULL;
	long v;

	if (!vp27_arg(args, "vayu_about27_fix", val, sizeof(val)) || val[0] == '\0') {
		return 0;
	}
	v = strtol(val, &end, 10);
	return (end != val && *end == '\0' && v != 0) ? 1 : 0;
}

static inline int
vp27_bool_override(const char *args, const char *key, int *out_bool, const char **why)
{
	if (why != NULL) {
		*why = NULL;
	}
	if (key == NULL || out_bool == NULL || !vp27_about_fix_on(args)) {
		return 0;
	}
	if (strcmp(key, "cellular-data") == 0) {
		char cell[32];
		if (vp27_arg(args, "vayu_cell27", cell, sizeof(cell)) && atoi(cell) != 0) {
			return 0; /* real cellular subsystem active: pass through */
		}
		*out_bool = 0;
		if (why != NULL) {
			*why = "vayu_cell27=0: no active cellular SIM contexts (avoids empty subscriptionContexts[0] throw in About)";
		}
		return 1;
	}
	if (strcmp(key, "SecureElement") == 0) {
		*out_bool = 0;
		if (why != NULL) {
			*why = "no Apple Secure Element hardware on SM8150";
		}
		return 1;
	}
	if (strcmp(key, "DeviceSupportsBatteryInformation") == 0) {
		*out_bool = 0;
		if (why != NULL) {
			*why = "no Apple battery auth gas gauge IC on SM8150";
		}
		return 1;
	}
	return 0;
}

/*
 * The keys the shim must never answer: they are the booter's to provide from the device tree, and
 * a value invented here would show a wrong identity in General > About and, worse, ride adid's
 * provisioning.  The shim logs them as `missing-identity` so the diagnosis names the right owner.
 * [F] oneios/docs/userland.md 4c: serial-number, mlb-serial-number, model-number, /product
 * udid-version and unique-chip-id are what these answers are made of.
 */
static const char *const vp27_identity_keys[] = {
	"SerialNumber", "MLBSerialNumber", "ModelNumber", "UniqueDeviceID", "UniqueChipID",
	"ProductType", "DeviceClass", "RegionInfo", "RegulatoryModelNumber",
	"InternationalMobileEquipmentIdentity", "WiFiAddress", "BluetoothAddress",
	"EthernetMacAddress", "HWModelStr", "MarketingName",
};

/* The answer this key may be given when the real one is missing, and the reason (output). */
static inline enum vp27_answer
vp27_answer_for(const char *key, const char **why)
{
	if (why != NULL) {
		*why = NULL;
	}
	if (key == NULL) {
		return VP27_ANSWER_NONE;
	}
	for (size_t i = 0; i < sizeof(vp27_fallbacks) / sizeof(vp27_fallbacks[0]); i++) {
		if (strcmp(vp27_fallbacks[i].key, key) == 0) {
			if (why != NULL) {
				*why = vp27_fallbacks[i].why;
			}
			return vp27_fallbacks[i].answer;
		}
	}
	return VP27_ANSWER_NONE;
}

/* 1 when the key belongs to the booter, not to this shim. */
static inline int
vp27_identity_key(const char *key)
{
	if (key == NULL) {
		return 0;
	}
	for (size_t i = 0; i < sizeof(vp27_identity_keys) / sizeof(vp27_identity_keys[0]); i++) {
		if (strcmp(vp27_identity_keys[i], key) == 0) {
			return 1;
		}
	}
	return 0;
}

/*
 * One line per key.  A missing answer is asked for again and again (the keyboard dock alone asks
 * on every availability post), so the log remembers what it has said.  When the table is full the
 * shim stops logging -- `dropped` counts what it did not say -- and behaviour is untouched.
 */
struct vp27_seen {
	char keys[VP27_SEEN_MAX][VP27_KEY_MAX];
	unsigned count;
	unsigned dropped;
};

static inline void
vp27_seen_reset(struct vp27_seen *seen)
{
	if (seen != NULL) {
		memset(seen, 0, sizeof(*seen));
	}
}

/* 1 the first time this key is logged, 0 after that (or once the table is full). */
static inline int
vp27_seen_take(struct vp27_seen *seen, const char *key)
{
	char folded[VP27_KEY_MAX];
	size_t length;

	if (seen == NULL || key == NULL || *key == '\0') {
		return 0;
	}
	length = strlen(key);
	if (length >= sizeof(folded)) {
		length = sizeof(folded) - 1;   /* a longer name is remembered by its head */
	}
	memcpy(folded, key, length);
	folded[length] = '\0';
	for (unsigned i = 0; i < seen->count; i++) {
		if (strcmp(seen->keys[i], folded) == 0) {
			return 0;
		}
	}
	if (seen->count == VP27_SEEN_MAX) {
		seen->dropped++;
		return 0;
	}
	memcpy(seen->keys[seen->count], folded, length + 1);
	seen->count++;
	return 1;
}

/*
 * `vayu-prefs27: TAG: event: key: detail\n`, bounded and always NUL-terminated, the length
 * returned (0 when nothing was written).  Used by the dylib for every line it writes, so that a
 * long service name cannot produce a line without its newline.
 */
static inline int
vp27_line(char *out, size_t size, const char *tag, const char *event, const char *key,
    const char *detail)
{
	int written;

	if (out == NULL || size == 0) {
		return 0;
	}
	written = snprintf(out, size, "vayu-prefs27: %s: %s: %s%s%s\n",
	    tag != NULL ? tag : "?", event != NULL ? event : "note", key != NULL ? key : "-",
	    detail != NULL && *detail != '\0' ? ": " : "", detail != NULL ? detail : "");
	if (written < 0) {
		out[0] = '\0';
		return 0;
	}
	if ((size_t)written >= size) {
		/* snprintf truncated it: make sure the line still ends in a newline */
		out[size - 2] = '\n';
		out[size - 1] = '\0';
		return (int)(size - 1);
	}
	return written;
}

#endif /* VAYU_PREFS27_LOGIC_H */
