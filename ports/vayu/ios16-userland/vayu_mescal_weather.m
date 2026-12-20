/*
 * libhakios-mescal-weather.dylib: Weather's Mescal signature, from the phone's own sapd.
 *
 * Why. Weather signs every request it makes to Apple with a Mescal (SAP) signature:
 * WeatherDaemon's WDSJWTMescalSigner takes the forecast request's JWT header and payload and asks AMS
 * for +[AMSMescal signatureFromData:type:bag:error:] -- in weatherd, and in the app's extension
 * com.apple.weatherkit.authservice. On this phone the signature that comes back is not Apple's: the
 * device's CoreFP refuses (-42184, an obfuscated check it will not pass without a real FairPlay
 * provisioning), and weatherd logs "Error while creating local signature ... Mescal Failed" and never
 * sends the request -- the app shows its cities and no weather at all.
 *
 * What this does. The signature is not rooted in the Secure Enclave; it is Apple's software. sapd
 * (tools/sapd, cross-built for ios/arm64 on Linux, started by rc.jobs) runs that software on this
 * phone and does the small SAP handshake with Apple over its own Wi-Fi, and answers at
 * 127.0.0.1:8099. This library takes the bytes Weather would have signed, has sapd sign them, and
 * hands the signature back: Weather then does what it always does -- puts it in the request's
 * X-Apple-ActionSignature -- and Apple answers a real forecast. Apple's own path runs only when sapd
 * gives nothing, so a phone without sapd behaves exactly as it does today.
 *
 * The declaration of "type". It is an integer (an NSInteger in the cache) and MUST be declared as one
 * here. This file is ARC (as libhakios.mescal is), so a parameter declared `id` is objc_retain'd on
 * entry: declared `id`, the integer 1 went to objc_retain and the App Store died the moment it asked
 * for a signature -- signal 11, far 1, esr 92000005 (a read of address 1). Long long, not id: the
 * ABI puts it in the same register either way, and nothing retains it.
 *
 * Boot arguments, both default 0, so that a boot without them changes nothing:
 *   vayu_weather_mescal=1      the hooks, in a process whose name has "weather" in it (weatherd, the
 *                              Weather app, com.apple.weatherkit.authservice, the widget)
 *   vayu_weather_mescal_all=1  the hooks in any process that has the AMS Mescal classes (for a run
 *                              that has to find out where else they are used)
 *
 * A port of oosex_inject_mescal.m (ca471628), kept to the two class methods Weather signs with.
 */
#import <Foundation/Foundation.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/sysctl.h>
#include <mach-o/dyld.h>
#include <unistd.h>
#include "vayu_store_f38_logic.h" /* n03_f38_weather_hdr */

#define SAPD_URL        "http://127.0.0.1:8099/sign"   /* (sapd runs on the phone; no host) */
#define SAPD_TIMEOUT_S  30

extern const char *getprogname(void);

static bool ours;

static void
say(const char *format, ...)
{
	char line[320];
	va_list ap;
	int fd, n;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 1) {
		n = (int)sizeof(line) - 1;
	}
	fd = open("/dev/console", O_WRONLY);
	if (fd >= 0) {
		write(fd, line, (size_t)n);
		close(fd);
	}
	write(2, line, (size_t)n);
}

/*
 * The boot arguments, read once -- 8192 bytes, because a boot argument string of this phone's has
 * been longer than the 1024 the older shims gave it.
 */
/* n03_f38_weather_bootarg */
static bool
read_bootargs_buf(char *args, size_t cap)
{
	size_t size = cap - 1;
	memset(args, 0, cap);
	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0 || size == 0) {
		args[0] = '\0';
		return false;
	}
	args[size < cap ? size : cap - 1] = '\0';
	return true;
}

static bool
boot_arg(const char *name)
{
	char args[VAYU_F38_BOOTARGS_BUF];
	if (!read_bootargs_buf(args, sizeof(args))) {
		return false;
	}
	return vayu_f38_flag(args, name, 0) != 0;
}

/* POST the bytes to sapd and wait for the signature; a straight line, so it blocks on the reply */
static NSData *
sapd_sign(NSData *data)
{
	NSMutableURLRequest *request = [NSMutableURLRequest requestWithURL:[NSURL URLWithString:@SAPD_URL]];
	__block NSData *signature = nil;
	dispatch_semaphore_t done = dispatch_semaphore_create(0);

	if (data.length == 0) {
		return nil;
	}
	request.HTTPMethod = @"POST";
	request.HTTPBody = data;
	[request setValue:@"application/octet-stream" forHTTPHeaderField:@"Content-Type"];
	[request setTimeoutInterval:SAPD_TIMEOUT_S];
	/* n03_f38_weather_ephemeral */
	static NSURLSession *wsession;
	static dispatch_once_t wonce;
	dispatch_once(&wonce, ^{
		NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
		cfg.connectionProxyDictionary = @{};
		cfg.URLCache = nil;
		cfg.HTTPCookieStorage = nil;
		cfg.timeoutIntervalForRequest = 20.0;
		cfg.timeoutIntervalForResource = 20.0;
		wsession = [NSURLSession sessionWithConfiguration:cfg];
	});
	[[wsession dataTaskWithRequest:request
	    completionHandler:^(NSData *body, NSURLResponse *response, NSError *error) {
		    long status = [response isKindOfClass:[NSHTTPURLResponse class]] ?
		        (long)((NSHTTPURLResponse *)response).statusCode : 0;

		    if (error != nil) {
			    say("hakios: mescal-weather: sapd: %s\n", [[error localizedDescription] UTF8String]);
		    }
		    if (status == 200 && body.length > 0) {
			    signature = body;
		    }
		    dispatch_semaphore_signal(done);
	    }] resume];
	dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, (int64_t)SAPD_TIMEOUT_S * NSEC_PER_SEC));
	return signature;
}

/*
 * The synchronous form, +[AMSMescal signatureFromData:type:bag:error:], which is the one Weather
 * signs every forecast request with (WeatherDaemon's WDSJWTMescalSigner). sapd's signature goes back;
 * Apple's own runs only when sapd gives nothing. "type" is an integer, as above -- long long.
 */
static id (*old_signature_from_data)(id, SEL, id, long long, id, NSError **);

static id
new_signature_from_data(id self, SEL _cmd, id data, long long type, id bag, NSError **error)
{
	NSData *signature = [data isKindOfClass:[NSData class]] ? sapd_sign(data) : nil;

	if (signature.length > 0) {
		say("hakios: mescal-weather: +[AMSMescal signatureFromData:type:] (type %lld) %lu bytes -> sapd %lu "
		    "bytes in \"%s\"\n", type, (unsigned long)[data length], (unsigned long)signature.length,
		    getprogname());
		if (error != NULL) {
			*error = nil;
		}
		return signature;
	}
	say("hakios: mescal-weather: +[AMSMescal signatureFromData:type:] (type %lld) %lu bytes -> sapd gave "
	    "nothing, Apple's own runs (\"%s\")\n", type, (unsigned long)[data length], getprogname());
	return old_signature_from_data(self, _cmd, data, type, bag, error);
}

/*
 * The promise form, +[AMSMescal signaturePromiseFromData:type:bag:], which returns a promise of the
 * same signature: given one already finished, the whole FairPlay SAP session is skipped -- and it is
 * that session (SAPInit, -42605 on this phone) which fails and takes the request down with it. "type"
 * is an integer here too.
 */
static id (*old_signature_promise)(id, SEL, id, long long, id);

static id
new_signature_promise(id self, SEL _cmd, id data, long long type, id bag)
{
	NSData *signature = [data isKindOfClass:[NSData class]] ? sapd_sign(data) : nil;
	Class promise_class = objc_getClass("AMSPromise");
	SEL make = sel_registerName("promiseWithResult:");
	/*
	 * (AMSPromise is nobody's declared class here: it is soft, looked up and sent to through its own
	 * IMP, so that this library loads -- and does nothing -- in a process without it.)
	 */
	IMP make_imp = promise_class != Nil ? class_getMethodImplementation(object_getClass((id)promise_class), make) : NULL;

	if (signature.length > 0 && make_imp != NULL) {
		id promise = ((id (*)(id, SEL, id))make_imp)((id)promise_class, make, signature);

		if (promise != nil) {
			say("hakios: mescal-weather: +[AMSMescal signaturePromiseFromData:type:] (type %lld) %lu bytes "
			    "-> sapd %lu bytes, finished (\"%s\")\n", type, (unsigned long)[data length],
			    (unsigned long)signature.length, getprogname());
			return promise;
		}
	}
	say("hakios: mescal-weather: +[AMSMescal signaturePromiseFromData:type:] (type %lld) %lu bytes -> sapd "
	    "gave nothing, Apple's own runs (\"%s\")\n", type, (unsigned long)[data length], getprogname());
	return old_signature_promise(self, _cmd, data, type, bag);
}

/* a +method of AMSMescal replaced, its own returned (NULL: it is not there) */
static IMP
hook_class_method(Class cls, const char *selector, IMP replacement)
{
	Method method = cls != Nil ? class_getClassMethod(cls, sel_registerName(selector)) : NULL;

	if (method == NULL) {
		say("hakios: mescal-weather: +[AMSMescal %s] not found\n", selector);
		return NULL;
	}
	say("hakios: mescal-weather: +[AMSMescal %s] now answers sapd's signature\n", selector);
	return method_setImplementation(method, replacement);
}

/* (the Weather app, weatherd, com.apple.weatherkit.authservice, the widget: all of them "weather") */
static bool
is_weather(const char *name)
{
	if (name == NULL) {
		return false;
	}
	for (const char *at = name; *at != '\0'; at++) {
		if (strncasecmp(at, "weather", 7) == 0) {
			return true;
		}
	}
	return false;
}

/* n03_f38_weather_compat_init */
static bool g_weather_hooked;

static void
hakios_weather_try_install(void)
{
	Class mescal;
	if (g_weather_hooked) {
		return;
	}
	if (getenv("VAYU_MESCAL_F38_CLASS_HOOKED") != NULL) {
		say("hakios: mescal-weather: yielding to libhakios-mescal-full.dylib (+[AMSMescal] already hooked)\n");
		g_weather_hooked = true;
		return;
	}
	mescal = objc_getClass("AMSMescal");
	if (mescal == Nil) {
		return;
	}
	ours = true;
	g_weather_hooked = true;
	old_signature_from_data = (id (*)(id, SEL, id, long long, id, NSError **))hook_class_method(mescal,
	    "signatureFromData:type:bag:error:", (IMP)new_signature_from_data);
	old_signature_promise = (id (*)(id, SEL, id, long long, id))hook_class_method(mescal,
	    "signaturePromiseFromData:type:bag:", (IMP)new_signature_promise);
}

static void
hakios_weather_on_image(const struct mach_header *mh, intptr_t slide)
{
	(void)mh;
	(void)slide;
	hakios_weather_try_install();
}

__attribute__((constructor))
static void
hakios_weather_mescal_start(void)
{
	const char *name = getprogname();
	char args[VAYU_F38_BOOTARGS_BUF];
	int mescal_full_hooked = (getenv("VAYU_MESCAL_F38_CLASS_HOOKED") != NULL) ? 1 : 0;

	if (!read_bootargs_buf(args, sizeof(args))) {
		return;
	}
	if (!vayu_weather_should_hook(args, name, mescal_full_hooked)) {
		return;
	}
	say("hakios: mescal-weather: armed in \"%s\", sapd at %s\n", name != NULL ? name : "(null)", SAPD_URL);
	hakios_weather_try_install();
	_dyld_register_func_for_add_image(hakios_weather_on_image);
}
