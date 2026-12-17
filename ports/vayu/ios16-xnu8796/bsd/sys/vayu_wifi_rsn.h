/*
 * W25: WPA2-PSK (RSN) 4-way handshake for the vayu station, and the data path that follows it.
 *
 * The PMK comes from /redwood/etc/vayu-wifi/wifi.pmk (64 hex digits, one line; vayu_wifi_pmk_name=NAME
 * reads another file of that directory), read when the handshake arms and only with the boot argument
 * vayu_wifi_pmk_file=1: boot arguments are logged by
 * the loader, the kernel, launchd and a panic buffer, so no secret may travel in one.  The handshake is IEEE 802.11i / 802.1X-2004 with key descriptor
 * version 2: PRF-SHA1 for the PTK, HMAC-SHA1-128 for the MIC, RFC 3394 AES key unwrap for the
 * GTK.  Crypto goes through libkern's registered provider (osfmk/minicrypto in this kernel):
 * g_crypto_funcs->cchmac_fn + ccsha1_di, and g_crypto_funcs->ccaes_ecb_decrypt.  A self-test
 * (RFC 2202 HMAC-SHA1, RFC 3394 unwrap) runs once before anything is used; a failure stops the
 * handshake instead of installing a wrong key.
 *
 * EAPOL frames reach this file from the HTT rx path (bsd/dev/vayu_wifi_scan.c), frames of the
 * data path from vayu_wifi_net.c.
 * i16-06: two boot arguments of this file, both default 0 (vayu_wifi_gtk_fix=1: a group key
 * handshake the access point sent again is answered again, the key installed with a retry and the
 * replay counter moved only once it is in; vayu_wifi_roam_fix=1: the cached PMK is reused across a
 * roam to another BSSID of the same name, its PMKID goes in the association request, and only the
 * EAPOL of the access point the handshake is with is taken).  vayu_wifi_rsn.c has what each changes.
 */
#ifndef _SYS_VAYU_WIFI_RSN_H_
#define _SYS_VAYU_WIFI_RSN_H_

#include <sys/cdefs.h>
#include <stdbool.h>
#include <stdint.h>

/* What the station (bsd/dev/vayu_wifi_sta.c) and the HTC/HTT layer provide. */
struct vayu_rsn_ops {
	int (*log)(const char *format, ...) __printflike(1, 2);
	/* One WMI message (cmd id + TLVs) on the WMI endpoint. */
	int (*wmi_send)(const uint8_t *msg, uint32_t len, uint32_t wait_ms);
	/* One native-wifi data frame on the HTT endpoint; clear = send unencrypted (EAPOL). */
	int (*tx_data)(const uint8_t *frame, uint32_t len, bool clear);
	const uint8_t *mac;             /* our address, from WMI READY (6 bytes) */
	const uint8_t *bssid;           /* the AP's (6 bytes) */
	const uint8_t *rsn_ie;          /* the RSN IE of our assoc request */
	uint32_t rsn_ie_len;
	uint32_t group_cipher;          /* WMI_CIPHER_*: 2 TKIP, 4 CCMP */
};

/* Reads vayu_wifi_pmk_file and clears the state; call after vayu_sta_reset(). */
void vayu_rsn_reset(int (*log)(const char *format, ...) __printflike(1, 2));
/* W25r: a network iOS asked for (bsd/dev/hakios.apple80211.c -> hakios.sta -> vayu_wifi_sta.c).
 * The PMK is either given as it is, or made from the passphrase the way WPA2 says:
 * PBKDF2-HMAC-SHA1(passphrase, ssid, 4096, 32).  Neither is ever printed; the log gets lengths. */
bool vayu_rsn_set_pmk(const uint8_t *pmk, uint32_t len);
bool vayu_rsn_set_passphrase(const uint8_t *passphrase, uint32_t passphrase_len, const uint8_t *ssid, uint32_t ssid_len);
/* Forget the PMK (a network was left, or another one is being joined): the file is read again if asked. */
void vayu_rsn_forget(void);
/* True when a PMK is set and the crypto self-test passed: the handshake can run. */
bool vayu_rsn_armed(void);
/* Wipe the keys (VDEV_STOP, a failed join, the end of the run). */
void vayu_rsn_stop(void);

/* Start waiting for message 1/4 of the handshake. */
void vayu_rsn_start(const struct vayu_rsn_ops *ops);
/* One EAPOL frame (starting at the EAPOL version byte), only while started. */
void vayu_rsn_eapol_rx(const uint8_t *eapol, uint32_t len);
/* i16-06 (boot-arg vayu_wifi_roam_fix=1, default 0): one received frame with an EAPOL at offset eo
 * (hdr = its L2 header length).  With the flag, only the frame of the access point the running
 * handshake is with is taken; without it every EAPOL is, exactly as the base does. */
void vayu_rsn_eapol_frame(const uint8_t *f, uint32_t hdr, uint32_t eo, uint32_t len);
/* i16-06 (vayu_wifi_roam_fix=1): the PMKID of the cached PMK for an access point, IEEE 802.11i
 * 12.7.1.3: Truncate-128(HMAC-SHA1(PMK, "PMK Name" || AA || SPA)); goes in the association
 * request's RSN IE.  false when the flag is off or no PMK is set.  The PMKID itself is not secret. */
bool vayu_rsn_pmkid(const uint8_t *aa, const uint8_t *spa, uint8_t out[16]);
/* 0 = keys installed, 1 = still waiting, -1 = failed. */
int vayu_rsn_poll(void);
/* The pairwise key is installed (frames may pass). */
bool vayu_rsn_keyed(void);

#endif /* _SYS_VAYU_WIFI_RSN_H_ */
