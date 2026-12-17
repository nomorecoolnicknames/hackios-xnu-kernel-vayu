/*
 * Darwin-on-hakios: Apple80211, answered in the kernel.
 *
 * iOS's Wi-Fi side -- wifid, and through it Settings and the status bar -- talks to a Wi-Fi
 * driver in requests that were once ioctls and are, where the driver offers no user client,
 * ioctls still: SIOCGA80211 and SIOCSA80211 on any socket, with a struct apple80211req that
 * names the interface, a request type, a value, and a buffer in the caller's memory
 * (IO80211.framework: Apple80211Get/Set and their kin all end there). XNU hands an interface
 * ioctl it does not know to the interface, so they arrive in bsd/dev/hakios.net.c, which
 * passes them here when its link is a radio.
 *
 * What is asked is answered from the station boundary (sys/hakios.sta.h): the radio's power,
 * its channels, a scan and what it heard, the network joined. What happens there by itself is
 * told to iOS the way a driver tells it: kernel events of class 6 (IEEE 802.11), subclass 1,
 * whose code is Apple80211's own event number and whose data begins with the interface's name
 * in 16 bytes (IO80211.framework reads them from a PF_SYSTEM socket and compares the name).
 *
 * Every request is still written to the log -- who asks, get or set, the type, the value, the
 * length -- because which of them wifid needs is found that way. Never what a request carries:
 * a network's name or its key may be in there.
 *
 * The request types and the layouts are Apple's. The old ones are as the headers of its open
 * IO80211 sources once described them (apple80211_ioctl.h, apple80211_var.h); where iOS 16.5
 * differs the layout was read out of IO80211.framework of 16.5, which fills and reads the same
 * structures on the other side (Apple80211GetWithIOCTL, _getScanData, _addScanResultToList,
 * _performAssociation, _dispatchAsyncAssocEvent, _dispatchLinkChangedEvent).
 *
 * A join: ASSOCIATE (20) carries the network's name, perhaps its access point, and the
 * passphrase as typed (the framework does not make the key of it), and is answered at once;
 * when the station has joined or failed, event 9 says so, and ASSOCIATE_RESULT (21) gives the
 * outcome as one of Apple80211's result numbers, which the framework turns into its errors:
 * 1 success, 21 "invalid PMK" (a wrong passphrase), 9 a timeout, 2 anything else.
 *
 * From other HakiOS ports (APSL 2.0, as this file): vayu_wifi_bounds=1's RSSI_BOUNDS order, telegdyd/hakios-xnu-kernel,
 * branch negroni-dev, commit b4c39cc65b12, and kiwiiiii-eth/hakios-xnu-kernel, branch fajita, commit d82116fb9050;
 * vayu_wifi_snr=1's noise floor and SNR, kiwiiiii-eth/hakios-xnu-kernel, branch fajita, commit 68594340fc87
 * (sys/hakios.apple80211.h).
 */
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/kern_event.h>
#include <sys/kernel.h>
#include <sys/proc.h>
#include <sys/hakios.apple80211.h>
#include <sys/hakios.input.h>
#include <sys/hakios.net.h>
#include <sys/hakios.sta.h>
#include <sys/vayu_wifi_ap.h>
#include <sys/vayu_wifi_awdl.h>
#include <sys/sockio.h>
#include <sys/systm.h>

#define SIOCSA80211             0x802869c8u     /* _IOW('i', 200, struct apple80211req) */
#define SIOCGA80211             0xc02869c9u     /* _IOWR('i', 201, struct apple80211req) */

struct apple80211req {
	char req_if_name[16];
	int32_t req_type;
	int32_t req_val;
	uint32_t req_len;
	user_addr_t req_data __attribute__((aligned(8)));
};

/* (as far as they have come by: the names help reading the log) */
static const char *
type_name(int32_t type)
{
	static const struct {
		int32_t type;
		const char *name;
	} names[] = {
		{ 1, "SSID" }, { 2, "AUTH_TYPE" }, { 3, "CIPHER_KEY" }, { 4, "CHANNEL" }, { 5, "POWERSAVE" }, { 6, "PROTMODE" },
		{ 7, "TXPOWER" }, { 8, "RATE" }, { 9, "BSSID" }, { 10, "SCAN_REQ" }, { 11, "SCAN_RESULT" }, { 12, "CARD_CAPABILITIES" },
		{ 13, "STATE" }, { 14, "PHY_MODE" }, { 15, "OP_MODE" }, { 16, "RSSI" }, { 17, "NOISE" }, { 18, "INT_MIT" }, { 19, "POWER" },
		{ 20, "ASSOCIATE" }, { 21, "ASSOCIATE_RESULT" }, { 22, "DISASSOCIATE" }, { 23, "STATUS_DEV_NAME" }, { 24, "IBSS_MODE" },
		{ 25, "HOST_AP_MODE" }, { 26, "AP_MODE" }, { 27, "SUPPORTED_CHANNELS" }, { 28, "LOCALE" }, { 29, "DEAUTH" },
		{ 30, "COUNTERMEASURES" }, { 32, "RATE_SET" }, { 42, "STATION_LIST" }, { 43, "DRIVER_VERSION" },
		{ 44, "HARDWARE_VERSION" }, { 46, "RSN_IE" }, { 47, "BACKGROUND_SCAN" }, { 48, "AP_IE_LIST" }, { 49, "STATS" },
		{ 50, "ASSOCIATION_STATUS" }, { 51, "COUNTRY_CODE" }, { 54, "RADIO_INFO" }, { 57, "MCS" }, { 66, "MCS_INDEX_SET" },
		{ 79, "STA_STATS" }, { 80, "ROAM_THRESH" }, { 85, "IE" }, { 86, "SCAN_REQ_MULTIPLE" }, { 87, "BTCOEX_MODE" },
		{ 90, "SCANCACHE_CLEAR" }, { 94, "VIRTUAL_IF_CREATE" }, { 95, "VIRTUAL_IF_DELETE" },
		/*
		 * From 96 on: the names iOS 16.5's own IO80211.framework gives them, read out of its
		 * type-to-name table (0x1dab4fec0 in IO80211 of 20F66, entries of {type, pad, name}).
		 * The framework's table agrees with the old header for 1..95 (94/95 are the virtual
		 * interface's create/delete there too); above that the old header is wrong: 96 is
		 * VIRTUAL_IF_ROLE, 97 VIRTUAL_IF_PARENT, 383 SET_PROPERTY, 419 LTE_RESTRICTED_CHANNELS.
		 */
		{ 96, "VIRTUAL_IF_ROLE" }, { 97, "VIRTUAL_IF_PARENT" }, { 103, "CURRENT_NETWORK" },
		{ 106, "RSSI_BOUNDS" }, { 115, "POWER_DEBUG_INFO" }, { 207, "CHANNELS_INFO" },
		{ 254, "HW_SUPPORTED_CHANNELS" }, { 383, "SET_PROPERTY" }, { 384, "LQM_METRICS_CRASHTRACER_DATA" },
		{ 386, "LQM_SUMMARY" }, { 387, "COLOCATED_NETWORK_SCOPE_ID" }, { 402, "LINKDOWN_DEBOUNCE_STATUS" },
		{ 403, "SOFTAP_EXTENDED_CAPABILITIES_IE" }, { 408, "SENSING_ENABLE" }, { 409, "SENSING_DISABLE" },
		{ 419, "LTE_RESTRICTED_CHANNELS" }, { 420, "NANPH_SOFTAP_CSA" }, { 422, "6G_MODE" },
		{ 423, "COUNTRY_BAND_SUPPORT" },
	};

	for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		if (names[i].type == type) {
			return names[i].name;
		}
	}
	return "?";
}

/* ---- the layouts ------------------------------------------------------------------------------------------ */

#define CHANNEL_20MHZ           0x2u
#define CHANNEL_2GHZ            0x8u
#define CHANNEL_5GHZ            0x10u
#define CHANNEL_ACTIVE          0x80u           /* the radio may send there */
#define CHANNEL_DFS             0x100u

struct apple80211_channel {
	uint32_t version, channel, flags;
};

/* SUPPORTED_CHANNELS (27) and HW_SUPPORTED_CHANNELS (254): 4824 bytes */
struct apple80211_channels {
	uint32_t version, count;
	struct apple80211_channel channels[401];
	uint32_t unused;
};

/* CHANNELS_INFO (207): 10016 bytes; of each channel a byte in each of several rows, and a word of flags */
struct apple80211_channels_info {
	uint8_t unknown_0[12];
	uint16_t count;
	uint8_t unknown_1[800];
	uint8_t number[400], indoor[400], dfs[400], passive[400], wide_40[400], wide_80[400];
	uint8_t unknown_2[1602];
	uint32_t flags[400];
	uint8_t unknown_3[3600];
} __attribute__((packed));

/* SCAN_REQ (10): 5456 bytes */
struct apple80211_scan_request {
	uint32_t version, bss_type;
	uint8_t bssid[6], unused_0[2];
	uint32_t ssid_length;
	uint8_t ssid[32];
	uint32_t scan_type;                     /* 1: asking, 2: listening only */
	uint32_t phy_mode;
	uint16_t dwell_ms, unused_1;
	uint32_t rest_ms;
	uint32_t channel_count;
	struct apple80211_channel channels[400];
	uint64_t flags;
	uint32_t unused_2;
	uint32_t name_count;                    /* networks asked for by name, each in 56 bytes */
	uint8_t names[10][56];
	uint32_t short_ssid, unused_3;
};

/* SCAN_RESULT (11) and CURRENT_NETWORK (103): 1164 bytes */
struct apple80211_scan_result {
	uint32_t version;
	struct apple80211_channel channel;
	uint16_t noise_known;
	int16_t noise, snr, rssi;
	uint16_t beacon_interval, capability;
	uint8_t bssid[6];
	uint8_t rate_count, unused_0;
	uint32_t rates[15];                     /* Mbit/s */
	uint8_t ssid_length, ssid[32], unused_1[3];
	uint32_t age_ms;
	uint8_t flags, unused_2;
	uint16_t elements_length;               /* comes in as the room there is */
	uint8_t elements[1024];
};

/* ASSOCIATE (20): 592 bytes; of what follows the key (the RSN element wifid built, flags) nothing is used */
struct apple80211_assoc {
	uint32_t version;
	uint16_t mode, auth_lower, auth_upper, unused_0;
	uint32_t ssid_length;
	uint8_t ssid[32];
	uint8_t bssid[6], unused_1[2];
	uint32_t key_version, key_length, key_cipher;   /* cipher 10: a passphrase as typed; 6: the key (from 64 hex digits) */
	uint16_t key_flags, key_index;
	uint8_t key[64];
	uint8_t rest[0x250 - 0x88];
};

#define CIPHER_PMK              6
#define CIPHER_PASSPHRASE       10

/* the link event's data (at least 32 bytes, or the framework drops the event) */
struct apple80211_link_changed {
	uint8_t down, unused_0[3];
	int32_t rssi;
	uint16_t snr, noise;
	uint8_t unused_1[4];
	uint8_t involuntary, unused_2[3];
	uint32_t reason, subreason;
	uint8_t unused_3[4];
};

_Static_assert(sizeof(struct apple80211_assoc) == 592 && offsetof(struct apple80211_assoc, key) == 0x48,
    "the association request as iOS 16.5 has it");
_Static_assert(sizeof(struct apple80211_link_changed) == 32 && offsetof(struct apple80211_link_changed, reason) == 0x14,
    "the link event as iOS 16.5 reads it");
_Static_assert(sizeof(struct apple80211_channels) == 4824, "the channel list as iOS 16.5 has it");
_Static_assert(sizeof(struct apple80211_channels_info) == 10016 && offsetof(struct apple80211_channels_info, number) == 0x32e &&
    offsetof(struct apple80211_channels_info, flags) == 0x12d0, "the channels' description as iOS 16.5 has it");
_Static_assert(sizeof(struct apple80211_scan_request) == 5456 && offsetof(struct apple80211_scan_request, channels) == 0x48 &&
    offsetof(struct apple80211_scan_request, flags) == 0x1308 && offsetof(struct apple80211_scan_request, names) == 0x1318,
    "the scan request as iOS 16.5 has it");
_Static_assert(sizeof(struct apple80211_scan_result) == 1164 && offsetof(struct apple80211_scan_result, ssid_length) == 0x60 &&
    offsetof(struct apple80211_scan_result, age_ms) == 0x84 && offsetof(struct apple80211_scan_result, elements) == 0x8c,
    "a scan's result as iOS 16.5 has it");

/* 20F66 IO80211-verified HostAP structures (0x1d30deaf0, 0x1d30d70fc, 0x1d30cd554) */
struct apple80211_vif_create {
	uint32_t version;
	uint32_t flags;
	uint32_t unused_0;
	uint32_t role;
	char ifname[16];
};
struct apple80211_vif_delete {
	uint32_t version;
	char ifname[16];
};
struct apple80211_hostap_mode {
	uint32_t version;               /* +0x00 */
	uint16_t mode;                  /* +0x04 (2 = HostAP) */
	uint16_t auth_lower;            /* +0x06 */
	uint16_t auth_upper;            /* +0x08 (0x08 = WPA2-PSK, 0x1000 = SAE) */
	uint16_t unused_0;              /* +0x0a */
	struct apple80211_channel chan; /* +0x0c (version, channel, flags) */
	uint32_t ssid_length;           /* +0x18 */
	uint8_t ssid[32];               /* +0x1c */
	uint32_t key_version;           /* +0x3c */
	uint32_t key_length;            /* +0x40 */
	uint32_t key_cipher;            /* +0x44 (6 = 32B PMK, 10 = passphrase) */
	uint16_t key_flags;             /* +0x48 */
	uint16_t key_index;             /* +0x4a */
	uint8_t key[64];                /* +0x4c */
};
struct apple80211_sta_entry {
	uint8_t mac[6];
	uint8_t pad0[2];
	uint32_t flags;
	uint32_t pad1;
};
struct apple80211_sta_list {
	uint32_t version;
	uint32_t count;
	uint32_t pad;
	struct apple80211_sta_entry list[127];
	uint8_t tail_mac[6];
	uint8_t tail_pad[2];
	uint32_t tail_flags;
};
_Static_assert(sizeof(struct apple80211_vif_create) == 32 && offsetof(struct apple80211_vif_create, role) == 0x0c &&
    offsetof(struct apple80211_vif_create, ifname) == 0x10, "20F66 VIRTUAL_IF_CREATE layout");
_Static_assert(sizeof(struct apple80211_vif_delete) == 20 && offsetof(struct apple80211_vif_delete, ifname) == 0x04,
    "20F66 VIRTUAL_IF_DELETE layout");
_Static_assert(offsetof(struct apple80211_hostap_mode, ssid_length) == 0x18 &&
    offsetof(struct apple80211_hostap_mode, key_length) == 0x40 &&
    offsetof(struct apple80211_hostap_mode, key_cipher) == 0x44 &&
    offsetof(struct apple80211_hostap_mode, key) == 0x4c, "20F66 HOST_AP_MODE layout");
_Static_assert(sizeof(struct apple80211_sta_list) == 0x808 && offsetof(struct apple80211_sta_list, list) == 0x0c,
    "20F66 STATION_LIST layout");

/* Apple80211's events (APPLE80211_M_..., verified from 20F66 0x1dab518e0) */
enum { EVENT_POWER_CHANGED = 1, EVENT_SSID_CHANGED = 2, EVENT_BSSID_CHANGED = 3, EVENT_LINK_CHANGED = 4, EVENT_ASSOC_DONE = 9,
       EVENT_SCAN_DONE = 10, EVENT_STA_ARRIVE = 12, EVENT_STA_LEAVE = 13 };
static uint32_t ap_vif_role = 4;        /* echoed on VIRTUAL_IF_ROLE(96) for ap1 */
static uint32_t awdl_vif_role = 2;      /* echoed on VIRTUAL_IF_ROLE(96) for awdl0 */
static struct vayu_ap_start_req ap_staged;
static bool ap_staged_ssid;

static const char interface_name[16] = "en0";   /* (bsd/dev/hakios.net.c makes one interface, and that is its name) */

static LCK_GRP_DECLARE(apple80211_lock_group, "hakios-apple80211");
static LCK_MTX_DECLARE(apple80211_lock, &apple80211_lock_group);
static unsigned result_next;                    /* which of what the last scan heard a SCAN_RESULT request gets next */
static uint32_t join_result;                    /* of the last join asked for: 0 while it runs, then Apple80211's number */
static char country[3] = "RU";                  /* the two letters the radio is tuned for; wifid reads them back */
static bool country_asked;                      /* (the boot argument is looked at once) */
static int bounds_forks = -1, snr_given = -1;   /* vayu_wifi_bounds=1, vayu_wifi_snr=1 (sys/hakios.apple80211.h); -1: not looked at */

/* A switch of this file's, looked at once. */
static bool
a80211_switch(const char *name, int *value)
{
	if (*value < 0) {
		uint32_t asked = 0;

		*value = PE_parse_boot_argn(name, &asked, sizeof(asked)) && asked != 0;
	}
	return *value != 0;
}

/* ---- channels ---------------------------------------------------------------------------------------- */

static unsigned
channel_number(unsigned frequency)
{
	return frequency == 2484 ? 14 : frequency < 4000 ? (frequency - 2407) / 5 : (frequency - 5000) / 5;
}

static unsigned
channel_frequency(const struct apple80211_channel *channel)
{
	bool low = channel->flags & CHANNEL_2GHZ ? true : channel->flags & CHANNEL_5GHZ ? false : channel->channel <= 14;

	if (channel->channel == 0 || channel->channel > 196 || (channel->flags & 0x2000)) {     /* (0x2000: 6 GHz) */
		return 0;
	}
	return low ? (channel->channel == 14 ? 2484 : 2407 + 5 * channel->channel) : 5000 + 5 * channel->channel;
}

static void
channel_fill(struct apple80211_channel *channel, unsigned frequency, unsigned flags)
{
	channel->version = 1;
	channel->channel = channel_number(frequency);
	channel->flags = CHANNEL_20MHZ | (frequency < 4000 ? CHANNEL_2GHZ : CHANNEL_5GHZ) | (flags & HAKIOS_STA_CHANNEL_PASSIVE ?
	    0 : CHANNEL_ACTIVE) | (flags & HAKIOS_STA_CHANNEL_RADAR ? CHANNEL_DFS : 0);
}

/* ---- what the caller is given back ------------------------------------------------------------------- */

/* At most as many bytes as it has room for. */
static int
give(const struct apple80211req *request, const void *data, size_t length)
{
	return request->req_data == USER_ADDR_NULL ? 0 : copyout(data, request->req_data, length < request->req_len ? length :
	       request->req_len);
}

/* An access point in the form a scan's result has; the caller has said how much room for elements there is. */
static int
give_network(const struct apple80211req *request, const struct hakios_sta_bss *bss)
{
	struct apple80211_scan_result *result = kalloc_data(sizeof(*result), Z_WAITOK | Z_ZERO);
	unsigned room = sizeof(result->elements);
	int error;

	if (result == NULL) {
		return ENOMEM;
	}
	if (request->req_len >= sizeof(*result) && copyin(request->req_data, result, offsetof(struct apple80211_scan_result,
	    elements)) == 0 && result->elements_length < room) {
		room = result->elements_length;
	}
	bzero(result, sizeof(*result));
	result->version = 1;
	channel_fill(&result->channel, bss->frequency, 0);
	result->rssi = bss->rssi;
	if (a80211_switch("vayu_wifi_snr", &snr_given)) {
		result->noise_known = 1;
		result->noise = HAKIOS_A80211_NOISE_FLOOR;
		result->snr = hakios_a80211_snr(bss->rssi);
	}
	result->beacon_interval = bss->beacon_interval;
	result->capability = bss->capability;
	memcpy(result->bssid, bss->bssid, sizeof(result->bssid));
	result->ssid_length = bss->ssid_length;
	memcpy(result->ssid, bss->ssid, bss->ssid_length);
	result->age_ms = bss->age_ms;
	result->elements_length = (uint16_t)(bss->elements_length <= room ? bss->elements_length : 0);
	memcpy(result->elements, bss->elements, result->elements_length);
	/* the rates it says it has (elements 1 and 50: units of 500 kbit/s, the top bit marks the ones everybody must have) */
	for (unsigned at = 0; at + 2 <= bss->elements_length && at + 2 + bss->elements[at + 1] <= bss->elements_length;
	    at += 2 + bss->elements[at + 1]) {
		for (unsigned i = 0; (bss->elements[at] == 1 || bss->elements[at] == 50) && i < bss->elements[at + 1]; i++) {
			unsigned rate = (bss->elements[at + 2 + i] & 0x7f) / 2;

			if (rate != 0 && rate <= 54 && result->rate_count < 15) {
				result->rates[result->rate_count++] = rate;
			}
		}
	}
	error = give(request, result, sizeof(*result));
	kfree_data(result, sizeof(*result));
	return error;
}

/* ---- get ---------------------------------------------------------------------------------------------- */

/*
 * The two letters of the country the radio is in. iOS reads them before it decides whether it has to
 * program a country of its own (wifid's locale timer: it compares what it read with what it worked
 * out, and sets COUNTRY_CODE only when they differ). Left unanswered, wifid has no country for the
 * radio at all and never sets one. "RU" or whatever `vayu_wifi_country=` says.
 */
static void
country_get(char *letters)
{
	if (!country_asked) {
		char asked[4] = "";

		country_asked = true;
		if (PE_parse_boot_argn("vayu_wifi_country", asked, sizeof(asked)) && asked[0] != 0) {
			country[0] = asked[0];
			country[1] = asked[1] != 0 ? asked[1] : 'U';
		}
	}
	memcpy(letters, country, sizeof(country));
}

static int
get(struct apple80211req *request)
{
	struct hakios_sta_state *state;
	int error = 0;

	switch (request->req_type) {
	case 43:
	case 44: {                              /* the driver's and the hardware's name: the text alone, in 256 bytes */
		static const char name[256] = "hakios: ath11k for the WCN6750";

		return give(request, name, sizeof(name));
	}
	case 51: {                              /* the country: two letters and a terminator, 3 bytes (see country_get) */
		char letters[4];

		country_get(letters);
		letters[2] = 0;
		letters[3] = 0;
		return give(request, letters, 3);
	}
	case 14: {                              /* what the radio can be: 11a, 11b, 11g, 11n, 11ac (a bit each) */
		enum { PHY_11A = 1, PHY_11B = 2, PHY_11G = 4, PHY_11N = 8, PHY_11AC = 16 };
		uint32_t modes = PHY_11A | PHY_11B | PHY_11G | PHY_11N | PHY_11AC;

		return give(request, &modes, sizeof(modes));
	}
	case 17: {                              /* how quiet the channel is, in dBm: (the radio does not say) */
		int32_t noise = -95;

		return give(request, &noise, sizeof(noise));
	}
	case 106: {                             /* when to roam: the strongest and the weakest it should be heard, and the */
		/* threshold between them (sys/hakios.apple80211.h: which order, and vayu_wifi_bounds=1) */
		struct hakios_a80211_rssi_bounds answer = hakios_a80211_bounds(a80211_switch("vayu_wifi_bounds", &bounds_forks));

		return give(request, &answer, sizeof(answer));
	}
	case 96: {                              /* VIRTUAL_IF_ROLE */
		uint32_t role = 0;
		if (strncmp(request->req_if_name, "ap", 2) == 0) role = ap_vif_role;
		else if (strncmp(request->req_if_name, "awdl", 4) == 0 && vayu_awdl_enabled()) role = awdl_vif_role;
		if (request->req_len == 0) {
			request->req_val = (int32_t)role;
			return 0;
		}
		return give(request, &role, sizeof(role));
	}
	case 97: {                              /* VIRTUAL_IF_PARENT */
		char parent[16] = "";
		if (strncmp(request->req_if_name, "ap", 2) == 0 ||
		    (strncmp(request->req_if_name, "awdl", 4) == 0 && vayu_awdl_enabled())) {
			strlcpy(parent, "en0", sizeof(parent));
		}
		return give(request, parent, sizeof(parent));
	}
	case 115: {                             /* the radio's power counters, for a debug dump: none to tell */
		uint8_t answer[64] = { 0 };

		return give(request, answer, sizeof(answer));
	}
	case 12: {
		/*
		 * What the card can do, a bit each (apple80211_var.h: APPLE80211_CAP_*): the 13 bytes are the
		 * bits alone, from the first (the framework hands in a buffer that begins after the old
		 * header's version word). AES, AES-CCM, power management, short slot and preamble, WPA2, WME,
		 * short guard interval at 20 MHz. Read wrong, the framework sees no WPA2 and builds no join
		 * for a WPA2 network ("Unable to join").
		 */
		uint8_t bits[13] = { 0 };
		static const uint8_t has[] = { 2, 3, 6, 9, 10, 14, 17, 19 };

		for (unsigned i = 0; i < sizeof(has); i++) {
			bits[has[i] / 8] |= (uint8_t)(1u << (has[i] % 8));
		}
		if (vayu_ap_enabled()) {
			bits[7 / 8] |= (uint8_t)(1u << (7 % 8)); /* APPLE80211_CAP_HOSTAP (bit 7) */
		}
		return give(request, bits, sizeof(bits));
	}
	case 19: {                              /* the radio's power: one radio. Until the driver is up it counts as on: it */
		struct {                        /* is being brought up, and iOS asks this once, early */
			uint32_t version, radios, state[4];
		} answer = { .version = 1, .radios = 1, .state = { !hakios_sta_present() || hakios_sta_powered() } };

		return give(request, &answer, sizeof(answer));
	}
	case 15:                                /* OP_MODE: 1 = STA, 8 = HOSTAP */
		request->req_val = strncmp(request->req_if_name, "ap", 2) == 0 ? 8 : 1;
		return 0;
	case 42: {                              /* STATION_LIST (20F66 0x808 bytes) */
		struct apple80211_sta_list *sl;
		struct vayu_ap_status apst;

		if (!vayu_ap_enabled() || strncmp(request->req_if_name, "ap", 2) != 0) {
			return EOPNOTSUPP;
		}
		sl = kalloc_data(sizeof(*sl), Z_WAITOK | Z_ZERO);
		if (sl == NULL) {
			return ENOMEM;
		}
		vayu_ap_get_status(&apst);
		sl->version = 1;
		sl->count = apst.client_count;
		for (uint32_t i = 0; i < apst.client_count && i < 127; i++) {
			memcpy(sl->list[i].mac, apst.client_macs[i], 6);
		}
		error = give(request, sl, sizeof(*sl));
		kfree_data(sl, sizeof(*sl));
		return error;
	}
	case 27:
	case 254: {                             /* the channels the radio may tune to */
		struct apple80211_channels *answer;
		struct hakios_sta_channel channels[96];
		unsigned count = hakios_sta_channels(channels, 96);

		if (count == 0 || (answer = kalloc_data(sizeof(*answer), Z_WAITOK | Z_ZERO)) == NULL) {
			return count == 0 ? ENXIO : ENOMEM;
		}
		answer->version = 1;
		answer->count = count;
		for (unsigned i = 0; i < count; i++) {
			channel_fill(&answer->channels[i], channels[i].frequency, channels[i].flags);
		}
		error = give(request, answer, sizeof(*answer));
		kfree_data(answer, sizeof(*answer));
		return error;
	}
	case 207: {                             /* ... and more of each */
		struct apple80211_channels_info *answer;
		struct hakios_sta_channel channels[96];
		unsigned count = hakios_sta_channels(channels, 96);

		if (count == 0 || (answer = kalloc_data(sizeof(*answer), Z_WAITOK | Z_ZERO)) == NULL) {
			return count == 0 ? ENXIO : ENOMEM;
		}
		answer->count = (uint16_t)count;
		for (unsigned i = 0; i < count; i++) {
			struct apple80211_channel channel;

			channel_fill(&channel, channels[i].frequency, channels[i].flags);
			answer->number[i] = (uint8_t)channel.channel;
			answer->dfs[i] = (channels[i].flags & HAKIOS_STA_CHANNEL_RADAR) != 0;
			answer->passive[i] = (channels[i].flags & HAKIOS_STA_CHANNEL_PASSIVE) != 0;
			answer->flags[i] = channel.flags;
		}
		error = give(request, answer, sizeof(*answer));
		kfree_data(answer, sizeof(*answer));
		return error;
	}
	case 21:                                /* how the last join went (0: not over yet) */
		lck_mtx_lock(&apple80211_lock);
		request->req_val = (int32_t)join_result;
		lck_mtx_unlock(&apple80211_lock);
		return 0;
	case 11: {                              /* what the last scan heard, one access point a request; EIO: that was all */
		struct hakios_sta_bss *bss = kalloc_data(sizeof(*bss), Z_WAITOK);
		unsigned index;
		bool there;

		if (bss == NULL) {
			return ENOMEM;
		}
		lck_mtx_lock(&apple80211_lock);
		index = result_next++;
		lck_mtx_unlock(&apple80211_lock);
		there = hakios_sta_heard(index, bss);
		error = there ? give_network(request, bss) : EIO;
		kfree_data(bss, sizeof(*bss));
		return error;
	}
	default:
		break;
	}

	if (strncmp(request->req_if_name, "awdl", 4) == 0 && vayu_awdl_enabled()) {
		struct vayu_awdl_status ast;
		vayu_awdl_get_status(&ast);
		switch (request->req_type) {
		case 13: /* STATE */
			request->req_val = ast.up ? 4 : 0;
			return 0;
		case 9: /* BSSID */
		case 177: { /* AWDL_BSSID */
			uint8_t bssid[6];
			vayu_awdl_get_bssid(bssid);
			return give(request, bssid, 6);
		}
		case 4: { /* CHANNEL */
			struct { uint32_t version; struct apple80211_channel channel; } ans = { .version = 1 };
			channel_fill(&ans.channel, ast.freq != 0 ? ast.freq : 2437, 0);
			return give(request, &ans, sizeof(ans));
		}
		case 19: /* OP_MODE */
			request->req_val = 0x10; /* APPLE80211_M_AWDL */
			return 0;
		case 132: /* AWDL_ELECTION_ID */
			request->req_val = (int32_t)ast.election_id;
			return 0;
		case 138: /* AWDL_SYNC_STATE */
			request->req_val = ast.up ? 1 : 0;
			return 0;
		case 144: /* AWDL_SYNC_ENABLED */
			request->req_val = (int32_t)ast.sync_enabled;
			return 0;
		case 145: /* AWDL_OPMODE */
			request->req_val = (int32_t)ast.opmode;
			return 0;
		case 176: /* AWDL_STRATEGY */
			request->req_val = (int32_t)ast.strategy;
			return 0;
		case 146: { /* AWDL_ELECTION_PARAMS */
			struct { uint32_t version; uint32_t flags; uint32_t id; uint32_t dist; uint32_t master_metric; uint32_t self_metric; uint8_t master[6]; uint8_t pad[2]; } ans;
			memset(&ans, 0, sizeof(ans));
			ans.version = 1;
			ans.id = ast.election_id;
			ans.master_metric = ast.master_metric;
			ans.self_metric = ast.self_metric;
			memcpy(ans.master, ast.master_addr, 6);
			return give(request, &ans, sizeof(ans));
		}
		default:
			return EOPNOTSUPP;
		}
	}
	if (strncmp(request->req_if_name, "ap", 2) == 0 && vayu_ap_enabled()) {
		struct vayu_ap_status apst;
		vayu_ap_get_status(&apst);
		switch (request->req_type) {
		case 13:
			request->req_val = apst.up ? 4 : 0;
			return 0;
		case 1:
			if (!apst.up) return ENXIO;
			if ((error = give(request, apst.ssid, apst.ssid_len)) == 0) request->req_len = apst.ssid_len;
			return error;
		case 9:
			return !apst.up ? ENXIO : give(request, apst.bssid, 6);
		case 4: {
			struct { uint32_t version; struct apple80211_channel channel; } ans = { .version = 1 };
			if (!apst.up) return ENXIO;
			channel_fill(&ans.channel, apst.freq != 0 ? apst.freq : 2437, 0);
			return give(request, &ans, sizeof(ans));
		}
		case 2: {
			struct { uint32_t version; uint32_t lower, upper, extended; } ans = { .version = 1, .lower = 1,
			    .upper = ap_staged.wpa2 ? 8U : 0U };
			return give(request, &ans, sizeof(ans));
		}
		case 103:
			return !apst.up ? ENXIO : EOPNOTSUPP;
		default:
			return EOPNOTSUPP;
		}
	}
	/* the rest is about the network joined, and there is none unless the station says so */
	if ((state = kalloc_data(sizeof(*state), Z_WAITOK)) == NULL) {
		return ENOMEM;
	}
	hakios_sta_state(state);
	switch (request->req_type) {
	case 13:                                /* the state: APPLE80211_S_INIT 0, _SCAN 1, _AUTH 2, _ASSOC 3, _RUN 4 */
		request->req_val = state->phase == HAKIOS_STA_JOINED ? 4 : state->phase == HAKIOS_STA_JOINING ? 2 :
		    state->phase == HAKIOS_STA_SCANNING ? 1 : 0;
		break;
	case 1:                                 /* its name; the length goes back in the request */
		if (state->phase != HAKIOS_STA_JOINED) {
			error = ENXIO;
		} else if ((error = give(request, state->bss.ssid, state->bss.ssid_length)) == 0) {
			request->req_len = state->bss.ssid_length;
		}
		break;
	case 9:                                 /* its access point's address */
		error = state->phase != HAKIOS_STA_JOINED ? ENXIO : give(request, state->bss.bssid, 6);
		break;
	case 4: {                               /* its channel */
		struct {
			uint32_t version;
			struct apple80211_channel channel;
		} answer = { .version = 1 };

		if (state->phase != HAKIOS_STA_JOINED) {
			error = ENXIO;
		} else {
			channel_fill(&answer.channel, state->bss.frequency, 0);
			error = give(request, &answer, sizeof(answer));
		}
		break;
	}
	case 16: {                              /* how strongly it is heard: dBm, per radio and all together, twice over */
		struct {
			uint32_t version, radios, unit;
			int32_t each[4], all, each_ext[4], all_ext;
		} answer = { .version = 1, .radios = 1, .each = { state->bss.rssi }, .all = state->bss.rssi,
			     .each_ext = { state->bss.rssi }, .all_ext = state->bss.rssi };

		error = state->phase != HAKIOS_STA_JOINED ? ENXIO : give(request, &answer, sizeof(answer));
		break;
	}
	case 103:                               /* all of it, as a scan's result */
		error = state->phase != HAKIOS_STA_JOINED ? ENXIO : give_network(request, &state->bss);
		break;
	case 5:                                 /* what is left of the link, asked field by field when 103 has no answer */
	case 6:
	case 8:
	case 18:
	case 57: {
		uint32_t value = 0;

		error = state->phase != HAKIOS_STA_JOINED ? ENXIO : give(request, &value, sizeof(value));
		break;
	}
	case 2: {                               /* how it was joined: open system, then WPA2 with a passphrase */
		struct {
			uint32_t version, lower, upper, extended;
		} answer = { .version = 1, .lower = 1, .upper = 8 };

		error = state->phase != HAKIOS_STA_JOINED ? ENXIO : give(request, &answer, sizeof(answer));
		break;
	}
	default:
		error = EOPNOTSUPP;
		break;
	}
	kfree_data(state, sizeof(*state));
	return error;
}

/* ---- set ---------------------------------------------------------------------------------------------- */

static int
set_scan(const struct apple80211req *request, char *said, size_t said_size)
{
	struct apple80211_scan_request *asked;
	struct hakios_sta_scan *what;
	unsigned unknown = 0;
	int error;

	if (request->req_len != sizeof(*asked)) {
		return EINVAL;
	}
	if (!hakios_sta_present()) {
		return EBUSY;                   /* (the radio is still being brought up: the framework tries again) */
	}
	asked = kalloc_data(sizeof(*asked), Z_WAITOK);
	what = kalloc_data(sizeof(*what), Z_WAITOK | Z_ZERO);
	if (asked == NULL || what == NULL || (error = copyin(request->req_data, asked, sizeof(*asked))) != 0) {
		error = asked == NULL || what == NULL ? ENOMEM : error;
		goto out;
	}
	if (asked->ssid_length <= sizeof(what->ssid)) {
		what->ssid_length = (uint8_t)asked->ssid_length;
		memcpy(what->ssid, asked->ssid, asked->ssid_length);
	}
	what->passive = asked->scan_type == 2;
	what->dwell_ms = asked->dwell_ms;
	/* (more channels than there is room to name: every channel) */
	for (unsigned i = 0; i < asked->channel_count && i < 400 && asked->channel_count <= 64; i++) {
		unsigned frequency = channel_frequency(&asked->channels[i]);

		if (frequency != 0) {
			what->frequencies[what->frequency_count++] = (uint16_t)frequency;
		} else {
			unknown++;
		}
	}
	snprintf(said, said_size, " (a scan: type %u, %u channels of which %u are not the radio's, %u ms on each, a name of %u bytes, "
	    "%u more names, flags %#llx)", asked->scan_type, asked->channel_count, unknown, asked->dwell_ms, asked->ssid_length,
	    asked->name_count, asked->flags);
	if (asked->channel_count != 0 && asked->channel_count <= 64 && what->frequency_count == 0) {
		error = EINVAL;                 /* (nothing of what is asked for is a channel of this radio's) */
	} else {
		lck_mtx_lock(&apple80211_lock);
		result_next = 0;
		lck_mtx_unlock(&apple80211_lock);
		error = hakios_sta_ask_scan(what);
	}
out:
	if (asked != NULL) {
		kfree_data(asked, sizeof(*asked));
	}
	if (what != NULL) {
		kfree_data(what, sizeof(*what));
	}
	return error;
}

static int
set_join(const struct apple80211req *request, char *said, size_t said_size)
{
	struct apple80211_assoc *asked;
	struct hakios_sta_join *what;
	int error;

	if (request->req_len < offsetof(struct apple80211_assoc, rest)) {
		return EINVAL;
	}
	asked = kalloc_data(sizeof(*asked), Z_WAITOK | Z_ZERO);
	what = kalloc_data(sizeof(*what), Z_WAITOK | Z_ZERO);
	if (asked == NULL || what == NULL || (error = copyin(request->req_data, asked, offsetof(struct apple80211_assoc, rest))) != 0) {
		error = asked == NULL || what == NULL ? ENOMEM : error;
		goto out;
	}
	/* (lengths and kinds only: the name, the access point and the key stay out of the log) */
	snprintf(said, said_size, " (a join: a name of %u bytes, %s access point, authentication %#x/%#x, a key of %u bytes of kind %u)",
	    asked->ssid_length, asked->bssid[0] | asked->bssid[1] | asked->bssid[2] | asked->bssid[3] | asked->bssid[4] |
	    asked->bssid[5] ? "a given" : "any", asked->auth_lower, asked->auth_upper, asked->key_length, asked->key_cipher);
	if (asked->ssid_length == 0 || asked->ssid_length > sizeof(what->ssid)) {
		error = EINVAL;
		goto out;
	}
	what->ssid_length = (uint8_t)asked->ssid_length;
	memcpy(what->ssid, asked->ssid, asked->ssid_length);
	memcpy(what->bssid, asked->bssid, sizeof(what->bssid));
	if (asked->key_length == 0) {
		what->security = HAKIOS_STA_OPEN;
	} else if (asked->key_cipher == CIPHER_PASSPHRASE && asked->key_length >= 8 && asked->key_length <= 63) {
		what->security = HAKIOS_STA_WPA2_PSK;
		what->passphrase_length = (uint8_t)asked->key_length;
		memcpy(what->passphrase, asked->key, asked->key_length);
	} else if (asked->key_cipher == CIPHER_PMK && asked->key_length == sizeof(what->pmk)) {
		what->security = HAKIOS_STA_WPA2_PSK;
		memcpy(what->pmk, asked->key, sizeof(what->pmk));
	} else {
		error = EINVAL;
		goto out;
	}
	lck_mtx_lock(&apple80211_lock);
	join_result = 0;
	lck_mtx_unlock(&apple80211_lock);
	error = hakios_sta_ask_join(what);
out:
	if (asked != NULL) {
		memset_s(asked, sizeof(*asked), 0, sizeof(*asked));
		kfree_data(asked, sizeof(*asked));
	}
	if (what != NULL) {
		memset_s(what, sizeof(*what), 0, sizeof(*what));
		kfree_data(what, sizeof(*what));
	}
	return error;
}

static int
set(const struct apple80211req *request, char *said, size_t said_size)
{
	switch (request->req_type) {
	case 20:
		return set_join(request, said, said_size);
	case 22:                                /* leave the network */
		return hakios_sta_ask_leave();
	case 51: {                              /* the country iOS worked out; it is what is read back from then on */
		char asked[4] = "";

		country_asked = true;
		if (request->req_len != 0 && request->req_data != USER_ADDR_NULL &&
		    copyin(request->req_data, asked, request->req_len < sizeof(asked) ? request->req_len : sizeof(asked)) == 0 &&
		    asked[0] != 0) {
			country[0] = asked[0];
			country[1] = asked[1] != 0 ? asked[1] : 'U';
			snprintf(said, said_size, " (the country is now %c%c)", country[0], country[1]);
		}
		return 0;
	}
	case 19: {                              /* the radio's power */
		struct {
			uint32_t version, radios, state[4];
		} asked;
		int error;

		if (request->req_len < sizeof(asked) || (error = copyin(request->req_data, &asked, sizeof(asked))) != 0) {
			return request->req_len < sizeof(asked) ? EINVAL : error;
		}
		snprintf(said, said_size, " (power: %s)", asked.state[0] ? "on" : "off");
		return hakios_sta_ask_power(asked.state[0] != 0);
	}
	case 10:
		return set_scan(request, said, said_size);
	case 132: /* AWDL_ELECTION_ID */
		if (!vayu_awdl_enabled()) return EOPNOTSUPP;
		return vayu_awdl_set_election_id((uint32_t)request->req_val);
	case 144: /* AWDL_SYNC_ENABLED */
		if (!vayu_awdl_enabled()) return EOPNOTSUPP;
		return vayu_awdl_set_sync_enabled((uint32_t)request->req_val);
	case 145: /* AWDL_OPMODE */
		if (!vayu_awdl_enabled()) return EOPNOTSUPP;
		return vayu_awdl_set_opmode((uint32_t)request->req_val);
	case 176: /* AWDL_STRATEGY */
		if (!vayu_awdl_enabled()) return EOPNOTSUPP;
		return vayu_awdl_set_strategy((uint32_t)request->req_val);
	case 165: { /* AWDL_PEER_TRAFFIC_REGISTRATION */
		if (!vayu_awdl_enabled()) return EOPNOTSUPP;
		vayu_awdl_note_traffic_reg(NULL, request->req_len);
		snprintf(said, said_size, " (awdl traffic reg len %u)", request->req_len);
		return 0;
	}
	case 139: case 142: case 146: case 151: case 163: /* AWDL config sets */
		if (!vayu_awdl_enabled()) return EOPNOTSUPP;
		snprintf(said, said_size, " (awdl cfg %u len %u)", request->req_type, request->req_len);
		return 0;
	case 1: case 2: case 3: case 4: {
		int err;
		if (vayu_awdl_enabled() && strncmp(request->req_if_name, "awdl", 4) == 0 && request->req_type == 4) {
			return vayu_awdl_set_channel((uint8_t)request->req_val);
		}
		if (!vayu_ap_enabled() || strncmp(request->req_if_name, "ap", 2) != 0) {
			return EOPNOTSUPP;
		}
		if (request->req_type == 1) {
			if (request->req_len == 0 || request->req_len > VAYU_AP_SSID_MAX ||
			    request->req_data == USER_ADDR_NULL) {
				return EINVAL;
			}
			if ((err = copyin(request->req_data, ap_staged.ssid, request->req_len)) != 0) {
				return err;
			}
			ap_staged.ssid_len = request->req_len;
			ap_staged_ssid = true;
			snprintf(said, said_size, " (ap1 staged SSID: %u bytes)", request->req_len);
			return 0;
		}
		if (request->req_type == 4) {
			uint32_t ch = (uint32_t)request->req_val;
			if (ch < 1 || ch > 14) return EINVAL;
			ap_staged.channel = ch;
			snprintf(said, said_size, " (ap1 staged channel %u)", ch);
			return 0;
		}
		if (request->req_type == 2) {
			ap_staged.wpa2 = (request->req_val & 0x8) != 0;
			snprintf(said, said_size, " (ap1 staged auth %#x)", request->req_val);
			return 0;
		}
		if (request->req_len == 0 || request->req_len > sizeof(ap_staged.passphrase) ||
		    request->req_data == USER_ADDR_NULL) {
			return EINVAL;
		}
		if ((err = copyin(request->req_data, ap_staged.passphrase, request->req_len)) != 0) {
			return err;
		}
		ap_staged.passphrase_len = request->req_len;
		ap_staged.wpa2 = true;
		snprintf(said, said_size, " (ap1 staged key: %u bytes)", request->req_len);
		return 0;
	}
	case 94: {                              /* VIRTUAL_IF_CREATE (32B, 20F66 0x1d30d70fc) */
		struct apple80211_vif_create vif;
		int err;

		if (request->req_len < sizeof(vif) || (err = copyin(request->req_data, &vif, sizeof(vif))) != 0) {
			return request->req_len < sizeof(vif) ? EINVAL : err;
		}
		if (vayu_awdl_enabled() && (vif.role == 2 || vif.role == 3 || strncmp(vif.ifname, "awdl", 4) == 0)) {
			awdl_vif_role = vif.role != 0 ? vif.role : 2;
			err = vayu_awdl_iface_create();
			if (err != 0) return err;
			memset(vif.ifname, 0, sizeof(vif.ifname));
			strlcpy(vif.ifname, "awdl0", sizeof(vif.ifname));
			snprintf(said, said_size, " (vif create role %u -> awdl0)", vif.role);
			return copyout(&vif, request->req_data, sizeof(vif));
		}
		if (!vayu_ap_enabled()) {
			return EOPNOTSUPP;
		}
		if (vif.role != 0) {
			ap_vif_role = vif.role;
		}
		err = vayu_ap_iface_create(NULL);
		if (err != 0) {
			return err;
		}
		memset(vif.ifname, 0, sizeof(vif.ifname));
		strlcpy(vif.ifname, "ap1", sizeof(vif.ifname));
		snprintf(said, said_size, " (vif create role %u -> ap1)", vif.role);
		return copyout(&vif, request->req_data, sizeof(vif));
	}
	case 95: {                              /* VIRTUAL_IF_DELETE (20B, 20F66 0x1d30d71b4) */
		struct apple80211_vif_delete vif;
		int err;

		if (request->req_len < sizeof(vif) || (err = copyin(request->req_data, &vif, sizeof(vif))) != 0) {
			return request->req_len < sizeof(vif) ? EINVAL : err;
		}
		vif.ifname[sizeof(vif.ifname) - 1] = 0;
		snprintf(said, said_size, " (vif delete %.15s)", vif.ifname);
		if (strncmp(vif.ifname, "awdl", 4) == 0 && vayu_awdl_enabled()) {
			vayu_awdl_iface_delete();
			return 0;
		}
		if (!vayu_ap_enabled()) {
			return EOPNOTSUPP;
		}
		if (strncmp(vif.ifname, "ap", 2) == 0) {
			vayu_ap_iface_delete();
		}
		return 0;
	}
	case 25: {                              /* HOST_AP_MODE (20F66 0x1d30deaf0: val=1 start, val=2 stop) */
		struct apple80211_hostap_mode *hm;
		struct vayu_ap_start_req *sreq;
		int err;

		if (!vayu_ap_enabled()) {
			return 0;                       /* legacy no-op when vayu_wifi_ap=0 */
		}
		if (request->req_val == 2 || (request->req_val == 0 && request->req_len == 0)) {
			snprintf(said, said_size, " (HostAP stop, val %d)", request->req_val);
			ap_staged_ssid = false;
			memset_s(&ap_staged, sizeof(ap_staged), 0, sizeof(ap_staged));
			return vayu_ap_request_stop();
		}
		if (request->req_len == 0) {
			if (!ap_staged_ssid || ap_staged.ssid_len == 0) {
				snprintf(said, said_size, " (HostAP mode-only start without staged SSID)");
				return EINVAL;
			}
			sreq = kalloc_data(sizeof(*sreq), Z_WAITOK | Z_ZERO);
			if (sreq == NULL) return ENOMEM;
			*sreq = ap_staged;
			ap_staged_ssid = false;
			memset_s(&ap_staged, sizeof(ap_staged), 0, sizeof(ap_staged));
			snprintf(said, said_size, " (HostAP start from staged: ssid_len %u ch %u wpa2 %u)",
			    sreq->ssid_len, sreq->channel, sreq->wpa2 ? 1U : 0U);
			err = vayu_ap_request_start(sreq);
			memset_s(sreq, sizeof(*sreq), 0, sizeof(*sreq));
			kfree_data(sreq, sizeof(*sreq));
			return err;
		}
		if (request->req_len < sizeof(*hm) || request->req_data == USER_ADDR_NULL) {
			return EINVAL;
		}
		hm = kalloc_data(sizeof(*hm), Z_WAITOK | Z_ZERO);
		sreq = kalloc_data(sizeof(*sreq), Z_WAITOK | Z_ZERO);
		if (hm == NULL || sreq == NULL || (err = copyin(request->req_data, hm, sizeof(*hm))) != 0) {
			err = (hm == NULL || sreq == NULL) ? ENOMEM : err;
			goto hm_out;
		}
		snprintf(said, said_size, " (HostAP start: mode %u ssid_len %u ch %u auth %#x/%#x key_len %u cipher %u)",
		    hm->mode, hm->ssid_length, hm->chan.channel, hm->auth_lower, hm->auth_upper, hm->key_length, hm->key_cipher);
		if (hm->mode != 0 && hm->mode != 2) {
			err = EINVAL;
			goto hm_out;
		}
		if (hm->ssid_length == 0 || hm->ssid_length > VAYU_AP_SSID_MAX) {
			err = EINVAL;
			goto hm_out;
		}
		memcpy(sreq->ssid, hm->ssid, hm->ssid_length);
		sreq->ssid_len = hm->ssid_length;
		sreq->channel = (hm->chan.channel >= 1 && hm->chan.channel <= 14) ? hm->chan.channel : 6;
		if (hm->key_length > 0 || (hm->auth_upper & 0x140aU) != 0) {
			sreq->wpa2 = true;
			if (hm->key_cipher == CIPHER_PMK && hm->key_length == 32) {
				sreq->pmk_valid = true;
				memcpy(sreq->pmk, hm->key, 32);
			} else if (hm->key_length >= 8 && hm->key_length <= 63) {
				memcpy(sreq->passphrase, hm->key, hm->key_length);
				sreq->passphrase_len = hm->key_length;
			} else {
				err = EINVAL;
				goto hm_out;
			}
		}
		err = vayu_ap_request_start(sreq);
	hm_out:
		if (hm != NULL) { memset_s(hm, sizeof(*hm), 0, sizeof(*hm)); kfree_data(hm, sizeof(*hm)); }
		if (sreq != NULL) { memset_s(sreq, sizeof(*sreq), 0, sizeof(*sreq)); kfree_data(sreq, sizeof(*sreq)); }
		return err;
	}
	/*
	 * Configuration iOS gives a driver it takes for capable: the host AP's mode, IBSS and
	 * background scan lists, roaming thresholds, the LTE coexistence restriction, LQM and
	 * SoftAP low-power tuning, queue sizes and the 6 GHz switch. None of it is acted on --
	 * the station does its own thing -- but all of it is answered 0. A refusal here
	 * (EOPNOTSUPP, "not built" in the log) is how wifid learns a device cannot do a thing,
	 * and it then stops asking for the rest as well.
	 */
	case 5: case 6: case 18: case 24: case 47: case 57:
	case 241: case 245: case 248: case 258: case 261: case 267:
	case 336: case 337: case 347: case 350: case 352:
	case 380: case 381: case 382: case 383: case 392:
	case 403: case 419: case 420: case 422:
		return 0;
	default:
		return EOPNOTSUPP;
	}
}

/* ---- events -------------------------------------------------------------------------------------------- */

static void
post_on(const char *ifn, uint32_t code, const void *data, uint32_t length)
{
	struct kev_msg message = { .vendor_code = KEV_VENDOR_APPLE, .kev_class = KEV_IEEE80211_CLASS, .kev_subclass = 1,
		                   .event_code = code };
	char name[16] = { 0 };

	strlcpy(name, ifn != NULL ? ifn : interface_name, sizeof(name));
	message.dv[0].data_length = sizeof(name);
	message.dv[0].data_ptr = name;
	if (length != 0) {
		message.dv[1].data_length = length;
		message.dv[1].data_ptr = __DECONST(void *, data);
	}
	kev_post_msg(&message);
}

void
hakios_apple80211_ap_sta_event(bool arrived, const uint8_t mac[6])
{
	uint8_t addr[6] = { 0 };
	if (mac != NULL) {
		memcpy(addr, mac, 6);
	}
	post_on("ap1", arrived ? EVENT_STA_ARRIVE : EVENT_STA_LEAVE, addr, sizeof(addr));
}

static void
post(uint32_t code, const void *data, uint32_t length)
{
	post_on(interface_name, code, data, length);
}

/* What the station side says has happened (bsd/dev/hakios.sta.c calls this, on its thread or the station's). */
void
hakios_apple80211_event(enum hakios_sta_event event, int status)
{
	static unsigned said;

	if (said < 200) {
		said++;
		printf("apple80211: the station says: %s, %d\n", event == HAKIOS_STA_POWER ? "power" : event == HAKIOS_STA_SCAN_DONE ?
		    "a scan is over" : event == HAKIOS_STA_JOIN_DONE ? "a join is over" : "the link", status);
	}
	switch (event) {
	case HAKIOS_STA_POWER:
		post(EVENT_POWER_CHANGED, NULL, 0);
		break;
	case HAKIOS_STA_SCAN_DONE:
		lck_mtx_lock(&apple80211_lock);
		result_next = 0;
		lck_mtx_unlock(&apple80211_lock);
		post(EVENT_SCAN_DONE, NULL, 0);
		break;
	case HAKIOS_STA_JOIN_DONE:
		lck_mtx_lock(&apple80211_lock);
		join_result = status == 0 ? 1 : status == EAUTH ? 21 : status == ETIMEDOUT ? 9 : 2;
		lck_mtx_unlock(&apple80211_lock);
		post(EVENT_ASSOC_DONE, NULL, 0);
		break;
	case HAKIOS_STA_LINK: {
		struct apple80211_link_changed link = { .down = status != 1, .involuntary = status != 1 && status != 0,
			                                .reason = status != 1 && status != 0 ? 4 : 0 };      /* (4: gone, not asked) */
		struct hakios_sta_state *state = kalloc_data(sizeof(*state), Z_WAITOK | Z_ZERO);

		if (state != NULL) {
			hakios_sta_state(state);
			link.rssi = status == 1 ? state->bss.rssi : 0;
			if (a80211_switch("vayu_wifi_snr", &snr_given)) {
				link.noise = (uint16_t)HAKIOS_A80211_NOISE_FLOOR;
				link.snr = status == 1 ? (uint16_t)hakios_a80211_snr(state->bss.rssi) : 0;
			}
			kfree_data(state, sizeof(*state));
		}
		post(EVENT_SSID_CHANGED, NULL, 0);
		post(EVENT_BSSID_CHANGED, NULL, 0);
		post(EVENT_LINK_CHANGED, &link, sizeof(link));
		break;
	}
	}
}

/* ---- the requests as they arrive --------------------------------------------------------------------- */

/*
 * How often each kind of request came and how it fared: said when the run ends, because the
 * lines said along the way can be lost with the middle of a long log.
 */
static struct {
	int32_t type;
	bool set;
	unsigned times, answered;
	int last_error;
} kinds[96];
static unsigned kind_count;

static void
note(const struct apple80211req *request, bool is_set, int error)
{
	unsigned i;

	lck_mtx_lock(&apple80211_lock);
	for (i = 0; i < kind_count && !(kinds[i].type == request->req_type && kinds[i].set == is_set); i++) {
	}
	if (i < sizeof(kinds) / sizeof(kinds[0])) {
		if (i == kind_count) {
			kinds[kind_count++] = (typeof(kinds[0])) { .type = request->req_type, .set = is_set };
		}
		kinds[i].times++;
		kinds[i].answered += error == 0;
		kinds[i].last_error = error != 0 ? error : kinds[i].last_error;
	}
	lck_mtx_unlock(&apple80211_lock);
}

void
hakios_apple80211_summary(void)
{
	static bool said;

	if (said) {
		return;
	}
	said = true;
	for (unsigned i = 0; i < kind_count; i++) {
		printf("apple80211: in this run: %s %d (%s) %u times, answered %u times%s", kinds[i].set ? "set" : "get", kinds[i].type,
		    type_name(kinds[i].type), kinds[i].times, kinds[i].answered, kinds[i].last_error == 0 ? "\n" : "");
		if (kinds[i].last_error != 0) {
			printf("; the last refusal: %d%s\n", kinds[i].last_error, kinds[i].last_error == EOPNOTSUPP ? " (not built)" : "");
		}
	}
}

/* An Apple80211 request for the radio's interface, from the process that is running now. */
errno_t
hakios_apple80211_ioctl(u_long command, void *data)
{
	static unsigned said;
	struct apple80211req *request = data;
	char who[32] = "?", what[200] = "";
	bool is_set = command == SIOCSA80211;
	int error;

	if (command != SIOCSA80211 && command != SIOCGA80211) {
		return EOPNOTSUPP;
	}
	proc_selfname(who, sizeof(who));
	error = is_set ? set(request, what, sizeof(what)) : get(request);
	note(request, is_set, error);
	/* (a request that is repeated for ever is said a few hundred times) */
	if (said < 800) {
		said++;
		printf("apple80211: %s %s %d (%s), value %d, %u bytes%s: %s", who, is_set ? "sets" : "gets", request->req_type,
		    type_name(request->req_type), request->req_val, request->req_len, what, error == 0 ? "answered\n" : error ==
		    EOPNOTSUPP ? "REFUSED\n" : "");
		if (error != 0 && error != EOPNOTSUPP) {
			printf("error %d\n", error);
		}
	}
	return error;
}
