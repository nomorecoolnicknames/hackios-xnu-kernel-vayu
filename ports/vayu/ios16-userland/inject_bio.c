/*
 * libhakios.bio.dylib (BIO=1, boot-arg vayu_bio=1): what AppleMesaLib does for the fingerprint
 * sensor of this phone, and the answers the biometric screens need when it cannot do it.
 *
 * Two jobs, one file, because they ask the same questions of the same service:
 *
 * 1. The sensor's user-space half. On Apple hardware AppleMesaLib.plugin is the code that opens
 *    the sensor's IOKit service (IOServiceOpen, client type 1) and drives it in the selectors the
 *    20F66 dyld cache shows (reports/P/BIO-FINGERPRINT-STUDY.md: Open 3, Close 4, Reset 5,
 *    StartCapture 6, Stop 7, Pause 8, GetStatus 9, Provision 14, SetPower 15, SetParameters 16,
 *    StartFingerDetect 24). Here that service is the kernel's AppleBiometricServices
 *    (iokit/Kernel/MiniAppleBiometric.cpp), and the calls below are exactly that conversation:
 *    bio_mesa_*() is the client half, with the same client type and the same selectors. The
 *    daemon userland/src/vayu_biod.c links this file for it, and the same file is the library
 *    that is injected into the biometrics clients (build.sh INJECT).
 *
 * 2. The answer to "is there a Touch ID here", in the process that asks it. Settings'
 *    Touch ID & Passcode pane, AutoFill and the Keychain prompts ask LocalAuthentication, whose
 *    LAContext then answers from the Secure Enclave. There is no SEP on this phone; whether the
 *    scanner can work is a fact this library can read (the kernel's status above), and it is the
 *    only thing it answers:
 *
 *      -[LAContext biometryType]                            Touch ID (1) when the scanner really can
 *                                                           capture, none (0) otherwise
 *      -[LAContext canEvaluatePolicy:error:]                with no scanner: NO at once and
 *                                                           LAErrorBiometryNotAvailable (-6), so
 *                                                           the pane offers the passcode instead of
 *                                                           waiting forever
 *      -[LAContext evaluatePolicy:localizedReason:reply:]   the same, the reply block called at
 *      -[LAContext evaluatePolicy:options:reply:]           once, on a queue of ours
 *
 *    With a working scanner the two evaluate methods are left alone: the passcode and the finger
 *    are LocalAuthentication's and the daemon's business then, and a reply written here would be
 *    a reply in their way. The passcode's own policy (LAPolicyDeviceOwnerAuthentication, 2) is
 *    always forwarded untouched, whatever the scanner says. No question is ever answered "yes"
 *    by this file: a library that pretended a finger had been read would hand the phone to
 *    whoever picked it up.
 *
 * Nothing here writes a register, a pin, a PMIC line or the flash: the sensor belongs to
 * bsd/dev/vayu_fp.c behind its own boot argument. Boot arguments read from kern.bootargs, as
 * src/inject.c reads its own (the loader puts the line there):
 *
 *   vayu_bio=1              everything above. Without it -- the default -- the constructor returns
 *                           before it looks at a single class, and every question goes where it
 *                           went before.
 *   vayu_bio_mesa=N         how long the sensor connection is kept open between questions, in
 *                           seconds (default 30): closing it costs the part a re-probe, and a lock
 *                           screen asks several times in a row.
 *
 * The framework path is the flat one this image uses (<Name>.framework/<Name>, no Versions/A), and
 * the two numbers are LocalAuthentication's public ones (LABiometryTypeTouchID 1, LAError -6).
 */
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include <IOKit/IOKitLib.h>

#include "hakios_bio.h"

#define BIO_SERVICE_NAME    "AppleBiometricServices"
#define LA_FRAMEWORK        "/System/Library/Frameworks/LocalAuthentication.framework/LocalAuthentication"
#define LA_DOMAIN           "com.apple.LocalAuthentication"
#define LA_NOT_AVAILABLE    (-6)        /* LAErrorBiometryNotAvailable */
#define LA_POLICY_PASSCODE  2           /* LAPolicyDeviceOwnerAuthentication */
#define LA_TYPE_NONE        0           /* LABiometryTypeNone */
#define LA_TYPE_TOUCH_ID    1           /* LABiometryTypeTouchID (Face ID, which this phone has not, is 2) */
#define BIO_TICKS           240         /* a minute of seconds-long looks, four times a second */

/* The Mesa selectors: AppleMesaLib's, from the study's table (see the header comment). */
enum {
	kMesaCallbackCapture   = 1,
	kMesaOpen              = 3,
	kMesaClose             = 4,
	kMesaReset             = 5,
	kMesaStartCapture      = 6,
	kMesaStop              = 7,
	kMesaPause             = 8,
	kMesaGetStatus         = 9,
	kMesaProvision         = 14,
	kMesaSetPower          = 15,
	kMesaSetParameters     = 16,
	kMesaCallbackInterrupt = 21,
	kMesaStartFingerDetect = 24,
};

/* SetParameters keys, as iokit/Kernel/MiniAppleBiometric.cpp reads them. */
#define BIO_PARAM_CAPTURE_TIMEOUT   1
#define BIO_PARAM_DETECT_TIMEOUT    2

/* libSystem's, as <Block.h> declares them (the SDK's BlocksRuntime header is not in this build). */
extern void *_Block_copy(const void *block);
extern void _Block_release(const void *block);

/* ------------------------------------------------------------------ logging */

static void
say(const char *format, ...)
{
	char line[400];
	va_list list;
	static int console = -1;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	if (console < 0) {
		console = open("/dev/console", O_WRONLY);
	}
	if (console >= 0 && length > 0) {
		write(console, line, (size_t)length);
	}
}

/* ------------------------------------------------------------------ the kernel's command line */

static char gBootArgs[8192];
static bool gBootArgsRead;

static const char *
boot_args(void)
{
	if (!gBootArgsRead) {
		size_t length = sizeof(gBootArgs) - 1;

		gBootArgsRead = true;
		gBootArgs[0] = 0;
		if (sysctlbyname("kern.bootargs", gBootArgs, &length, NULL, 0) != 0) {
			gBootArgs[0] = 0;
			return gBootArgs;
		}
		gBootArgs[length < sizeof(gBootArgs) ? length : sizeof(gBootArgs) - 1] = 0;
	}
	return gBootArgs;
}

/* The value of `name=N` on the kernel's command line; 0 when the argument is not there. */
static long
boot_arg(const char *name)
{
	size_t length = strlen(name);
	const char *p = boot_args();

	while ((p = strstr(p, name)) != NULL) {
		/* a name that ends here and starts the line or follows a blank is the argument asked for */
		if (p[length] == '=' && (p == boot_args() || p[-1] == ' ')) {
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

/* ------------------------------------------------------------------ the sensor's service */

/*
 * Open the sensor: the service by name (that is how AppleMesaLib finds a sensor service) and
 * client type 1. The kernel refuses any other type, so a failure here is a real one and is said.
 */
int
bio_mesa_open(struct bio_mesa *mesa)
{
	io_service_t service;
	kern_return_t result;
	uint64_t handle = 0;
	uint32_t count = 1;

	if (mesa == NULL) {
		return EINVAL;
	}
	memset(mesa, 0, sizeof(*mesa));
	service = IOServiceGetMatchingService(0, IOServiceMatching(BIO_SERVICE_NAME));
	if (service == 0) {
		return ENODEV;
	}
	result = IOServiceOpen(service, mach_task_self(), 1, &mesa->connection);
	if (result != KERN_SUCCESS) {
		say("libhakios.bio: IOServiceOpen(%s, type 1) -> %#x\n", BIO_SERVICE_NAME, result);
		IOObjectRelease(service);
		return ENODEV;
	}
	IOObjectRelease(service);
	result = IOConnectCallScalarMethod(mesa->connection, kMesaOpen, NULL, 0, &handle, &count);
	if (result != KERN_SUCCESS || handle == 0) {
		say("libhakios.bio: Mesa Open -> %#x, handle %llu\n", result, (unsigned long long)handle);
		IOServiceClose(mesa->connection);
		mesa->connection = 0;
		return EIO;
	}
	mesa->opened = time(NULL);
	return 0;
}

void
bio_mesa_close(struct bio_mesa *mesa)
{
	uint32_t count = 0;

	if (mesa == NULL || mesa->connection == 0) {
		return;
	}
	(void) IOConnectCallScalarMethod(mesa->connection, kMesaClose, NULL, 0, NULL, &count);
	IOServiceClose(mesa->connection);
	mesa->connection = 0;
}

/* The scanner's own state: magic, version, level, ready, flags, counts, and one line of detail. */
int
bio_mesa_status(struct bio_mesa *mesa, struct vayu_fp_info *info)
{
	size_t size = sizeof(*info);
	kern_return_t result;

	if (mesa == NULL || mesa->connection == 0 || info == NULL) {
		return ENODEV;
	}
	memset(info, 0, sizeof(*info));
	result = IOConnectCallStructMethod(mesa->connection, kMesaGetStatus, NULL, 0, info, &size);
	if (result != KERN_SUCCESS || size < sizeof(*info) || info->magic != VAYU_FP_MAGIC ||
	    info->version != VAYU_FP_VERSION) {
		memset(info, 0, sizeof(*info));
		return EIO;
	}
	return 0;
}

/*
 * One raw sample. The kernel waits for the part as long as its capture timeout says, and a
 * refusal stays a refusal: nothing is filled in to keep a caller happy.
 */
int
bio_mesa_capture(struct bio_mesa *mesa, void *buffer, size_t capacity, size_t *length)
{
	size_t size = capacity;
	kern_return_t result;

	if (length != NULL) {
		*length = 0;
	}
	if (mesa == NULL || mesa->connection == 0 || buffer == NULL || capacity == 0) {
		return ENODEV;
	}
	result = IOConnectCallStructMethod(mesa->connection, kMesaStartCapture, NULL, 0, buffer, &size);
	if (result == kIOReturnTimeout) {
		return EAGAIN;
	}
	if (result == kIOReturnNotReady || result == kIOReturnNotOpen) {
		return ENODEV;
	}
	if (result != KERN_SUCCESS || size == 0) {
		return EIO;
	}
	if (length != NULL) {
		*length = size;
	}
	return 0;
}

/* Is a finger on the part: 1 yes, 0 not within the kernel's timeout, or -errno. */
int
bio_mesa_detect(struct bio_mesa *mesa)
{
	uint64_t value = 0;
	uint32_t count = 1;
	kern_return_t result;

	if (mesa == NULL || mesa->connection == 0) {
		return -ENODEV;
	}
	result = IOConnectCallScalarMethod(mesa->connection, kMesaStartFingerDetect, NULL, 0, &value, &count);
	if (result == kIOReturnTimeout) {
		return 0;
	}
	if (result == kIOReturnNotReady || result == kIOReturnNotOpen) {
		return -ENODEV;
	}
	if (result != KERN_SUCCESS) {
		return -EIO;
	}
	return value != 0 ? 1 : 0;
}

int
bio_mesa_reset(struct bio_mesa *mesa)
{
	uint32_t count = 0;

	if (mesa == NULL || mesa->connection == 0) {
		return ENODEV;
	}
	return IOConnectCallScalarMethod(mesa->connection, kMesaReset, NULL, 0, NULL, &count) == KERN_SUCCESS ?
	       0 : EIO;
}

/* The trustlet's provisioning step: the payload goes to the kernel unchanged and is not ours. */
int
bio_mesa_provision(struct bio_mesa *mesa, const uint8_t payload[VAYU_FP_PROVISION_BYTES])
{
	kern_return_t result;

	if (mesa == NULL || mesa->connection == 0 || payload == NULL) {
		return ENODEV;
	}
	result = IOConnectCallMethod(mesa->connection, kMesaProvision, NULL, 0,
	    payload, VAYU_FP_PROVISION_BYTES, NULL, NULL, NULL, NULL);
	return result == KERN_SUCCESS ? 0 : EIO;
}

/* The sensor's supply bookkeeping; the kernel records the request and writes nothing. */
int
bio_mesa_set_power(struct bio_mesa *mesa, int on)
{
	uint64_t value = on != 0 ? 1 : 0;
	uint32_t count = 0;

	if (mesa == NULL || mesa->connection == 0) {
		return ENODEV;
	}
	return IOConnectCallScalarMethod(mesa->connection, kMesaSetPower, &value, 1, NULL, &count) ==
	       KERN_SUCCESS ? 0 : EIO;
}

int
bio_mesa_set_parameters(struct bio_mesa *mesa, const uint32_t *pairs, size_t count)
{
	kern_return_t result;

	if (mesa == NULL || mesa->connection == 0 || pairs == NULL || count == 0) {
		return EINVAL;
	}
	result = IOConnectCallMethod(mesa->connection, kMesaSetParameters, NULL, 0,
	    pairs, count * 2 * sizeof(uint32_t), NULL, NULL, NULL, NULL);
	return result == KERN_SUCCESS ? 0 : EIO;
}

/*
 * The two waits are set before they are used: the kernel's own defaults come from its boot
 * arguments, and a caller that wants a shorter wait says so here.
 */
int
bio_mesa_set_timeouts(struct bio_mesa *mesa, unsigned capture_ms, unsigned detect_ms)
{
	uint32_t pairs[4];

	pairs[0] = BIO_PARAM_CAPTURE_TIMEOUT;
	pairs[1] = capture_ms;
	pairs[2] = BIO_PARAM_DETECT_TIMEOUT;
	pairs[3] = detect_ms;
	return bio_mesa_set_parameters(mesa, pairs, 2);
}

/* Is the sensor's IOKit service in the registry at all (the kernel's vayu_fp_biometrickit)? */
bool
bio_mesa_present(void)
{
	io_service_t service = IOServiceGetMatchingService(0, IOServiceMatching(BIO_SERVICE_NAME));

	if (service == 0) {
		return false;
	}
	IOObjectRelease(service);
	return true;
}

/*
 * The one question the LocalAuthentication side asks: can this phone read a finger at all. It is
 * answered from the kernel's status and nothing else, so it is true or false with a reason, and
 * never from an old answer: a status call is cheap, the connection around it is not, so the one
 * connection is kept for vayu_bio_mesa seconds after its last use and no longer.
 */
static struct bio_mesa gMesaCache;
static time_t           gMesaUsed;
static pthread_mutex_t  gMesaLock = PTHREAD_MUTEX_INITIALIZER;

bool
bio_mesa_usable(void)
{
	static long keep;
	struct vayu_fp_info info;
	bool usable;

	if (keep == 0) {
		keep = boot_arg("vayu_bio_mesa");
		if (keep <= 0) {
			keep = 30;
		}
	}
	pthread_mutex_lock(&gMesaLock);
	if (gMesaCache.connection != 0 && time(NULL) - gMesaUsed > keep) {
		bio_mesa_close(&gMesaCache);
	}
	if (gMesaCache.connection == 0 && bio_mesa_open(&gMesaCache) != 0) {
		pthread_mutex_unlock(&gMesaLock);
		return false;
	}
	usable = bio_mesa_status(&gMesaCache, &info) == 0 && info.ready != 0 &&
	    (info.flags & (VAYU_FP_F_CAPTURE | VAYU_FP_F_TA)) == (VAYU_FP_F_CAPTURE | VAYU_FP_F_TA);
	gMesaUsed = time(NULL);
	pthread_mutex_unlock(&gMesaLock);
	return usable;
}

/*
 * From here on it is the injected half. src/vayu_biod.c links this file for the sensor calls above
 * and nothing else: it builds it with HAKIOS_BIO_NO_INJECT, so that the daemon neither replaces
 * LocalAuthentication's methods in itself nor runs a constructor that opens a second connection to
 * the part the daemon already holds.
 */
#ifndef HAKIOS_BIO_NO_INJECT

/* ------------------------------------------------------------------ MobileGestalt (Touch ID capability) */

extern CFTypeRef MGCopyAnswer(CFStringRef key);
extern CFTypeRef MGCopyAnswerWithError(CFStringRef key, void *unknown, int *error);
extern Boolean MGGetBoolAnswer(CFStringRef key);

static const char *const bio_mg_yes_keys[] = {
	"HasMesa", "HV7WDiidgMf7lwAu++Lk5w",
	"mesa", "h0OUwg53vKp+IPdzLG4NrA",
	"touch-id", "8Shl+AdVKo09f1Sldkb0kA",
	"TouchIDCapability", "4/DY21tHB40GBdt7Xk8Sdg",
};

static const char *const bio_mg_no_keys[] = {
	"PearlIDCapability", "8olRm6C1xqr7AJGpLRnpSw",
	"pearl", "f7CxSocM/9MzUZx+QegScw",
	"HasPearl", "zHeENZu+wbg7PUprwNwBWg",
};

static const char *const cell_mg_yes_keys[] = {
	"contains-cellular-radio", "yRZv0s7Dpj8ZBk0S+0+nMA",
	"CellularTelephonyCapability", "ebyBs0j3KAquBsgcfrNZIg",
	"HasBaseband", "AJFQheZDyUbvI6RmBMT9Cg",
	"cellular-data", "L5al7b+7JATD/izSJeH0aQ",
	"telephony", "ZApuwHXWV8RCz0iVzMnqLw",
};

static bool
bio_mg_active(void)
{
	static int cached = -1;
	if (cached < 0) {
		cached = (boot_arg("vayu_bio") > 0 && bio_mesa_present()) ? 1 : 0;
	}
	return cached != 0;
}

static bool
cell_mg_active(void)
{
	static int cached = -1;
	if (cached < 0) {
		cached = boot_arg("ct_lte") > 0 ? 1 : 0;
	}
	return cached != 0;
}

/* Returns: 1 -> YES, 0 -> NO, -1 -> passthrough */
static int
bio_mg_lookup(CFStringRef key, const char *how)
{
	static unsigned told_yes, told_no, told_cell;
	char name[64];
	if (key == NULL || CFGetTypeID(key) != CFStringGetTypeID() ||
	    !CFStringGetCString(key, name, sizeof(name), kCFStringEncodingUTF8)) {
		return -1;
	}
	if (cell_mg_active()) {
		for (unsigned i = 0; i < sizeof(cell_mg_yes_keys) / sizeof(cell_mg_yes_keys[0]); i++) {
			if (strcmp(name, cell_mg_yes_keys[i]) == 0) {
				if (!(told_cell & (1u << i))) {
					told_cell |= 1u << i;
					say("libhakios.bio: %s asked MobileGestalt %s(\"%s\"): YES (ct_lte=1)\n",
					    getprogname() ? getprogname() : "?", how, name);
				}
				return 1;
			}
		}
	}
	if (!bio_mg_active()) {
		return -1;
	}
	for (unsigned i = 0; i < sizeof(bio_mg_yes_keys) / sizeof(bio_mg_yes_keys[0]); i++) {
		if (strcmp(name, bio_mg_yes_keys[i]) == 0) {
			if (!(told_yes & (1u << i))) {
				told_yes |= 1u << i;
				say("libhakios.bio: %s asked MobileGestalt %s(\"%s\"): YES\n",
				    getprogname() ? getprogname() : "?", how, name);
			}
			return 1;
		}
	}
	for (unsigned i = 0; i < sizeof(bio_mg_no_keys) / sizeof(bio_mg_no_keys[0]); i++) {
		if (strcmp(name, bio_mg_no_keys[i]) == 0) {
			if (!(told_no & (1u << i))) {
				told_no |= 1u << i;
				say("libhakios.bio: %s asked MobileGestalt %s(\"%s\"): NO\n",
				    getprogname() ? getprogname() : "?", how, name);
			}
			return 0;
		}
	}
	return -1;
}

static CFTypeRef
bio_mg_copy(CFStringRef key)
{
	int v = bio_mg_lookup(key, "MGCopyAnswer");
	if (v >= 0) return CFRetain(v ? kCFBooleanTrue : kCFBooleanFalse);
	return MGCopyAnswer(key);
}

static CFTypeRef
bio_mg_copy_err(CFStringRef key, void *unknown, int *error)
{
	int v = bio_mg_lookup(key, "MGCopyAnswerWithError");
	if (v >= 0) {
		if (error != NULL) *error = 0;
		return CFRetain(v ? kCFBooleanTrue : kCFBooleanFalse);
	}
	return MGCopyAnswerWithError(key, unknown, error);
}

static Boolean
bio_mg_bool(CFStringRef key)
{
	int v = bio_mg_lookup(key, "MGGetBoolAnswer");
	if (v >= 0) return v ? true : false;
	return MGGetBoolAnswer(key);
}

__attribute__((used)) static struct {
	const void *ours, *theirs;
} bio_mg_interpose[] __attribute__((section("__DATA,__interpose"))) = {
	{ (const void *)bio_mg_copy, (const void *)MGCopyAnswer },
	{ (const void *)bio_mg_copy_err, (const void *)MGCopyAnswerWithError },
	{ (const void *)bio_mg_bool, (const void *)MGGetBoolAnswer },
};

/* ------------------------------------------------------------------ LocalAuthentication */

static bool
enabled(void)
{
	static int answer = -1;

	if (answer < 0) {
		answer = boot_arg("vayu_bio") > 0 || boot_arg("vayu_fp_real") > 0;
	}
	return answer != 0;
}

/* Everything but the passcode's own policy asks for the sensor. */
static bool
wants_sensor(long policy)
{
	return policy != LA_POLICY_PASSCODE;
}

/*
 * An NSError of ours. `owned` = false is what a method that hands the error back by reference wants
 * (+0, autoreleased in the caller's pool, as LocalAuthentication's own convention); `owned` = true
 * is for a block that outlives this call, because a block copied in C does not retain what it
 * captures and the caller's pool is gone by the time it runs.
 */
static id
not_available(bool owned)
{
	Class error_class = objc_getClass("NSError");
	id error;

	if (error_class == Nil) {
		return NULL;
	}
	if (!owned) {
		return ((id (*)(id, SEL, id, long, id))(void *)objc_msgSend)((id)error_class,
		    sel_registerName("errorWithDomain:code:userInfo:"), (id)CFSTR(LA_DOMAIN),
		    (long)LA_NOT_AVAILABLE, (id)NULL);
	}
	error = ((id (*)(id, SEL))(void *)objc_msgSend)((id)error_class, sel_registerName("alloc"));
	if (error == nil) {
		return nil;
	}
	return ((id (*)(id, SEL, id, long, id))(void *)objc_msgSend)(error,
	    sel_registerName("initWithDomain:code:userInfo:"), (id)CFSTR(LA_DOMAIN),
	    (long)LA_NOT_AVAILABLE, (id)NULL);
}

static void
told(const char *what, long policy)
{
	static unsigned said;

	if (policy >= 0 && policy < 32 && (said & (1u << policy)) == 0) {
		say("libhakios.bio: %s: %s: no scanner (vayu_fp_biometrickit / vayu_fp_real), answered "
		    "\"no biometric sensor\" for policy %ld\n", getprogname(), what, policy);
		said |= 1u << policy;
	}
}

/* The reply the real method would have sent, sent now, on a queue of its own. */
static void
answer_later(const void *reply)
{
	void (^answer)(bool, id) = reply != NULL ? (void (^)(bool, id))_Block_copy(reply) : NULL;
	id error = not_available(true);         /* ours, +1: the block below gives it back */

	if (answer == NULL) {
		if (error != nil) {
			((void (*)(id, SEL))(void *)objc_msgSend)(error, sel_registerName("release"));
		}
		return;
	}
	dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{
		answer(false, error);
		if (error != nil) {
			((void (*)(id, SEL))(void *)objc_msgSend)(error, sel_registerName("release"));
		}
		_Block_release(answer);
	});
}

/*
 * f15x: Check /dev/vayu-fp directly via VAYU_FP_IOC_BIO_INFO when vayu_fp_gf_real > 0, so
 * SpringBoard/LocalAuthentication do not report "scanner not usable" just because
 * AppleBiometricServices reports idle.
 */
struct vayu_fp_info_min {
	uint32_t level;
	uint32_t ready;
	uint32_t flags;
	uint32_t enrolled;
	uint32_t max_fingers;
	uint32_t chip_id;
	uint32_t ta_version;
	char     detail[64];
};
#define VAYU_FP_IOC_BIO_INFO_MIN _IOR('F', 1, struct vayu_fp_info_min)
#define VAYU_FP_F_TA_MIN         (1u << 0)
#define VAYU_FP_F_CAPTURE_MIN    (1u << 1)

static bool
bio_driver_usable(void)
{
	int fd;
	bool ok = false;

	if (boot_arg("vayu_fp_gf_real") <= 0 && boot_arg("vayu_fp_real") <= 0) {
		return false;
	}
	/* f41-03: real struct vayu_fp_info ABI */
	if (boot_arg("vayu_bio_unlock_f41") > 0) {
		struct vayu_fp_info real_info;
		fd = open(VAYU_FP_DEVICE, O_RDONLY);
		if (fd < 0) {
			return bio_mesa_usable();
		}
		memset(&real_info, 0, sizeof(real_info));
		real_info.magic = VAYU_FP_MAGIC;
		real_info.version = VAYU_FP_VERSION;
		if (ioctl(fd, VAYU_FP_IOC_BIO_INFO, &real_info) == 0) {
			ok = (real_info.magic == VAYU_FP_MAGIC &&
			    real_info.version == VAYU_FP_VERSION &&
			    real_info.ready != 0 &&
			    (real_info.flags & (VAYU_FP_F_TA | VAYU_FP_F_CAPTURE)) ==
			    (VAYU_FP_F_TA | VAYU_FP_F_CAPTURE));
			close(fd);
			return ok;
		}
		close(fd);
		return bio_mesa_usable();
	}
	struct vayu_fp_info_min info;
	fd = open("/dev/vayu-fp", O_RDONLY);
	if (fd < 0) {
		/* sandboxed away from /dev: fall back to IOKit probe */
		return bio_mesa_usable();
	}
	memset(&info, 0, sizeof(info));
	if (ioctl(fd, VAYU_FP_IOC_BIO_INFO_MIN, &info) == 0 &&
	    info.ready != 0 &&
	    (info.flags & (VAYU_FP_F_TA_MIN | VAYU_FP_F_CAPTURE_MIN)) ==
	    (VAYU_FP_F_TA_MIN | VAYU_FP_F_CAPTURE_MIN)) {
		ok = true;
	}
	close(fd);
	return ok;
}

static bool
bio_sensor_usable(void)
{
	return bio_mesa_usable() || bio_driver_usable();
}

static IMP original_can_evaluate;               /* -[LAContext canEvaluatePolicy:error:] */
static IMP original_evaluate_reason;            /* -[LAContext evaluatePolicy:localizedReason:reply:] */
static IMP original_evaluate_options;           /* -[LAContext evaluatePolicy:options:reply:] */

static bool
bio_can_evaluate(id self, SEL selector, long policy, id *error)
{
	if (!wants_sensor(policy) || bio_sensor_usable()) {
		return ((bool (*)(id, SEL, long, id *))original_can_evaluate)(self, selector, policy, error);
	}
	told("canEvaluatePolicy:error:", policy);
	if (error != NULL) {
		*error = not_available(false);
	}
	return false;
}

/*
 * Both evaluate spellings. A bool is returned as well as the reply block called: a caller whose
 * declaration wants a value must not read whatever else was in the register.
 */
static bool
evaluate(id self, SEL selector, long policy, id detail, const void *reply, IMP original, const char *what)
{
	if (!wants_sensor(policy) || bio_sensor_usable()) {
		return ((bool (*)(id, SEL, long, id, const void *))original)(self, selector, policy, detail, reply);
	}
	told(what, policy);
	answer_later(reply);
	return true;
}

static bool
bio_evaluate_reason(id self, SEL selector, long policy, id reason, const void *reply)
{
	return evaluate(self, selector, policy, reason, reply, original_evaluate_reason,
	    "evaluatePolicy:localizedReason:reply:");
}

static bool
bio_evaluate_options(id self, SEL selector, long policy, id options, const void *reply)
{
	return evaluate(self, selector, policy, options, reply, original_evaluate_options,
	    "evaluatePolicy:options:reply:");
}

/*
 * Touch ID only when it works: a screen that is offered "add a finger" must be able to read one.
 * The answer is asked of the kernel each time rather than cached over a boot, because the sensor
 * can be brought up (vayu_fp_real) after the library loaded.
 */
static long
bio_biometry_type(id self, SEL selector)
{
	static unsigned said;
	bool present = bio_mesa_present();
	bool usable = bio_sensor_usable();
	bool show = usable || (present && boot_arg("vayu_bio") > 0);

	(void)self;
	(void)selector;
	if (said++ == 0) {
		say("libhakios.bio: %s: biometryType answered %s (present=%d usable=%d)\n", getprogname(),
		    show ? "LABiometryTypeTouchID" : "LABiometryTypeNone", present ? 1 : 0, usable ? 1 : 0);
	}
	return show ? LA_TYPE_TOUCH_ID : LA_TYPE_NONE;
}

/* The four methods of LAContext, replaced only where this iOS has them. */
static void
replace_la_context(void)
{
	static bool done;
	static const struct {
		const char *name;
		IMP replacement;
		IMP *original;
	} methods[] = {
		{ "canEvaluatePolicy:error:", (IMP)bio_can_evaluate, &original_can_evaluate },
		{ "evaluatePolicy:localizedReason:reply:", (IMP)bio_evaluate_reason, &original_evaluate_reason },
		{ "evaluatePolicy:options:reply:", (IMP)bio_evaluate_options, &original_evaluate_options },
		{ "biometryType", (IMP)bio_biometry_type, NULL },
	};
	char names[352] = "";
	Class context;
	bool any = false;

	if (done || (context = objc_getClass("LAContext")) == Nil) {
		return;
	}
	done = true;
	for (unsigned i = 0; i < sizeof(methods) / sizeof(methods[0]); i++) {
		Method method = class_getInstanceMethod(context, sel_registerName(methods[i].name));
		IMP was;

		if (method == NULL) {
			say("libhakios.bio: LAContext has no -%s: left alone\n", methods[i].name);
			continue;
		}
		was = method_setImplementation(method, methods[i].replacement);
		if (methods[i].original != NULL) {
			*methods[i].original = was;
		}
		if (any) {
			strlcat(names, ", ", sizeof(names));
		}
		strlcat(names, methods[i].name, sizeof(names));
		any = true;
	}
	if (any) {
		say("libhakios.bio: %s: LAContext's %s replaced: with no scanner the question is answered "
		    "\"not available\", with one it goes to LocalAuthentication\n", getprogname(), names);
	}
}

/*
 * BiometricKit asks its question over the Mach service com.apple.biometrickitd, which the daemon
 * answers; nothing of its client is replaced here. What is written down is what the client looks
 * like in this image, once, because that is what a bring-up run needs in its log.
 */

static BOOL
bio_bk_touchid_avail(id self, SEL cmd, int *failure)
{
	static int said;
	(void)self; (void)cmd;
	if (failure != NULL) *failure = 0;
	if (!said) {
		said = 1;
		say("libhakios.bio: %s: +[BKDeviceTouchID deviceAvailableWithFailure:] -> YES (AppleBiometricServices present)\n",
		    getprogname() ? getprogname() : "?");
	}
	return YES;
}

static BOOL
bio_bk_pearl_avail(id self, SEL cmd, int *failure)
{
	(void)self; (void)cmd;
	if (failure != NULL) *failure = 0;
	return NO;
}

static BOOL
bio_bk_capable(id self, SEL cmd)
{
	(void)self; (void)cmd;
	return YES;
}

static BOOL
bio_prefs_show_touchid(id self, SEL cmd)
{
	static int said;
	(void)self; (void)cmd;
	if (!said) {
		said = 1;
		say("libhakios.bio: Preferences: -[PSUIPrefsListController shouldShowTouchID] -> YES (AppleBiometricServices present)\n");
	}
	return YES;
}

static BOOL
bio_prefs_show_faceid(id self, SEL cmd)
{
	(void)self; (void)cmd;
	return NO;
}

static void
replace_prefs_touchid(void)
{
	static bool done;
	const char *prog = getprogname();
	if (done || prog == NULL || strcmp(prog, "Preferences") != 0 || !bio_mg_active()) return;
	if (objc_getClass("PSUIPrefsListController") == Nil) {
		(void)dlopen("/System/Library/PrivateFrameworks/PreferencesUI.framework/PreferencesUI", RTLD_LAZY);
	}
	Class plc = objc_getClass("PSUIPrefsListController");
	if (plc == Nil) return;
	Method mt = class_getInstanceMethod(plc, sel_registerName("shouldShowTouchID"));
	if (mt != NULL && method_getImplementation(mt) != (IMP)bio_prefs_show_touchid) {
		method_setImplementation(mt, (IMP)bio_prefs_show_touchid);
	}
	Method mf = class_getInstanceMethod(plc, sel_registerName("shouldShowFaceID"));
	if (mf != NULL && method_getImplementation(mf) != (IMP)bio_prefs_show_faceid) {
		method_setImplementation(mf, (IMP)bio_prefs_show_faceid);
	}
	done = true;
	say("libhakios.bio: Preferences: PSUIPrefsListController Touch ID row hooked (shouldShowTouchID=YES, shouldShowFaceID=NO)\n");
}

static id (*orig_bk_conn_type)(id, SEL, long);
static id (*orig_bk_init_type)(id, SEL, long);
static id (*orig_bk_init_type_client)(id, SEL, long, long);

static id
bio_bk_conn_type(id self, SEL cmd, long dtype)
{
	long orig_dtype = dtype;
	if (dtype == 0) {
		dtype = 1;
	}
	id r = orig_bk_conn_type ? orig_bk_conn_type(self, cmd, dtype) : nil;
	if (r == nil && dtype == 1 && bio_mg_active()) {
		static id s_touchid_conn;
		static dispatch_once_t s_once;
		dispatch_once(&s_once, ^{
			id allocd = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("alloc"));
			if (allocd != nil) {
				s_touchid_conn = ((id (*)(id, SEL, long))objc_msgSend)(allocd, sel_registerName("initWithDeviceType:"), 1L);
			}
			say("libhakios.bio: %s: +[BiometricKitXPCClientConnection connectionWithDeviceType:%ld] -> real Touch ID XPC conn %p\n",
			    getprogname() ? getprogname() : "?", orig_dtype, (void *)s_touchid_conn);
		});
		r = s_touchid_conn;
	}
	return r;
}

static id
bio_bk_init_type(id self, SEL cmd, long dtype)
{
	if (dtype == 0) dtype = 1;
	return orig_bk_init_type ? orig_bk_init_type(self, cmd, dtype) : nil;
}

static id
bio_bk_init_type_client(id self, SEL cmd, long dtype, long ctype)
{
	if (dtype == 0) dtype = 1;
	return orig_bk_init_type_client ? orig_bk_init_type_client(self, cmd, dtype, ctype) : nil;
}

static void
replace_biometrickit_avail(void)
{
	static bool done;
	if (done || !bio_mg_active()) return;
	if (objc_getClass("BKDeviceTouchID") == Nil) {
		(void)dlopen("/System/Library/PrivateFrameworks/BiometricKit.framework/BiometricKit", RTLD_LAZY);
	}
	Class tid = objc_getClass("BKDeviceTouchID");
	if (tid == Nil) return;
	Method m = class_getClassMethod(tid, sel_registerName("deviceAvailableWithFailure:"));
	if (m != NULL && method_getImplementation(m) != (IMP)bio_bk_touchid_avail) {
		method_setImplementation(m, (IMP)bio_bk_touchid_avail);
	}
	Class prl = objc_getClass("BKDevicePearl");
	if (prl != Nil) {
		Method mp = class_getClassMethod(prl, sel_registerName("deviceAvailableWithFailure:"));
		if (mp != NULL && method_getImplementation(mp) != (IMP)bio_bk_pearl_avail) {
			method_setImplementation(mp, (IMP)bio_bk_pearl_avail);
		}
	}
	Class xcc = objc_getClass("BiometricKitXPCClientConnection");
	if (xcc != Nil) {
		Method mc = class_getClassMethod(xcc, sel_registerName("connectionWithDeviceType:"));
		if (mc != NULL && method_getImplementation(mc) != (IMP)bio_bk_conn_type) {
			orig_bk_conn_type = (id (*)(id, SEL, long))method_setImplementation(mc, (IMP)bio_bk_conn_type);
		}
	}
	Class xc = objc_getClass("BiometricKitXPCClient");
	if (xc != Nil) {
		Method m1 = class_getInstanceMethod(xc, sel_registerName("initWithDeviceType:"));
		if (m1 != NULL && method_getImplementation(m1) != (IMP)bio_bk_init_type) {
			orig_bk_init_type = (id (*)(id, SEL, long))method_setImplementation(m1, (IMP)bio_bk_init_type);
		}
		Method m2 = class_getInstanceMethod(xc, sel_registerName("initWithDeviceType:clientType:"));
		if (m2 != NULL && method_getImplementation(m2) != (IMP)bio_bk_init_type_client) {
			orig_bk_init_type_client = (id (*)(id, SEL, long, long))method_setImplementation(m2, (IMP)bio_bk_init_type_client);
		}
	}
	Class bk = objc_getClass("BiometricKit");
	if (bk != Nil) {
		Method mc = class_getInstanceMethod(bk, sel_registerName("isTouchIDCapable"));
		if (mc != NULL && method_getImplementation(mc) != (IMP)bio_bk_capable) {
			method_setImplementation(mc, (IMP)bio_bk_capable);
		}
	}
	done = true;
	say("libhakios.bio: %s: BKDeviceTouchID/BiometricKit availability hooked (AppleBiometricServices present)\n",
	    getprogname() ? getprogname() : "?");
}

static void
report_biometrickit(void)
{
	static bool reported;
	Class client;
	Method *methods;
	unsigned count = 0, shown = 0;

	if (reported || (client = objc_getClass("BiometricKitXPCClient")) == Nil) {
		return;
	}
	reported = true;
	methods = class_copyMethodList(client, &count);
	for (unsigned i = 0; i < count && shown < 8; i++) {
		const char *name = sel_getName(method_getName(methods[i]));

		if (strstr(name, "iometryAvailability") == NULL && strstr(name, "ensorInfo") == NULL &&
		    strstr(name, "nrolled") == NULL && strstr(name, "onnect") == NULL) {
			continue;
		}
		shown++;
		say("libhakios.bio: BiometricKitXPCClient %s %s\n", name, method_getTypeEncoding(methods[i]));
	}
	if (methods != NULL) {
		free(methods);
	}
	say("libhakios.bio: BiometricKit's client is here: %u sensor selectors written down, none replaced\n",
	    shown);
}


/* Read-only Phase-2 trace (vayu_bio_trace=1, default 0): logs native BKExtendEnrollTouchIDOperation
 * and BKUIFingerprintEnrollViewController Phase-2 callbacks without altering return values or state. */
static void (*orig_ext_match_result)(id, SEL, id, id, uint64_t);
static void (*orig_vc_extend_enroll)(id, SEL, id, BOOL);
static void (*orig_vc_op_finished)(id, SEL, id, long);
static void (*orig_vc_match_result)(id, SEL, id, id);

static void
bio_trace_vc_match(id self, SEL cmd, id ident, id details)
{
	id matchInfo = details != nil ? ((id (*)(id, SEL, id))objc_msgSend)(details,
	    sel_registerName("objectForKey:"), CFSTR("BKMatchInfo")) : nil;
	id infoDict = matchInfo != nil && ((BOOL (*)(id, SEL, SEL))objc_msgSend)(matchInfo,
	    sel_registerName("respondsToSelector:"), sel_registerName("details")) ?
	    ((id (*)(id, SEL))objc_msgSend)(matchInfo, sel_registerName("details")) : nil;
	id tplUpd = infoDict != nil ? ((id (*)(id, SEL, id))objc_msgSend)(infoDict,
	    sel_registerName("objectForKey:"), CFSTR("BKTemplateUpdated")) : nil;
	int tplVal = (tplUpd != nil && ((BOOL (*)(id, SEL, SEL))objc_msgSend)(tplUpd,
	    sel_registerName("respondsToSelector:"), sel_registerName("intValue"))) ?
	    ((int (*)(id, SEL))objc_msgSend)(tplUpd, sel_registerName("intValue")) : -1;
	id tc = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("tutorialController"));
	id tv = tc != nil ? ((id (*)(id, SEL))objc_msgSend)(tc, sel_registerName("view")) : nil;
	BOOL hidden = tv != nil ? ((BOOL (*)(id, SEL))objc_msgSend)(tv, sel_registerName("isHidden")) : NO;
	Ivar ivProg = class_getInstanceVariable(object_getClass(self), "_currentProgress");
	Ivar ivSteps = class_getInstanceVariable(object_getClass(self), "_mesaEnrollSecondPhaseSteps");
	Ivar ivInProg = class_getInstanceVariable(object_getClass(self), "_matchInProgress");
	float prog = ivProg ? *(const float *)((const char *)self + ivar_getOffset(ivProg)) : -1.0f;
	long steps = ivSteps ? *(const long *)((const char *)self + ivar_getOffset(ivSteps)) : -1;
	BOOL inProg = ivInProg ? (*(const unsigned char *)((const char *)self + ivar_getOffset(ivInProg)) != 0) : NO;
	say("libhakios.bio: TRACE BKUIFingerprintEnroll matchResult: ident=%s hasMatchInfo=%d tplUpdated=%d matchInProgress=%d tutorialHidden=%d prog=%.3f steps=%ld\n",
	    ident != nil ? "YES" : "nil", matchInfo != nil ? 1 : 0, tplVal, inProg ? 1 : 0, hidden ? 1 : 0, prog, steps);
	if (orig_vc_match_result) orig_vc_match_result(self, cmd, ident, details);
	float progAfter = ivProg ? *(const float *)((const char *)self + ivar_getOffset(ivProg)) : -1.0f;
	if (progAfter != prog) {
		say("libhakios.bio: TRACE BKUIFingerprintEnroll matchResult AFTER: prog %.3f -> %.3f\n", prog, progAfter);
	}
}

static void
bio_trace_ext_match(id self, SEL cmd, id ident, id details, uint64_t cid)
{
	id del = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("delegate"));
	BOOL resp = del != nil && ((BOOL (*)(id, SEL, SEL))objc_msgSend)(del,
	    sel_registerName("respondsToSelector:"), sel_registerName("extendEnroll:hasUpdated:"));
	say("libhakios.bio: TRACE BKExtendEnroll matchResult: ident=%s cid=%llu del=%p resp=%d\n",
	    ident != nil ? "YES" : "nil", (unsigned long long)cid, (void *)del, resp ? 1 : 0);
	if (orig_ext_match_result) orig_ext_match_result(self, cmd, ident, details, cid);
}

static void
bio_trace_vc_extend(id self, SEL cmd, id op, BOOL hasUpdated)
{
	id tc = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("tutorialController"));
	id tv = tc != nil ? ((id (*)(id, SEL))objc_msgSend)(tc, sel_registerName("view")) : nil;
	BOOL hidden = tv != nil ? ((BOOL (*)(id, SEL))objc_msgSend)(tv, sel_registerName("isHidden")) : NO;
	say("libhakios.bio: TRACE BKUIFingerprintEnroll extendEnroll:hasUpdated=%d tutorialHidden=%d\n",
	    hasUpdated ? 1 : 0, hidden ? 1 : 0);
	if (orig_vc_extend_enroll) orig_vc_extend_enroll(self, cmd, op, hasUpdated);
}

static void
bio_trace_vc_finished(id self, SEL cmd, id op, long reason)
{
	say("libhakios.bio: TRACE BKUIFingerprintEnroll operation:finishedWithReason=%ld\n", reason);
	if (orig_vc_op_finished) orig_vc_op_finished(self, cmd, op, reason);
}

static void
install_bio_phase2_trace(void)
{
	static bool done;
	const char *prog = getprogname();
	if (done || prog == NULL || strcmp(prog, "Preferences") != 0 || (boot_arg("vayu_bio_trace") <= 0 && boot_arg("vayu_fp_f15") < 2)) {
		return;
	}
	if (objc_getClass("BKExtendEnrollTouchIDOperation") == Nil) {
		(void)dlopen("/System/Library/PrivateFrameworks/BiometricKit.framework/BiometricKit", RTLD_LAZY);
	}
	if (objc_getClass("BKUIFingerprintEnrollViewController") == Nil) {
		(void)dlopen("/System/Library/PrivateFrameworks/BiometricKitUI.framework/BiometricKitUI", RTLD_LAZY);
	}
	Class ext = objc_getClass("BKExtendEnrollTouchIDOperation");
	if (ext != Nil) {
		Method m = class_getInstanceMethod(ext, sel_registerName("matchResult:details:client:"));
		if (m != NULL && method_getImplementation(m) != (IMP)bio_trace_ext_match) {
			orig_ext_match_result = (void (*)(id, SEL, id, id, uint64_t))method_setImplementation(m, (IMP)bio_trace_ext_match);
		}
	}
	Class vc = objc_getClass("BKUIFingerprintEnrollViewController");
	if (vc != Nil) {
		Method m1 = class_getInstanceMethod(vc, sel_registerName("extendEnroll:hasUpdated:"));
		if (m1 != NULL && method_getImplementation(m1) != (IMP)bio_trace_vc_extend) {
			orig_vc_extend_enroll = (void (*)(id, SEL, id, BOOL))method_setImplementation(m1, (IMP)bio_trace_vc_extend);
		}
		Method m2 = class_getInstanceMethod(vc, sel_registerName("operation:finishedWithReason:"));
		if (m2 != NULL && method_getImplementation(m2) != (IMP)bio_trace_vc_finished) {
			orig_vc_op_finished = (void (*)(id, SEL, id, long))method_setImplementation(m2, (IMP)bio_trace_vc_finished);
		}
		Method m3 = class_getInstanceMethod(vc, sel_registerName("matchResult:withDetails:"));
		if (m3 != NULL && method_getImplementation(m3) != (IMP)bio_trace_vc_match) {
			orig_vc_match_result = (void (*)(id, SEL, id, id))method_setImplementation(m3, (IMP)bio_trace_vc_match);
		}
	}
	done = true;
	say("libhakios.bio: Preferences: Phase-2 trace hooks installed (ext=%p vc=%p)\n", (void *)ext, (void *)vc);
}

/* f41-03: SpringBoard Rest-Finger-to-Open trigger hook */
static void (*orig_sb_really_set_auth)(id, SEL, BOOL, id);

static BOOL
bio_f41_rest_finger_to_open(id self, SEL cmd)
{
	(void)self;
	(void)cmd;
	return YES;
}

static void
bio_f41_trace_really_set_auth(id self, SEL cmd, BOOL auth, id kbState)
{
	unsigned long long lockState = 0;
	unsigned long long lockout = 0;
	BOOL matchEn = NO;
	if (kbState != nil) {
		lockState = ((unsigned long long (*)(id, SEL))objc_msgSend)(kbState, sel_registerName("lockState"));
	}
	lockout = ((unsigned long long (*)(id, SEL))objc_msgSend)(self, sel_registerName("biometricLockoutState"));
	matchEn = ((BOOL (*)(id, SEL))objc_msgSend)(self, sel_registerName("isMatchingEnabled"));
	say("libhakios.bio: f41 SB _reallySetAuthenticated=%d kb.lockState=%llu lockout=%llu matchEn=%d\n",
	    auth ? 1 : 0, lockState, lockout, matchEn ? 1 : 0);
	if (orig_sb_really_set_auth != NULL) {
		orig_sb_really_set_auth(self, cmd, auth, kbState);
	}
}

static bool
install_sb_bio_unlock_f41(void)
{
	static bool rest_done;
	static bool trace_done;
	const char *prog = getprogname();
	if (prog == NULL || strcmp(prog, "SpringBoard") != 0 || boot_arg("vayu_bio_unlock_f41") <= 0) {
		return true;
	}
	if (!rest_done) {
		Class cfg = objc_getClass("SBDashBoardMesaUnlockBehaviorConfiguration");
		if (cfg != Nil) {
			Method m = class_getInstanceMethod(cfg,
			    sel_registerName("_isAccessibilityRestingUnlockPreferenceEnabled"));
			if (m != NULL && method_getImplementation(m) != (IMP)bio_f41_rest_finger_to_open) {
				method_setImplementation(m, (IMP)bio_f41_rest_finger_to_open);
				rest_done = true;
				say("libhakios.bio: f41 SpringBoard Rest-Finger-to-Open (SBAccessibilityMesaUnlockTrigger) enabled\n");
			}
		}
	}
	if (!trace_done) {
		Class res = objc_getClass("SBUIBiometricResource");
		if (res != Nil) {
			Method m = class_getInstanceMethod(res,
			    sel_registerName("_reallySetAuthenticated:keybagState:"));
			if (m != NULL && method_getImplementation(m) != (IMP)bio_f41_trace_really_set_auth) {
				orig_sb_really_set_auth = (void (*)(id, SEL, BOOL, id))method_setImplementation(
				    m, (IMP)bio_f41_trace_really_set_auth);
				trace_done = true;
			}
		}
	}
	return rest_done && trace_done;
}

/* ------------------------------------------------------------------ start */

__attribute__((constructor)) static void
start(void)
{
	static unsigned ticks;
	dispatch_source_t timer;

	if (!enabled()) {
		return;
	}
	/*
	 * The framework is opened here rather than left to whoever asks first: a pane asks as it
	 * loads, and an answer installed by a timer after that question has gone out is one question
	 * too late (src/inject_loc.c's reason for doing the same).
	 */
	if (objc_getClass("LAContext") == Nil && dlopen(LA_FRAMEWORK, RTLD_LAZY) == NULL) {
		say("libhakios.bio: %s: %s\n", LA_FRAMEWORK, dlerror());
	}
	replace_la_context();
	replace_biometrickit_avail();
	replace_prefs_touchid();
	install_bio_phase2_trace();
	/* f41-03: call install_sb_bio_unlock_f41 */
	bool sb_f41_done = install_sb_bio_unlock_f41();
	report_biometrickit();
	say("libhakios.bio: %s: vayu_bio=%ld vayu_fp_real=%ld, scanner %s\n", getprogname(),
	    boot_arg("vayu_bio"), boot_arg("vayu_fp_real"),
	    bio_sensor_usable() ? "usable" : "not usable (vayu_fp_biometrickit / vayu_fp_real)");
	if (objc_getClass("LAContext") != Nil && sb_f41_done) {
		return;
	}
	/* ... and a pane's framework may come long after the program starts. */
	timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_global_queue(0, 0));
	if (timer == NULL) {
		return;
	}
	dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, 0), NSEC_PER_SEC / 4, NSEC_PER_SEC / 20);
	dispatch_source_set_event_handler(timer, ^{
		if (objc_getClass("LAContext") == Nil) {
			dlopen(LA_FRAMEWORK, RTLD_LAZY);
		}
		replace_la_context();
		/* f41-03: deferred install_sb_bio_unlock_f41 */
		bool sb_done_now = install_sb_bio_unlock_f41();
		report_biometrickit();
		if ((objc_getClass("LAContext") != Nil && sb_done_now) || ++ticks >= BIO_TICKS) {
			if (objc_getClass("LAContext") == Nil) {
				say("libhakios.bio: %s: LAContext never came in a minute\n", getprogname());
			}
			dispatch_source_cancel(timer);
		}
	});
	dispatch_resume(timer);
}
#endif /* !HAKIOS_BIO_NO_INJECT */
