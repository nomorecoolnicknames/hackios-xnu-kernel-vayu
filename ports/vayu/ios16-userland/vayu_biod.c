/*
 * vayu_biod -- the daemon that takes the Mach service com.apple.biometrickitd on the POCO X3 Pro
 * (vayu, SM8150-AC), and answers the protocol the biometric screens of iOS 16.5 already speak from
 * the fingerprint scanner that is really in the power button.
 *
 * Why it exists. backboardd asks for that service a second into every boot and, with nothing
 * behind the name, its log says
 *     AssertMacros: 0 (value = 0x0), BiometricKitXPCClient.m, line: 89 and 535
 *     AssertMacros: _xpcClient (value = 0x0), BiometricKit.m, line: 133
 *     BKDeviceTouchID::deviceAvailableWithFailure -> 0
 * Apple's own biometrickitd is not started here: userland/mkjobs.py keeps it in DENY, because it
 * needs a Secure Enclave (reports/P/BIO-FINGERPRINT-STUDY.md). So this program is the only owner
 * of the name, and it answers with what the phone has:
 *
 *   backboardd / SpringBoard / Settings / LocalAuthentication's client
 *     -> BiometricKit.framework's BiometricKitXPCClient   (protocol BiometricKitXpcProtocol)
 *     -> XPC com.apple.biometrickitd                      <- this daemon
 *     -> /dev/vayu-fp                                     <- bsd/dev/vayu_fp.c (vayu_fp_real=N)
 *     -> the Goodix part and its trustlet "gfvayu"        (the sensor's own identity store)
 *
 * and, for the part of the chain that Apple's AppleMesaLib owns:
 *
 *   src/inject_bio.c (AppleMesaLib's half) -> AppleBiometricServices (iokit/Kernel/MiniAppleBiometric.cpp)
 *
 * An identity is the trustlet's, not this daemon's. `/dev/vayu-fp` answers with its slot numbers,
 * its template token and its matches (VAYU_FP_IOC_BIO_IDS, _ENROLL, _AUTH, _REMOVE in src/vayu_fp.h);
 * what this file keeps is the part a TA has no business knowing -- the name a human gave a finger,
 * when it was added -- in /private/var/hakios/bio_db.bin, one record per slot, each with a
 * keyed tag over it. The key is 32 bytes from the kernel's random source, wrapped by AppleKeyStore
 * before it reaches the volume (the same wrap key the keychain uses, MiniAppleKeyStore.cpp
 * selector 0x0a), so the file cannot be edited without the tag ceasing to check -- and nothing in
 * it is a fingerprint: the minutiae never leave the secure world. /private/var is a memory
 * filesystem on this port (bsd/miscfs/ramfs), and src/var_store.c packs it into the phone's flash
 * and unpacks it at the next boot (boot-arg var_store=1, the job com.hakios.varstore), which is
 * what makes the records outlive a run; a boot without that argument starts with an empty store,
 * and the daemon then reports "no identity" -- the truth -- rather than inventing one.
 *
 * What this file does NOT do, and says so in its log rather than pretending:
 *   - It does not match a finger itself. A match is the trustlet's answer to VAYU_FP_IOC_BIO_AUTH;
 *     when the TA cannot answer, the answer to BiometricKit is "no match" with the reason.
 *   - It never answers "matched" without that answer, and there is no threshold to tune here.
 *   - It does not fill in BiometricKit's sensor-info class: the class and its setters are in the
 *     16.5 dyld cache and not in this tree, so `getSensorInfo:` is answered nil and logged.
 *
 * Boot arguments, read from kern.bootargs (the loader puts the line there), all default 0:
 *   vayu_bio=1              this daemon does anything at all. Without it it exits at once, so a
 *                           kernel and an image that never had it behave exactly as before.
 *   vayu_biod=1             the same switch under this daemon's own name: a Touch ID bring-up that
 *                           wants BiometricKit's half and not AppleMesaLib's is started by
 *                           "vayu_fp_real=2 vayu_biod=1" (vayu_bio stays the AppleMesaLib half's).
 *   vayu_bio_samples=N      captures per enrolment, 1..16 (default 5)
 *   vayu_bio_wait=MS        how long one enrolment step waits for the finger (default 5000)
 *   The kernel needs its own pair for the hardware underneath: vayu_fp_real=N (the driver) and
 *   vayu_fp_biometrickit=N (AppleBiometricServices, which src/inject_bio.c speaks to).
 *
 * The protocol is not guessed. BiometricKitXpcProtocol's selectors are taken out of
 * BiometricKit.framework at run time (the study lists connect:client:replyBlock:,
 * enroll:user:options:async:client:replyBlock:, completeEnrollment:replyBlock:,
 * match:options:async:client:replyBlock:, getBiometryAvailabilityForUser:client:replyBlock:,
 * getSensorInfo:replyBlock:, and the delegate's enrollResult:details:client: and
 * matchResult:details:client:), so the encodings NSXPC builds for the answers are the client's own
 * by construction, which is the way the port's other shims answer a private protocol. The *values* the
 * protocol carries (what a "result" means to BiometricKit) are not in this tree: a result is sent
 * as NSNumber 1 or 0 and a progress step as its index, and every line here says which was sent.
 */
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include <dispatch/dispatch.h>
#include <notify.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <IOKit/IOKitLib.h>

#include "hakios_bio.h"
#include "vayu_fp.h"
#include "vayu_fp_f43_logic.h" /* F43-11: shared fatal-vs-transient auth classifier */

/* ------------------------------------------------------------------ logging */

static void
bdlog(const char *format, ...)
{
	va_list list;

	fprintf(stderr, "vayu_biod: ");
	va_start(list, format);
	vfprintf(stderr, format, list);
	va_end(list);
	fputc('\n', stderr);
	fflush(stderr);
}

/* ------------------------------------------------------------------ the kernel's command line */

static char gBootArgs[8192];

static void
read_boot_args(void)
{
	size_t length = sizeof(gBootArgs) - 1;

	gBootArgs[0] = 0;
	if (sysctlbyname("kern.bootargs", gBootArgs, &length, NULL, 0) != 0) {
		gBootArgs[0] = 0;
		return;
	}
	gBootArgs[length < sizeof(gBootArgs) ? length : sizeof(gBootArgs) - 1] = 0;
}

/* The value of `name=N` on the kernel's command line; 0 when the argument is not there. */
static long
boot_arg(const char *name)
{
	size_t length = strlen(name);
	const char *p = gBootArgs;

	while ((p = strstr(p, name)) != NULL) {
		if (p[length] == '=' && (p == gBootArgs || p[-1] == ' ')) {
			char *end = NULL;
			long value = strtol(p + length + 1, &end, 0);

			if (end != p + length + 1) {
				return value;
			}
		}
		p += length;
	}
	return 0;
}

/* ------------------------------------------------------------------ SHA-256 and HMAC-SHA-256 */

/*
 * The tag of a store record. CommonCrypto would do it in three lines, but this image is assembled
 * from Apple's user space by name and a daemon is not the place to find out at run time which of
 * the dylibs of the shared cache happens to be in it; and a wrong tag is worse than none. So the
 * digest is here, in the form FIPS 180-4 states it (SHA-256, 64 rounds, big-endian words), and the
 * keyed form is HMAC as RFC 2104 states it.
 */
struct sha256 {
	uint32_t state[8];
	uint64_t bytes;
	uint8_t  block[64];
	size_t   used;
};

static const uint32_t kSha256K[64] = {
	0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
	0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
	0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
	0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
	0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
	0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
	0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
	0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

static uint32_t
rotr(uint32_t value, unsigned bits)
{
	return (value >> bits) | (value << (32 - bits));
}

static void
sha256_compress(struct sha256 *sha, const uint8_t block[64])
{
	uint32_t w[64];
	uint32_t a, b, c, d, e, f, g, h;

	for (unsigned i = 0; i < 16; i++) {
		w[i] = ((uint32_t)block[4 * i] << 24) | ((uint32_t)block[4 * i + 1] << 16) |
		    ((uint32_t)block[4 * i + 2] << 8) | (uint32_t)block[4 * i + 3];
	}
	for (unsigned i = 16; i < 64; i++) {
		uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
		uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);

		w[i] = w[i - 16] + s0 + w[i - 7] + s1;
	}
	a = sha->state[0];
	b = sha->state[1];
	c = sha->state[2];
	d = sha->state[3];
	e = sha->state[4];
	f = sha->state[5];
	g = sha->state[6];
	h = sha->state[7];
	for (unsigned i = 0; i < 64; i++) {
		uint32_t s1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
		uint32_t ch = (e & f) ^ (~e & g);
		uint32_t t1 = h + s1 + ch + kSha256K[i] + w[i];
		uint32_t s0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
		uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
		uint32_t t2 = s0 + maj;

		h = g;
		g = f;
		f = e;
		e = d + t1;
		d = c;
		c = b;
		b = a;
		a = t1 + t2;
	}
	sha->state[0] += a;
	sha->state[1] += b;
	sha->state[2] += c;
	sha->state[3] += d;
	sha->state[4] += e;
	sha->state[5] += f;
	sha->state[6] += g;
	sha->state[7] += h;
}

static void
sha256_init(struct sha256 *sha)
{
	static const uint32_t iv[8] = {
		0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19,
	};

	memcpy(sha->state, iv, sizeof(iv));
	sha->bytes = 0;
	sha->used = 0;
}

static void
sha256_update(struct sha256 *sha, const void *data, size_t length)
{
	const uint8_t *bytes = (const uint8_t *)data;

	sha->bytes += length;
	while (length > 0) {
		size_t take = 64 - sha->used;

		if (take > length) {
			take = length;
		}
		memcpy(sha->block + sha->used, bytes, take);
		sha->used += take;
		bytes += take;
		length -= take;
		if (sha->used == 64) {
			sha256_compress(sha, sha->block);
			sha->used = 0;
		}
	}
}

static void
sha256_final(struct sha256 *sha, uint8_t out[32])
{
	uint64_t bits = sha->bytes * 8;
	uint8_t pad[72];
	size_t padLength;

	memset(pad, 0, sizeof(pad));
	pad[0] = 0x80;
	padLength = sha->used < 56 ? 56 - sha->used : 120 - sha->used;
	sha256_update(sha, pad, padLength);
	for (unsigned i = 0; i < 8; i++) {
		pad[i] = (uint8_t)(bits >> (56 - 8 * i));
	}
	sha256_update(sha, pad, 8);
	for (unsigned i = 0; i < 8; i++) {
		out[4 * i] = (uint8_t)(sha->state[i] >> 24);
		out[4 * i + 1] = (uint8_t)(sha->state[i] >> 16);
		out[4 * i + 2] = (uint8_t)(sha->state[i] >> 8);
		out[4 * i + 3] = (uint8_t)sha->state[i];
	}
}

static void
hmac_sha256(const uint8_t *key, size_t keyLength, const uint8_t *data, size_t length, uint8_t out[32])
{
	uint8_t normalized[64];
	uint8_t inner[64];
	uint8_t outer[64];
	uint8_t digest[32];
	struct sha256 sha;

	memset(normalized, 0, sizeof(normalized));
	if (keyLength > sizeof(normalized)) {
		sha256_init(&sha);
		sha256_update(&sha, key, keyLength);
		sha256_final(&sha, digest);
		memcpy(normalized, digest, sizeof(digest));
	} else {
		memcpy(normalized, key, keyLength);
	}
	for (unsigned i = 0; i < sizeof(normalized); i++) {
		inner[i] = normalized[i] ^ 0x36;
		outer[i] = normalized[i] ^ 0x5c;
	}
	sha256_init(&sha);
	sha256_update(&sha, inner, sizeof(inner));
	sha256_update(&sha, data, length);
	sha256_final(&sha, digest);
	sha256_init(&sha);
	sha256_update(&sha, outer, sizeof(outer));
	sha256_update(&sha, digest, sizeof(digest));
	sha256_final(&sha, out);
}

/* A comparison that does not stop at the first difference: a tag is not a place to leak answers. */
static bool
same_bytes(const uint8_t *a, const uint8_t *b, size_t length)
{
	uint8_t difference = 0;

	for (size_t i = 0; i < length; i++) {
		difference |= (uint8_t)(a[i] ^ b[i]);
	}
	return difference == 0;
}

/* ------------------------------------------------------------------ AppleKeyStore */

/*
 * The wrap key of the keychain, for a store of ours: MiniAppleKeyStore.cpp answers selector 0x0a
 * with the key "wrapped" for the item's protection class and 0x0b with it unwrapped again. Class 3
 * is NSFileProtectionCompleteUntilFirstUserAuthentication, which is what a Touch ID record would
 * be kept under on a device that had a keybag. Nothing here is a secret of Apple's, and nothing
 * here is a key of the secure world's: it is the only keystore this port has.
 */
#define AKS_WRAP_KEY        0x0a
#define AKS_UNWRAP_KEY      0x0b
#define AKS_GET_LOCK_STATE  0x07
#define AKS_HK_STATUS       0x102
#define AKS_BIO_UNLOCK      0x103
#define AKS_STATE_UNLOCKED_ONCE 0x4u
#define BIO_PROTECTION      3

/* f41-03: aks_bio_lockout_wire_state */
#define VAYU_BIO_WIRE_LOCKOUT_NONE         0x208LL /* bit3 (token valid) | bit9 -> BK 1 -> SBUI 0 */
#define VAYU_BIO_WIRE_LOCKOUT_AFTER_REBOOT 0x210LL /* bit4 -> BK 2 -> SBUI 4 */
#define VAYU_BIO_WIRE_LOCKOUT_BIO_LOCKOUT  0x204LL /* bit2 -> BK 4 -> SBUI 2 */

static bool
bio_unlock_f41_enabled(void)
{
	return boot_arg("vayu_bio_unlock_f41") > 0;
}

static long long
aks_bio_lockout_wire_state(void)
{
	if (!bio_unlock_f41_enabled()) {
		return 0;
	}
	io_service_t service = IOServiceGetMatchingService(0, IOServiceMatching("AppleKeyStore"));
	if (service == 0) {
		return VAYU_BIO_WIRE_LOCKOUT_NONE;
	}
	io_connect_t connection = 0;
	long long wire = VAYU_BIO_WIRE_LOCKOUT_NONE;
	if (IOServiceOpen(service, mach_task_self(), 0, &connection) == KERN_SUCCESS) {
		uint64_t st[5] = { 0 };
		uint32_t stCount = 5;
		uint64_t handle = 0;
		uint64_t flags = 0;
		uint32_t fCount = 1;
		bool haveSt = IOConnectCallScalarMethod(connection, AKS_HK_STATUS, NULL, 0, st, &stCount) == KERN_SUCCESS && stCount >= 4;
		bool haveFl = IOConnectCallScalarMethod(connection, AKS_GET_LOCK_STATE, &handle, 1, &flags, &fCount) == KERN_SUCCESS && fCount >= 1;
		if (haveSt) {
			bool hasPasscode = (st[0] != 0);
			uint64_t secBlocked = st[3];
			if (secBlocked > 0) {
				wire = VAYU_BIO_WIRE_LOCKOUT_BIO_LOCKOUT;
			} else if (hasPasscode && haveFl && (flags & AKS_STATE_UNLOCKED_ONCE) == 0) {
				wire = VAYU_BIO_WIRE_LOCKOUT_AFTER_REBOOT;
			} else {
				wire = VAYU_BIO_WIRE_LOCKOUT_NONE;
			}
		}
		IOServiceClose(connection);
	}
	IOObjectRelease(service);
	return wire;
}

static int
aks_call(uint32_t selector, uint32_t cls, const uint8_t *in, size_t inLength, uint8_t *out,
    size_t capacity, size_t *outLength)
{
	io_service_t service;
	io_connect_t connection = 0;
	uint64_t scalars[2];
	kern_return_t result;
	size_t written = capacity;              /* in: what `out` holds; out: what the keystore wrote */
	int error;

	if (outLength != NULL) {
		*outLength = 0;
	}
	service = IOServiceGetMatchingService(0, IOServiceMatching("AppleKeyStore"));
	if (service == 0) {
		return ENODEV;
	}
	if (IOServiceOpen(service, mach_task_self(), 0, &connection) != KERN_SUCCESS) {
		IOObjectRelease(service);
		return ENODEV;
	}
	scalars[0] = 0;                 /* the system keybag: the only handle this keystore has */
	scalars[1] = cls;
	result = IOConnectCallMethod(connection, selector, scalars, 2, in, inLength, NULL, NULL, out,
	    &written);
	error = result == KERN_SUCCESS && written > 0 ? 0 : EIO;
	if (error == 0 && outLength != NULL) {
		*outLength = written;
	}
	IOServiceClose(connection);
	IOObjectRelease(service);
	return error;
}

/*
 * Native Touch ID -> AppleKeyStore unlock bridge (MiniAppleKeyStore.cpp kHKBioUnlock = 0x103).
 * Root-only in kernel; strictly refused until first passcode unlock since boot and during lockout delay.
 * Returns KERN_SUCCESS if unlocked (or no passcode set), kIOReturnNotPermitted if passcode required first
 * or blocked, kIOReturnUnsupported if vayu_passcode=0.
 */
static kern_return_t
aks_bio_unlock(void)
{
	io_service_t service = IOServiceGetMatchingService(0, IOServiceMatching("AppleKeyStore"));
	io_connect_t connection = 0;
	kern_return_t kr;

	if (service == 0) {
		return kIOReturnNoDevice;
	}
	kr = IOServiceOpen(service, mach_task_self(), 0, &connection);
	if (kr == KERN_SUCCESS) {
		kr = IOConnectCallMethod(connection, AKS_BIO_UNLOCK, NULL, 0, NULL, 0, NULL, NULL, NULL, NULL);
		IOServiceClose(connection);
	}
	IOObjectRelease(service);
	return kr;
}

/* ------------------------------------------------------------------ the identity store */

#define BIO_DB_DIR          "/private/var/hakios"
#define BIO_DB_PATH         "/private/var/hakios/bio_db.bin"
#define BIO_DB_TEMP         "/private/var/hakios/bio_db.bin.new"
#define BIO_DB_MAGIC        "BIOFPDB1"
#define BIO_DB_VERSION      1
#define BIO_DB_RECORDS      VAYU_FP_MAX_FINGERS
#define BIO_DB_KEY_BYTES    32
#define BIO_DB_WRAPPED_MAX  (BIO_DB_KEY_BYTES + 16)
#define BIO_DB_TAG_LABEL    "hakios-bio-db-record"

struct bio_db_header {
	char     magic[8];              /* BIO_DB_MAGIC, without its terminator */
	uint32_t version;
	uint32_t records;
	uint32_t key_bytes;             /* the wrapped key that follows the records */
	uint32_t reserved;
	uint64_t generation;            /* bumped by every save: a record is tagged with its file's */
};

struct bio_db_record {
	uint32_t finger_id;             /* the trustlet's slot: the identity itself */
	uint32_t flags;                 /* VAYU_FP_ID_ENROLLED */
	uint64_t created;               /* seconds since 1970, as this daemon first saw it */
	char     name[VAYU_FP_NAME_MAX];
	uint32_t token_bytes;
	uint32_t reserved;
	uint8_t  token[VAYU_FP_TOKEN_BYTES];    /* the TA's opaque token, kept to prove which template */
	uint8_t  tag[32];               /* HMAC-SHA-256 over the fields above, with the file's generation */
};

struct bio_db {
	struct bio_db_record records[BIO_DB_RECORDS];
	unsigned             count;
	uint64_t             generation;
	uint8_t              key[BIO_DB_KEY_BYTES];     /* the store key, unwrapped, in memory only */
	uint8_t              wrapped[BIO_DB_WRAPPED_MAX];
	uint32_t             wrapped_bytes;
	bool                 key_ready;
};

static void
record_tag(const struct bio_db *db, const struct bio_db_record *record, uint8_t out[32])
{
	uint8_t message[(sizeof(BIO_DB_TAG_LABEL) - 1) + sizeof(db->generation) +
	    sizeof(*record) - sizeof(record->tag)];
	size_t at = 0;

	/* the label first, so that a tag of this file cannot be read as one of another */
	memcpy(message, BIO_DB_TAG_LABEL, sizeof(BIO_DB_TAG_LABEL) - 1);
	at = sizeof(BIO_DB_TAG_LABEL) - 1;
	memcpy(message + at, &db->generation, sizeof(db->generation));
	at += sizeof(db->generation);
	memcpy(message + at, record, sizeof(*record) - sizeof(record->tag));
	at += sizeof(*record) - sizeof(record->tag);
	hmac_sha256(db->key, sizeof(db->key), message, at, out);
}

/* The store key: 32 bytes from the kernel's random source, wrapped by AppleKeyStore before it is
 * written; an unwrapped key never reaches the volume. */
static bool
key_make(struct bio_db *db)
{
	uint8_t raw[BIO_DB_KEY_BYTES];
	size_t wrapped = 0;
	int fd;
	ssize_t got;

	fd = open("/dev/urandom", O_RDONLY, 0);
	if (fd < 0) {
		bdlog("store: /dev/urandom: %s", strerror(errno));
		return false;
	}
	got = read(fd, raw, sizeof(raw));
	close(fd);
	if (got != (ssize_t)sizeof(raw)) {
		bdlog("store: /dev/urandom gave %zd of %zu bytes", got, sizeof(raw));
		return false;
	}
	if (aks_call(AKS_WRAP_KEY, BIO_PROTECTION, raw, sizeof(raw), db->wrapped, sizeof(db->wrapped),
	    &wrapped) != 0 || wrapped == 0 || wrapped > sizeof(db->wrapped)) {
		bdlog("store: AppleKeyStore cannot wrap the store key; the store stays empty");
		memset(raw, 0, sizeof(raw));
		return false;
	}
	memcpy(db->key, raw, sizeof(db->key));
	memset(raw, 0, sizeof(raw));
	db->wrapped_bytes = (uint32_t)wrapped;
	db->key_ready = true;
	return true;
}

/* A key that came back from the volume: unwrapped by AppleKeyStore, which is the only way it is
 * ever readable again. */
static bool
key_load(struct bio_db *db)
{
	uint8_t raw[BIO_DB_KEY_BYTES];
	size_t unwrapped = 0;

	if (db->wrapped_bytes != BIO_DB_KEY_BYTES + 8 && db->wrapped_bytes != BIO_DB_KEY_BYTES + 16) {
		bdlog("store: %u wrapped key bytes is not a shape this build writes", db->wrapped_bytes);
		return false;
	}
	if (aks_call(AKS_UNWRAP_KEY, BIO_PROTECTION, db->wrapped, db->wrapped_bytes, raw, sizeof(raw),
	    &unwrapped) != 0 || unwrapped != sizeof(raw)) {
		bdlog("store: AppleKeyStore cannot unwrap the store key");
		memset(raw, 0, sizeof(raw));
		return false;
	}
	memcpy(db->key, raw, sizeof(db->key));
	memset(raw, 0, sizeof(raw));
	db->key_ready = true;
	return true;
}

static int
store_load(struct bio_db *db)
{
	struct bio_db_header header;
	struct bio_db_record record;
	int fd;
	bool ok;

	memset(db, 0, sizeof(*db));
	fd = open(BIO_DB_PATH, O_RDONLY, 0);
	if (fd < 0) {
		if (errno != ENOENT) {
			bdlog("store: %s: %s", BIO_DB_PATH, strerror(errno));
		}
		return errno == ENOENT ? 0 : -1;
	}
	if (read(fd, &header, sizeof(header)) != (ssize_t)sizeof(header) ||
	    memcmp(header.magic, BIO_DB_MAGIC, sizeof(header.magic)) != 0 ||
	    header.version != BIO_DB_VERSION || header.records > BIO_DB_RECORDS ||
	    header.key_bytes == 0 || header.key_bytes > sizeof(db->wrapped)) {
		bdlog("store: %s is not a store this build wrote; nothing is used from it", BIO_DB_PATH);
		close(fd);
		return -1;
	}
	db->generation = header.generation;
	db->wrapped_bytes = header.key_bytes;
	ok = read(fd, db->records, header.records * sizeof(record)) == (ssize_t)(header.records * sizeof(record)) &&
	    read(fd, db->wrapped, header.key_bytes) == (ssize_t)header.key_bytes;
	close(fd);
	if (!ok) {
		bdlog("store: %s ends early; nothing is used from it", BIO_DB_PATH);
		memset(db, 0, sizeof(*db));
		return -1;
	}
	if (!key_load(db)) {
		memset(db, 0, sizeof(*db));
		return -1;
	}
	for (unsigned i = 0; i < header.records; i++) {
		uint8_t tag[32];

		memcpy(&record, &db->records[i], sizeof(record));
		record_tag(db, &record, tag);
		if (!same_bytes(tag, record.tag, sizeof(tag))) {
			bdlog("store: record %u (finger %u) does not carry this store's tag; refused", i,
			    record.finger_id);
			/* nothing of a store that does not verify is used, not even the records before it */
			memset(db, 0, sizeof(*db));
			return -1;
		}
		db->count = i + 1;
	}
	bdlog("store: %u identit%s from %s (generation %llu)", db->count,
	    db->count == 1 ? "y" : "ies", BIO_DB_PATH, db->generation);
	return 0;
}

static int
store_save(struct bio_db *db)
{
	struct bio_db_header header;
	int fd;
	bool ok;

	if (!db->key_ready && !key_make(db)) {
		return -1;
	}
	if (mkdir(BIO_DB_DIR, 0700) != 0 && errno != EEXIST) {
		bdlog("store: %s: %s", BIO_DB_DIR, strerror(errno));
		return -1;
	}
	db->generation++;
	for (unsigned i = 0; i < db->count; i++) {
		record_tag(db, &db->records[i], db->records[i].tag);
	}
	memset(&header, 0, sizeof(header));
	memcpy(header.magic, BIO_DB_MAGIC, sizeof(header.magic));
	header.version = BIO_DB_VERSION;
	header.records = db->count;
	header.key_bytes = db->wrapped_bytes;
	header.generation = db->generation;

	/* written beside the old one and renamed over it: a save that stops half way loses nothing */
	fd = open(BIO_DB_TEMP, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0) {
		bdlog("store: %s: %s", BIO_DB_TEMP, strerror(errno));
		return -1;
	}
	ok = write(fd, &header, sizeof(header)) == (ssize_t)sizeof(header) &&
	    write(fd, db->records, db->count * sizeof(db->records[0])) ==
	    (ssize_t)(db->count * sizeof(db->records[0])) &&
	    write(fd, db->wrapped, db->wrapped_bytes) == (ssize_t)db->wrapped_bytes;
	if (ok && fsync(fd) != 0) {
		ok = false;
	}
	close(fd);
	if (!ok) {
		bdlog("store: %s was not written completely; the old store stays", BIO_DB_TEMP);
		unlink(BIO_DB_TEMP);
		return -1;
	}
	if (rename(BIO_DB_TEMP, BIO_DB_PATH) != 0) {
		bdlog("store: %s -> %s: %s", BIO_DB_TEMP, BIO_DB_PATH, strerror(errno));
		unlink(BIO_DB_TEMP);
		return -1;
	}
	bdlog("store: %u identit%s saved to %s (generation %llu)", db->count,
	    db->count == 1 ? "y" : "ies", BIO_DB_PATH, db->generation);
	return 0;
}

/* The record of an identity the trustlet no longer holds goes with it. */
static void
store_forget(struct bio_db *db, uint32_t finger_id)
{
	for (unsigned i = 0; i < db->count; i++) {
		if (db->records[i].finger_id != finger_id) {
			continue;
		}
		for (unsigned j = i + 1; j < db->count; j++) {
			db->records[j - 1] = db->records[j];
		}
		db->count--;
		memset(&db->records[db->count], 0, sizeof(db->records[0]));
		return;
	}
}

static struct bio_db_record *
store_record(struct bio_db *db, uint32_t finger_id)
{
	for (unsigned i = 0; i < db->count; i++) {
		if (db->records[i].finger_id == finger_id) {
			return &db->records[i];
		}
	}
	return NULL;
}

/* ------------------------------------------------------------------ the scanner */

struct sensor {
	int  fd;
	bool open;
};

static pthread_mutex_t gSensorOpenLock = PTHREAD_MUTEX_INITIALIZER;

static bool
sensor_open_quiet(struct sensor *sensor, bool quiet)
{
	struct vayu_fp_info info;

	memset(sensor, 0, sizeof(*sensor));
	sensor->fd = open(VAYU_FP_DEVICE, O_RDWR, 0);
	if (sensor->fd < 0) {
		if (!quiet) {
			bdlog("sensor: %s: %s (the kernel needs vayu_fp_real)", VAYU_FP_DEVICE, strerror(errno));
		}
		return false;
	}
	memset(&info, 0, sizeof(info));
	info.magic = VAYU_FP_MAGIC;
	info.version = VAYU_FP_VERSION;
	if (ioctl(sensor->fd, VAYU_FP_IOC_BIO_INFO, &info) != 0) {
		if (!quiet) {
			bdlog("sensor: INFO: %s", strerror(errno));
		}
		close(sensor->fd);
		sensor->fd = -1;
		return false;
	}
	if (info.magic != VAYU_FP_MAGIC || info.version != VAYU_FP_VERSION) {
		if (!quiet) {
			bdlog("sensor: %s speaks magic %#x version %u; this daemon %#x version %u", VAYU_FP_DEVICE,
			    info.magic, info.version, VAYU_FP_MAGIC, VAYU_FP_VERSION);
		}
		close(sensor->fd);
		sensor->fd = -1;
		return false;
	}
	sensor->open = true;
	bdlog("sensor: level %u, ready %u, flags %#x, %u of %u slots used, chip %#x, TA %#x: %s",
	    info.level, info.ready, info.flags, info.enrolled, info.max_fingers, info.chip_id,
	    info.ta_version, info.detail);
	return true;
}

static bool
sensor_open(struct sensor *sensor)
{
	return sensor_open_quiet(sensor, false);
}

static bool
sensor_ensure_open(struct sensor *sensor)
{
	static time_t last_log;
	bool opened;

	if (sensor->open) {
		return true;
	}
	pthread_mutex_lock(&gSensorOpenLock);
	if (sensor->open) {
		pthread_mutex_unlock(&gSensorOpenLock);
		return true;
	}
	{
		time_t now = time(NULL);
		bool quiet = last_log != 0 && (now - last_log) < 30;

		opened = sensor_open_quiet(sensor, quiet);
		if (!opened && !quiet) {
			last_log = now;
		}
	}
	pthread_mutex_unlock(&gSensorOpenLock);
	return opened;
}

static void
sensor_close(struct sensor *sensor)
{
	if (sensor->fd >= 0) {
		close(sensor->fd);
	}
	memset(sensor, 0, sizeof(*sensor));
	sensor->fd = -1;
}

static int
sensor_info(struct sensor *sensor, struct vayu_fp_info *info)
{
	memset(info, 0, sizeof(*info));
	info->magic = VAYU_FP_MAGIC;
	info->version = VAYU_FP_VERSION;
	if (!sensor_ensure_open(sensor)) {
		return ENODEV;
	}
	if (ioctl(sensor->fd, VAYU_FP_IOC_BIO_INFO, info) != 0) {
		return errno != 0 ? errno : EIO;
	}
	if (info->magic != VAYU_FP_MAGIC || info->version != VAYU_FP_VERSION) {
		return EPROTO;
	}
	return 0;
}

/*
 * One enrolment command. finger_id and samples_wanted are the caller's (they are in the request
 * only for STEP, FINISH and ABORT, and 0 for START); the answer carries the trustlet's own verdict
 * in `result` and the slot and token it committed. The return value is 0 or a positive errno, so
 * that a caller can tell "the TA said no" (result) from "the call did not get there" (returned).
 */
static int
sensor_enroll(struct sensor *sensor, uint32_t action, uint32_t finger_id, uint32_t samples_wanted,
    struct vayu_fp_enroll *answer)
{
	int error;

	memset(answer, 0, sizeof(*answer));
	answer->magic = VAYU_FP_MAGIC;
	answer->version = VAYU_FP_VERSION;
	answer->action = action;
	answer->finger_id = finger_id;
	answer->samples_wanted = samples_wanted;
	if (!sensor->open) {
		answer->result = -ENODEV;
		return ENODEV;
	}
	if (ioctl(sensor->fd, VAYU_FP_IOC_BIO_ENROLL, answer) != 0) {
		error = errno != 0 ? errno : EIO;
		answer->result = -error;
		return error;
	}
	if (answer->result == 0) {
		return 0;
	}
	return answer->result < 0 ? -answer->result : answer->result;
}

/* One match attempt: the trustlet waits for the finger itself and answers with the slot it knew. */
static int
sensor_auth(struct sensor *sensor, uint32_t timeout_ms, struct vayu_fp_auth *answer)
{
	int error;

	memset(answer, 0, sizeof(*answer));
	answer->magic = VAYU_FP_MAGIC;
	answer->version = VAYU_FP_VERSION;
	answer->timeout_ms = timeout_ms;
	if (!sensor->open) {
		answer->result = -ENODEV;
		return ENODEV;
	}
	if (ioctl(sensor->fd, VAYU_FP_IOC_BIO_AUTH, answer) != 0) {
		error = errno != 0 ? errno : EIO;
		answer->result = -error;
		return error;
	}
	if (answer->result == 0) {
		return 0;
	}
	return answer->result < 0 ? -answer->result : answer->result;
}

static int
sensor_ids(struct sensor *sensor, struct vayu_fp_ids *ids)
{
	memset(ids, 0, sizeof(*ids));
	ids->magic = VAYU_FP_MAGIC;
	ids->version = VAYU_FP_VERSION;
	if (!sensor->open) {
		return ENODEV;
	}
	return ioctl(sensor->fd, VAYU_FP_IOC_BIO_IDS, ids) == 0 ? 0 : (errno != 0 ? errno : EIO);
}

/*
 * The trustlet's session is brought up on the kernel's side by the first call that needs it
 * (boot-arg vayu_fp_bio_ta=1, bsd/dev/vayu_fp.c): asking for the id list once is what makes a boot
 * with vayu_fp_real=2 and no vayu_fp_ta=1 answer with the scanner it has instead of answering "no
 * Touch ID". The list is one this daemon asks for anyway, and a driver that cannot bring the session
 * up says why in its own log -- this only makes sure that the question is asked before the answer to
 * BiometricKit is decided.
 */
static void
sensor_warm_ta(struct sensor *sensor)
{
	struct vayu_fp_info info;
	struct vayu_fp_ids ids;

	if (sensor_info(sensor, &info) != 0 || info.level < 2 || (info.flags & VAYU_FP_F_TA) != 0) {
		return;
	}
	(void) sensor_ids(sensor, &ids);
}

static int
sensor_remove(struct sensor *sensor, uint32_t finger_id){
	struct vayu_fp_remove remove;

	memset(&remove, 0, sizeof(remove));
	remove.magic = VAYU_FP_MAGIC;
	remove.version = VAYU_FP_VERSION;
	remove.finger_id = finger_id;
	if (!sensor->open) {
		return ENODEV;
	}
	if (ioctl(sensor->fd, VAYU_FP_IOC_BIO_REMOVE, &remove) != 0) {
		return errno != 0 ? errno : EIO;
	}
	if (remove.result == 0) {
		return 0;
	}
	return remove.result < 0 ? -remove.result : remove.result;
}

static void
sensor_cancel(struct sensor *sensor)
{
	struct vayu_fp_cancel cancel;

	memset(&cancel, 0, sizeof(cancel));
	cancel.magic = VAYU_FP_MAGIC;
	cancel.version = VAYU_FP_VERSION;
	if (sensor->open) {
		(void) ioctl(sensor->fd, VAYU_FP_IOC_BIO_CANCEL, &cancel);
	}
}

/* ------------------------------------------------------------------ the protocol's objects */

static NSMutableDictionary<NSString *, NSString *> *gMethodTypes;
static NSMutableDictionary<NSString *, NSString *> *gDelegateTypes;
static NSMutableSet *gUnknownSelectors;

static void
add_protocol_methods(Protocol *proto, NSMutableDictionary<NSString *, NSString *> *into, int depth)
{
	unsigned count = 0;
	struct objc_method_description *list;
	Protocol *__unsafe_unretained *subs;

	if (proto == NULL || depth > 4) {
		return;
	}
	list = protocol_copyMethodDescriptionList(proto, YES, YES, &count);
	for (unsigned i = 0; i < count; i++) {
		if (list[i].name != NULL && list[i].types != NULL) {
			into[NSStringFromSelector(list[i].name)] = [NSString stringWithUTF8String:list[i].types];
		}
	}
	free(list);
	count = 0;
	list = protocol_copyMethodDescriptionList(proto, NO, YES, &count);
	for (unsigned i = 0; i < count; i++) {
		if (list[i].name != NULL && list[i].types != NULL) {
			into[NSStringFromSelector(list[i].name)] = [NSString stringWithUTF8String:list[i].types];
		}
	}
	free(list);
	subs = protocol_copyProtocolList(proto, &count);
	for (unsigned i = 0; i < count; i++) {
		add_protocol_methods(subs[i], into, depth + 1);
	}
	free(subs);
}

/*
 * NSXPC refuses an object argument whose class it was not told about, and the protocol's `@` says
 * nothing more. Everything this server may see is a Foundation type or a BiometricKit class, and
 * the latter are taken from the runtime (whatever the loaded frameworks registered under their own
 * prefixes) rather than guessed.
 */
static void
allow_classes(NSXPCInterface *interface, Protocol *proto, int depth)
{
	static NSMutableSet *allowed;
	unsigned count = 0;
	struct objc_method_description *list;
	Protocol *__unsafe_unretained *subs;

	if (allowed == nil) {
		allowed = [NSMutableSet new];
		for (NSString *name in @[ @"NSData", @"NSString", @"NSNumber", @"NSDictionary", @"NSArray",
		    @"NSDate", @"NSUUID", @"NSError", @"NSNull" ]) {
			Class cls = NSClassFromString(name);

			if (cls != Nil) {
				[allowed addObject:cls];
			}
		}
		unsigned classCount = objc_getClassList(NULL, 0);

		if (classCount > 0 && classCount < 200000) {
			Class *classes = (Class *)malloc(sizeof(Class) * classCount);

			if (classes != NULL) {
				classCount = objc_getClassList(classes, (int)classCount);
				for (unsigned i = 0; i < classCount; i++) {
					const char *name = class_getName(classes[i]);

					if (name != NULL && (strncmp(name, "BK", 2) == 0 ||
					    strncmp(name, "Biometric", 9) == 0)) {
						[allowed addObject:classes[i]];
					}
				}
				free(classes);
			}
		}
		bdlog("NSXPC: %lu classes allowed for object arguments", (unsigned long)[allowed count]);
	}
	if (proto == NULL || depth > 4) {
		return;
	}
	list = protocol_copyMethodDescriptionList(proto, YES, YES, &count);
	for (unsigned i = 0; i < count; i++) {
		NSMethodSignature *signature = list[i].types != NULL ?
		    [NSMethodSignature signatureWithObjCTypes:list[i].types] : nil;
		NSUInteger arguments = signature != nil ? [signature numberOfArguments] : 0;

		for (NSUInteger a = 2; a < arguments; a++) {
			const char *type = [signature getArgumentTypeAtIndex:a];

			if (type != NULL && type[0] == '@' && type[1] != '?') {
				@try {
					[interface setClasses:allowed forSelector:list[i].name
					    argumentIndex:(NSUInteger)(a - 2) ofReply:NO];
				} @catch (NSException *e) {
					(void)e;
				}
			}
		}
		if (list[i].types != NULL && strstr(list[i].types, "@?") != NULL) {
			@try {
				[interface setClasses:allowed forSelector:list[i].name
				    argumentIndex:0 ofReply:YES];
			} @catch (NSException *e) {
				(void)e;
			}
		}
	}
	free(list);
	subs = protocol_copyProtocolList(proto, &count);
	for (unsigned i = 0; i < count; i++) {
		allow_classes(interface, subs[i], depth + 1);
	}
	free(subs);
}

/* ------------------------------------------------------------------ reply blocks */

/*
 * A reply block's signature is not in the protocol, so the number of values it takes comes from the
 * block itself (libsystem_blocks' _Block_signature), which is the only place that knows it: the
 * protocol says `@?` and nothing else.
 */
struct block_layout {
	void *isa;
	int   flags;
	int   reserved;
	void (*invoke)(void *, ...);
};

static const char *
block_signature(id block)
{
	static const char *(*fn)(void *);

	if (fn == NULL) {
		fn = (const char *(*)(void *))dlsym(RTLD_DEFAULT, "_Block_signature");
	}
	return fn != NULL ? fn((void *)block) : NULL;
}

static const char *
skip_encoding(const char *p)
{
	while (*p == 'r' || *p == 'n' || *p == 'N' || *p == 'o' || *p == 'O' || *p == 'R' || *p == 'V' ||
	    *p == 'A') {
		p++;
	}
	switch (*p) {
	case 0:
		return NULL;
	case '^':
		p = skip_encoding(p + 1);
		break;
	case '@':
		p++;
		if (*p == '?') {
			p++;
			if (*p == '<') {
				while (*p != 0 && *p != '>') {
					p++;
				}
				if (*p == '>') {
					p++;
				}
			}
		} else if (*p == '"') {
			p++;
			while (*p != 0 && *p != '"') {
				p++;
			}
			if (*p == '"') {
				p++;
			}
		}
		break;
	case '{':
	case '(': {
		char close = *p == '{' ? '}' : ')';
		int depth = 0;

		do {
			if (*p == close) {
				depth--;
			} else if (*p == (close == '}' ? '{' : '(')) {
				depth++;
			}
			p++;
		} while (*p != 0 && depth > 0);
		break;
	}
	case '[':
		while (*p != 0 && *p != ']') {
			p++;
		}
		if (*p == ']') {
			p++;
		}
		break;
	case 'b':
		p++;
		while (*p >= '0' && *p <= '9') {
			p++;
		}
		break;
	default:
		if (strchr("cislqCISLQfdBv*:#?", *p) == NULL) {
			return NULL;
		}
		p++;
		break;
	}
	while (*p >= '0' && *p <= '9') {
		p++;
	}
	return p;
}

static int
block_argument_count(id block, const char **signature_out, const char **first_type_out)
{
	const char *sig = block_signature(block);
	const char *p;
	int count = 0;

	if (signature_out != NULL) {
		*signature_out = sig;
	}
	if (first_type_out != NULL) {
		*first_type_out = NULL;
	}
	if (sig == NULL || *sig == 0) {
		return -1;
	}
	p = skip_encoding(sig);
	if (p == NULL || p[0] != '@' || p[1] != '?') {
		return -1;
	}
	if (first_type_out != NULL) {
		const char *q = skip_encoding(p);

		if (q != NULL) {
			*first_type_out = q;
		}
	}
	while (p != NULL && *p != 0) {
		p = skip_encoding(p);
		count++;
	}
	if (p == NULL) {
		return -1;
	}
	return count > 0 ? count - 1 : 0;
}

static int
type_is_scalar(const char *type)
{
	return type != NULL && strchr("BcislqCISLQ", type[0]) != NULL;
}

/* Answer a reply block with what its own signature declares: an object, a number, or nothing. */
static void
send_reply(id block, id object, BOOL object_valid, long scalar)
{
	const char *sig = NULL;
	const char *first = NULL;
	struct block_layout *layout = (struct block_layout *)block;
	int arguments;

	if (block == nil || layout->invoke == NULL) {
		return;
	}
	arguments = block_argument_count(block, &sig, &first);
	if (arguments < 0) {
		arguments = 2;                  /* every BiometricKit reply is (result, error) as far as we know */
		first = "@";
	}
	(void)sig;
	switch (arguments) {
	case 0:
		((void (*)(void *))layout->invoke)(block);
		break;
	case 1:
		if (type_is_scalar(first)) {
			((void (*)(void *, long))layout->invoke)(block, scalar);
		} else {
			((void (*)(void *, void *))layout->invoke)(block, object_valid ? object : nil);
		}
		break;
	case 2:
		if (type_is_scalar(first)) {
			((void (*)(void *, long, void *))layout->invoke)(block, scalar, nil);
		} else {
			((void (*)(void *, void *, void *))layout->invoke)(block, object_valid ? object : nil, nil);
		}
		break;
	default:
		((void (*)(void *, void *, void *, void *, void *))layout->invoke)(block,
		    object_valid ? object : nil, nil, nil, nil);
		break;
	}
}

static void
send_reply_iq(id block, int err_code, long long value)
{
	struct block_layout *layout = (struct block_layout *)block;
	if (block == nil || layout->invoke == NULL) return;
	((void (*)(void *, int, long long))layout->invoke)(block, err_code, value);
}

/* ------------------------------------------------------------------ one client */

struct enrolment {
	bool     active;
	volatile bool cancelled;        /* set by cancel: on XPC thread to stop gEnrolQueue cleanly */
	bool     committed;             /* the trustlet has been asked to commit and said yes */
	uint32_t wanted;
	uint32_t done;
	uint32_t finger_id;
	uint8_t  token[VAYU_FP_TOKEN_BYTES];
	uint32_t token_bytes;
};

@interface VayuBioClient : NSObject {
@public
	NSXPCConnection *connection;
	id               clientHandle;
	uint64_t         clientId;
	uint64_t         enrolClientId;
	uint64_t         matchClientId;
	struct enrolment enrolment;
	/*
	 * matchActive is set by the selector that starts the operation, before it is queued, and
	 * cleared by whoever bumps matchGen (both cancel paths): a cancel that arrives while
	 * run_match is still behind the enrolment queue has to find the operation, or nobody hears it.
	 */
	volatile bool    matchActive;
	volatile bool    matchCancelled;
	volatile uint64_t matchGen;
	volatile uint64_t matchUnlockedGen;     /* B03: generation whose keybag unlock succeeded */
	bool             matchAutoRetry;
	bool             lastMatchExtend;
	bool             lastMatchStopOnSuccess;  /* BKOptionMatchStopOnSuccess of that match */
	bool             lastMatchForUnlock;      /* BKOptionMatchForUnlock (default YES when !extend) */
	NSData          *lastMatchCredSet;        /* BKOptionCredentialSet, retained if provided */
	uint32_t         lastMatchFilter;         /* BKFilterIdentity of that match, as a finger: 0 none */
	BOOL             invalidated;
}
@end

@implementation VayuBioClient
@end

static NSMutableArray *gClients;
static struct sensor  gSensor;
static struct bio_db  gStore;
static pthread_mutex_t gStoreLock = PTHREAD_MUTEX_INITIALIZER;
static bool gServiceMissingSaid;
static pthread_mutex_t gEnrolLock = PTHREAD_MUTEX_INITIALIZER;
static dispatch_queue_t gEnrolQueue;
static long gSamplesWanted = 5;
static long gStepWaitMs = 5000;
#define VAYU_BIO_STEP_TRIES     40      /* ~3 min continuous wait (4.5s step + 50ms yield), interruptible by cancel */

static VayuBioClient *
client_for_connection(NSXPCConnection *conn)
{
	if (conn == nil || gClients == nil) {
		return nil;
	}
	@synchronized (gClients) {
		for (VayuBioClient *client in gClients) {
			if (client->connection == conn) {
				return client;
			}
		}
	}
	return nil;
}

/*
 * BKStatusMessage, as the 16.5 frameworks read it. The numbers are not this file's choice: the
 * screens branch on them. -[BKUIBundleEnrollViewController afterStatusMessage:] compares the
 * message against 64 alone and only then shows "keep your finger", so 64 is a finger lifting, and
 * 63 -- the other half of the pair every result is wrapped in -- is one arriving.
 * -[BKExtendEnrollTouchIDOperation statusMessage:client:] maps a message through a helper and, when
 * that helper answers with an error, ends the capture with
 * fingerprintCaptureOperation:encounteredCaptureError: -- which is why nothing but these two (and
 * the operation's own end) is sent while a finger is being read. 66 is the operation cancelled:
 * -[BKOperation statusMessage:client:] turns it into operationEndsWithReason:.
 */
#define BK_STATUS_FINGER_ON     63
#define BK_STATUS_FINGER_OFF    64
#define BK_STATUS_CANCELLED     66

/* The delegate methods of BiometricKitDelegateXpcProtocol, called on the client's own proxy. */
static void
notify_delegate_cid(VayuBioClient *client, uint64_t cid, NSString *selector, id value, id details)
{
	NSXPCConnection *conn;
	id proxy;

	if (client == nil || client->invalidated || gDelegateTypes[selector] == nil) {
		return;
	}
	conn = client->connection;
	if (conn == nil) {
		return;
	}
	proxy = [conn remoteObjectProxyWithErrorHandler:^(NSError *error) {
		bdlog("delegate %s to pid %d failed: %s", selector.UTF8String, conn.processIdentifier,
		    [[error localizedDescription] UTF8String]);
	}];
	if (proxy == nil) {
		return;
	}
	@try {
		SEL sel = sel_registerName(selector.UTF8String);
		if ([selector isEqualToString:@"statusMessage:client:"]) {
			uint32_t code = [value respondsToSelector:@selector(unsignedIntValue)] ? [value unsignedIntValue] : 0;
			((void (*)(id, SEL, uint32_t, uint64_t))objc_msgSend)(proxy, sel, code, cid);
		} else if ([selector isEqualToString:@"enrollUpdate:client:"]) {
			((void (*)(id, SEL, id, uint64_t))objc_msgSend)(proxy, sel, value, cid);
		} else if ([selector isEqualToString:@"statusMessage:details:client:"]) {
			uint32_t code = [value respondsToSelector:@selector(unsignedIntValue)] ? [value unsignedIntValue] : 0;
			((void (*)(id, SEL, uint32_t, id, uint64_t))objc_msgSend)(proxy, sel, code, details, cid);
		} else {
			((void (*)(id, SEL, id, id, uint64_t))objc_msgSend)(proxy, sel, value, details, cid);
		}
		bdlog("delegate %s -> pid %d (client=%llu): %s / %s", selector.UTF8String, conn.processIdentifier,
		    (unsigned long long)cid, [[value description] UTF8String], [[details description] UTF8String]);
	} @catch (NSException *e) {
		bdlog("delegate %s raised %s: %s", selector.UTF8String, e.name.UTF8String, e.reason.UTF8String);
	}
}

/*
 * f15x: SpringBoard's -[_SBUIBiometricKitInterface init] (20F66 0x1a33b0c10 / 0x1a33b10d8) caches
 * _enrolledIdentitiesCount and listens for com.apple.BiometricKit.enrollmentChanged AND delegate
 * templateUpdate:details:client:. Without both on commit/remove, SpringBoard never learns a finger
 * was enrolled and never creates a BKMatchOperation on the lock screen.
 */
static void
announce_template_update(id ident, const char *why)
{
	NSArray *snapshot = nil;

	@synchronized (gClients) {
		snapshot = [gClients copy];
	}
	for (VayuBioClient *c in snapshot) {
		if (c->invalidated || c->clientId == 0) {
			continue;
		}
		notify_delegate_cid(c, c->clientId, @"templateUpdate:details:client:", ident, @{});
	}
	[snapshot release];
	(void) notify_post("com.apple.BiometricKit.enrollmentChanged");
	bdlog("templateUpdate (%s): notified %lu client(s) + com.apple.BiometricKit.enrollmentChanged",
	    why ? why : "change", (unsigned long)[snapshot count]);
}

/* ------------------------------------------------------------------ Phase 2 delivery (vayu_bio_extend=1) */
static dispatch_queue_t gDelegateQueue;
static bool             gExtendMode;            /* vayu_bio_extend=1 */
static bool             gExtendQuiet = true;    /* vayu_bio_extend_nil=0 -> suppress nil spam in Phase 2 */
static long             gExtendFirstMs = 350;   /* vayu_bio_extend_first_ms */
static long             gExtendGapMs = 60;      /* vayu_bio_extend_gap_ms */
static bool             gExtendProgress;        /* vayu_bio_extend_progress=1: Phase-2 progress code */
static bool             gExtendCommit;          /* f37 (vayu_bio_extend_commit=1): BKTemplateUpdated=@1 on real TA match */
/* n06-f38: vayu_bio_sleep_fix */
static bool             gBioSleepFix;           /* f38 (vayu_bio_sleep_fix=1): silent wake retry + gStore fallback */
static bool             gBioLastReady;          /* last-known-good hardware ready across brief wake hiccups */
static long             gExtendSteps;           /* vayu_bio_extend_steps=N: captures that are 100 % */
static pthread_mutex_t  gExtendLock = PTHREAD_MUTEX_INITIALIZER;
static bool             gExtendFirstSent;
static unsigned         gExtendEvents;

/*
 * The enrolment-progress code the curves view is fed from Phase 1 (100 = none of it, 355 = all of it).
 * The range is this port's reading of the wire and is not proven by the 20F66 dumps -- nothing there
 * compares against 100..355 -- so Phase 2 uses it only when vayu_bio_extend_progress=1 asks for it,
 * with vayu_bio_extend_steps saying how many captures are the 100 %.
 */
static uint32_t
enrol_progress_code(unsigned step, unsigned wanted)
{
	uint32_t code;

	if (wanted == 0 || step >= wanted) {
		return 355u;
	}
	code = 100u + (step * 255u) / wanted;
	return code >= 355u ? 354u : code;
}

static void
extend_begin(void)
{
	pthread_mutex_lock(&gExtendLock);
	gExtendFirstSent = false;
	gExtendEvents = 0;
	pthread_mutex_unlock(&gExtendLock);
}

static bool
extend_latch(void)
{
	bool first;
	pthread_mutex_lock(&gExtendLock);
	first = !gExtendFirstSent;
	gExtendFirstSent = true;
	gExtendEvents++;
	pthread_mutex_unlock(&gExtendLock);
	return first;
}

/*
 * One capture, delivered the way BiometricKit's operation reads it: the finger is on (63), the
 * result is there, the finger is off (64). The three go out on the one serial delegate queue, so a
 * capture cannot overtake the capture before it or a cancellation (66) that followed it, and the
 * client's pacing (vayu_bio_extend_first_ms / _gap_ms) is spent there rather than in the scanning
 * loop: the loop has to be back in the trustlet for the next touch, not asleep in an XPC call.
 * Every capture delivered here is the trustlet's own answer for a touch that really happened;
 * nothing is repeated on the client's behalf.
 */
/*
 * Byte-exact BKMatchDetailTopologyData (0xC08 = 3080 bytes) verified against 20F66 BiometricKit:
 *   -[BiometricKit _matchResult:withDictionary:] @ 0x1ab0a1748
 *   -[BiometricKit createMatchInfo:withTopology:withMatchImage:] @ 0x1ab09ee98
 *   sub_1ab0a5460 / sub_1ab0a49f4 / sub_1ab0a5298 / sub_1ab08e33c
 * Without this NSData in matchResult:details:client:, BiometricKit skips createMatchInfo: and leaves
 * details[@"BKMatchInfo"] == nil, causing -[BKUIFingerprintEnrollViewController matchResult:withDetails:]
 * (0x1cd954058) to return early on every real Phase-2 touch.
 */
static NSData *
make_extend_topology_data(void)
{
	uint8_t topo[0xC08];
	uint8_t *in = topo + 0x0C;

	memset(topo, 0, sizeof(topo));
	*(int16_t *)(topo + 0x04) = 0;         /* matchNode (< 300) */
	*(uint16_t *)(in + 0x00) = 0x0BF4;      /* exact inner size @ 0x1ab0a4a2c */
	*(uint16_t *)(in + 0x02) = 0x0003;      /* exact version 3 @ 0x1ab0a4a38 */
	*(int16_t *)(in + 0x04) = 2;            /* node 0 = active root, node 1 = -1 sentinel */
	*(int16_t *)(in + 0x06) = gExtendCommit ? 0 : -1; /* f37: 0 -> BKTemplateUpdated=@1 on real TA match */
	*(int16_t *)(in + 0x2E) = 500;          /* DPI divisor (must be non-zero @ 0x1ab0a4aa4) */
	/* Node 0 @ in + 0x30 (10 bytes): all 0, parent=0 (self-root) */
	/* Node 1 @ in + 0x3A (10 bytes): parent=-1 sentinel @ in + 0x40 so sub_1ab0a5298 stops at count=1 */
	*(int16_t *)(in + 0x40) = -1;
	*(uint16_t *)(in + 0xBE8) = 1;          /* largestCompNodes */
	*(int16_t *)(in + 0xBEA) = 100;         /* largestCompArea */
	*(uint16_t *)(in + 0xBEC) = 1;          /* totalNodes */
	*(int16_t *)(in + 0xBEE) = 100;         /* totalArea */
	return [NSData dataWithBytes:topo length:sizeof(topo)];
}

static void
deliver_capture(VayuBioClient *client, uint64_t cid, id ident, id details, uint64_t gen, bool extend,
    unsigned step, uint32_t finger)
{
	uint64_t pace_ms = 0;

	if (client == nil || ident == nil) {
		return;
	}
	if (extend && gExtendMode) {
		pace_ms = extend_latch() ? (uint64_t)gExtendFirstMs : (uint64_t)gExtendGapMs;
	}
	id det = details ? [details copy] : [@{} copy];
	[client retain];
	[ident retain];
	dispatch_async(gDelegateQueue, ^{
		@autoreleasepool {
			if (pace_ms != 0) {
				usleep((useconds_t)(pace_ms * 1000));
			}
			/*
			 * The check is after the pause, not before it: a capture the client cancelled while it
			 * was being paced must not arrive after the operation's own "cancelled".
			 */
			if (!client->invalidated &&
			    ((client->matchGen == gen && !client->matchCancelled) ||
			     client->matchUnlockedGen == gen)) {
				bdlog("capture %u: finger %u, cid=%llu%s", step, finger, (unsigned long long)cid,
				    extend ? " (extend)" : "");
				notify_delegate_cid(client, cid, @"statusMessage:client:",
				    [NSNumber numberWithUnsignedInt:BK_STATUS_FINGER_ON], nil);
				if (extend) {
					usleep(35 * 1000);
				}
				notify_delegate_cid(client, cid, @"matchResult:details:client:", ident, det);
				if (extend) {
					usleep(35 * 1000);
				}
				if (extend && gExtendProgress && gExtendSteps > 0) {
					notify_delegate_cid(client, cid, @"statusMessage:client:",
					    [NSNumber numberWithUnsignedInt:
					    enrol_progress_code(step, (unsigned)gExtendSteps)], nil);
				}
				notify_delegate_cid(client, cid, @"statusMessage:client:",
				    [NSNumber numberWithUnsignedInt:BK_STATUS_FINGER_OFF], nil);
			}
		}
		[det release];
		[ident release];
		[client release];
	});
}

/* ------------------------------------------------------------------ availability and identities */

static bool
store_reconcile(const struct vayu_fp_ids *ids)
{
	bool changed = false;

	pthread_mutex_lock(&gStoreLock);
	for (unsigned i = 0; i < gStore.count; ) {
		bool held = false;

		for (unsigned j = 0; j < ids->count && j < VAYU_FP_MAX_FINGERS; j++) {
			if (ids->fingers[j].finger_id == gStore.records[i].finger_id) {
				held = true;
				break;
			}
		}
		if (held) {
			i++;
			continue;
		}
		bdlog("store: finger %u is no longer in the trustlet; its record goes",
		    gStore.records[i].finger_id);
		store_forget(&gStore, gStore.records[i].finger_id);
		changed = true;
	}
	for (unsigned j = 0; j < ids->count && j < VAYU_FP_MAX_FINGERS; j++) {
		struct bio_db_record *record;

		if ((ids->fingers[j].flags & VAYU_FP_ID_ENROLLED) == 0) {
			continue;
		}
		if (store_record(&gStore, ids->fingers[j].finger_id) != NULL) {
			continue;
		}
		if (gStore.count >= BIO_DB_RECORDS) {
			break;
		}
		record = &gStore.records[gStore.count++];
		memset(record, 0, sizeof(*record));
		record->finger_id = ids->fingers[j].finger_id;
		record->flags = VAYU_FP_ID_ENROLLED;
		record->created = (uint64_t)time(NULL);
		snprintf(record->name, sizeof(record->name), "Finger %u", gStore.count);
		bdlog("store: finger %u is in the trustlet with no record here; recorded as \"%s\"",
		    record->finger_id, record->name);
		changed = true;
	}
	if (changed) {
		(void) store_save(&gStore);
	}
	pthread_mutex_unlock(&gStoreLock);
	return changed;
}

static bool
operation_running(void)
{
	bool running = false;

	@synchronized (gClients) {
		for (VayuBioClient *client in gClients) {
			if (client->matchActive || client->enrolment.active) {
				running = true;
				break;
			}
		}
	}
	return running;
}

/*
 * Availability is a fact about the hardware and the store, not a wish: the driver must have the
 * sensor ready with its trustlet's session up, and there must be at least one identity the TA
 * holds and this store still has a record of. Anything else is 0, and the client shows no Touch ID.
 */
static int
biometry_available(void)
{
	struct vayu_fp_info info;
	struct vayu_fp_ids ids;
	int available = 0;

	if (sensor_info(&gSensor, &info) != 0 || info.ready == 0) {
		if (gBioSleepFix && gBioLastReady && operation_running()) {
			return 1;
		}
		return 0;
	}
	if ((info.flags & VAYU_FP_F_TA) == 0) {
		/* the kernel brings the session up on the first call that needs it */
		sensor_warm_ta(&gSensor);
		if (sensor_info(&gSensor, &info) != 0) {
			return 0;
		}
	}
	if ((info.flags & (VAYU_FP_F_TA | VAYU_FP_F_CAPTURE)) != (VAYU_FP_F_TA | VAYU_FP_F_CAPTURE)) {
		return 0;
	}
	/*
	 * ... and, when the kernel published it, the sensor the way BiometricKit's own user space
	 * reaches it (src/inject_bio.c over AppleBiometricServices): a screen that cannot capture has
	 * nothing to offer, so "available" means both ends answer. A kernel without
	 * vayu_fp_biometrickit has no such service, and then the trustlet's own store decides -- the
	 * daemon says once, below, that the UI half is missing.
	 */
	if (boot_arg("vayu_fp_gf_real") > 0) {
		gBioLastReady = true;
		return 1;
	}
	if (bio_mesa_present()) {
		if (!operation_running() && !bio_mesa_usable()) {
			return 0;
		}
	} else if (gServiceMissingSaid == false) {
		gServiceMissingSaid = true;
		bdlog("availability: no AppleBiometricServices (the kernel needs vayu_fp_biometrickit); the "
		    "identities below are the trustlet's alone");
	}
	if (sensor_ids(&gSensor, &ids) != 0) {
		return 0;
	}
	if (!operation_running()) {
		(void) store_reconcile(&ids);
	}
	pthread_mutex_lock(&gStoreLock);
	for (unsigned i = 0; i < ids.count && i < VAYU_FP_MAX_FINGERS; i++) {
		if (ids.fingers[i].flags & VAYU_FP_ID_ENROLLED) {
			if (store_record(&gStore, ids.fingers[i].finger_id) != NULL) {
				available = 1;
				break;
			}
			bdlog("availability: the TA holds finger %u, this store has no record of it",
			    ids.fingers[i].finger_id);
		}
	}
	pthread_mutex_unlock(&gStoreLock);
	return available;
}

/* One line about every identity both sides know, into the log and into an array a client can read. */
static id
make_bk_identity(uint32_t fid, NSString *nm)
{
	Class idCls = NSClassFromString(@"BiometricKitIdentity");
	if (idCls == Nil) return nil;
	id ident = [[[idCls alloc] init] autorelease];
	if ([ident respondsToSelector:@selector(setType:)]) ((void (*)(id, SEL, int))objc_msgSend)(ident, @selector(setType:), 1);
	if ([ident respondsToSelector:@selector(setUserID:)]) ((void (*)(id, SEL, unsigned))objc_msgSend)(ident, @selector(setUserID:), 501);
	if ([ident respondsToSelector:@selector(setName:)]) ((void (*)(id, SEL, id))objc_msgSend)(ident, @selector(setName:), nm ?: @"Finger");
	if ([ident respondsToSelector:@selector(setUuid:)]) {
		unsigned char ub[16] = { 0x56, 0x41, 0x59, 0x55, 0x46, 0x50, 0x00, 0x01, 0, 0, 0, 0, 0, 0, 0, 0 };
		memcpy(ub + 12, &fid, 4);
		NSUUID *u = [[[NSUUID alloc] initWithUUIDBytes:ub] autorelease];
		((void (*)(id, SEL, id))objc_msgSend)(ident, @selector(setUuid:), u);
	}
	if ([ident respondsToSelector:@selector(setCreationTime:)]) {
		((void (*)(id, SEL, id))objc_msgSend)(ident, @selector(setCreationTime:), [NSDate date]);
	}
	return ident;
}

static NSArray *
identities_for_client(void)
{
	struct vayu_fp_ids ids;
	NSMutableArray *list = [NSMutableArray array];

	if (sensor_ids(&gSensor, &ids) != 0) {
		if (gBioSleepFix) {
			/* f38: transient wake/busy error must not tell SpringBoard 0 fingers are enrolled */
			pthread_mutex_lock(&gStoreLock);
			for (unsigned i = 0; i < gStore.count && i < BIO_DB_RECORDS; i++) {
				if (gStore.records[i].finger_id == 0) continue;
				NSString *nm = gStore.records[i].name[0] ?
				    [NSString stringWithUTF8String:gStore.records[i].name] :
				    [NSString stringWithFormat:@"Finger %u", i + 1];
				id ident = make_bk_identity(gStore.records[i].finger_id, nm);
				if (ident != nil) [list addObject:ident];
			}
			pthread_mutex_unlock(&gStoreLock);
			bdlog("identities: sensor_ids busy/wake err -> served %lu cached record(s)", (unsigned long)list.count);
		}
		return list;
	}
	if (!operation_running()) {
		(void) store_reconcile(&ids);
	}
	pthread_mutex_lock(&gStoreLock);
	Class idCls = NSClassFromString(@"BiometricKitIdentity");
	for (unsigned i = 0; i < ids.count && i < VAYU_FP_MAX_FINGERS; i++) {
		if (ids.fingers[i].finger_id == 0) {
			continue;
		}
		struct bio_db_record *record = store_record(&gStore, ids.fingers[i].finger_id);
		NSString *nm = (record != NULL && record->name[0]) ?
		    [NSString stringWithUTF8String:record->name] :
		    [NSString stringWithFormat:@"Finger %u", i + 1];
		if (idCls != Nil) {
			id ident = [[idCls alloc] init];
			if ([ident respondsToSelector:@selector(setType:)]) ((void (*)(id, SEL, int))objc_msgSend)(ident, @selector(setType:), 1);
			if ([ident respondsToSelector:@selector(setUserID:)]) ((void (*)(id, SEL, unsigned))objc_msgSend)(ident, @selector(setUserID:), 501);
			if ([ident respondsToSelector:@selector(setName:)]) ((void (*)(id, SEL, id))objc_msgSend)(ident, @selector(setName:), nm);
			if ([ident respondsToSelector:@selector(setUuid:)]) {
				unsigned char ub[16] = { 0x56, 0x41, 0x59, 0x55, 0x46, 0x50, 0x00, 0x01, 0, 0, 0, 0, 0, 0, 0, 0 };
				uint32_t fid = ids.fingers[i].finger_id;
				memcpy(ub + 12, &fid, 4);
				NSUUID *u = [[[NSUUID alloc] initWithUUIDBytes:ub] autorelease];
				((void (*)(id, SEL, id))objc_msgSend)(ident, @selector(setUuid:), u);
			}
			if ([ident respondsToSelector:@selector(setCreationTime:)]) {
				((void (*)(id, SEL, id))objc_msgSend)(ident, @selector(setCreationTime:), [NSDate date]);
			}
			[list addObject:ident];
			[ident release];
		}
	}
	pthread_mutex_unlock(&gStoreLock);
	return list;
}

/*
 * The finger number this port puts in an identity's UUID -- its last four bytes, the same place
 * -updateIdentity and -removeIdentity already read it from -- or 0 for an object that carries no
 * UUID this port wrote. A match's identity argument carries BKFilterIdentity during an extend
 * enrolment: the client saying "this operation is about that finger", which is what keeps a
 * Phase-2 capture on the finger being extended.
 */
static uint32_t
identity_finger_id(id identity)
{
	unsigned char bytes[16];
	uint32_t finger = 0;
	NSUUID *uuid;

	if (identity == nil || ![identity respondsToSelector:@selector(uuid)]) {
		return 0;
	}
	uuid = ((id (*)(id, SEL))objc_msgSend)(identity, @selector(uuid));
	if (uuid == nil || ![uuid isKindOfClass:[NSUUID class]]) {
		return 0;
	}
	[uuid getUUIDBytes:bytes];
	memcpy(&finger, bytes + 12, sizeof(finger));
	return finger;
}

static id
object_argument(NSInvocation *invocation, NSUInteger index)
{
	__unsafe_unretained id value = nil;

	[invocation getArgument:&value atIndex:index];
	return value;
}

/* An identity removed: the trustlet's slot first, its record here second -- a record of a finger
 * the TA no longer has would make the availability answer a lie. The finger is the caller's first
 * number argument; a call without one removes nothing and says so. */
static void
remove_identity(NSInvocation *invocation, NSMethodSignature *signature, NSUInteger count, int pid)
{
	for (NSUInteger i = 2; i < count; i++) {
		const char *type = [signature getArgumentTypeAtIndex:i];
		id value;

		if (type == NULL || type[0] != '@') {
			continue;
		}
		value = object_argument(invocation, i);
		uint32_t finger = 0;
		if ([value isKindOfClass:[NSNumber class]]) {
			finger = (uint32_t)[value unsignedIntValue];
		} else if (value != nil && [value respondsToSelector:@selector(uuid)]) {
			NSUUID *u = ((id (*)(id, SEL))objc_msgSend)(value, @selector(uuid));
			if (u != nil) {
				unsigned char ub[16];
				[u getUUIDBytes:ub];
				memcpy(&finger, ub + 12, 4);
			}
		} else {
			continue;
		}
		if (finger == 0) continue;
		int error = sensor_remove(&gSensor, finger);

		bdlog("remove finger %u from pid %d: %d", finger, pid, error);
		if (error == 0 || error == ENOENT) {
			pthread_mutex_lock(&gStoreLock);
			store_forget(&gStore, finger);
			(void) store_save(&gStore);
			pthread_mutex_unlock(&gStoreLock);
			announce_template_update(nil, "remove");
		}
		return;
	}
	bdlog("an identity was to be removed from pid %d, and no finger number came with it", pid);
}

static void
update_identity(NSInvocation *invocation, NSMethodSignature *signature, NSUInteger count, int pid)
{
	for (NSUInteger i = 2; i < count; i++) {
		const char *type = [signature getArgumentTypeAtIndex:i];
		id value;

		if (type == NULL || type[0] != '@' || type[1] == '?') {
			continue;
		}
		value = object_argument(invocation, i);
		if (value == nil || ![value respondsToSelector:@selector(uuid)]) {
			continue;
		}
		NSUUID *u = ((id (*)(id, SEL))objc_msgSend)(value, @selector(uuid));
		uint32_t finger = 0;
		if (u != nil) {
			unsigned char ub[16];
			[u getUUIDBytes:ub];
			memcpy(&finger, ub + 12, 4);
		}
		if (finger == 0) continue;
		NSString *nm = [value respondsToSelector:@selector(name)] ?
		    ((id (*)(id, SEL))objc_msgSend)(value, @selector(name)) : nil;
		if (nm != nil && [nm isKindOfClass:[NSString class]] && nm.length > 0) {
			pthread_mutex_lock(&gStoreLock);
			struct bio_db_record *record = store_record(&gStore, finger);
			if (record != NULL) {
				strlcpy(record->name, nm.UTF8String, sizeof(record->name));
				(void) store_save(&gStore);
				bdlog("update finger %u name -> \"%s\" from pid %d", finger, record->name, pid);
			}
			pthread_mutex_unlock(&gStoreLock);
		}
		return;
	}
}

/* ------------------------------------------------------------------ enrolment and match */

/*
 * An enrolment is the trustlet's: a start, one capture per step, and a finish that makes the TA
 * commit its template. This daemon sees the slot number and the token and nothing else -- which is
 * exactly what a biometric enrolment is worth on a device with a secure world.
 */
static void
run_enrolment(VayuBioClient *client, uint64_t targetCid)
{
	struct enrolment *enrolment = &client->enrolment;
	struct vayu_fp_enroll answer;
	uint32_t wanted;

	pthread_mutex_lock(&gEnrolLock);
	wanted = (uint32_t)gSamplesWanted;
	enrolment->active = true;
	enrolment->cancelled = false;
	enrolment->committed = false;
	enrolment->done = 0;
	enrolment->wanted = wanted;
	enrolment->finger_id = 0;
	enrolment->token_bytes = 0;
	memset(enrolment->token, 0, sizeof(enrolment->token));

	bdlog("enrolment: %u capture(s) asked for", wanted);
	if (sensor_enroll(&gSensor, VAYU_FP_ENROLL_START, 0, wanted, &answer) != 0) {
		bdlog("enrolment: the TA will not start: %d", answer.result);
		notify_delegate_cid(client, targetCid, @"enrollResult:details:client:", nil, @{});
		enrolment->active = false;
		pthread_mutex_unlock(&gEnrolLock);
		return;
	}
	enrolment->finger_id = answer.finger_id;
	for (uint32_t step = 0; step < wanted; ) {
		struct vayu_fp_enroll step_answer;
		unsigned attempt;

		for (attempt = 0; attempt < VAYU_BIO_STEP_TRIES; attempt++) {
			if (enrolment->cancelled || client->invalidated) {
				step_answer.result = -ECANCELED;
				break;
			}
			int error = sensor_enroll(&gSensor, VAYU_FP_ENROLL_STEP, enrolment->finger_id, wanted,
			    &step_answer);

			if (error == 0) {
				break;
			}
			if (error != EAGAIN || attempt == 0 || ((attempt + 1) % 5) == 0) {
				bdlog("enrolment: step %u of %u (try %u): the TA said %d (%s)", step + 1, wanted,
				    attempt + 1, step_answer.result, strerror(error));
			}
			if (enrolment->cancelled || client->invalidated) {
				break;
			}
			if (error != EAGAIN && error != ECANCELED && error != EBUSY) {
				break;
			}
			if (attempt + 1 == VAYU_BIO_STEP_TRIES) {
				break;
			}
			usleep(50 * 1000);
		}
		if (step_answer.result == -ECANCELED && !enrolment->cancelled && !client->invalidated) {
			bdlog("enrolment: step %u of %u interrupted by another cancel; retrying", step + 1, wanted);
			usleep(200 * 1000);
			continue;
		}
		if (step_answer.result != 0) {
			bdlog("enrolment: step %u of %u was not taken; the enrolment is given up", step + 1,
			    wanted);
			notify_delegate_cid(client, targetCid, @"enrollResult:details:client:", nil, @{});
			(void) sensor_enroll(&gSensor, VAYU_FP_ENROLL_ABORT, enrolment->finger_id, 0, &answer);
			enrolment->active = false;
			pthread_mutex_unlock(&gEnrolLock);
			return;
		}
		if (step_answer.finger_id != 0) enrolment->finger_id = step_answer.finger_id;
		if (step_answer.samples_wanted > 0 && step_answer.samples_wanted <= 32) {
			wanted = step_answer.samples_wanted;
			enrolment->wanted = wanted;
		}
		enrolment->done++;
		bdlog("enrolment: step %u of %u taken (%u by the TA's count, fid=%u)", step + 1, wanted,
		    step_answer.samples_done, enrolment->finger_id);
		notify_delegate_cid(client, targetCid, @"statusMessage:client:", [NSNumber numberWithUnsignedInt:BK_STATUS_FINGER_ON], nil);
		{
			/* The progress code the curves view is fed with, from the one formula enrol_progress_code()
			 * states (100..355 for none..all of the captures). */
			uint32_t prog_msg = enrol_progress_code(enrolment->done, wanted);

			notify_delegate_cid(client, targetCid, @"statusMessage:client:", [NSNumber numberWithUnsignedInt:prog_msg], nil);
		}
		notify_delegate_cid(client, targetCid, @"statusMessage:client:", [NSNumber numberWithUnsignedInt:BK_STATUS_FINGER_OFF], nil);
		step++;
		if (step_answer.samples_wanted > 0 && step_answer.samples_done >= step_answer.samples_wanted) {
			break;
		}
	}
	if (enrolment->done < wanted) {
		bdlog("enrolment: %u of %u captures taken; nothing is committed", enrolment->done, wanted);
		(void) sensor_enroll(&gSensor, VAYU_FP_ENROLL_ABORT, enrolment->finger_id, 0, &answer);
		enrolment->active = false;
		pthread_mutex_unlock(&gEnrolLock);
		return;
	}
	if (sensor_enroll(&gSensor, VAYU_FP_ENROLL_FINISH, enrolment->finger_id, wanted, &answer) != 0) {
		bdlog("enrolment: the TA will not commit: %d", answer.result);
		notify_delegate_cid(client, targetCid, @"enrollResult:details:client:", nil, @{});
		/* a refused commit can still have left the captures in the TA's hands */
		(void) sensor_enroll(&gSensor, VAYU_FP_ENROLL_ABORT, enrolment->finger_id, 0, &answer);
		enrolment->active = false;
		pthread_mutex_unlock(&gEnrolLock);
		return;
	}
	enrolment->finger_id = answer.finger_id;
	enrolment->committed = true;
	enrolment->token_bytes = VAYU_FP_TOKEN_BYTES;
	memcpy(enrolment->token, answer.token, VAYU_FP_TOKEN_BYTES);
	bdlog("enrolment: the TA committed finger %u; saving record and notifying delegate",
	    enrolment->finger_id);
	{
		NSString *fname = nil;
		pthread_mutex_lock(&gStoreLock);
		struct bio_db_record *rec = store_record(&gStore, enrolment->finger_id);
		if (rec == NULL && gStore.count < BIO_DB_RECORDS) {
			rec = &gStore.records[gStore.count++];
			memset(rec, 0, sizeof(*rec));
		}
		if (rec != NULL) {
			struct timeval now;
			rec->finger_id = enrolment->finger_id;
			rec->flags = VAYU_FP_ID_ENROLLED;
			gettimeofday(&now, NULL);
			rec->created = (uint64_t)now.tv_sec;
			snprintf(rec->name, sizeof(rec->name), "Finger %u", gStore.count);
			rec->token_bytes = enrolment->token_bytes;
			memcpy(rec->token, enrolment->token, sizeof(rec->token));
			(void) store_save(&gStore);
			fname = [NSString stringWithUTF8String:rec->name];
		}
		pthread_mutex_unlock(&gStoreLock);
		if (fname == nil) fname = [NSString stringWithFormat:@"Finger %u", gStore.count + 1];
		id ident = make_bk_identity(enrolment->finger_id, fname);
		enrolment->active = false;
		notify_delegate_cid(client, targetCid, @"enrollResult:details:client:", ident, @{});
		announce_template_update(ident, "enroll");
	}
	pthread_mutex_unlock(&gEnrolLock);
}

/* The record of a committed identity: the part a trustlet has no business knowing. */
static int
store_committed(VayuBioClient *client)
{
	struct enrolment *enrolment = &client->enrolment;
	struct bio_db_record *record;
	struct timeval now;
	int error = 0;

	if (!enrolment->committed) {
		bdlog("enrolment: completeEnrollment without a committed identity");
		return ENOENT;
	}
	pthread_mutex_lock(&gStoreLock);
	record = store_record(&gStore, enrolment->finger_id);
	if (record != NULL) {
		pthread_mutex_unlock(&gStoreLock);
		return 0;
	}
	if (gStore.count >= BIO_DB_RECORDS) {
		pthread_mutex_unlock(&gStoreLock);
		bdlog("store: %u records already; finger %u not recorded", BIO_DB_RECORDS,
		    enrolment->finger_id);
		return ENOSPC;
	}
	record = &gStore.records[gStore.count++];
	memset(record, 0, sizeof(*record));
	record->finger_id = enrolment->finger_id;
	record->flags = VAYU_FP_ID_ENROLLED;
	gettimeofday(&now, NULL);
	record->created = (uint64_t)now.tv_sec;
	snprintf(record->name, sizeof(record->name), "Finger %u", gStore.count);
	record->token_bytes = enrolment->token_bytes;
	memcpy(record->token, enrolment->token, sizeof(record->token));
	error = store_save(&gStore) == 0 ? 0 : EIO;
	pthread_mutex_unlock(&gStoreLock);
	if (error == 0) {
		enrolment->active = false;
	}
	return error;
}

/*
 * A match is the trustlet's answer, never this daemon's arithmetic: VAYU_FP_IOC_BIO_AUTH waits for the
 * finger and returns the slot the TA recognised, or EAGAIN when none came, or ENOENT when the TA
 * holds nothing. There is no threshold here and no comparison of bytes: what a finger is belongs to
 * the secure world.
 */
static void
cancel_all_active_matches(void)
{
	bool any = false;
	@synchronized (gClients) {
		for (VayuBioClient *c in gClients) {
			if (c->matchActive) {
				/*
				 * One sensor, so a new match or enrolment does end whatever match was
				 * running.  Which client lost its operation is the one fact that makes the
				 * f15y "match asked by pid 21 ... cancel from pid 21" churn readable, so it
				 * is said here instead of being inferred from the absence of a result.
				 */
				bdlog("match: cancelling cid=%llu (pid %d) for a new operation",
				    (unsigned long long)c->matchClientId, c->connection.processIdentifier);
				c->matchCancelled = true;
				c->matchGen++;
				c->matchActive = false;   /* the operation is over; run_match only unwinds now */
				any = true;
			}
		}
	}
	if (any) {
		sensor_cancel(&gSensor);
	}
}

static void
run_match(VayuBioClient *client, uint64_t targetCid, bool continuous, bool stopOnSuccess, bool extendEnroll,
    bool matchForUnlock, NSData *credentialSet, uint64_t myGen, uint32_t filterFinger)
{
	struct vayu_fp_auth answer;
	unsigned faults = 0;
	unsigned extendStep = 0;
	bool delivered = false;

	if (client->matchGen != myGen || client->invalidated) {
		bdlog("match: skipped stale queued match (cid=%llu)", (unsigned long long)targetCid);
		if (client->invalidated && client->matchGen == myGen) {
			client->matchActive = false;
		}
		return;
	}
	/*
	 * matchActive was set, and matchCancelled cleared, by the selector that queued this call, on
	 * the connection's own thread. Neither is touched again here: clearing the cancel flag at this
	 * point would erase a cancel that arrived while the call was still behind the enrolment queue,
	 * and the operation would then run to the end of its five-second capture with nobody listening.
	 */
	bdlog("match: started (cid=%llu continuous=%d extend=%d gen=%llu)", (unsigned long long)targetCid,
	    continuous ? 1 : 0, extendEnroll ? 1 : 0, (unsigned long long)myGen);
	/*
	 * An extend enrolment begins where the enrolment's last step left the part: the trustlet's
	 * session may still be armed and the interrupt line latched by that touch. Closing the session
	 * once here is what makes the first capture of the phase a touch of its own. This is the
	 * trustlet's own CANCEL -- one synchronous call, so nothing has to be slept away afterwards.
	 */
	if (extendEnroll) {
		sensor_cancel(&gSensor);
	}
	while (client->matchGen == myGen && !client->matchCancelled && !client->invalidated) {
		memset(&answer, 0, sizeof(answer));
		int error = sensor_auth(&gSensor, (uint32_t)gStepWaitMs, &answer);
		if (client->matchGen != myGen || client->matchCancelled || client->invalidated) {
			bdlog("match: cancelled (cid=%llu)", (unsigned long long)targetCid);
			break;
		}
		/*
		 * sensor_auth() returns -answer.result as errno (e.g. ENOENT=2 for -ENOENT, ECANCELED=89
		 * for -ECANCELED), so checking `error == 0 && answer.result == -ENOENT` was unreachable and
		 * broke Phase 2 on the first outer-edge non-match (ta_rc=1064). Check answer.result directly.
		 */
		if (answer.result == 0 && answer.finger_id != 0) {
			NSString *matchedName = nil;
			pthread_mutex_lock(&gStoreLock);
			struct bio_db_record *record = store_record(&gStore, answer.finger_id);
			if (record != NULL && record->name[0]) {
				matchedName = [NSString stringWithUTF8String:record->name];
				bdlog("match: finger %u (%s) REAL MATCH! (cid=%llu continuous=%d)",
				    answer.finger_id, record->name, (unsigned long long)targetCid, continuous ? 1 : 0);
			} else {
				matchedName = [NSString stringWithFormat:@"Finger %u", answer.finger_id];
				bdlog("match: the TA matched finger %u (cid=%llu continuous=%d)",
				    answer.finger_id, (unsigned long long)targetCid, continuous ? 1 : 0);
			}
			pthread_mutex_unlock(&gStoreLock);
			NSDictionary *details = @{};
			BOOL unlocked = NO;
			if (extendEnroll) {
				NSData *topoData = make_extend_topology_data();
				if (topoData != nil) {
					details = @{ @"BKMatchDetailTopologyData": topoData };
				}
			} else {
				/*
				 * f15x: Real Goodix TA match is ALWAYS delivered truthfully with BKMatchDetailUnlocked
				 * and BKMatchDetailLockoutState (20F66 -[BKMatchResultInfo initWithServerIdentity:details:device:]
				 * @ 0x1ab0b468c). If AppleKeyStore refuses (e.g. passcode required after reboot), SpringBoard
				 * sees identity + unlocked=NO + lockout=0 and shows "Your passcode is required to enable Touch ID"
				 * instead of swallowing the touch.
				 *
				 * f16: the keybag is unlocked only for a match that is still the client's
				 * operation.  SpringBoard cancels the lock-screen match on every screen-off
				 * ("cancel from pid 21"), and a cancel that landed while the trustlet was
				 * answering used to unlock the keybag while deliver_capture() dropped the result
				 * on its generation check: the device was unlocked and the lock screen stayed.
				 * A dead operation unlocks nothing.
				 *
				 * BKMatchDetailResult 0 is "the trustlet matched this finger": the key the later
				 * BiometricKit builds read the outcome from, and it costs nothing to state it
				 * next to the f15x key.
				 *
				 * BKMatchDetailCredentialAdded is 0, always: nothing is added to any keybag here.
				 * f15x echoed the caller's own BKOptionCredentialSet back as
				 * BKMatchDetailCredentialSet and claimed a credential had been added whenever the
				 * unlock succeeded -- a claim this port cannot make, because nothing is added.
				 */
				bool current = false;
				kern_return_t ukr = KERN_SUCCESS;

				@synchronized (gClients) {
					current = client->matchGen == myGen && !client->matchCancelled &&
					    !client->invalidated;
					if (matchForUnlock && current) {
						ukr = aks_bio_unlock();
						if (ukr == KERN_SUCCESS) {
							client->matchUnlockedGen = myGen;
						}
					}
				}

				unlocked = (matchForUnlock && current && ukr == KERN_SUCCESS);
				if (unlocked) {
					bdlog("match: finger %u bio unlock OK (AppleKeyStore unlocked)", answer.finger_id);
				} else if (matchForUnlock && current) {
					bdlog("match: finger %u matched in TA, AppleKeyStore refused bio unlock (0x%x); delivering unlocked=0",
					    answer.finger_id, ukr);
				} else if (matchForUnlock) {
					bdlog("match: finger %u matched in TA after the operation was cancelled; "
					    "no unlock, delivering unlocked=0", answer.finger_id);
				}
				/*
				 * B03: 20F66 -[BKMatchOperation matchResultInfoWithServerIdentity:details:] reads
				 * Unlocked, CredentialAdded, LockoutState. Restore truthful CredentialAdded=@(unlocked).
				 */
				/* f23: 20F66 BKMatchOperation requires CredentialAdded=@(unlocked) + Unlocked=@(unlocked) */
				/* f41-03: match BKMatchDetailLockoutState */
				long long matchLockoutWire = aks_bio_lockout_wire_state();
				if (credentialSet != nil) {
					details = @{
					    @"BKMatchDetailUnlocked": @(unlocked),
					    @"BKMatchDetailCredentialSet": credentialSet,
					    @"BKMatchDetailCredentialAdded": @(unlocked),
					    @"BKMatchDetailLockoutState": @(matchLockoutWire),
					    @"BKMatchDetailResult": @0,
					};
				} else {
					details = @{
					    @"BKMatchDetailUnlocked": @(unlocked),
					    @"BKMatchDetailCredentialAdded": @(unlocked),
					    @"BKMatchDetailLockoutState": @(matchLockoutWire),
					    @"BKMatchDetailResult": @0,
					};
				}
			}
			if (extendEnroll && filterFinger != 0 && answer.finger_id != filterFinger) {
				bdlog("extend: the touch matched finger %u, the operation extends finger %u: not a "
				    "capture of this phase (cid=%llu)", answer.finger_id, filterFinger,
				    (unsigned long long)targetCid);
			} else {
				@autoreleasepool {
					id ident = make_bk_identity(answer.finger_id, matchedName);
					extendStep++;
					delivered = true;
					deliver_capture(client, targetCid, ident, details, myGen, extendEnroll,
					    extendStep, answer.finger_id);
				}
			}
			faults = 0;
			/*
			 * f15x: -[_SBUIBiometricKitInterface createMatchOperationsWithMode:] (20F66 0x1a33b14c4)
			 * only sends setStopOnSuccess:1 to BKMatchPearlOperation (nil on Touch ID), so stop on
			 * first real delivered lock-screen match when !extendEnroll.
			 */
			if ((!extendEnroll && (stopOnSuccess || delivered)) || !continuous) {
				break;
			}
			/*
			 * One capture per touch. The trustlet's authentication for the touch that just matched is
			 * closed here with its own CANCEL -- the way a client ends an operation -- so the next
			 * capture starts from a low interrupt line. Goodix latches that line until it is cleared:
			 * a second AUTH without this answers for the same touch again, and Phase 2 would count a
			 * capture the finger never made. The sleep is the client's pacing, not the trustlet's.
			 */
			sensor_cancel(&gSensor);
			if (gExtendMode && extendEnroll) {
				usleep(60 * 1000);
			} else {
				usleep(450 * 1000);
			}
			continue;
		}
		/* F43-11: classify sensor/TA auth result; NEVER turn fatal errno into phantom NO_MATCH */
		enum vayu_fp_f43_auth_action auth_act = vayu_fp_f43_classify_auth_rc(answer.result);
		if (auth_act == VAYU_FP_F43_AUTH_FATAL) {
			bdlog("match: fatal sensor/TA err rc=%d (NOT a finger mismatch); aborting match (cid=%llu)",
			    answer.result, (unsigned long long)targetCid);
			break;
		}
		if (!extendEnroll && auth_act == VAYU_FP_F43_AUTH_TRANSIENT) {
			if (vayu_fp_f43_should_silent_retry(auth_act, extendEnroll, gBioSleepFix, faults)) {
				faults++;
				bdlog("match: transient wake/quality err rc=%d -> silent retry %u/4 (cid=%llu)",
				    answer.result, faults, (unsigned long long)targetCid);
				usleep(60 * 1000);
				continue;
			}
			bdlog("match: capture quality err rc=%d -> retryable non-match (cid=%llu continuous=%d)",
			    answer.result, (unsigned long long)targetCid, continuous ? 1 : 0);
			answer.result = -ENOENT;
		}
		if (extendEnroll && auth_act == VAYU_FP_F43_AUTH_TRANSIENT) {
			bdlog("extend: capture rejected by TA rc=%d (edge/low coverage/duplicate; cid=%llu)",
			    answer.result, (unsigned long long)targetCid);
			if (!(gExtendMode && gExtendQuiet)) {
				notify_delegate_cid(client, targetCid, @"statusMessage:client:", [NSNumber numberWithUnsignedInt:BK_STATUS_FINGER_ON], nil);
				usleep((extendStep == 0 ? 450 : 80) * 1000);
				notify_delegate_cid(client, targetCid, @"matchResult:details:client:", nil, @{});
				usleep(80 * 1000);
				notify_delegate_cid(client, targetCid, @"statusMessage:client:", [NSNumber numberWithUnsignedInt:BK_STATUS_FINGER_OFF], nil);
			}
			faults = 0;
			usleep(40 * 1000);
			continue;
		}
		if (answer.result == -ENOENT) {
			bdlog("match: wrong finger / edge touched (no match, cid=%llu continuous=%d extend=%d)",
			    (unsigned long long)targetCid, continuous ? 1 : 0, extendEnroll ? 1 : 0);
			if (!(gExtendMode && extendEnroll && gExtendQuiet)) {
				notify_delegate_cid(client, targetCid, @"statusMessage:client:", [NSNumber numberWithUnsignedInt:BK_STATUS_FINGER_ON], nil);
				if (extendEnroll) {
					usleep((extendStep == 0 ? 450 : 80) * 1000);
				}
				/* f41-03: nomatch BKMatchDetailLockoutState */
				NSDictionary *noMatchDetails = bio_unlock_f41_enabled() ? @{
				    @"BKMatchDetailLockoutState": @(aks_bio_lockout_wire_state()),
				    @"BKMatchDetailUnlocked": @NO,
				    @"BKMatchDetailCredentialAdded": @NO,
				} : @{};
				notify_delegate_cid(client, targetCid, @"matchResult:details:client:", nil, noMatchDetails);
				if (extendEnroll) {
					usleep(80 * 1000);
				}
				notify_delegate_cid(client, targetCid, @"statusMessage:client:", [NSNumber numberWithUnsignedInt:BK_STATUS_FINGER_OFF], nil);
			}
			faults = 0;
			if (!continuous) {
				break;
			}
			if (!(gExtendMode && extendEnroll)) {
				usleep(450 * 1000);
			} else {
				usleep(40 * 1000);
			}
			continue;
		}
		if (answer.result == -EAGAIN || error == EAGAIN) {
			continue;
		}
		if (answer.result == -ECANCELED || error == ECANCELED) {
			if (client->matchGen != myGen || client->matchCancelled || client->invalidated) {
				bdlog("match: cancelled in kernel (cid=%llu)", (unsigned long long)targetCid);
				break;
			}
			bdlog("match: stray kernel cancel while still active; retrying");
			usleep(120 * 1000);
			continue;
		}
		bdlog("match: scanner failed err=%d res=%d (cid=%llu continuous=%d)", error, answer.result,
		    (unsigned long long)targetCid, continuous ? 1 : 0);
		if (faults++ < 2) {
			sensor_close(&gSensor);
			if (sensor_ensure_open(&gSensor)) {
				usleep(200 * 1000);
				continue;
			}
		}
		notify_delegate_cid(client, targetCid, @"matchResult:details:client:", nil, @{});
		break;
	}
	if (client->matchGen == myGen) {
		client->matchActive = false;
		if (!delivered && !client->matchCancelled && !client->invalidated) {
			VayuBioClient *cRet = [client retain];
			dispatch_async(gDelegateQueue, ^{
				notify_delegate_cid(cRet, targetCid, @"statusMessage:client:",
				    [NSNumber numberWithUnsignedInt:BK_STATUS_CANCELLED], nil);
				[cRet release];
			});
		}
	}
	if (extendEnroll) {
		bdlog("extend: the operation ended after %u capture(s), cid=%llu%s", extendStep,
		    (unsigned long long)targetCid,
		    (client->matchCancelled || client->matchGen != myGen) ? " (cancelled by the client)" : "");
	}
}

/* ------------------------------------------------------------------ the server object */

@interface VayuBioServer : NSObject {
@public
	NSXPCConnection *connection;
}
@end

@implementation VayuBioServer

- (BOOL)respondsToSelector:(SEL)selector
{
	return gMethodTypes[NSStringFromSelector(selector)] != nil || [super respondsToSelector:selector];
}

- (NSMethodSignature *)methodSignatureForSelector:(SEL)selector
{
	NSString *types = gMethodTypes[NSStringFromSelector(selector)];

	if (types != nil) {
		return [NSMethodSignature signatureWithObjCTypes:types.UTF8String];
	}
	return [super methodSignatureForSelector:selector];
}

- (void)forwardInvocation:(NSInvocation *)invocation
{
	NSString *selector = NSStringFromSelector([invocation selector]);
	NSMethodSignature *signature = [invocation methodSignature];
	NSUInteger count = [signature numberOfArguments];
	__unsafe_unretained id reply = nil;
	VayuBioClient *client = nil;
	id result = nil;
	long scalar = 0;
	BOOL valid = NO;
	int pid = connection.processIdentifier;

	@autoreleasepool {
		client = client_for_connection(connection);
		for (NSUInteger i = 2; i < count; i++) {
			const char *type = [signature getArgumentTypeAtIndex:i];

			if (type != NULL && type[0] == '@' && type[1] == '?') {
				__unsafe_unretained id block = nil;

				[invocation getArgument:&block atIndex:i];
				reply = block;
				continue;
			}
		}
		if (client == nil) {
			/* every connection is recorded when it is accepted; without the record there is nowhere
			 * to remember the handle or the enrolment, so the call is answered and said. */
			bdlog("%s from an unknown connection (pid %d): answered nil", selector.UTF8String, pid);
			send_reply(reply, nil, NO, 0);
			return;
		}
		uint64_t callCid = 0;
		for (NSUInteger i = 2; i < count; i++) {
			const char *type = [signature getArgumentTypeAtIndex:i];

			if (type != NULL && type[0] == '@' && type[1] == '?' && reply != nil) {
				continue;
			}
			if (type != NULL && (type[0] == 'Q' || type[0] == 'q')) {
				uint64_t cid = 0;
				[invocation getArgument:&cid atIndex:i];
				if (cid != 0) {
					callCid = cid;
					client->clientId = cid;
				}
			} else if (type != NULL && type[0] == '@' && [selector hasPrefix:@"connect"]) {
				id value = object_argument(invocation, i);
				if (value != nil) {
					[client->clientHandle release];
					client->clientHandle = [value retain];
				}
			}
		}
		@try {
			if ([selector isEqualToString:@"connect:client:replyBlock:"]) {
				bdlog("connect from pid %d: %s", pid,
				    biometry_available() ? "the scanner can read a finger" :
				    "no usable scanner yet (vayu_bio / vayu_fp_real / vayu_fp_biometrickit, and an "
				    "identity)");
				send_reply(reply, nil, NO, 0);
				return;
			}
			/* f41-03: availability + lockout + isXARTAvailable */
			if ([selector hasPrefix:@"getBiometryAvailability"]) {
				long long avail = biometry_available();
				if (bio_unlock_f41_enabled() && avail == 0) {
					avail = 2; /* 20F66 BKDevice rejects 0; valid enum values are 1, 2, 3 */
				}
				bdlog("availability for pid %d (client=%llu): err=0 avail=%lld", pid,
				    (unsigned long long)client->clientId, avail);
				send_reply_iq(reply, 0, avail);
				return;
			} else if ([selector hasPrefix:@"getBioLockoutState"]) {
				long long lstate = aks_bio_lockout_wire_state();
				bdlog("lockout state for pid %d: err=0 state=0x%llx", pid, (unsigned long long)lstate);
				send_reply_iq(reply, 0, lstate);
				return;
			} else if ([selector hasPrefix:@"getMaxIdentityCount"]) {
				bdlog("max identity count for pid %d: 5", pid);
				send_reply(reply, nil, NO, 5);
				return;
			} else if ([selector hasPrefix:@"isXARTAvailable"]) {
				long xart = bio_unlock_f41_enabled() ? (biometry_available() ? 1 : 0) : 0;
				bdlog("%s for pid %d: %ld", selector.UTF8String, pid, xart);
				send_reply(reply, nil, NO, xart);
				return;
			} else if (
			    [selector hasPrefix:@"getSensorCalibrationStatus"] ||
			    [selector hasPrefix:@"registerDelegate"] ||
			    [selector hasPrefix:@"enableBackgroundFdet"] ||
			    [selector hasPrefix:@"notifyAppIsBackground"] ||
			    [selector hasPrefix:@"notifyAppIsInactive"] ||
			    [selector hasPrefix:@"logEventOrCode"] ||
			    [selector hasPrefix:@"disconnect:"]) {
				/* f15x: 20F66 -[BiometricKitXPCClient enableBackgroundFdet:] (0x1ab095d98) treats 0 as success. */
				bdlog("%s for pid %d: 0", selector.UTF8String, pid);
				send_reply(reply, nil, NO, 0);
				return;
			} else if ([selector hasPrefix:@"getSensorInfo"]) {
				/*
				 * BiometricKit's sensor-info class and its setters are in the 16.5 dyld cache, not
				 * in this tree: an object made here would be an object its clients cannot read, so
				 * the answer is nil and the log says why.
				 */
				bdlog("sensor info asked by pid %d: answered nil (no BiometricKit sensor-info class "
				    "in this tree)", pid);
			} else if ([selector hasPrefix:@"enroll:"] || [selector isEqualToString:@"enroll"]) {
				uint64_t ecid = callCid != 0 ? callCid : client->clientId;
				cancel_all_active_matches();
				client->enrolClientId = ecid;
				dispatch_async(gEnrolQueue, ^{
					run_enrolment(client, ecid);
				});
				bdlog("enrolment asked by pid %d (cid=%llu): started", pid, (unsigned long long)ecid);
			} else if ([selector hasPrefix:@"completeEnrollment"]) {
				(void) store_committed(client);
				scalar = 0;
				bdlog("completeEnrollment from pid %d: ok (0)", pid);
			} else if ([selector hasPrefix:@"enrollContinue"]) {
				scalar = 0;
				bdlog("enrollContinue from pid %d: ok (0)", pid);
			} else if ([selector hasPrefix:@"enableMatchAutoRetry"]) {
				BOOL ar = NO;
				if (count > 2) {
					const char *t = [signature getArgumentTypeAtIndex:2];
					if (t && (t[0] == 'B' || t[0] == 'c')) {
						[invocation getArgument:&ar atIndex:2];
					} else if (t && (t[0] == 'i' || t[0] == 'I')) {
						int iv = 0; [invocation getArgument:&iv atIndex:2]; ar = (iv != 0);
					}
				}
				client->matchAutoRetry = (ar != NO);
				scalar = 0;
				bdlog("enableMatchAutoRetry(%d) from pid %d", ar ? 1 : 0, pid);
			} else if ([selector hasPrefix:@"startNewMatchAttempt"]) {
				uint64_t mcid = callCid != 0 ? callCid : client->matchClientId;
				bool ext = client->lastMatchExtend;
				bool stop = client->lastMatchStopOnSuccess;
				bool forUnlock = client->lastMatchForUnlock;
				bool cont = ext || client->matchAutoRetry;
				NSData *cred = [client->lastMatchCredSet retain];
				if (!client->matchActive && mcid != 0) {
					uint64_t myGen = ++client->matchGen;
					/* f41-03: reset matchUnlockedGen on startNewMatchAttempt */
					if (bio_unlock_f41_enabled()) {
						client->matchUnlockedGen = 0;
					}
					client->matchCancelled = false;
					client->matchClientId = mcid;
					client->matchActive = true;     /* from here on, a cancel finds the operation */
					dispatch_async(gEnrolQueue, ^{
						run_match(client, mcid, cont, stop, ext, forUnlock, cred, myGen, client->lastMatchFilter);
						[cred release];
					});
				} else {
					[cred release];
				}
				scalar = 0;
				bdlog("startNewMatchAttempt from pid %d (cid=%llu cont=%d extend=%d)", pid,
				    (unsigned long long)mcid, cont ? 1 : 0, ext ? 1 : 0);
			} else if ([selector hasPrefix:@"match:"]) {
				/*
				 * The two options of BiometricKit -match:withOptions: that decide how long the
				 * operation lives: BKOptionMatchForExtendEnrollment ("this match fills out the
				 * template of an identity that already exists") and BKOptionMatchStopOnSuccess
				 * ("one match, then the operation is over"). BKExtendEnrollTouchIDOperation sends
				 * the first from its own optionsDictionaryWithError:; the second is what a client
				 * that asked for a single unlock expects and what this daemon used to ignore.
				 */
				bool extendEnroll = false;
				bool stopOnSuccess = false;
				/*
				 * vayu_bio_unlock=1 (default 0 keeps the f15y rule): unlock the keybag only for a
				 * match the caller asked to be an unlock -- an explicit BKOptionMatchForUnlock, or
				 * the BKOptionCredentialSet that only the unlock path supplies.  The f15x default
				 * was "yes", so a plain match:withOptions: from any client that can reach
				 * com.apple.biometrickitd unlocked the device keybag on a real finger: the kext can
				 * only check uid 0 and this daemon is root, so an application's LocalAuthentication
				 * check would have unlocked the phone.  The trustlet's answer is still the only
				 * thing that can produce a match; this only decides whether that match reaches the
				 * keybag.
				 */
				bool explicitUnlock = boot_arg("vayu_bio_unlock") > 0;
				bool strictUnlock = boot_arg("vayu_bio_unlock_strict") > 0;
				bool askedForUnlock = false;
				bool matchForUnlock = !explicitUnlock;
				NSData *credSet = nil;
				uint32_t filterFinger = 0;
				for (NSUInteger ai = 2; ai < count; ai++) {
					const char *t = [signature getArgumentTypeAtIndex:ai];
					if (t && t[0] == '@' && t[1] != '?') {
						id obj = object_argument(invocation, ai);
						if ([obj isKindOfClass:[NSDictionary class]]) {
							NSDictionary *d = (NSDictionary *)obj;
							id v = d[@"BKOptionMatchForExtendEnrollment"];
							if (v != nil && [v respondsToSelector:@selector(boolValue)] && [v boolValue]) {
								extendEnroll = true;
							}
							v = d[@"BKOptionMatchStopOnSuccess"];
							if (v != nil && [v respondsToSelector:@selector(boolValue)] && [v boolValue]) {
								stopOnSuccess = true;
							}
							v = d[@"BKOptionMatchForUnlock"];
							if (v != nil && [v respondsToSelector:@selector(boolValue)]) {
								askedForUnlock = ([v boolValue] != NO);
								if (!explicitUnlock) {
									matchForUnlock = askedForUnlock;
								}
							}
							v = d[@"BKOptionMatchForCredentialSet"];
							if (v != nil && [v respondsToSelector:@selector(boolValue)] && [v boolValue]) {
								askedForUnlock = true;
							}
							v = d[@"BKOptionCredentialSet"];
							if (v == nil || ![v isKindOfClass:[NSData class]]) {
								v = d[@"BKOptionAuthWithCredentialSet"];
							}
							if (v == nil || ![v isKindOfClass:[NSData class]]) {
								v = d[@"BKOptionMatchCredentialSetForExtendEnrollment"];
							}
							if (v != nil && [v isKindOfClass:[NSData class]]) {
								credSet = (NSData *)v;
							}
							v = d[@"BKFilterIdentity"];
							if (v != nil && filterFinger == 0) {
								filterFinger = identity_finger_id(v);
							}
							v = d[@"BKFilterUUID"];
							if (v != nil && filterFinger == 0 && [v isKindOfClass:[NSUUID class]]) {
								unsigned char ub[16];
								[(NSUUID *)v getUUIDBytes:ub];
								if (memcmp(ub, "VAYUFP\0\1", 8) == 0) {
									memcpy(&filterFinger, ub + 12, sizeof(filterFinger));
								}
							}
						}
					}
				}
				if (explicitUnlock) {
					matchForUnlock = !extendEnroll &&
					    (strictUnlock ? (askedForUnlock || credSet != nil) : true);
				} else if (extendEnroll) {
					matchForUnlock = false;
				}
				cancel_all_active_matches();
				uint64_t mcid = callCid != 0 ? callCid : client->clientId;
				bool cont = extendEnroll || client->matchAutoRetry;
				uint64_t myGen = ++client->matchGen;
				/* f41-03: reset matchUnlockedGen on match */
				if (bio_unlock_f41_enabled()) {
					client->matchUnlockedGen = 0;
				}
				client->matchCancelled = false;
				client->matchClientId = mcid;
				client->lastMatchExtend = extendEnroll;
				client->lastMatchStopOnSuccess = stopOnSuccess;
				client->lastMatchForUnlock = matchForUnlock;
				[client->lastMatchCredSet release];
				client->lastMatchCredSet = [credSet retain];
				client->lastMatchFilter = filterFinger;
				client->matchActive = true;     /* from here on, a cancel finds the operation */
				if (extendEnroll) {
					extend_begin();
				}
				NSData *credCopy = [credSet retain];
				dispatch_async(gEnrolQueue, ^{
					run_match(client, mcid, cont, stopOnSuccess, extendEnroll, matchForUnlock, credCopy, myGen, filterFinger);
					[credCopy release];
				});
				bdlog("match asked by pid %d (cid=%llu): started (extend=%d autoRetry=%d "
				    "stopOnSuccess=%d filter=%u cont=%d gen=%llu)",
				    pid, (unsigned long long)mcid, extendEnroll ? 1 : 0, client->matchAutoRetry ? 1 : 0,
				    stopOnSuccess ? 1 : 0, filterFinger, cont ? 1 : 0, (unsigned long long)myGen);
			} else if ([selector rangeOfString:@"ancel"].location != NSNotFound) {
				bool cancelEnrol = client->enrolment.active && (callCid == 0 || callCid == client->enrolClientId);
				bool cancelMatch = client->matchActive && (callCid == 0 || callCid == client->matchClientId);
				if (cancelEnrol) client->enrolment.cancelled = true;
				if (cancelMatch) {
					@synchronized (gClients) {
						if (client->matchUnlockedGen != client->matchGen) {
							client->matchCancelled = true;
							client->matchGen++;
							client->matchActive = false;
						} else {
							/* f41-03: cancel clears stale matchActive after unlock */
							if (bio_unlock_f41_enabled()) {
								client->matchActive = false;
								client->matchUnlockedGen = 0;
							}
							cancelMatch = false;
						}
					}
				}
				if (cancelEnrol || cancelMatch) {
					sensor_cancel(&gSensor);
				}
				bdlog("cancel from pid %d (cid=%llu enrol_cid=%llu[%d] match_cid=%llu[%d])",
				    pid, (unsigned long long)callCid,
				    (unsigned long long)client->enrolClientId, cancelEnrol ? 1 : 0,
				    (unsigned long long)client->matchClientId, cancelMatch ? 1 : 0);
				send_reply(reply, nil, NO, 0);
				if (callCid != 0) {
					/*
					 * BK_STATUS_CANCELLED on the delegate's own queue: that queue is serial and FIFO,
					 * so a capture already queued is delivered before the cancellation and the client
					 * never sees a result after the operation is over. -[BKOperation
					 * statusMessage:client:] turns it into operationEndsWithReason:, which is how
					 * Phase 2 of the enrolment screen finishes. (The 15 ms sleep this replaces was a
					 * guess at that ordering, and it raced the capture queue instead of joining it.)
					 */
					VayuBioClient *cRet = [client retain];
					uint64_t ncid = callCid;
					dispatch_async(gDelegateQueue, ^{
						notify_delegate_cid(cRet, ncid, @"statusMessage:client:",
						    [NSNumber numberWithUnsignedInt:BK_STATUS_CANCELLED], nil);
						[cRet release];
					});
				}
				return;
			} else if ([selector hasPrefix:@"updateIdentity"]) {
				update_identity(invocation, signature, count, pid);
				scalar = 0;
				bdlog("%s for pid %d: 0", selector.UTF8String, pid);
			} else if ([selector hasPrefix:@"removeIdentity"] ||
			    (([selector rangeOfString:@"emove"].location != NSNotFound ||
			      [selector rangeOfString:@"elete"].location != NSNotFound) &&
			     [selector rangeOfString:@"dentit"].location != NSNotFound)) {
				remove_identity(invocation, signature, count, pid);
				scalar = 0;
				bdlog("%s for pid %d: 0", selector.UTF8String, pid);
			} else if ([selector rangeOfString:@"dentit"].location != NSNotFound) {
				result = identities_for_client();
				valid = YES;
				bdlog("%s for pid %d: %lu", selector.UTF8String, pid, (unsigned long)[result count]);
			} else if ([selector hasPrefix:@"detectPresenceWithOptions"]) {
				/* f15y: BKPresenceDetectOperation ("is a finger resting on the button").
				 * /dev/vayu-fp has no presence ioctl yet -> reply honestly err=0, present=0
				 * (zero fake presence, zero fake match; real touches come via match:). */
				BOOL async = NO;

				if (count > 3) {
					const char *type = [signature getArgumentTypeAtIndex:3];
					if (type != NULL && (type[0] == 'B' || type[0] == 'c')) {
						[invocation getArgument:&async atIndex:3];
					}
				}
				bdlog("presence: pid %d (client=%llu async=%d): err=0 present=0", pid,
				    (unsigned long long)client->clientId, async ? 1 : 0);
				send_reply(reply, nil, NO, 0);
				return;
			} else {
				@synchronized (gUnknownSelectors) {
					if (![gUnknownSelectors containsObject:selector]) {
						[gUnknownSelectors addObject:selector];
						bdlog("selector %s is not answered (types %s): the client sees nil",
						    selector.UTF8String, [gMethodTypes[selector] UTF8String]);
					}
				}
			}
			send_reply(reply, result, valid, scalar);
		} @catch (NSException *e) {
			bdlog("%s raised %s: %s; answering nil", selector.UTF8String, e.name.UTF8String,
			    e.reason.UTF8String);
			send_reply(reply, nil, NO, 0);
		}
	}
}

@end

/* ------------------------------------------------------------------ accepting a client */

@interface VayuBioListener : NSObject <NSXPCListenerDelegate>
@end

@implementation VayuBioListener

- (BOOL)listener:(NSXPCListener *)listener shouldAcceptNewConnection:(NSXPCConnection *)newConnection
{
	(void)listener;
	@autoreleasepool {
		@try {
			Protocol *protocol = NSProtocolFromString(@"BiometricKitXpcProtocol");
			Protocol *delegate = NSProtocolFromString(@"BiometricKitDelegateXpcProtocol");
			NSXPCInterface *interface;
			VayuBioServer *server;
			VayuBioClient *client;

			if (protocol == nil) {
				bdlog("connection from pid %d refused: no BiometricKitXpcProtocol in this process",
				    newConnection.processIdentifier);
				return NO;
			}
			interface = [NSXPCInterface interfaceWithProtocol:protocol];
			allow_classes(interface, protocol, 0);
			newConnection.exportedInterface = interface;
			server = [[VayuBioServer alloc] init];
			server->connection = newConnection;
			newConnection.exportedObject = server;

			if (delegate != nil) {
				NSXPCInterface *delegateInterface = [NSXPCInterface interfaceWithProtocol:delegate];

				allow_classes(delegateInterface, delegate, 0);
				newConnection.remoteObjectInterface = delegateInterface;
			} else {
				bdlog("no BiometricKitDelegateXpcProtocol: results will not be pushed to clients");
			}

			client = [[VayuBioClient alloc] init];
			client->connection = [newConnection retain];
			@synchronized (gClients) {
				[gClients addObject:client];
			}
			[newConnection setInvalidationHandler:^{
				client->invalidated = YES;
				@synchronized (gClients) {
					[gClients removeObjectIdenticalTo:client];
				}
				/*
				 * The client held the connection and the caller's handle; both go with it, or a
				 * daemon that lives for the boot keeps every process that ever asked. The free
				 * waits for the enrolment queue, the one place outside this connection that reads
				 * them (notify_delegate), so nothing is released under a live caller.
				 */
				dispatch_queue_t queue = gEnrolQueue;

				if (queue != NULL) {
					[client retain];
					dispatch_async(queue, ^{
						[client->lastMatchCredSet release];
						client->lastMatchCredSet = nil;
						[client->clientHandle release];
						client->clientHandle = nil;
						[client->connection release];
						client->connection = nil;
						[client release];
					});
				}
				bdlog("connection invalidated (pid %d)", newConnection.processIdentifier);
			}];
			[newConnection setInterruptionHandler:^{
				bdlog("connection interrupted (pid %d)", newConnection.processIdentifier);
			}];
			[newConnection resume];
			bdlog("accepted connection from pid %d", newConnection.processIdentifier);
			return YES;
		} @catch (NSException *e) {
			bdlog("exception while accepting a connection: %s: %s", e.name.UTF8String,
			    e.reason.UTF8String);
			return NO;
		}
	}
}

@end

/* ------------------------------------------------------------------ main */

static void
print_status(void)
{
	struct vayu_fp_info info;
	struct vayu_fp_ids ids;

	if (sensor_info(&gSensor, &info) != 0) {
		printf("vayu_biod: no scanner (%s; the kernel needs vayu_fp_real)\n", VAYU_FP_DEVICE);
	} else {
		printf("vayu_biod: level %u ready %u flags %#x chip %#x TA %#x, %u of %u slots: %s\n",
		    info.level, info.ready, info.flags, info.chip_id, info.ta_version, info.enrolled,
		    info.max_fingers, info.detail);
	}
	if (sensor_ids(&gSensor, &ids) == 0) {
		for (unsigned i = 0; i < ids.count && i < VAYU_FP_MAX_FINGERS; i++) {
			printf("vayu_biod: finger %u flags %#x created %llu\n", ids.fingers[i].finger_id,
			    ids.fingers[i].flags, ids.fingers[i].created);
		}
		if (ids.count > VAYU_FP_MAX_FINGERS) {
			printf("vayu_biod: the driver reports %u slots; only %u are read\n", ids.count,
			    (unsigned) VAYU_FP_MAX_FINGERS);
		}
	}
	if (store_load(&gStore) == 0) {
		for (unsigned i = 0; i < gStore.count; i++) {
			printf("vayu_biod: record %u: finger %u, %s, %llu, token %u bytes\n", i,
			    gStore.records[i].finger_id, gStore.records[i].name, gStore.records[i].created,
			    gStore.records[i].token_bytes);
		}
	}
	{
		struct bio_mesa mesa;

		if (bio_mesa_open(&mesa) == 0) {
			struct vayu_fp_info apple;

			if (bio_mesa_status(&mesa, &apple) == 0) {
				printf("vayu_biod: AppleBiometricServices: level %u ready %u flags %#x: %s\n",
				    apple.level, apple.ready, apple.flags, apple.detail);
			}
			bio_mesa_close(&mesa);
		} else {
			printf("vayu_biod: no AppleBiometricServices (the kernel needs vayu_fp_biometrickit)\n");
		}
	}
	printf("vayu_biod: availability %d\n", biometry_available());
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		long level;
		long fp_real;
		long samples;

		read_boot_args();
		level = boot_arg("vayu_bio");
		fp_real = boot_arg("vayu_fp_real");
		{
			/*
			 * vayu_biod=1 is the same switch by the daemon's own name: a run that names the
			 * daemon (vayu_fp_real=2 vayu_biod=1) starts it even when the AppleMesaLib half
			 * (vayu_bio) is off, which is the shape a Touch ID bring-up takes -- the scanner
			 * through BiometricKit without the injected half of AppleMesaLib.
			 */
			long own = boot_arg("vayu_biod");

			if (own > 0 && level <= 0) {
				level = own;
			}
		}
		if (level <= 0 && fp_real <= 0) {
			/* Without either argument nothing of this daemon runs: a kernel and an image that never
			 * had it behave exactly as they did. */
			bdlog("not started: none of vayu_bio, vayu_biod or vayu_fp_real is on the kernel's command line");
			return 0;
		}
		samples = boot_arg("vayu_bio_samples");
		if (samples > 0) {
			gSamplesWanted = samples > 16 ? 16 : samples;
		}
		if (boot_arg("vayu_bio_wait") > 0) {
			gStepWaitMs = boot_arg("vayu_bio_wait");
		}
		if (boot_arg("vayu_fp_f15") > 0 && strstr(gBootArgs, "vayu_bio_extend=0") == NULL) {
			gExtendMode = true;
		}
		if (boot_arg("vayu_bio_extend") > 0) {
			gExtendMode = true;
		}
		if (boot_arg("vayu_fp_f15") >= 2 && strstr(gBootArgs, "vayu_bio_extend_nil=0") == NULL &&
		    boot_arg("vayu_f37") <= 0) {
			gExtendQuiet = false;
		}
		if (boot_arg("vayu_bio_extend_nil") > 0) {
			gExtendQuiet = false;
		}
		if ((boot_arg("vayu_f37") > 0 || boot_arg("vayu_f38") > 0) &&
		    strstr(gBootArgs, "vayu_bio_extend_commit=0") == NULL) {
			gExtendCommit = true;
		}
		if (boot_arg("vayu_f38") > 0 && strstr(gBootArgs, "vayu_bio_sleep_fix=0") == NULL) {
			gBioSleepFix = true;
		}
		if (boot_arg("vayu_bio_sleep_fix") > 0) {
			gBioSleepFix = true;
		}
		if (boot_arg("vayu_bio_extend_first_ms") > 0) {
			gExtendFirstMs = boot_arg("vayu_bio_extend_first_ms");
		}
		if (boot_arg("vayu_bio_extend_gap_ms") > 0) {
			gExtendGapMs = boot_arg("vayu_bio_extend_gap_ms");
		}
		if (boot_arg("vayu_bio_extend_progress") > 0) {
			gExtendProgress = true;
		}
		if (boot_arg("vayu_bio_extend_commit") > 0) {
			gExtendCommit = true;
		}
		if (boot_arg("vayu_bio_extend_steps") > 0) {
			gExtendSteps = boot_arg("vayu_bio_extend_steps") > 16 ? 16 : boot_arg("vayu_bio_extend_steps");
		}
		(void) mkdir("/private/var/db/vayu-fp-sfs", 0700);
		gSensor.fd = -1;
	/* F43_11B_MKDIR_SFS: ensure persistent Goodix gfvayu SFS dir exists before first /dev/vayu-fp open */
	(void)mkdir("/private/var/db", 0755);
	(void)mkdir("/private/var/db/vayu-fp-sfs", 0700);
		(void) sensor_open(&gSensor);
		(void) store_load(&gStore);
		sensor_warm_ta(&gSensor);       /* vayu_fp_bio_ta=1: the session starts here, not at boot */
		bdlog("start: pid %d, vayu_bio=%ld, vayu_fp_real=%ld, %ld capture(s) per enrolment, %ld ms per step",
		    getpid(), level, fp_real, gSamplesWanted, gStepWaitMs);

		if (argc > 1 && strcmp(argv[1], "--status") == 0) {
			print_status();
			sensor_close(&gSensor);
			return 0;
		}

		/*
		 * The protocol objects live in BiometricKit.framework: loaded here so that the interface
		 * this daemon exports is built from the client's own protocol, not from a copy of it.
		 */
		void *kit = dlopen("/System/Library/PrivateFrameworks/BiometricKit.framework/BiometricKit",
		    RTLD_NOW);
		bdlog("BiometricKit: %s", kit != NULL ? "loaded" : dlerror());
		gMethodTypes = [NSMutableDictionary new];
		gDelegateTypes = [NSMutableDictionary new];
		gUnknownSelectors = [NSMutableSet new];
		gClients = [NSMutableArray new];
		add_protocol_methods(NSProtocolFromString(@"BiometricKitXpcProtocol"), gMethodTypes, 0);
		add_protocol_methods(NSProtocolFromString(@"BiometricKitDelegateXpcProtocol"), gDelegateTypes, 0);
		bdlog("protocol: %lu server selector(s), %lu delegate selector(s)",
		    (unsigned long)gMethodTypes.count, (unsigned long)gDelegateTypes.count);
		for (NSString *dk in [gDelegateTypes.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
			bdlog("delegate-sel: %s (%s)", dk.UTF8String, gDelegateTypes[dk].UTF8String);
		}
		if (gMethodTypes.count == 0) {
			bdlog("BiometricKitXpcProtocol is not registered: no client can be answered");
		}
		gEnrolQueue = dispatch_queue_create("com.hakios.vayu-biod.enrolment", DISPATCH_QUEUE_SERIAL);
		gDelegateQueue = dispatch_queue_create("com.hakios.vayu-biod.delegate", DISPATCH_QUEUE_SERIAL);
		if (gExtendMode) {
			bdlog("extend: async Phase-2 delivery enabled (quiet_nil=%d first=%ldms gap=%ldms "
			    "progress=%d steps=%ld)", gExtendQuiet ? 1 : 0, gExtendFirstMs, gExtendGapMs,
			    gExtendProgress ? 1 : 0, gExtendSteps);
		}

		VayuBioListener *listenerDelegate = [[VayuBioListener alloc] init];
		/* -initWithMachServiceName: is API_UNAVAILABLE(ios) in the 16.5 SDK but Foundation has it,
		 * and it is how CommCenter's own server and src/ctshimd.m open their names. */
		NSXPCListener *listener = ((id (*)(id, SEL, id))objc_msgSend)([NSXPCListener alloc],
		    sel_registerName("initWithMachServiceName:"), @"com.apple.biometrickitd");

		listener.delegate = listenerDelegate;
		if (listener == nil) {
			@try {
				listener = [NSXPCListener serviceListener];
			} @catch (NSException *e) {
				bdlog("+serviceListener raised %s", e.reason.UTF8String);
				listener = nil;
			}
			bdlog("initWithMachServiceName: refused; +serviceListener -> %s",
			    listener != nil ? "a listener" : "nil");
		}
		if (listener == nil) {
			bdlog("NSXPC listener com.apple.biometrickitd could not be created");
			return 1;
		}
		[listener resume];
		bdlog("NSXPC listener com.apple.biometrickitd is up");

		/* One line a minute about the scanner while it runs: the log of a run is the only place a
		 * bring-up can be followed after the fact. */
		dispatch_queue_t queue = dispatch_queue_create("com.hakios.vayu-biod.status", DISPATCH_QUEUE_SERIAL);
		dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, queue);

		if (timer != NULL) {
			dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, 60 * NSEC_PER_SEC),
			    60 * NSEC_PER_SEC, 5 * NSEC_PER_SEC);
			dispatch_source_set_event_handler(timer, ^{
				struct vayu_fp_info info;

				if (sensor_info(&gSensor, &info) == 0) {
					bdlog("scanner: level %u ready %u flags %#x, %u identit%s, transfers %llu, "
					    "faults %llu: %s", info.level, info.ready, info.flags, info.enrolled,
					    info.enrolled == 1 ? "y" : "ies", info.transfers, info.faults,
					    info.detail);
				}
			});
			dispatch_resume(timer);
		}
		dispatch_main();
	}
	return 0;
}
