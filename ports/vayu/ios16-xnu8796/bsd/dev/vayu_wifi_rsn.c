/*
 * W25: the WPA2-PSK 4-way handshake of the vayu station (see sys/vayu_wifi_rsn.h).
 *
 * The PMK is read from /redwood/etc/vayu-wifi/wifi.pmk (the payload image, md1) (boot-arg vayu_wifi_pmk_file=1; another
 * file of that directory: vayu_wifi_pmk_name=NAME), never from a boot argument: boot arguments are logged by the loader,
 * the kernel, launchd and panics.
 *
 * Flow: message 1/4 (pairwise, ack, no MIC) -> SNonce random, PTK = PRF-384(PMK, "Pairwise key
 * expansion", AA|SPA|ANonce|SNonce ordered the standard's way) -> 2/4 with the RSN IE of our
 * assoc request and a HMAC-SHA1-128 MIC under the KCK.  Message 3/4 -> MIC checked, GTK
 * unwrapped with the KEK (RFC 3394), 4/4 sent in the clear, WMI_VDEV_INSTALL_KEY for the
 * pairwise TK (index 0) and the group key, then WMI_PEER_SET_PARAM AUTHORIZE.  Later, a group key
 * handshake message 1/2 (a new GTK) -> MIC and replay checked, the GTK KDE unwrapped, the new GTK
 * installed and 2/2 sent back under the pairwise key (vayu_wifi_gtk_rekey, default 1; 0: such a
 * message is only logged, as before, and the AP ends the link with DEAUTH reason 16).
 *
 * i16-06, boot-arg vayu_wifi_gtk_fix=1 (default 0: everything below is as the base): a group key
 * handshake the access point is not finished with.  A 1/2 sent again -- the AP did not take our 2/2,
 * because the frame was lost or the firmware's TX slot was busy -- is a replay by its counter, and the
 * base drops it in silence until the AP's own group-key timer ends the link (run 1078: four 1/2 at
 * 522-525 s, DEAUTH reason 16 at 589 s).  With the flag such a 1/2 is answered again under the
 * pairwise key with the same counter and the key in use stays; the new group key is installed with a
 * bounded retry while the firmware has no room for it; and the replay counter moves only once the key
 * is in, so a 1/2 that could not be honoured at all is answered by its retransmission.
 * i16-06, boot-arg vayu_wifi_roam_fix=1 (default 0): after a roam to another BSSID of the same
 * network, the PMK cached here is reused (it is per name, so it fits any BSSID of it), its PMKID is
 * put in the association request's RSN IE (vayu_rsn_pmkid), and only the EAPOL-Key frames of the
 * access point the running handshake is with are taken (vayu_rsn_eapol_frame) -- the old AP's
 * retransmits must not restart the new handshake.  At 0 everything is as the base.
 * Layouts are ath10k's wmi-tlv (wmi.h: struct wmi_vdev_install_key_cmd, wmi_peer_set_param_cmd)
 * and EAPOL-Key as IEEE 802.1X-2004 7.6 / 8.5.  Nothing secret is printed: no PMK, PTK, KCK,
 * KEK, TK, GTK or nonce ever reaches the log; the addresses are masked the way the rest of the
 * Wi-Fi lines mask them.
 *
 * kern.vayu_wifi_rsn (read-only, one line): the state of the handshake, the group key in use and
 * what the group key handshake did, for a test to read back after a join and after a rekey
 * (userland/src/net_test.m "wifi-check").  No name, no address and no key is in it.
 * MIT License.  Copyright (c) 2026 The Redwood Project (W25 adaptation).
 */
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <mach/mach_types.h>
#include <kern/clock.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <sys/kauth.h>
#include <sys/random.h>
#include <sys/systm.h>
#include <sys/sysctl.h>
#include <sys/vnode.h>
#include <sys/vnode_internal.h>
#include <sys/vayu_wifi.h>
#include <sys/vayu_wifi_rsn.h>
#include <libkern/crypto/crypto_internal.h>
#include <corecrypto/ccmode.h>

/* ---- EAPOL-Key (802.1X-2004) ------------------------------------------------------------------ */

#define EAPOL_TYPE_KEY          3U
#define KI_PAIRWISE             0x0008U
#define KI_INSTALL              0x0040U
#define KI_ACK                  0x0080U
#define KI_MIC                  0x0100U
#define KI_SECURE               0x0200U
#define KI_ENC_KD               0x1000U
#define EAPOL_KEY_FIXED         95U     /* the Key Descriptor body without key data */
#define EAPOL_HDR               4U

/* ---- WMI -------------------------------------------------------------------------------------- */

#define CMD_VDEV_INSTALL_KEY    0x5009U
#define CMD_PEER_SET_PARAM      0x6004U
#define TAG_VDEV_INSTALL_KEY    0x60U
#define TAG_PEER_SET_PARAM      0x64U
#define PEER_PARAM_AUTHORIZE    3U
#define WMI_CIPHER_TKIP         2U
#define WMI_CIPHER_CCMP         4U

#define PMK_DIR                 "/redwood/etc/vayu-wifi/"
#define PMK_NAME                "wifi.pmk"      /* vayu_wifi_pmk_name=NAME: another file of PMK_DIR */
#define PMK_NAME_MAX            64U
#define PMK_LEN                 32U
#define PTK_LEN                 48U
#define KCK_LEN                 16U
#define KEK_LEN                 16U
#define TK_LEN                  16U
#define NONCE_LEN               32U
#define MIC_LEN                 16U
#define GTK_MAX                 32U

enum rsn_state { RSN_OFF, RSN_WAIT_M1, RSN_WAIT_M3, RSN_KEYED, RSN_FAILED };

static struct {
	bool pmk_set, pmk_file, tested, armed, started;
	bool roam_fix;                  /* i16-06: vayu_wifi_roam_fix=1 */
	bool gtk_fix;                   /* i16-06: vayu_wifi_gtk_fix=1 */
	uint32_t foreign;               /* i16-06: EAPOL frames of other access points, dropped */
	uint32_t gtk_repeats;           /* i16-06: 1/2 answered again (a retransmit of one already answered) */
	char pmk_path[sizeof(PMK_DIR) + PMK_NAME_MAX];
	uint32_t state;
	uint8_t pmk[PMK_LEN];
	uint8_t ptk[PTK_LEN], snonce[NONCE_LEN], anonce[NONCE_LEN];
	uint8_t gtk[GTK_MAX];
	uint32_t gtk_len, gtk_idx;
	uint64_t replay, anonce_replay;
	uint32_t eapol_ver, key_ver;
	uint32_t msg1s, msg3s, bad_mic, ignored, late, msg4s, msg4_dumps;
	uint32_t group_cipher, invalid_msg3;
	uint32_t gtk_rekey, group_rekeys, invalid_group;        /* vayu_wifi_gtk_rekey; the group key handshakes */
	uint32_t gtk_fails;             /* a group key the firmware refused (kern.vayu_wifi_rsn) */
	uint64_t gtk_last_ms;           /* when the group key in use was installed, in uptime ms */
	struct vayu_rsn_ops ops;        /* a copy: the station's is a block-local that ends before the late EAPOL does */
	int (*log)(const char *format, ...) __printflike(1, 2);
} rsn;

/* ---- crypto through libkern's provider -------------------------------------------------------- */

/* Uptime in milliseconds, for the age of the group key a test reads back (kern.vayu_wifi_rsn). */
static uint64_t
rsn_now_ms(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000000ULL;
}

static bool
sha1_hmac(const uint8_t *key, uint32_t key_len, const uint8_t *data, uint32_t data_len, uint8_t out[20])
{
	if (g_crypto_funcs == NULL || g_crypto_funcs->cchmac_fn == NULL || g_crypto_funcs->ccsha1_di == NULL) {
		return false;
	}
	g_crypto_funcs->cchmac_fn(g_crypto_funcs->ccsha1_di, key_len, key, data_len, data, out);
	return true;
}

/* PBKDF2-HMAC-SHA1 (RFC 2898), the one thing WPA2-PSK takes of it: PMK = PBKDF2(passphrase,
 * ssid, 4096, 32).  Two blocks of twenty bytes (the second takes twelve), 4096 rounds each;
 * libkern's HMAC is the same one the handshake uses.  Nothing is kept here: the caller's
 * passphrase and the PMK made of it are wiped before this returns. */
#define PBKDF2_ROUNDS   4096U

static bool
pbkdf2_sha1(const uint8_t *pass, uint32_t pass_len, const uint8_t *salt, uint32_t salt_len,
    uint32_t rounds, uint8_t *out, uint32_t out_len)
{
	uint8_t block[64], u[20], t[20];
	uint32_t i, j, have = 0, n = 1;

	if (pass == NULL || salt == NULL || out == NULL || salt_len > sizeof(block) - 4 || rounds == 0) {
		return false;
	}
	while (have < out_len && n <= 0xffffffffU) {
		memcpy(block, salt, salt_len);
		block[salt_len] = (uint8_t)(n >> 24);
		block[salt_len + 1] = (uint8_t)(n >> 16);
		block[salt_len + 2] = (uint8_t)(n >> 8);
		block[salt_len + 3] = (uint8_t)n;
		if (!sha1_hmac(pass, pass_len, block, salt_len + 4, u)) {
			goto out;
		}
		memcpy(t, u, sizeof(t));
		for (j = 1; j < rounds; j++) {
			if (!sha1_hmac(pass, pass_len, u, sizeof(u), u)) {
				goto out;
			}
			for (i = 0; i < sizeof(t); i++) {
				t[i] ^= u[i];
			}
		}
		for (i = 0; i < sizeof(t) && have < out_len; i++) {
			out[have++] = t[i];
		}
		n++;
	}
out:
	memset(block, 0, sizeof(block));
	memset(u, 0, sizeof(u));
	memset(t, 0, sizeof(t));
	return have == out_len;
}

bool
vayu_rsn_set_pmk(const uint8_t *pmk, uint32_t len)
{
	if (pmk == NULL || len != PMK_LEN) {
		return false;
	}
	memcpy(rsn.pmk, pmk, PMK_LEN);
	rsn.pmk_set = true;
	rsn.tested = false;             /* the provider is checked once more, and nothing else uses it before */
	rsn.armed = false;
	if (rsn.log != NULL) {
		rsn.log("vayu-wifi: W25 S0 pmk: OK a key of %u bytes, given for this join\n", len);
	}
	return true;
}

bool
vayu_rsn_set_passphrase(const uint8_t *passphrase, uint32_t passphrase_len, const uint8_t *ssid, uint32_t ssid_len)
{
	uint8_t pmk[PMK_LEN];
	bool ok;

	if (passphrase == NULL || passphrase_len < 8 || passphrase_len > 63 || ssid == NULL || ssid_len == 0 ||
	    ssid_len > 32) {
		if (rsn.log != NULL) {
			rsn.log("vayu-wifi: W25 S0 pmk: ERROR a passphrase of %u bytes for a name of %u bytes\n",
			    passphrase_len, ssid_len);
		}
		return false;
	}
	ok = pbkdf2_sha1(passphrase, passphrase_len, ssid, ssid_len, PBKDF2_ROUNDS, pmk, sizeof(pmk));
	if (ok) {
		memcpy(rsn.pmk, pmk, sizeof(pmk));
		rsn.pmk_set = true;
		rsn.tested = false;
		rsn.armed = false;
	}
	memset(pmk, 0, sizeof(pmk));
	if (rsn.log != NULL) {
		rsn.log("vayu-wifi: W25 S0 pmk: %s from a passphrase of %u bytes and a name of %u bytes, %u rounds\n",
		    ok ? "OK" : "ERROR", passphrase_len, ssid_len, PBKDF2_ROUNDS);
	}
	return ok;
}

void
vayu_rsn_forget(void)
{
	memset(rsn.pmk, 0, sizeof(rsn.pmk));
	rsn.pmk_set = false;
	rsn.armed = false;
	rsn.tested = false;
}

/* AES-ECB decrypt, one block at a time: the whole of RFC 3394 needs of the cipher. */
static bool
aes_ecb_decrypt(const uint8_t key[16], const uint8_t in[16], uint8_t out[16])
{
	const struct ccmode_ecb *ecb;
	uint8_t ctx[512] __attribute__((aligned(16)));

	if (g_crypto_funcs == NULL || (ecb = g_crypto_funcs->ccaes_ecb_decrypt) == NULL ||
	    ecb->size > sizeof(ctx) || ecb->init == NULL || ecb->ecb == NULL) {
		return false;
	}
	if (ecb->init(ecb, (ccecb_ctx *)ctx, 16, key) != 0) {
		return false;
	}
	ecb->ecb((ccecb_ctx *)ctx, 1, in, out);
	memset(ctx, 0, sizeof(ctx));
	return true;
}

/* RFC 3394 §2.2.2, n = 1..; plain = len - 8 bytes, len must be a multiple of 8 and >= 24. */
static bool
aes_unwrap(const uint8_t kek[KEK_LEN], const uint8_t *in, uint32_t len, uint8_t *out)
{
	uint8_t a[8], b[16], r[256];
	uint32_t n, i, j, t;

	if (len < 24 || (len & 7U) != 0 || len - 8 > sizeof(r)) {
		return false;
	}
	n = (len - 8) / 8;
	memcpy(a, in, 8);
	memcpy(r, in + 8, len - 8);
	for (j = 6; j-- > 0;) {
		for (i = n; i-- > 0;) {
			t = n * j + (i + 1);
			memcpy(b, a, 8);
			b[4] ^= (uint8_t)(t >> 24);     /* A ^= t, the 32-bit counter in the low half */
			b[5] ^= (uint8_t)(t >> 16);
			b[6] ^= (uint8_t)(t >> 8);
			b[7] ^= (uint8_t)t;
			memcpy(b + 8, r + 8 * i, 8);
			if (!aes_ecb_decrypt(kek, b, b)) {
				return false;
			}
			memcpy(a, b, 8);
			memcpy(r + 8 * i, b + 8, 8);
		}
	}
	static const uint8_t iv[8] = { 0xa6, 0xa6, 0xa6, 0xa6, 0xa6, 0xa6, 0xa6, 0xa6 };

	if (memcmp(a, iv, 8) != 0) {
		return false;
	}
	memcpy(out, r, len - 8);
	memset(r, 0, sizeof(r));
	memset(b, 0, sizeof(b));
	return true;
}

/* IEEE 802.11i PRF-SHA1 (802.11-2016 12.7.1.2): HMAC-SHA1(PMK, label|0|data|i), i from 0. */
static bool
prf_sha1(const uint8_t *key, uint32_t key_len, const char *label, const uint8_t *data, uint32_t data_len,
    uint8_t *out, uint32_t out_len)
{
	uint8_t buf[128], digest[20], counter = 0;
	uint32_t label_len = (uint32_t)strlen(label);

	if (label_len + 1 + data_len + 1 > sizeof(buf)) {
		return false;
	}
	memcpy(buf, label, label_len);
	buf[label_len] = 0;
	memcpy(buf + label_len + 1, data, data_len);
	while (out_len != 0) {
		uint32_t take;

		buf[label_len + 1 + data_len] = counter++;
		if (!sha1_hmac(key, key_len, buf, label_len + 2 + data_len, digest)) {
			return false;
		}
		take = out_len < sizeof(digest) ? out_len : sizeof(digest);
		memcpy(out, digest, take);
		out += take;
		out_len -= take;
	}
	memset(buf, 0, sizeof(buf));
	memset(digest, 0, sizeof(digest));
	return true;
}

/* Runs once: a wrong provider is better found here than in a key on the air. */
static bool
crypto_selftest(void)
{
	/* RFC 2202 test case 1: key 0x0b * 20, "Hi There" -> b617318655057264e28bc0b6fb378c8ef146be00 */
	static const uint8_t key[20] = { 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b,
		                         0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b };
	static const uint8_t text[8] = { 'H', 'i', ' ', 'T', 'h', 'e', 'r', 'e' };
	static const uint8_t mac[20] = { 0xb6, 0x17, 0x31, 0x86, 0x55, 0x05, 0x72, 0x64, 0xe2, 0x8b,
		                         0xc0, 0xb6, 0xfb, 0x37, 0x8c, 0x8e, 0xf1, 0x46, 0xbe, 0x00 };
	/* RFC 3394 §4.1: KEK 000102..0f, 128-bit key 00112233..ff, wrapped 1fa68b0a8112b447aef34bd8fb5a7b829d3e862371d2cfe5 */
	static const uint8_t kek[16] = { 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f };
	static const uint8_t wrapped[24] = { 0x1f, 0xa6, 0x8b, 0x0a, 0x81, 0x12, 0xb4, 0x47, 0xae, 0xf3, 0x4b, 0xd8,
		                             0xfb, 0x5a, 0x7b, 0x82, 0x9d, 0x3e, 0x86, 0x23, 0x71, 0xd2, 0xcf, 0xe5 };
	static const uint8_t plain[16] = { 0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
		                           0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff };
	uint8_t out[20], unwrapped[16];
	bool hmac_ok, unwrap_ok;

	hmac_ok = sha1_hmac(key, sizeof(key), text, sizeof(text), out) && memcmp(out, mac, sizeof(mac)) == 0;
	unwrap_ok = aes_unwrap(kek, wrapped, sizeof(wrapped), unwrapped) && memcmp(unwrapped, plain, 16) == 0;
	if (rsn.log != NULL) {
		rsn.log("vayu-wifi: W25 S3 crypto: %s hmac-sha1 %u rfc3394 %u\n",
		    hmac_ok && unwrap_ok ? "OK" : "ERROR", hmac_ok ? 1 : 0, unwrap_ok ? 1 : 0);
	}
	return hmac_ok && unwrap_ok;
}

/* ---- setup ------------------------------------------------------------------------------------- */

/* The PMK is a file on the root volume, 64 hex digits: boot arguments end up in every log
 * (the bootloader's cmdline, the kernel's boot-args, launchd's kern.bootargs, a panic buffer),
 * so no secret goes there.  Reading it is deferred to the first arming, long after the root is
 * mounted; the buffer is wiped before anything else happens to it. */
static bool
pmk_read_file(void)
{
	char text[160];
	uint8_t pmk[PMK_LEN];
	vfs_context_t context = vfs_context_kernel();
	vnode_t vnode = NULLVP;
	struct vnode_attr attributes;
	uint32_t len, i;
	int left = 0, error;
	bool ok = true;

	if (rootvnode == NULLVP) {
		rsn.log("vayu-wifi: W25 S0 pmk: ERROR no root volume\n");
		return false;
	}
	if (vnode_lookup(rsn.pmk_path, 0, &vnode, context) != 0) {
		rsn.log("vayu-wifi: W25 S0 pmk: ERROR %s not found\n", rsn.pmk_path);
		return false;
	}
	VATTR_INIT(&attributes);
	VATTR_WANTED(&attributes, va_data_size);
	if (vnode_getattr(vnode, &attributes, context) != 0 || attributes.va_data_size < 64 ||
	    attributes.va_data_size > (off_t)sizeof(text)) {
		vnode_put(vnode);
		rsn.log("vayu-wifi: W25 S0 pmk: ERROR size %lld (want 64 hex digits)\n",
		    (long long)attributes.va_data_size);
		return false;
	}
	len = (uint32_t)attributes.va_data_size;
	memset(text, 0, sizeof(text));
	error = vn_rdwr(UIO_READ, vnode, (caddr_t)text, (int)len, 0, UIO_SYSSPACE, 0,
	    vfs_context_ucred(context), &left, vfs_context_proc(context));
	vnode_put(vnode);
	if (error != 0 || left != 0) {
		memset(text, 0, sizeof(text));
		rsn.log("vayu-wifi: W25 S0 pmk: ERROR read %d, %d bytes left\n", error, left);
		return false;
	}
	while (len > 0 && (text[len - 1] == '\n' || text[len - 1] == '\r' || text[len - 1] == ' ')) {
		len--;
	}
	if (len != 2 * PMK_LEN) {
		ok = false;
	}
	for (i = 0; ok && i < PMK_LEN; i++) {
		uint32_t hi = (uint8_t)text[2 * i], lo = (uint8_t)text[2 * i + 1];
		uint32_t vh = (hi >= '0' && hi <= '9') ? hi - '0' :
		    ((hi | 0x20) >= 'a' && (hi | 0x20) <= 'f') ? (hi | 0x20) - 'a' + 10 : 0xff;
		uint32_t vl = (lo >= '0' && lo <= '9') ? lo - '0' :
		    ((lo | 0x20) >= 'a' && (lo | 0x20) <= 'f') ? (lo | 0x20) - 'a' + 10 : 0xff;

		if (vh == 0xff || vl == 0xff) {
			ok = false;
		} else {
			pmk[i] = (uint8_t)(vh << 4 | vl);
		}
	}
	memset(text, 0, sizeof(text));
	if (!ok) {
		memset(pmk, 0, sizeof(pmk));
		rsn.log("vayu-wifi: W25 S0 pmk: ERROR not 64 hex digits\n");
		return false;
	}
	memcpy(rsn.pmk, pmk, sizeof(pmk));
	memset(pmk, 0, sizeof(pmk));
	rsn.pmk_set = true;
	rsn.log("vayu-wifi: W25 S0 pmk: OK file (len %u)\n", PMK_LEN);
	return true;
}

/* A file name for PMK_DIR: 1..PMK_NAME_MAX-1 of [A-Za-z0-9._-], not starting with a dot (no path, no ".."). */
static bool
pmk_name_ok(const char *name)
{
	uint32_t i, len = (uint32_t)strlen(name);

	if (len == 0 || len >= PMK_NAME_MAX || name[0] == '.') {
		return false;
	}
	for (i = 0; i < len; i++) {
		char c = name[i];

		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
		    c == '.' || c == '_' || c == '-')) {
			return false;
		}
	}
	return true;
}

void
vayu_rsn_reset(int (*log)(const char *format, ...) __printflike(1, 2))
{
	uint32_t enabled = 0;
	char name[PMK_NAME_MAX + 1];

	memset(&rsn, 0, sizeof(rsn));
	rsn.log = log;
	rsn.state = RSN_OFF;
	rsn.gtk_rekey = 1;
	snprintf(rsn.pmk_path, sizeof(rsn.pmk_path), "%s%s", PMK_DIR, PMK_NAME);
	PE_parse_boot_argn("vayu_wifi_gtk_rekey", &rsn.gtk_rekey, sizeof(rsn.gtk_rekey));
	if (log == NULL) {
		return;
	}
	if (PE_parse_boot_arg_str("vayu_wifi_pmk_name", name, sizeof(name))) {
		if (pmk_name_ok(name)) {
			snprintf(rsn.pmk_path, sizeof(rsn.pmk_path), "%s%s", PMK_DIR, name);
			rsn.log("vayu-wifi: W25 S0 pmk: the file is %s (vayu_wifi_pmk_name)\n", rsn.pmk_path);
		} else {
			rsn.log("vayu-wifi: W25 S0 pmk: vayu_wifi_pmk_name is not a file name (1..%u of A-Z a-z 0-9 . _ -, "
			    "no leading dot); %s stays\n", PMK_NAME_MAX - 1, rsn.pmk_path);
		}
	}
	PE_parse_boot_argn("vayu_wifi_pmk_file", &enabled, sizeof(enabled));
	rsn.pmk_file = enabled != 0;
	if (!rsn.pmk_file) {
		rsn.log("vayu-wifi: W25 S0 pmk: ERROR not set (vayu_wifi_pmk_file=1 needed for RSN)\n");
	}
	{
		uint32_t f37 = 0, ll = 0;
		(void)PE_parse_boot_argn("vayu_f37", &f37, sizeof(f37));
		(void)PE_parse_boot_argn("vayu_wifi_linkloss", &ll, sizeof(ll));
		enabled = (f37 != 0 || ll != 0) ? 1 : 0;
	}
	PE_parse_boot_argn("vayu_wifi_roam_fix", &enabled, sizeof(enabled));
	rsn.roam_fix = enabled != 0 || vayu_wifi_native();
	if (rsn.roam_fix) {
		rsn.log("vayu-wifi: W25 S3 4way: vayu_wifi_roam_fix=1: the PMKID goes in the assoc request, "
		    "and only the EAPOL of the access point the handshake is with is taken\n");
	}
	enabled = 0;
	PE_parse_boot_argn("vayu_wifi_gtk_fix", &enabled, sizeof(enabled));
	rsn.gtk_fix = enabled != 0 || vayu_wifi_native();
	if (rsn.gtk_fix) {
		rsn.log("vayu-wifi: W25 S5 group: vayu_wifi_gtk_fix=1: a 1/2 sent again is answered again, "
		    "the new group key is installed with a retry, and the replay counter moves once it is in\n");
	}
}

bool
vayu_rsn_armed(void)
{
	if (!rsn.pmk_set && rsn.pmk_file && !pmk_read_file()) {
		return false;
	}
	if (!rsn.pmk_set) {
		return false;
	}
	if (!rsn.tested) {
		rsn.tested = true;
		rsn.armed = crypto_selftest();
	}
	return rsn.armed;
}

void
vayu_rsn_stop(void)
{
	if (rsn.gtk_len != 0) {
		memset(rsn.gtk, 0, sizeof(rsn.gtk));
	}
	memset(rsn.ptk, 0, sizeof(rsn.ptk));
	memset(rsn.snonce, 0, sizeof(rsn.snonce));
	memset(rsn.anonce, 0, sizeof(rsn.anonce));
	rsn.gtk_len = 0;
	rsn.replay = rsn.anonce_replay = 0;
	rsn.msg1s = rsn.msg3s = rsn.bad_mic = rsn.ignored = 0;
	rsn.invalid_msg3 = rsn.group_rekeys = rsn.invalid_group = 0;
	rsn.gtk_repeats = rsn.foreign = 0;
	rsn.gtk_fails = 0;
	rsn.gtk_last_ms = 0;
	rsn.started = false;
	rsn.state = RSN_OFF;
}

void
vayu_rsn_start(const struct vayu_rsn_ops *ops)
{
	if (ops == NULL || !vayu_rsn_armed()) {
		return;
	}
	rsn.ops = *ops;
	rsn.group_cipher = ops->group_cipher != 0 ? ops->group_cipher : WMI_CIPHER_CCMP;
	rsn.started = true;
	rsn.state = RSN_WAIT_M1;
	rsn.eapol_ver = 0;
	rsn.key_ver = 0;
	rsn.log("vayu-wifi: W25 S3 4way: OK waiting for message 1/4 (pairwise CCMP, AKM PSK)\n");
}

int
vayu_rsn_poll(void)
{
	if (!rsn.started) {
		return -1;
	}
	if (rsn.state == RSN_KEYED) {
		return 0;
	}
	if (rsn.state == RSN_FAILED) {
		return -1;
	}
	return 1;
}

bool
vayu_rsn_keyed(void)
{
	return rsn.state == RSN_KEYED;
}

/*
 * i16-06 (boot-arg vayu_wifi_roam_fix=1, default 0): one received frame that holds an EAPOL at
 * offset eo (hdr = its L2 header length).  After a roam the old access point's retransmitted
 * EAPOL-Key frames arrive as well; taken, a foreign 1/4 would install its ANonce and restart the
 * new handshake with the wrong AP.  So with the flag only the frame of the access point the running
 * handshake is with is taken.  An 802.11 header puts addr2 (the transmitter, the AP) at offset 10
 * whether it is 24, 26, 30 or 32 bytes long -- the QoS and fourth-address fields are after it; an
 * Ethernet frame (hdr 14, the data path's own shape) has its source at 6.  Without the flag every
 * EAPOL is taken, as the base does.
 */
void
vayu_rsn_eapol_frame(const uint8_t *f, uint32_t hdr, uint32_t eo, uint32_t len)
{
	if (rsn.roam_fix && rsn.started && eo != 0) {
		const uint8_t *src = NULL;

		if (hdr == 14U && len >= 12U) {
			src = f + 6;                    /* Ethernet source */
		} else if (hdr >= 24U && len >= hdr + 16U) {
			src = f + 10;                   /* 802.11 addr2: the transmitter, the AP */
		}
		if (src != NULL && memcmp(src, rsn.ops.bssid, 6) != 0) {
			if (rsn.foreign < 4) {
				rsn.foreign++;
				rsn.log("vayu-wifi: W25 S3 4way: an EAPOL-Key from another access point "
				    "(xx:xx:xx:xx:%02x:%02x), not taken\n", src[4], src[5]);
			}
			return;
		}
	}
	vayu_rsn_eapol_rx(f + eo, len - eo);
}

/*
 * i16-06 (vayu_wifi_roam_fix=1): the PMKID of the cached PMK for an access point, IEEE 802.11i
 * 12.7.1.3: Truncate-128(HMAC-SHA1(PMK, "PMK Name" || AA || SPA)).  In the association request's
 * RSN IE it names the cached PMK to the AP; a WPA2-PSK AP derives the PMK from the passphrase anyway
 * and may ignore it -- the 4-way runs either way.  WPA3/SAE is not supported by this file at all
 * (the station side stops on SAE-only), so there is no SAE PMKID to make.  The PMKID is not a
 * secret: it is a truncated hash under a key an attacker would have to know already.
 */
bool
vayu_rsn_pmkid(const uint8_t *aa, const uint8_t *spa, uint8_t out[16])
{
	static const uint8_t label[8] = { 'P', 'M', 'K', ' ', 'N', 'a', 'm', 'e' };
	uint8_t buf[20], digest[20];

	if (!rsn.roam_fix || !rsn.pmk_set || aa == NULL || spa == NULL || out == NULL) {
		return false;
	}
	memcpy(buf, label, sizeof(label));
	memcpy(buf + 8, aa, 6);
	memcpy(buf + 14, spa, 6);
	if (!sha1_hmac(rsn.pmk, PMK_LEN, buf, sizeof(buf), digest)) {
		memset(buf, 0, sizeof(buf));
		return false;
	}
	memcpy(out, digest, 16);
	memset(buf, 0, sizeof(buf));
	memset(digest, 0, sizeof(digest));
	return true;
}

/* ---- the frames -------------------------------------------------------------------------------- */

static uint32_t
be16(const uint8_t *p)
{
	return (uint32_t)p[0] << 8 | (uint32_t)p[1];
}

static uint64_t
be64(const uint8_t *p)
{
	uint64_t v = 0;

	for (uint32_t i = 0; i < 8; i++) {
		v = v << 8 | p[i];
	}
	return v;
}

static uint8_t *
put16be(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 8);
	p[1] = (uint8_t)v;
	return p + 2;
}

static uint8_t *
put_tlv(uint8_t *p, uint32_t tag, uint32_t len)
{
	p[0] = (uint8_t)len;
	p[1] = (uint8_t)(len >> 8);
	p[2] = (uint8_t)tag;
	p[3] = (uint8_t)(tag >> 8);
	return p + 4;
}

static uint8_t *
put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
	return p + 4;
}

static uint8_t *
put_mac8(uint8_t *p, const uint8_t *mac)
{
	memset(p, 0, 8);
	memcpy(p, mac, 6);
	return p + 8;
}

/* An EAPOL-Key frame over the 802.11 data path: 24-byte header (to DS), LLC/SNAP 88 8e, EAPOL.  The 4-way's
 * frames go in the clear (no key yet, and the 4/4 before the keys are installed); with `protect' the frame is
 * Protected and encrypted under the pairwise key like any data frame (the group key handshake's 2/2). */
static int
send_eapol(uint16_t key_info, const uint8_t *nonce, const uint8_t *kd, uint16_t kd_len, bool protect)
{
	static uint8_t f[24 + 8 + EAPOL_HDR + EAPOL_KEY_FIXED + 64];
	uint8_t mic[20];
	uint8_t *e = f + 24 + 8, *k;
	uint32_t eapol_len, flen;
	uint16_t version = rsn.eapol_ver != 0 ? (uint16_t)rsn.eapol_ver : 1;
	uint8_t desc = rsn.key_ver != 0 ? (uint8_t)rsn.key_ver : 2;

	if (rsn.ops.tx_data == NULL || kd_len > 64) {
		return -1;
	}
	/* W25l: the whole buffer, not just the header.  It is static, and W25k left the 2/4 MIC
	 * sitting at k+77 when the 4/4 was built: the 4/4 MIC was then computed over a frame whose
	 * MIC field held the 2/4's MIC instead of zeros, so the AP rejected every 4/4 (invalid MIC)
	 * while the 2/4, built first from a zeroed buffer, was accepted. */
	memset(f, 0, sizeof(f));
	f[0] = 0x08;                            /* data */
	f[1] = protect ? 0x41 : 0x01;           /* to DS (+ protected) */
	memcpy(f + 4, rsn.ops.bssid, 6);       /* addr1: the AP */
	memcpy(f + 10, rsn.ops.mac, 6);        /* addr2: us */
	memcpy(f + 16, rsn.ops.bssid, 6);      /* addr3: the AP */
	f[24] = 0xaa;
	f[25] = 0xaa;
	f[26] = 0x03;
	f[27] = 0x00;
	f[28] = 0x00;
	f[29] = 0x00;
	f[30] = 0x88;
	f[31] = 0x8e;
	e[0] = (uint8_t)version;
	e[1] = EAPOL_TYPE_KEY;
	(void)put16be(e + 2, EAPOL_KEY_FIXED + (uint32_t)kd_len);
	k = e + EAPOL_HDR;
	k[0] = desc;
	(void)put16be(k + 1, key_info);
	k[3] = 0;                               /* key length, informational */
	k[4] = 0;
	for (uint32_t i = 0; i < 8; i++) {
		k[5 + i] = (uint8_t)(rsn.replay >> (56 - 8 * i));
	}
	if (nonce != NULL) {
		memcpy(k + 13, nonce, NONCE_LEN);
	}
	(void)put16be(k + 93, kd_len);
	if (kd_len != 0) {
		memcpy(k + EAPOL_KEY_FIXED, kd, kd_len);
	}
	eapol_len = EAPOL_HDR + EAPOL_KEY_FIXED + kd_len;
	if ((key_info & KI_MIC) != 0) {
		if (!sha1_hmac(rsn.ptk, KCK_LEN, e, eapol_len, mic)) {
			return -1;
		}
		memcpy(k + 77, mic, MIC_LEN);
		memset(mic, 0, sizeof(mic));
	}
	flen = 24 + 8 + eapol_len;
	if (key_info == 0x030a && kd_len == 0) {
		rsn.msg4s++;
	}
	if (key_info == 0x030a && kd_len == 0 && rsn.msg4_dumps < 2) {
		rsn.msg4_dumps++;
		/* W25l: the whole 4/4, as it goes on the air: MAC bytes 0-3 masked, the MIC printed
		 * (a 4/4 has no nonce and no key data, and the MIC of a finished handshake is not a
		 * secret that opens anything). */
		char row[32 * 3 + 1];
		uint32_t row_at, i;

		for (row_at = 0; row_at < flen; row_at += 32) {
			uint32_t n = flen - row_at < 32 ? flen - row_at : 32, j = 0;

			for (i = 0; i < n; i++) {
				static const char hx[] = "0123456789abcdef";
				uint32_t at = row_at + i;
				/* the MIC (frame bytes 32+4+77 .. +16) is masked too: with the nonces it is what an
				 * offline dictionary attack on the passphrase needs (owner rule: no secrets in logs) */
				bool mac = (at >= 4 && at < 8) || (at >= 10 && at < 14) || (at >= 16 && at < 20) ||
				    (at >= 32 + 4 + 77 && at < 32 + 4 + 93);

				row[j++] = mac ? 'x' : hx[f[at] >> 4];
				row[j++] = mac ? 'x' : hx[f[at] & 15];
				row[j++] = ' ';
			}
			if (j != 0) {
				j--;
			}
			row[j] = 0;
			rsn.log("vayu-wifi: W25 S3 4/4 +%03u: %s\n", row_at, row);
		}
	}
	return rsn.ops.tx_data(f, flen, !protect);
}

static int
wmi_install_key(bool group, uint32_t idx, uint32_t cipher, const uint8_t *key, uint32_t key_len)
{
	static uint8_t m[4 + 4 + 92 + 4 + 40];
	uint8_t *p;
	uint32_t padded = (key_len + 3) & ~3U;

	if (rsn.ops.wmi_send == NULL || key_len > 40) {
		return -1;
	}
	memset(m, 0, sizeof(m));
	p = put_tlv(m + 4, TAG_VDEV_INSTALL_KEY, 92);
	p = put32(p, 0);                        /* vdev 0 */
	p = put_mac8(p, rsn.ops.bssid);
	p = put32(p, idx);
	p = put32(p, group ? 1 : 0);            /* key_flags */
	p = put32(p, cipher);
	p += 3 * 8 + 16 + 16;                   /* rsc/global/tsc/wpi counters: zero */
	p = put32(p, key_len);
	p = put32(p, 0);                        /* tx mic length */
	p = put32(p, 0);                        /* rx mic length */
	p = put_tlv(p, 0x11U, padded);          /* WMI_TLV_TAG_ARRAY_BYTE = 17 (W25g) */
	memcpy(p, key, key_len);
	put32(m, CMD_VDEV_INSTALL_KEY);
	return rsn.ops.wmi_send(m, (uint32_t)(4 + 4 + 92 + 4 + padded), 1000);
}

static int
wmi_peer_authorize(void)
{
	static uint8_t m[4 + 4 + 20];
	uint8_t *p;

	memset(m, 0, sizeof(m));
	p = put_tlv(m + 4, TAG_PEER_SET_PARAM, 20);
	p = put32(p, 0);                        /* vdev 0 */
	p = put_mac8(p, rsn.ops.bssid);
	p = put32(p, PEER_PARAM_AUTHORIZE);
	(void)put32(p, 1);
	put32(m, CMD_PEER_SET_PARAM);
	return rsn.ops.wmi_send(m, sizeof(m), 1000);
}

/* message 2/4: SNonce, the RSN IE of our assoc request, MIC under the KCK */
static int
send_msg2(void)
{
	return send_eapol(0x010a, rsn.snonce, rsn.ops.rsn_ie, (uint16_t)rsn.ops.rsn_ie_len, false);
}

/* message 4/4: no nonce, no key data, MIC under the KCK */
static int
send_msg4(void)
{
	return send_eapol(0x030a, NULL, NULL, 0, false);
}

/* ---- message 1/4 ------------------------------------------------------------------------------- */

static void
handle_msg1(const uint8_t *k, const uint8_t *eapol, uint32_t len, uint64_t replay)
{
	uint8_t data[6 + 6 + NONCE_LEN + NONCE_LEN];
	const uint8_t *aa = rsn.ops.bssid, *spa = rsn.ops.mac, *first_mac, *second_mac;
	const uint8_t *first_nonce, *second_nonce;

	rsn.eapol_ver = eapol[0];
	rsn.key_ver = k[0];
	rsn.replay = replay;
	rsn.anonce_replay = replay;
	memcpy(rsn.anonce, k + 13, NONCE_LEN);
	read_random(rsn.snonce, NONCE_LEN);

	if (memcmp(aa, spa, 6) < 0) {
		first_mac = aa;
		second_mac = spa;
	} else {
		first_mac = spa;
		second_mac = aa;
	}
	if (memcmp(rsn.anonce, rsn.snonce, NONCE_LEN) < 0) {
		first_nonce = rsn.anonce;
		second_nonce = rsn.snonce;
	} else {
		first_nonce = rsn.snonce;
		second_nonce = rsn.anonce;
	}
	memcpy(data, first_mac, 6);
	memcpy(data + 6, second_mac, 6);
	memcpy(data + 12, first_nonce, NONCE_LEN);
	memcpy(data + 44, second_nonce, NONCE_LEN);
	if (!prf_sha1(rsn.pmk, PMK_LEN, "Pairwise key expansion", data, sizeof(data), rsn.ptk, PTK_LEN)) {
		rsn.log("vayu-wifi: W25 S3 4way: ERROR PRF (no crypto provider)\n");
		rsn.state = RSN_FAILED;
		return;
	}
	memset(data, 0, sizeof(data));
	rsn.state = RSN_WAIT_M3;
	rsn.msg1s++;
	if (send_msg2() != 0) {
		rsn.log("vayu-wifi: W25 S3 4way: ERROR message 2 not sent\n");
		rsn.state = RSN_FAILED;
		return;
	}
	rsn.log("vayu-wifi: W25 S3 4way: OK message 1/4 (ver %u desc %u replay %llu) -> 2/4 sent\n",
	    rsn.eapol_ver, rsn.key_ver, (unsigned long long)replay);
}

/* ---- message 3/4 ------------------------------------------------------------------------------- */

static bool
mic_ok(const uint8_t *eapol, uint32_t len, const uint8_t *k)
{
	uint8_t want[MIC_LEN], got[20], saved[MIC_LEN];

	memcpy(want, k + 77, MIC_LEN);
	memcpy(saved, k + 77, MIC_LEN);
	memset((uint8_t *)(k + 77), 0, MIC_LEN);
	/* (the frame is ours to change: the RX buffer is reused and the parse below keeps no MIC) */
	bool ok = sha1_hmac(rsn.ptk, KCK_LEN, eapol, len, got) && memcmp(want, got, MIC_LEN) == 0;

	memcpy((uint8_t *)(k + 77), saved, MIC_LEN);
	memset(got, 0, sizeof(got));
	memset(saved, 0, sizeof(saved));
	return ok;
}

/*
 * A 3/4 is checked before the replay counter moves or anything is answered: its flags (pairwise, ack,
 * MIC, install; secure and encrypted key data allowed; descriptor version 2), the ANonce of our 1/4 and
 * its MIC under our KCK. A retransmit after the keys are in must prove the same. A frame that fails is
 * dropped without changing the state (a forged one with a large counter used to move the replay counter
 * and spend the 4/4 budget); the log says so the first time and every 64th.
 */
static bool
msg3_ok(const uint8_t *eapol, uint32_t len, const uint8_t *k, uint16_t info)
{
	const uint16_t required = KI_PAIRWISE | KI_ACK | KI_MIC | KI_INSTALL;
	const uint16_t allowed = required | KI_SECURE | KI_ENC_KD | 7U;

	if ((info & required) == required && (info & ~allowed) == 0 && (info & 7U) == 2 &&
	    memcmp(k + 13, rsn.anonce, NONCE_LEN) == 0) {
		if (mic_ok(eapol, len, k)) {
			return true;
		}
		rsn.bad_mic++;
	}
	rsn.invalid_msg3++;
	if (rsn.invalid_msg3 == 1 || rsn.invalid_msg3 % 64 == 0) {
		rsn.log("vayu-wifi: W25 S3 4way: ignored %u invalid 3/4 (%u bad MIC)\n", rsn.invalid_msg3, rsn.bad_mic);
	}
	return false;
}

/* the GTK KDE (00-0F-AC:1) in the unwrapped key data; RSC follows the key inside the KDE */
static bool
gtk_from_kde(const uint8_t *plain, uint32_t len, uint8_t gtk[GTK_MAX], uint32_t *gtk_len, uint32_t *gtk_idx)
{
	uint32_t o;

	for (o = 0; o + 2 <= len && o + 2 + plain[o + 1] <= len; o += 2 + plain[o + 1]) {
		uint32_t klen;

		if (plain[o] != 0xdd || plain[o + 1] < 6 || plain[o + 2] != 0x00 || plain[o + 3] != 0x0f ||
		    plain[o + 4] != 0xac || plain[o + 5] != 0x01) {
			continue;
		}
		klen = plain[o + 1] - 6;
		if (klen > GTK_MAX) {
			klen = GTK_MAX;
		}
		if (klen < 16) {
			return false;
		}
		*gtk_idx = plain[o + 6] & 3U;
		memcpy(gtk, plain + o + 8, klen);
		*gtk_len = klen;
		return true;
	}
	return false;
}

static void
handle_msg3(const uint8_t *k, const uint8_t *eapol, uint32_t len, uint64_t replay)
{
	uint16_t info = (uint16_t)be16(k + 1), kd_len = (uint16_t)be16(k + 93);
	uint8_t plain[256];
	bool have_gtk = false;

	rsn.msg3s++;
	if (replay < rsn.replay) {
		rsn.ignored++;
		return;
	}
	if (!msg3_ok(eapol, len, k, info)) {
		return;                         /* (still waiting: the station's RSN_WAIT_MS ends a wrong PMK) */
	}
	rsn.replay = replay;
	if ((info & KI_ENC_KD) != 0 && kd_len >= 24 && kd_len <= sizeof(plain) + 8) {
		if (!aes_unwrap(rsn.ptk + KCK_LEN, k + EAPOL_KEY_FIXED, kd_len, plain)) {
			rsn.log("vayu-wifi: W25 S3 4way: ERROR GTK unwrap failed (kd %u)\n", kd_len);
		} else {
			have_gtk = gtk_from_kde(plain, kd_len - 8, rsn.gtk, &rsn.gtk_len, &rsn.gtk_idx);
			memset(plain, 0, sizeof(plain));
		}
	} else if (kd_len != 0) {
		rsn.log("vayu-wifi: W25 S3 4way: ERROR key data %u without ENC_KD\n", kd_len);
	}
	if (send_msg4() != 0) {
		rsn.log("vayu-wifi: W25 S3 4way: ERROR message 4 not sent\n");
		rsn.state = RSN_FAILED;
		return;
	}
	/* 4/4 goes out in the clear: the keys are installed after it. W25k: 5 ms was not enough --
	 * TX is asynchronous, the firmware took the pairwise key first and the AP never accepted the
	 * 4/4 (run 134340: 3/4 repeated with replay 3 and 4, then DEAUTH 15). Leave it time to fly. */
	delay_for_interval(300, NSEC_PER_MSEC);
	if (wmi_install_key(false, 0, WMI_CIPHER_CCMP, rsn.ptk + KCK_LEN + KEK_LEN, TK_LEN) != 0) {
		rsn.log("vayu-wifi: W25 S3 4way: ERROR pairwise key install refused\n");
		rsn.state = RSN_FAILED;
		return;
	}
	if (have_gtk && wmi_install_key(true, rsn.gtk_idx, rsn.group_cipher, rsn.gtk, rsn.gtk_len) != 0) {
		rsn.gtk_fails++;
		rsn.log("vayu-wifi: W25 S3 4way: ERROR group key install refused\n");
	} else if (have_gtk) {
		rsn.gtk_last_ms = rsn_now_ms();
	}
	if (wmi_peer_authorize() != 0) {
		rsn.log("vayu-wifi: W25 S3 4way: ERROR PEER_AUTHORIZE refused\n");
		rsn.state = RSN_FAILED;
		return;
	}
	rsn.state = RSN_KEYED;
	rsn.log("vayu-wifi: W25 S3 4way: OK 3/4 verified, 4/4 sent, pairwise+group keys installed (gtk %u idx %u, cipher %u)\n",
	    have_gtk ? 1 : 0, rsn.gtk_idx, rsn.group_cipher);
}

/* ---- the group key handshake (IEEE 802.11-2016 12.7.7) ---------------------------------------- */

static void
group_invalid(const char *why)
{
	rsn.invalid_group++;
	if (rsn.invalid_group == 1 || rsn.invalid_group % 64 == 0) {
		rsn.log("vayu-wifi: W25 S5 group: ignored %u invalid 1/2 (%s)\n", rsn.invalid_group, why);
	}
}

/*
 * Message 1/2 of a new group key, with the link up: secure, MIC, ack and encrypted key data, not pairwise,
 * descriptor version 2; a replay counter beyond the last one; a MIC under our KCK.  The GTK KDE is unwrapped
 * with the KEK and the new GTK installed -- not again if it is the one already in use (wpa_supplicant's rule
 * against a reinstall) -- then 2/2 goes back: secure, MIC, the same replay counter, no nonce and no key data,
 * Protected under the pairwise key.  The counter moves as soon as the MIC is right, so a 1/2 the AP sends
 * again while the install waits for a WMI credit is a replay.  Run 1078 (k30): the AP sent four of these
 * (info 0x1382, replay 3..6) at 522-525 s, nothing answered them, and at 589 s it said DEAUTH reason 16,
 * the group key handshake's timeout.
 *
 * i16-06 (vayu_wifi_gtk_fix=1, default 0): the same 1/2 arriving again means the AP did not take our 2/2,
 * not that the counter went back -- it is answered again with the same counter and the key in use stays; the
 * key is installed with a bounded retry while the firmware has no room; and the counter moves only after the
 * key is in, so a 1/2 the firmware could not take at all is answered by its own retransmission instead of
 * running the AP into that timeout.
 */

/* The new group key in the firmware, a few times over: an install is refused when the WMI path has no
 * credit or no room at that moment, and the retry is a millisecond-scale wait, not a handshake. */
static bool
gtk_install(uint32_t idx, const uint8_t *key, uint32_t key_len, uint32_t tries)
{
	while (tries-- != 0) {
		if (wmi_install_key(true, idx, rsn.group_cipher, key, key_len) == 0) {
			return true;
		}
		if (tries != 0) {
			delay_for_interval(20, NSEC_PER_MSEC);
		}
	}
	return false;
}

static void
handle_group1(const uint8_t *k, const uint8_t *eapol, uint32_t len, uint64_t replay, uint16_t info)
{
	const uint16_t required = KI_ACK | KI_MIC | KI_SECURE | KI_ENC_KD;
	const uint16_t allowed = required | KI_INSTALL | 0x0030U | 7U;  /* (bits 4-5: WPA1's key index, 0 in RSN) */
	uint32_t kd_len = be16(k + 93), gtk_len = 0, gtk_idx = 0;
	uint8_t plain[256], gtk[GTK_MAX];
	bool same;

	if ((info & required) != required || (info & ~allowed) != 0 || (info & 7U) != 2) {
		group_invalid("flags");
		return;
	}
	if (rsn.gtk_fix ? replay < rsn.replay : replay <= rsn.replay) {
		group_invalid("replay counter not beyond the last");
		return;
	}
	if (!mic_ok(eapol, len, k)) {
		rsn.bad_mic++;
		group_invalid("MIC");
		return;
	}
	if (replay == rsn.replay) {
		/* (only reachable with vayu_wifi_gtk_fix=1: the counter of the 1/2 already answered here
		 * means the AP did not take our 2/2.  Answering is all it waits for and the key in use
		 * stays; the base takes it for a replay and says nothing, and the AP's group-key timer
		 * ends the link.) */
		if (send_eapol((uint16_t)(KI_SECURE | KI_MIC | (info & 7U)), NULL, NULL, 0, true) != 0) {
			rsn.log("vayu-wifi: W25 S5 group: ERROR 2/2 not sent again (replay %llu)\n",
			    (unsigned long long)replay);
			return;
		}
		rsn.gtk_repeats++;
		rsn.log("vayu-wifi: W25 S5 group: OK 1/2 sent again (replay %llu), 2/2 answered again (#%u); "
		    "the group key in use stays (gtk_fix)\n", (unsigned long long)replay, rsn.gtk_repeats);
		return;
	}
	if (!rsn.gtk_fix) {
		rsn.replay = replay;    /* the base: the counter moves as soon as the MIC is right */
	}
	if (kd_len < 24 || kd_len > sizeof(plain) + 8 || !aes_unwrap(rsn.ptk + KCK_LEN, k + EAPOL_KEY_FIXED, kd_len, plain)) {
		rsn.log("vayu-wifi: W25 S5 group: ERROR the key data (%u bytes) does not unwrap\n", kd_len);
		return;
	}
	if (!gtk_from_kde(plain, kd_len - 8, gtk, &gtk_len, &gtk_idx)) {
		memset(plain, 0, sizeof(plain));
		rsn.log("vayu-wifi: W25 S5 group: ERROR no group key in the key data\n");
		return;
	}
	memset(plain, 0, sizeof(plain));
	same = gtk_len == rsn.gtk_len && gtk_idx == rsn.gtk_idx && memcmp(gtk, rsn.gtk, gtk_len) == 0;
	if (!same) {
		if (!gtk_install(gtk_idx, gtk, gtk_len, rsn.gtk_fix ? 4U : 1U)) {
			memset(gtk, 0, sizeof(gtk));
			rsn.gtk_fails++;
			rsn.log("vayu-wifi: W25 S5 group: ERROR new group key install refused (idx %u): 2/2 not sent%s\n",
			    gtk_idx, rsn.gtk_fix ? ", the AP's retransmission is answered" : "");
			return;
		}
		memcpy(rsn.gtk, gtk, sizeof(rsn.gtk));
		rsn.gtk_len = gtk_len;
		rsn.gtk_idx = gtk_idx;
		rsn.gtk_last_ms = rsn_now_ms();
	}
	memset(gtk, 0, sizeof(gtk));
	if (rsn.gtk_fix) {
		rsn.replay = replay;    /* ... only now: until the key is in, a 1/2 with this counter is new again */
	}
	if (send_eapol((uint16_t)(KI_SECURE | KI_MIC | (info & 7U)), NULL, NULL, 0, true) != 0) {
		rsn.log("vayu-wifi: W25 S5 group: ERROR 2/2 not sent\n");
		return;
	}
	rsn.group_rekeys++;
	rsn.log("vayu-wifi: W25 S5 group: OK 1/2 verified (replay %llu), %s (idx %u, cipher %u), 2/2 sent (#%u)\n",
	    (unsigned long long)replay, same ? "the group key in use kept" : "new group key installed", rsn.gtk_idx,
	    rsn.group_cipher, rsn.group_rekeys);
}

/* ---- the received EAPOL frame ------------------------------------------------------------------ */

void
vayu_rsn_eapol_rx(const uint8_t *eapol, uint32_t len)
{
	const uint8_t *k;
	uint16_t info;
	uint32_t body, kd_len;
	uint64_t replay;

	if (!rsn.started || rsn.state == RSN_FAILED) {
		return;
	}
	if (len < EAPOL_HDR + EAPOL_KEY_FIXED || eapol[1] != EAPOL_TYPE_KEY) {
		return;
	}
	body = be16(eapol + 2);
	if (body < EAPOL_KEY_FIXED || EAPOL_HDR + body > len) {
		return;
	}
	k = eapol + EAPOL_HDR;
	if (k[0] != 2) {
		return;                         /* only the RSN key descriptor (WPA2) */
	}
	info = (uint16_t)be16(k + 1);
	kd_len = (uint16_t)be16(k + 93);
	if (EAPOL_KEY_FIXED + kd_len > body) {
		return;
	}
	replay = be64(k + 5);
	if (rsn.state == RSN_KEYED) {
		if ((info & KI_PAIRWISE) == 0 && (info & KI_ACK) != 0 && rsn.gtk_rekey != 0) {
			handle_group1(k, eapol, EAPOL_HDR + body, replay, info);
			return;
		}
		/* The AP resending 3/4 after our 4/4 means it did not take the 4/4.  wpa_supplicant
		 * answers a newer 3/4 with a new 4/4 carrying that replay counter; the keys stay. */
		if ((info & KI_PAIRWISE) != 0 && (info & KI_ACK) != 0 && (info & KI_MIC) != 0 &&
		    (info & KI_INSTALL) != 0 && replay > rsn.replay && rsn.msg4s < 8) {
			if (!msg3_ok(eapol, EAPOL_HDR + body, k, info)) {
				return;
			}
			rsn.replay = replay;
			rsn.log("vayu-wifi: W25 S3 4way: OK 3/4 again with replay %llu, 4/4 sent again (no "
			    "keys reinstalled)\n", (unsigned long long)replay);
			(void)send_msg4();
		} else if (rsn.late < 4) {
			rsn.late++;
			rsn.log("vayu-wifi: W25 S3 4way: WARNING eapol after the keys (info %#x replay %llu): "
			    "not answered\n", info, (unsigned long long)replay);
		}
		return;
	}
	if ((info & KI_PAIRWISE) != 0 && (info & KI_ACK) != 0 && (info & KI_MIC) == 0) {
		if (rsn.state != RSN_WAIT_M1) {
			rsn.ignored++;          /* a retransmitted 1/4 after our 2/4: answer again, same PTK */
			if (rsn.state == RSN_WAIT_M3 && replay == rsn.anonce_replay) {
				(void)send_msg2();
			}
			return;
		}
		if (rsn.msg1s >= 3) {
			rsn.log("vayu-wifi: W25 S3 4way: ERROR the AP keeps sending message 1 (wrong PMK?)\n");
			rsn.state = RSN_FAILED;
			return;
		}
		handle_msg1(k, eapol, EAPOL_HDR + body, replay);
		return;
	}
	if (rsn.state == RSN_WAIT_M3 && (info & KI_PAIRWISE) != 0 && (info & KI_ACK) != 0 &&
	    (info & KI_MIC) != 0 && (info & KI_INSTALL) != 0) {
		handle_msg3(k, eapol, EAPOL_HDR + body, replay);
		return;
	}
	rsn.ignored++;
}

/* ---- what a test reads back (kern.vayu_wifi_rsn) ---------------------------------------------- */

/*
 * One line of counters: how the 4-way stood, whether the pairwise key is in (state=3), the group key
 * in use (index, cipher, how long ago it was installed) and what the group key handshake did (rekeys,
 * 1/2 answered again, invalid 1/2, installs the firmware refused).  Nothing secret and nothing of the
 * network's: no name, no address, no key, no nonce.  The flags at the end are the ones this file
 * obeys (vayu_wifi_gtk_rekey, vayu_wifi_gtk_fix, vayu_wifi_roam_fix), so a log and a boot can be put
 * together.  `state`: 0 off, 1 message 1/4 waited for, 2 message 3/4 waited for, 3 keyed, 4 failed.
 */
static int
rsn_status_sysctl SYSCTL_HANDLER_ARGS
{
	char text[320];
	uint64_t now = rsn_now_ms();
	uint64_t age = rsn.gtk_last_ms != 0 && now > rsn.gtk_last_ms ? now - rsn.gtk_last_ms : 0;

	snprintf(text, sizeof(text),
	    "state=%u armed=%u keyed=%u pmk=%u gtk_len=%u gtk_idx=%u gtk_cipher=%u gtk_age_ms=%llu "
	    "rekeys=%u repeats=%u invalid=%u fails=%u msg1=%u msg3=%u msg4=%u bad_mic=%u foreign=%u "
	    "gtk_rekey=%u gtk_fix=%u roam_fix=%u\n",
	    (unsigned)rsn.state, rsn.armed ? 1U : 0U, rsn.state == RSN_KEYED ? 1U : 0U,
	    rsn.pmk_set ? 1U : 0U, rsn.gtk_len, rsn.gtk_idx, rsn.group_cipher,
	    (unsigned long long)age, rsn.group_rekeys, rsn.gtk_repeats, rsn.invalid_group, rsn.gtk_fails,
	    rsn.msg1s, rsn.msg3s, rsn.msg4s, rsn.bad_mic, rsn.foreign, rsn.gtk_rekey, rsn.gtk_fix ? 1U : 0U,
	    rsn.roam_fix ? 1U : 0U);
	return sysctl_handle_string(oidp, text, sizeof(text), req);
}
SYSCTL_PROC(_kern, OID_AUTO, vayu_wifi_rsn, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0,
    rsn_status_sysctl, "A", "WPA2 4-way and group-key state of the vayu station");
