/*
 * apphangd — the "no such service, and quickly" shim for Phone and Messages.
 *
 * Why it exists.  Two applications opened by the owner hang on vayu:
 *
 *   MobilePhone (com.apple.mobilephone)  asks CallServicesDaemon for
 *       com.apple.telephonyutilities.callservicesdaemon.callcapabilities,
 *       ...callprovidermanager, ...callstatecontroller (and ...conversationmanager);
 *       it also asks IDS for com.apple.identityservicesd.idquery.embedded.auth.
 *   MobileSMS   (com.apple.MobileSMS)    asks IMCore for the same CallServices names
 *       and, through IMCore, CoreTelephony.
 *
 * None of those names has an owner in the root image:
 *
 *   - there is no LaunchDaemon plist for callservicesd or identityservicesd in
 *     /redwood/LaunchDaemons (418 jobs, checked), and
 *   - the system image does not even carry their programs: select-system.py takes a
 *     framework file only up to 4 MB (callservicesd is 4 959 792 B, identityservicesd
 *     11 306 400 B), so mkjobs.py refused both jobs when the image was built
 *     (mkjobs.py's comment names callservicesd and identityservicesd among the seven
 *     jobs that exist only on a flash boot).
 *
 * A missing name makes launchd answer "No such process" immediately, and the clients
 * retry: in the 3 Nov run d15/141639-run.log MobileSMS asks
 * com.apple.commcenter.coretelephony.xpc 306 times in 24 s and MobilePhone asks
 * callcapabilities 33 times.  The CoreTelephony half is fixed by ctshimd (the base
 * image root30-ctshim owns com.apple.commcenter.coretelephony.xpc and
 * com.apple.commcenter.xpc).  This daemon is the other half.
 *
 * What it answers.  A generic "connection refused" would stop the lookup but not the
 * wait: TUCallProviderManagerXPCClient has -blockUntilInitialStateReceived and
 * TUCallCapabilities has a state reply, and both wait for a *reply*, not for a
 * connection error.  So for the ten CallServices names the shim exports the real
 * server protocol from TelephonyUtilities.framework (the same protocol objects the
 * client uses, so NSXPC's encoding is symmetric by construction) and answers the
 * launch-time questions with empty but valid objects:
 *
 *   TUCallCapabilitiesXPCServer        callCapabilitiesState:  -> TUCallCapabilitiesState
 *   TUCallProviderManagerXPCServer     providersByIdentifier:  -> empty NSDictionary
 *   TUCallCenterXPCServer              requestInitialState:    -> empty NSArray
 *   TUCallHistoryManagerXPCServer      recentCalls             -> empty NSArray
 *   TUConversationManagerXPCServer     (no launch-time data)   -> nil
 *   TUMomentsControllerXPCServer       (no launch-time data)   -> nil
 *
 * Every other selector of those protocols gets nil (and its reply block is still
 * called, so the client does not wait).
 *
 * It deliberately does NOT take:
 *   com.apple.imagent / com.apple.madrid-idswake / com.apple.imdpersistence.IMDPersistenceAgent
 * — those are real in this image: imagent (597 568 B, inside IMCore.framework) and the
 * IMDPersistenceAgent.xpc service are in the system image and do spawn (d15:321, d15:322).
 * Taking their names would replace working services with this shim.
 *
 * apphang2 (05.11 evening, after d1081c2 and d1081c3).  Three changes:
 *
 *   0. THE IDENTITYSERVICESD NAMES ARE GONE AGAIN, and that is the main lesson of d1081c3.
 *      apphang1 held com.apple.identityservicesd.embedded.auth with an "error-only"
 *      interface (every selector is an immediate NSXPC error).  In d1081c3 that name
 *      produced 36 113 accepts and 35 433 invalidations in 9 minutes — 34 connections a
 *      second from SpringBoard[9], apsd/aggregated[49], etc. (131417-run.log; the pairs
 *      "accepting pid N with an error-only interface" / "connection from pid N invalidated"
 *      fill ~71 000 lines of the 86 000-line log).  The clients do not back off after an
 *      NSXPC error: they drop the connection and connect again at once.  An absent name is
 *      strictly better: d15 has 34 embedded.auth lookups in a whole run, SpringBoard one.
 *      So this daemon now owns ONLY names for which it can export a real TelephonyUtilities
 *      server protocol and give a valid reply.  All error-only names (identityservicesd.*,
 *      callkit hosts, idswake routes, usernotifications delegates, voip) are left to
 *      launchd's "No such process", which is the cheap failure.
 *
 *   1. The dial path, for the owner's one approved number 0500.  Phone's call button
 *      ends in -[TUCallCenterXPCServer dialWithRequest:reply:] (protocol TUCallCenterXPCServer,
 *      the type string Vv32@0:8@16@?24).  The shim reads TUDialRequest's destinationID (or
 *      its handle's value), normalises it to digits and, only when it is exactly "0500",
 *      writes "dial 0500\n" to /dev/vayu-voice — the text protocol of the k31-voice QMI
 *      VOICE client (bsd/dev/vayu_voice.c: voice_command() -> VOICE_JOB_DIAL).  Every
 *      other number is refused with a line in the console log; the reply block is called
 *      at once with (nil, NSError), so Phone shows its normal failure instead of waiting.
 *      The call is ended with "end 1" after APPHANG_DIAL_HOLD seconds (default 45, 0 =
 *      never) and on -disconnectCall... / -disconnectAllCalls from the UI.  APPHANG_DIAL_DRYRUN=1
 *      logs the decision without touching the device.
 *
 *   1b. The green button of an incoming call, -answerCall.../-acceptCall...
 *      (matched by prefix, logged with the selector's own name), writes "answer <id>" to the
 *      same device, where <id> is the ringing call of the kernel's record
 *      (ioctl VAYU_VOICE_IOC_RECORD, vayu_voice_real=1; 1 when the record is not there). The
 *      red button does the same with "end <id>". The kernel's gates (vayu_call=2) are what
 *      decide; a refusal is its ERR line on the console.
 *   2. A connection-count limiter: the first 20 accepts/invalidations of each service are
 *      printed, then every 1000th.  d1081c3 showed that a client loop can drown the console
 *      (and the run log) in one line per connection; this keeps the evidence readable even
 *      if a future client loops, without hiding the fact that it does.
 *
 *   3. Console logging of the decision ("dial 0500: written to /dev/vayu-voice"), which goes
 *      straight to /dev/console and therefore survives even when oslogfwd does not: in
 *      d1081c2 oslogfwd printed only 477 of 62 544 events, dropped 1 583 at its rate limit
 *      and was reported "burning CPU" (d1081c2/125721-run.log:136318), so the application's
 *      own os_log never reached the run log.  That is also why this build adds MobileSMS,
 *      MobilePhone, imagent and IMDPersistenceAgent to /redwood/etc/oslogfwd.filter and puts
 *      libhakios.app.dylib into both applications (their stderr then goes to /dev/console,
 *      not through oslogfwd).
 *
 * Build: iOS 16.5 SDK, arm64, -fno-objc-arc, Foundation + TelephonyUtilities; see
 * scripts/build-artifacts.sh.
 */

#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include <time.h>
#include "vayu_voice.h"
#include "vayu_street_net_power_logic.h"
#include "vayu_f42_03_logic.h"
/* An interface with no methods: every real selector is absent, so NSXPC answers
 * "unrecognized selector" at once.  A custom empty protocol is used instead of
 * NSObject, whose -retain/-release methods are not NSXPC material. */
@protocol AppHangNoMethods
@end

/* f38: opt-in gate (vayu_calls_fix=1 or vayu_f38=1 unless vayu_calls_fix=0). */
static BOOL
apphang_calls_fix_enabled(void)
{
	static int cached = -1;
	if (cached < 0) {
		char args[4096];
		size_t size = sizeof(args) - 1;
		memset(args, 0, sizeof(args));
		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0) {
			args[size < sizeof(args) ? size : sizeof(args) - 1] = 0;
			if (strstr(args, "vayu_calls_fix=0") != NULL) {
				cached = 0;
			} else if (strstr(args, "vayu_calls_fix=1") != NULL ||
			    strstr(args, "vayu_f38=1") != NULL ||
			    strstr(args, "vayu_voice_f41=1") != NULL) {
				cached = 1;
			} else {
				cached = 0;
			}
		} else {
			cached = 0;
		}
	}
	return cached != 0;
}

static BOOL
apphang_voice_f41_enabled(void)
{
	static int cached = -1;
	if (cached < 0) {
		char args[4096];
		size_t size = sizeof(args) - 1;
		memset(args, 0, sizeof(args));
		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0) {
			args[size < sizeof(args) ? size : sizeof(args) - 1] = 0;
			cached = (strstr(args, "vayu_voice_f41=1") != NULL && strstr(args, "vayu_voice_f41=0") == NULL) ? 1 : 0;
		} else {
			cached = 0;
		}
	}
	return cached != 0;
}

static uint64_t
apphang_uptime_ms(void)
{
	return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000ULL;
}

static void
apphanglog(const char *fmt, ...)
{
	va_list ap;

	fprintf(stderr, "apphangd: ");
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	fflush(stderr);
}

/* ------------------------------------------------------------- block by signature */

struct block_layout {
	void *isa;
	int flags;
	int reserved;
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
	while (*p == 'r' || *p == 'n' || *p == 'N' || *p == 'o' || *p == 'O' || *p == 'R' || *p == 'V' || *p == 'A') {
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
				while (*p != 0 && *p != '>') p++;
				if (*p == '>') p++;
			}
		} else if (*p == '"') {
			p++;
			while (*p != 0 && *p != '"') p++;
			if (*p == '"') p++;
		}
		break;
	case '{':
	case '(': {
		char close = *p == '{' ? '}' : ')';
		int depth = 0;

		do {
			if (*p == close) depth--;
			else if (*p == (close == '}' ? '{' : '(')) depth++;
			p++;
		} while (*p != 0 && depth > 0);
		break;
	}
	case '[':
		while (*p != 0 && *p != ']') p++;
		if (*p == ']') p++;
		break;
	case 'b':
		p++;
		while (*p >= '0' && *p <= '9') p++;
		break;
	default:
		if (strchr("cislqCISLQfdBv*:#?", *p) == NULL) {
			return NULL;
		}
		p++;
		break;
	}
	if (p == NULL) {
		return NULL;
	}
	while (*p >= '0' && *p <= '9') p++;
	return p;
}

static int
block_argument_count(id block, const char **signature_out, const char **first_type_out)
{
	const char *sig = block_signature(block);
	const char *p;
	int count = 0;

	if (signature_out) *signature_out = sig;
	if (first_type_out) *first_type_out = NULL;
	if (sig == NULL || *sig == 0) {
		return -1;
	}
	p = skip_encoding(sig);
	if (p == NULL) return -1;
	if (p[0] != '@' || p[1] != '?') return -1;
	if (first_type_out) {
		const char *q = skip_encoding(p);
		if (q) *first_type_out = q;
	}
	while (p != NULL && *p != 0) {
		p = skip_encoding(p);
		count++;
	}
	if (p == NULL) return -1;
	return count > 0 ? count - 1 : 0;
}

static int
type_is_scalar(const char *t)
{
	return t != NULL && strchr("BcislqCISLQ", t[0]) != NULL;
}

/* Call a reply block with the arguments its own signature declares. */
static void
block_reply(id block, id object, BOOL object_valid, long scalar)
{
	const char *sig = NULL, *first = NULL;
	struct block_layout *b = (struct block_layout *)block;
	int n;

	if (block == nil || b->invoke == NULL) {
		return;
	}
	n = block_argument_count(block, &sig, &first);
	if (n < 0) {
		n = 2;
		first = "@";
	}
	apphanglog("reply %p: sig \"%s\" argc %d", block, sig ? sig : "(none)", n);
	switch (n) {
	case 0:
		((void (*)(void *))b->invoke)(block);
		break;
	case 1:
		if (type_is_scalar(first)) {
			((void (*)(void *, long))b->invoke)(block, scalar);
		} else {
			((void (*)(void *, void *))b->invoke)(block, object_valid ? object : nil);
		}
		break;
	case 2:
		if (type_is_scalar(first)) {
			((void (*)(void *, long, void *))b->invoke)(block, scalar, nil);
		} else {
			((void (*)(void *, void *, void *))b->invoke)(block, object_valid ? object : nil, nil);
		}
		break;
	case 3:
		if (type_is_scalar(first)) {
			((void (*)(void *, long, void *, void *))b->invoke)(block, scalar, nil, nil);
		} else {
			((void (*)(void *, void *, void *, void *))b->invoke)(block, object_valid ? object : nil, nil, nil);
		}
		break;
	case 4:
		((void (*)(void *, void *, void *, void *, void *))b->invoke)(block,
		    object_valid ? object : nil, nil, nil, nil);
		break;
	default:
		((void (*)(void *, void *, void *, void *, void *, void *))b->invoke)(block,
		    object_valid ? object : nil, nil, nil, nil, nil);
		break;
	}
}

/* --------------------------------------------------------------- protocol map */

static NSMutableDictionary<NSString *, NSString *> *g_method_types;

static void
add_protocol_methods_depth(Protocol *proto, int depth)
{
	unsigned int count = 0, i;
	struct objc_method_description *descs;

	/*
	 * The union protocols this daemon exports (TUCallServicesXPCServer,
	 * TUCallServicesXPCClient) carry no methods of their own: every selector is in an
	 * adopted protocol, so the walk has to recurse.  The depth limit is not decoration:
	 * protocol adoption is a graph, not a tree, and a build in which two of these
	 * protocols adopt each other (later TelephonyUtilities do) would otherwise recurse
	 * until the stack is gone at startup.
	 */
	if (proto == nil || depth > 8) {
		return;
	}
	descs = protocol_copyMethodDescriptionList(proto, YES, YES, &count);
	for (i = 0; i < count; i++) {
		if (descs[i].name != NULL && descs[i].types != NULL) {
			g_method_types[NSStringFromSelector(descs[i].name)] =
			    [NSString stringWithUTF8String:descs[i].types];
		}
	}
	free(descs);
	descs = protocol_copyMethodDescriptionList(proto, NO, YES, &count);
	for (i = 0; i < count; i++) {
		if (descs[i].name != NULL && descs[i].types != NULL) {
			g_method_types[NSStringFromSelector(descs[i].name)] =
			    [NSString stringWithUTF8String:descs[i].types];
		}
	}
	free(descs);

	Protocol *__unsafe_unretained *subs = protocol_copyProtocolList(proto, &count);
	for (i = 0; i < count; i++) {
		add_protocol_methods_depth(subs[i], depth + 1);
	}
	free(subs);
}

static void
add_protocol_methods(Protocol *proto)
{
	add_protocol_methods_depth(proto, 0);
}

static NSSet *
telephony_classes(void)
{
	static NSSet *set;
	int count, i;

	if (set != nil) {
		return set;
	}
	/* f38: NSSecureCoding-only class set — never put NSObject (not NSSecureCoding,
	 * which causes setClasses:forSelector:argumentIndex:ofReply: to throw). */
	NSMutableSet *classes = [NSMutableSet setWithObjects:
	    [NSString class], [NSArray class], [NSDictionary class],
	    [NSSet class], [NSNumber class], [NSData class], [NSDate class],
	    [NSUUID class], [NSError class], [NSXPCListenerEndpoint class], [NSURL class], [NSNull class], nil];
	if (!apphang_calls_fix_enabled()) {
		[classes addObject:[NSObject class]];
	} else {
		const char *extra_foundation[] = {
			"NSOrderedSet", "NSIndexSet", "NSValue", "NSLocale",
			"NSPersonNameComponents", "NSDateComponents", "NSAttributedString",
		};
		for (unsigned e = 0; e < sizeof(extra_foundation) / sizeof(extra_foundation[0]); e++) {
			Class fc = NSClassFromString([NSString stringWithUTF8String:extra_foundation[e]]);
			if (fc != Nil && [fc conformsToProtocol:@protocol(NSSecureCoding)]) {
				[classes addObject:fc];
			}
		}
	}
	count = objc_getClassList(NULL, 0);
	if (count > 0) {
		Class *list = calloc((size_t)count, sizeof(Class));
		if (list != NULL) {
			count = objc_getClassList(list, count);
			for (i = 0; i < count; i++) {
				const char *name = class_getName(list[i]);
				BOOL match = (name != NULL && strncmp(name, "TU", 2) == 0);
				if (!match && apphang_calls_fix_enabled() && name != NULL) {
					match = (strncmp(name, "CX", 2) == 0 || strncmp(name, "CN", 2) == 0);
				}
				if (match && [list[i] conformsToProtocol:@protocol(NSSecureCoding)]) {
					[classes addObject:list[i]];
				}
			}
			free(list);
		}
	}
	set = [classes copy];
	return set;
}

/*
 * Register the argument classes for the selectors of *this interface's own protocol* (and
 * the protocols it adopts), never for a name-keyed union of both halves of the XPC pair.
 *
 * This is the difference between a connection that lives and one that does not.  NSXPC
 * decodes an incoming message with the class set registered for (selector, argument index)
 * on the *exported* interface, and it decodes a reply the client sends back with the set
 * registered on the *remote object* interface.  A key it was not given cannot be decoded:
 * the invocation is never built and the connection is torn down, so forwardInvocation: is
 * never reached and both ends see only an invalidation (exactly the f15y trace for
 * callstatecontroller, and the reason src/ctshimd.m - the shim that does work - configures
 * its classes per protocol instead of from a flat map).
 */
static void
configure_protocol_classes(NSXPCInterface *interface, Protocol *proto, int depth)
{
	NSSet *classes = telephony_classes();
	unsigned int count = 0, i;
	struct objc_method_description *descs;
	Protocol *__unsafe_unretained *subs;

	if (interface == nil || proto == nil || depth > 8) {
		return;
	}
	for (int optional = 0; optional < 2; optional++) {
		descs = protocol_copyMethodDescriptionList(proto, optional == 0 ? YES : NO, YES, &count);
		for (i = 0; i < count; i++) {
			NSMethodSignature *signature;
			NSUInteger arguments;

			if (descs[i].name == NULL || descs[i].types == NULL) {
				continue;
			}
			signature = [NSMethodSignature signatureWithObjCTypes:descs[i].types];
			arguments = signature != nil ? [signature numberOfArguments] : 0;
			for (NSUInteger a = 2; a < arguments; a++) {
				const char *type = [signature getArgumentTypeAtIndex:a];

				if (type == NULL || type[0] != '@' || type[1] == '?') {
					continue;
				}
				@try {
					[interface setClasses:classes forSelector:descs[i].name
					    argumentIndex:a - 2 ofReply:NO];
				} @catch (__unused NSException *e) {
				}
			}
			/* The protocol spells a reply block as "@?" and says nothing about what
			 * the block carries; the launch-time replies carry TUCallCapabilitiesState,
			 * NSDictionary, NSArray.  Allow them at every reply index (0..3); NSXPC
			 * throws where the index does not exist and the @try keeps that harmless. */
			for (NSUInteger r = 0; r < 4; r++) {
				@try {
					[interface setClasses:classes forSelector:descs[i].name
					    argumentIndex:r ofReply:YES];
				} @catch (__unused NSException *e) {
				}
			}
		}
		free(descs);
	}
	subs = protocol_copyProtocolList(proto, &count);
	for (i = 0; i < count; i++) {
		configure_protocol_classes(interface, subs[i], depth + 1);
	}
	free(subs);
}

static void
configure_argument_classes(NSXPCInterface *interface)
{
	configure_protocol_classes(interface, interface.protocol, 0);
}

/*
 * f37b: Resolve Apple TelephonyUtilities' own pre-configured NSXPCInterface builders
 * (e.g. +[TUCallServicesInterface callServicesServerXPCInterface] / +[NSXPCInterface ...])
 * so complex endpoints like callstatecontroller get Apple's exact NSSecureCoding class sets
 * (including non-TU* classes like CX*, CN*, IM*, NSOrderedSet, etc.) instead of tearing down
 * the connection before forwardInvocation:.
 */
/*
 * f38 (vayu_calls_fix=1): Universal runtime discovery of Apple's TelephonyUtilities
 * NSXPCInterface builders via objc_getClassList + class_copyMethodList(metaclass).
 * Scans NSXPCInterface (categories added by TelephonyUtilities) and every class in
 * TelephonyUtilities (TU* or image path containing "TelephonyUtilities"), indexing
 * discovered 0-arg +*Interface class methods by protocol_getName(iface.protocol).
 * Populated once in main() before listeners start; read-only on XPC queues.
 */
struct tu_discovered_iface {
	Class cls;
	SEL sel;
	Protocol *proto;
	char proto_name[128];
	char source[192];
};

#define TU_DISCOVERED_MAX 64
static struct tu_discovered_iface g_tu_ifaces[TU_DISCOVERED_MAX];
static unsigned g_tu_iface_count = 0;

static BOOL
tu_selector_looks_like_xpc_interface(const char *sel_name)
{
	if (sel_name == NULL || strchr(sel_name, ':') != NULL) {
		return NO;
	}
	if (strstr(sel_name, "XPCInterface") != NULL) {
		return YES;
	}
	if (apphang_voice_f41_enabled() && (strstr(sel_name, "daemonXPCInterface") != NULL ||
	    strstr(sel_name, "Observer") != NULL || strstr(sel_name, "Delegate") != NULL) &&
	    strstr(sel_name, "Interface") != NULL) {
		return YES;
	}
	if (strstr(sel_name, "Interface") != NULL &&
	    (strstr(sel_name, "callServices") != NULL || strstr(sel_name, "CallServices") != NULL ||
	     strstr(sel_name, "Daemon") != NULL || strstr(sel_name, "Server") != NULL ||
	     strstr(sel_name, "Client") != NULL || strstr(sel_name, "Conduit") != NULL ||
	     strstr(sel_name, "CallCenter") != NULL)) {
		return YES;
	}
	return NO;
}

static void
apple_tu_discover_interfaces(void)
{
	int count;
	Class *list;
	Class xpc_cls = [NSXPCInterface class];

	if (!apphang_calls_fix_enabled()) {
		return;
	}
	g_tu_iface_count = 0;
	count = objc_getClassList(NULL, 0);
	if (count <= 0) {
		return;
	}
	list = calloc((size_t)count, sizeof(Class));
	if (list == NULL) {
		return;
	}
	count = objc_getClassList(list, count);
	for (int i = 0; i < count && g_tu_iface_count < TU_DISCOVERED_MAX; i++) {
		Class cls = list[i];
		const char *cname = class_getName(cls);
		const char *img = class_getImageName(cls);
		BOOL candidate = (cls == xpc_cls) ||
		    (cname != NULL && strncmp(cname, "TU", 2) == 0) ||
		    (img != NULL && strstr(img, "TelephonyUtilities") != NULL);
		if (!candidate) {
			continue;
		}
		Class meta = object_getClass((id)cls);
		if (meta == Nil) {
			continue;
		}
		unsigned int mcount = 0;
		Method *methods = class_copyMethodList(meta, &mcount);
		for (unsigned int m = 0; m < mcount && g_tu_iface_count < TU_DISCOVERED_MAX; m++) {
			SEL sel = method_getName(methods[m]);
			const char *sname = sel != NULL ? sel_getName(sel) : NULL;
			const char *enc = method_getTypeEncoding(methods[m]);
			if (!tu_selector_looks_like_xpc_interface(sname)) {
				continue;
			}
			if (method_getNumberOfArguments(methods[m]) != 2 || enc == NULL || enc[0] != '@') {
				continue;
			}
			@try {
				id obj = ((id (*)(id, SEL))objc_msgSend)(cls, sel);
				if (obj != nil && [obj isKindOfClass:xpc_cls]) {
					NSXPCInterface *iface = (NSXPCInterface *)obj;
					Protocol *p = iface.protocol;
					if (p != nil) {
						const char *pname = protocol_getName(p);
						struct tu_discovered_iface *slot = &g_tu_ifaces[g_tu_iface_count++];
						slot->cls = cls;
						slot->sel = sel;
						slot->proto = p;
						snprintf(slot->proto_name, sizeof(slot->proto_name), "%s",
						    pname != NULL ? pname : "?");
						snprintf(slot->source, sizeof(slot->source), "+[%s %s]",
						    cname != NULL ? cname : "?", sname);
						apphanglog("apple-iface-scan: %s -> %s", slot->source, slot->proto_name);
						if (strstr(slot->proto_name, "Server") != NULL ||
						    strstr(slot->proto_name, "Daemon") != NULL) {
							add_protocol_methods(p);
						}
					}
				}
			} @catch (NSException *e) {
				apphanglog("apple-iface-scan: +[%s %s] threw %s: %s",
				    cname ? cname : "?", sname, e.name.UTF8String, e.reason.UTF8String);
			}
		}
		free(methods);
	}
	free(list);
	apphanglog("apple-iface-scan: discovered %u native TelephonyUtilities NSXPCInterface(s)",
	    g_tu_iface_count);
}

static NSXPCInterface *
apple_tu_xpc_interface_for_protocol(NSString *protocolName, NSString *fallbackProtocol, NSString **usedSource)
{
	if (!apphang_calls_fix_enabled() || protocolName == nil || g_tu_iface_count == 0) {
		return nil;
	}
	const char *want = protocolName.UTF8String;
	const char *fb = fallbackProtocol != nil ? fallbackProtocol.UTF8String : NULL;
	/* Pass 1: exact protocol name match. */
	for (unsigned i = 0; i < g_tu_iface_count; i++) {
		if (strcmp(g_tu_ifaces[i].proto_name, want) == 0) {
			@try {
				id obj = ((id (*)(id, SEL))objc_msgSend)(g_tu_ifaces[i].cls, g_tu_ifaces[i].sel);
				if (obj != nil && [obj isKindOfClass:[NSXPCInterface class]]) {
					if (usedSource != NULL) {
						*usedSource = [NSString stringWithUTF8String:g_tu_ifaces[i].source];
					}
					return (NSXPCInterface *)obj;
				}
			} @catch (__unused NSException *e) {
			}
		}
	}
	/* Pass 2: fallback protocol name or protocol conformance (e.g. TUCallServicesXPCServer adopts TUCallCenterXPCServer). */
	Protocol *want_p = NSProtocolFromString(protocolName);
	Protocol *fb_p = fallbackProtocol != nil ? NSProtocolFromString(fallbackProtocol) : nil;
	for (unsigned i = 0; i < g_tu_iface_count; i++) {
		BOOL ok = (fb != NULL && strcmp(g_tu_ifaces[i].proto_name, fb) == 0) ||
		    (want_p != nil && protocol_conformsToProtocol(g_tu_ifaces[i].proto, want_p)) ||
		    (fb_p != nil && protocol_conformsToProtocol(g_tu_ifaces[i].proto, fb_p));
		if (ok) {
			@try {
				id obj = ((id (*)(id, SEL))objc_msgSend)(g_tu_ifaces[i].cls, g_tu_ifaces[i].sel);
				if (obj != nil && [obj isKindOfClass:[NSXPCInterface class]]) {
					if (usedSource != NULL) {
						*usedSource = [NSString stringWithUTF8String:g_tu_ifaces[i].source];
					}
					return (NSXPCInterface *)obj;
				}
			} @catch (__unused NSException *e) {
			}
		}
	}
	return nil;
}

static NSXPCInterface *
apple_tu_xpc_interface(NSString *selectorName, NSString **usedSource)
{
	static const char *const kOwners[] = {
		"NSXPCInterface",
		"TUCallServicesInterface",
		"TUCallProviderManagerXPCClient",
		"TUCallCapabilitiesXPCClient",
		"TUCallHistoryControllerXPCClient",
		"TUCallHistoryManagerXPCClient",
		"TUConversationManagerXPCClient",
		"TUNeighborhoodActivityConduitXPCClient",
	};
	if (selectorName == nil) {
		return nil;
	}
	SEL sel = NSSelectorFromString(selectorName);
	if (sel == NULL) {
		return nil;
	}
	for (unsigned i = 0; i < sizeof(kOwners) / sizeof(kOwners[0]); i++) {
		Class cls = NSClassFromString([NSString stringWithUTF8String:kOwners[i]]);
		if (cls != Nil && [cls respondsToSelector:sel]) {
			@try {
				id iface = ((id (*)(id, SEL))objc_msgSend)(cls, sel);
				if (iface != nil && [iface isKindOfClass:[NSXPCInterface class]]) {
					if (usedSource != NULL) {
						*usedSource = [NSString stringWithFormat:@"+[%s %@]",
						    kOwners[i], selectorName];
					}
					return (NSXPCInterface *)iface;
				}
			} @catch (NSException *e) {
				apphanglog("apple_tu_xpc_interface %s.%s threw %s: %s",
				    kOwners[i], selectorName.UTF8String,
				    e.name.UTF8String, e.reason.UTF8String);
			}
		}
	}
	return nil;
}

/* Call a reply block with (nil, error).  The dial reply's signature is
 * (TUCall *, NSError *) in this TelephonyUtilities; a nil call alone could be read as
 * success, so the error is what tells the UI to take its failure path. */
static void
block_reply_error(id block, id error)
{
	const char *sig = NULL, *first = NULL;
	struct block_layout *b = (struct block_layout *)block;
	int n;

	if (block == nil || b->invoke == NULL) {
		return;
	}
	n = block_argument_count(block, &sig, &first);
	apphanglog("reply %p: sig \"%s\" argc %d (error)", block, sig ? sig : "(none)", n);
	if (n == 2) {
		((void (*)(void *, void *, void *))b->invoke)(block, nil, error);
		return;
	}
	block_reply(block, nil, NO, 0);
}

/* ------------------------------------------------------------ the one number */

/* /dev/vayu-voice is the text protocol of the kernel VOICE client.  It exists only when
 * the kernel was built with vayu_voice and booted with vayu_call=2 vayu_call_dial=1; when
 * it does not exist the open fails, the line below says so, and the application still gets
 * its reply (no hang). */

static NSString *
voice_device_path(void)
{
	const char *path = getenv("APPHANG_VOICE");

	return path != NULL ? [NSString stringWithUTF8String:path] : @"/dev/vayu-voice";
}

static BOOL
voice_write_line(NSString *line, NSString **why)
{
	const char *path = voice_device_path().UTF8String;
	char buffer[128];
	int fd, n, saved;

	n = snprintf(buffer, sizeof(buffer), "%s\n", line.UTF8String);
	if (n < 0 || (size_t)n >= sizeof(buffer)) {
		if (why != NULL) {
			*why = @"the command line is too long for the device";
		}
		return NO;
	}
	fd = open(path, O_WRONLY);
	if (fd < 0) {
		saved = errno;
		if (why != NULL) {
			*why = [NSString stringWithFormat:@"open %s: %s", path, strerror(saved)];
		}
		return NO;
	}
	if (write(fd, buffer, (size_t)n) != n) {
		saved = errno;
		close(fd);
		if (why != NULL) {
			*why = [NSString stringWithFormat:@"write %s: %s", path, strerror(saved)];
		}
		return NO;
	}
	close(fd);
	return YES;
}

/* The kernel's record of the modem's calls (ioctl VAYU_VOICE_IOC_RECORD, vayu_voice_real=1): the
 * id of the call that is ringing, or of the one call there is.  Without vayu_voice_real=1 the ioctl
 * is ENOTTY and the id is 1, which is what the kernel numbers the first call. */
static unsigned
voice_record_call_id(BOOL want_incoming)
{
	const char *path = voice_device_path().UTF8String;
	struct vayu_voice_record record;
	int fd, saved;

	fd = open(path, O_RDWR);
	if (fd < 0) {
		return 1;
	}
	memset(&record, 0, sizeof(record));
	if (ioctl(fd, VAYU_VOICE_IOC_RECORD, &record) < 0) {
		saved = errno;
		close(fd);
		if (saved != ENOTTY && saved != EINVAL) {
			apphanglog("record: ioctl VAYU_VOICE_IOC_RECORD: %s; the call id is taken as 1",
			    strerror(saved));
		}
		return 1;
	}
	close(fd);
	if (record.magic != VAYU_VOICE_RECORD_MAGIC || record.version != VAYU_VOICE_RECORD_VERSION) {
		apphanglog("record: 0x%08x version %u, expected 0x%08x version %u; the call id is 1",
		    record.magic, record.version, VAYU_VOICE_RECORD_MAGIC, VAYU_VOICE_RECORD_VERSION);
		return 1;
	}
	for (uint32_t i = 0; i < record.calls && i < VAYU_VOICE_CALLS; i++) {
		const struct vayu_voice_call *call = &record.call[i];

		if (want_incoming && call->direction == VAYU_VOICE_DIRECTION_MT &&
		    (call->state == VAYU_VOICE_STATE_INCOMING || call->state == VAYU_VOICE_STATE_WAITING ||
		     call->state == VAYU_VOICE_STATE_ALERTING)) {
			return call->id;
		}
		if (!want_incoming) {
			return call->id;
		}
	}
	return 1;
}

static int
dial_hold_seconds(void)
{
	const char *text = getenv("APPHANG_DIAL_HOLD");
	int seconds;

	if (text == NULL) {
		return 45;
	}
	seconds = atoi(text);
	if (seconds < 0) {
		seconds = 0;
	}
	if (seconds > 600) {
		seconds = 600;
	}
	return seconds;
}

/* The error Phone shows when this build will not place the call. */
static id
dial_failure_error(void)
{
	return [NSError errorWithDomain:@"com.vayu.apphang" code:1 userInfo:@{
		NSLocalizedDescriptionKey: @"Calling is not available on this device"
	}];
}

/* TUDialRequest carries the number in -destinationID (a string) or in -handle, a TUHandle
 * whose -value is that string.  Both are read with objc_msgSend so this file needs no TU
 * headers. */
static NSString *
dial_destination(id request)
{
	id value;

	if (request == nil) {
		return nil;
	}
	if ([request respondsToSelector:@selector(destinationID)]) {
		value = ((id (*)(id, SEL))objc_msgSend)(request, @selector(destinationID));
		if ([value isKindOfClass:[NSString class]] && [value length] > 0) {
			return value;
		}
	}
	if ([request respondsToSelector:@selector(handle)]) {
		id handle = ((id (*)(id, SEL))objc_msgSend)(request, @selector(handle));
		if (handle != nil && [handle respondsToSelector:@selector(value)]) {
			value = ((id (*)(id, SEL))objc_msgSend)(handle, @selector(value));
			if ([value isKindOfClass:[NSString class]] && [value length] > 0) {
				return value;
			}
		}
	}
	return nil;
}

/* Digits, '+', '*' and '#': enough to compare a dialled number with the allowed one. */
static NSString *
dial_digits(NSString *value)
{
	NSMutableString *digits = [NSMutableString string];

	for (NSUInteger i = 0; i < value.length; i++) {
		unichar c = [value characterAtIndex:i];

		if ((c >= '0' && c <= '9') || c == '+' || c == '*' || c == '#') {
			[digits appendFormat:@"%C", c];
		}
	}
	return digits;
}

/* ------------------------------------------------------------ native calls */

@class AppHangServer;

static id tu_provider_identifier(id provider);
static void tu_set_status(id call, int status);
static void call_ended(unsigned call_id, const char *why);
static void push_calls_everywhere(id disconnected);
static BOOL connection_is_ready(NSXPCConnection *connection);

/*
 * The native TelephonyUtilities half (t09).  Everything here is behind
 * APPHANG_NATIVE_CALLS=1, so a run without it is byte-for-byte the old
 * behaviour (empty provider dictionary, an error at the dial).
 *
 * Why a provider and not a shortcut.  -[TUCallProviderManagerXPCClient
 * providersByIdentifier] does not read the reply of -providersByIdentifier: for
 * the live set: the daemon is expected to push it with
 * -[TUCallProviderManagerXPCClient _updateProvidersByIdentifier:
 * localProvidersByIdentifier:pairedHostDeviceProvidersByIdentifier:] over the
 * connection's *remote* object (the re dump has the client method at
 * 0x19b7955c8 and the log strings inside it: "updateProvidersByIdentifier
 * providersByIdentifier,: %@" / "...localProvidersByIdentifier: %@").  A reply
 * of @{} therefore leaves the manager with no provider at all, which is exactly
 * the failure of f15u: Phone has no provider, so the call button has no
 * provider to dial with.  So this daemon now (a) answers the reply with the
 * telephony provider and (b) pushes the same dictionary to every connected
 * client, which is what callservicesd itself does.
 */

static BOOL
native_calls_enabled(void)
{
	static int cached = -1;

	if (cached < 0) {
		cached = getenv("APPHANG_NATIVE_CALLS") != NULL ? 1 : 0;
	}
	return cached != 0;
}

/* With the kernel's vayu_call_dial=2 every number the grammar accepts may be
 * dialled; with vayu_call_dial=1 (the factory default) only vayu_call_allow.
 * This is the userland half of the same gate: by default only 0500 is offered
 * to the modem, APPHANG_DIAL_ANY=1 lifts it and leaves the kernel as the only
 * gate.  It never widens what the kernel allows. */
static BOOL
dial_any_enabled(void)
{
	const char *text = getenv("APPHANG_DIAL_ANY");
	if (text != NULL && text[0] != '0' && text[0] != 0) {
		return YES;
	}
	if (apphang_voice_f41_enabled()) {
		char args[4096];
		size_t size = sizeof(args) - 1;
		memset(args, 0, sizeof(args));
		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0) {
			args[size < sizeof(args) ? size : sizeof(args) - 1] = 0;
			return strstr(args, "vayu_call_dial=2") != NULL;
		}
	}
	return NO;
}

#define TU_PROVIDER_TELEPHONY   @"com.apple.coretelephony"
#define TU_PROVIDER_UUID        @"5E1A6C3D-2F4B-4B21-9A77-7C1E0D5B0042"
#define TU_HANDLE_TYPE_PHONE    2

/* TUCallStatus: legacy fallback constants (when vayu_calls_fix=0) and runtime-probed
 * iOS 16.5 TelephonyUtilities values (when vayu_calls_fix=1: Active=1, Held=2,
 * Sending/Dialing=3, Awaiting/Incoming=4, Disconnecting=5, Disconnected=6). */
static int g_tu_st_active        = 5;
static int g_tu_st_held          = 6;
static int g_tu_st_dialing       = 1;
static int g_tu_st_sending       = 2;
static int g_tu_st_ringing       = 3;
static int g_tu_st_incoming      = 4;
static int g_tu_st_disconnecting = 7;
static int g_tu_st_disconnected  = 8;

#define TU_CALL_STATUS_DIALING          g_tu_st_dialing
#define TU_CALL_STATUS_SENDING          g_tu_st_sending
#define TU_CALL_STATUS_RINGING          g_tu_st_ringing
#define TU_CALL_STATUS_INCOMING         g_tu_st_incoming
#define TU_CALL_STATUS_ACTIVE           g_tu_st_active
#define TU_CALL_STATUS_HELD             g_tu_st_held
#define TU_CALL_STATUS_DISCONNECTING    g_tu_st_disconnecting
#define TU_CALL_STATUS_DISCONNECTED     g_tu_st_disconnected

static void
tu_status_probe_runtime(void)
{
	if (!apphang_calls_fix_enabled()) {
		return;
	}
	/* Standard Apple TelephonyUtilities / CTCallStatus enum values. */
	g_tu_st_active        = 1;
	g_tu_st_held          = 2;
	g_tu_st_dialing       = 3;
	g_tu_st_sending       = 3;
	g_tu_st_ringing       = 4;
	g_tu_st_incoming      = 4;
	g_tu_st_disconnecting = 5;
	g_tu_st_disconnected  = 6;
	/* Self-verify against TUStringForCallStatus() in the loaded framework if exported. */
	typedef id (*tu_str_fn)(int);
	tu_str_fn fn = (tu_str_fn)dlsym(RTLD_DEFAULT, "TUStringForCallStatus");
	if (fn != NULL) {
		for (int s = 1; s <= 8; s++) {
			@try {
				id str = fn(s);
				if ([str isKindOfClass:[NSString class]]) {
					NSString *low = [(NSString *)str lowercaseString];
					if ([low rangeOfString:@"active"].location != NSNotFound) g_tu_st_active = s;
					else if ([low rangeOfString:@"held"].location != NSNotFound) g_tu_st_held = s;
					else if ([low rangeOfString:@"sending"].location != NSNotFound ||
					         [low rangeOfString:@"dialing"].location != NSNotFound) {
						g_tu_st_dialing = s; g_tu_st_sending = s;
					} else if ([low rangeOfString:@"awaiting"].location != NSNotFound ||
					           [low rangeOfString:@"incoming"].location != NSNotFound ||
					           [low rangeOfString:@"ringing"].location != NSNotFound) {
						g_tu_st_ringing = s; g_tu_st_incoming = s;
					} else if ([low rangeOfString:@"disconnecting"].location != NSNotFound) g_tu_st_disconnecting = s;
					else if ([low rangeOfString:@"disconnected"].location != NSNotFound) g_tu_st_disconnected = s;
				}
			} @catch (__unused NSException *e) {
			}
		}
	}
	apphanglog("calls: TUCallStatus map (%s): active=%d held=%d sending=%d incoming=%d disconnecting=%d disconnected=%d",
	    fn != NULL ? "TUStringForCallStatus" : "Apple TUCall.h",
	    g_tu_st_active, g_tu_st_held, g_tu_st_sending, g_tu_st_incoming,
	    g_tu_st_disconnecting, g_tu_st_disconnected);
}

static void
tu_try_set(id object, const char *name, id value)
{
	SEL sel = sel_registerName(name);

	if (object != nil && value != nil && [object respondsToSelector:sel]) {
		((void (*)(id, SEL, id))objc_msgSend)(object, sel, value);
	}
}

static void
tu_try_set_bool(id object, const char *name, BOOL value)
{
	SEL sel = sel_registerName(name);

	if (object != nil && [object respondsToSelector:sel]) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(object, sel, value);
	}
}

static void
tu_try_set_integer(id object, const char *name, long value)
{
	SEL sel = sel_registerName(name);

	if (object != nil && [object respondsToSelector:sel]) {
		((void (*)(id, SEL, long))objc_msgSend)(object, sel, value);
	}
}

/* KVC writes the ivar of a property the class does not publish a setter for
 * (callStatus, provider, callUUID ... are exactly what -[TUProxyCall
 * initWithCoder:] decodes into), so this is the framework's own mechanism, not
 * a cast of its layout. */
static void
tu_set_property(id object, NSString *key, id value)
{
	if (object == nil || value == nil) {
		return;
	}
	@try {
		[object setValue:value forKey:key];
	} @catch (NSException *e) {
		apphanglog("calls: setValue:%s forKey:%s: %s",
		    object_getClassName(object), key.UTF8String, e.reason.UTF8String);
	}
}

static id
tu_telephony_provider(void)
{
	static id provider;
	Class cls = NSClassFromString(@"TUCallProvider");
	NSSet *handle_types;

	if (provider != nil) {
		return provider;
	}
	if (cls == Nil) {
		apphanglog("calls: TUCallProvider is absent; no provider is offered");
		return nil;
	}
	provider = [[cls alloc] init];
	handle_types = [NSSet setWithObject:[NSNumber numberWithInteger:TU_HANDLE_TYPE_PHONE]];
	/* -isTelephonyProvider is a comparison of the identifier with
	 * "com.apple.coretelephony" (TUCallProvider has no ivar for it: the dump
	 * lists _identifier, _localizedName, _supportedHandleTypes, the _supports*
	 * flags ... and no _isTelephonyProvider), so the identifier is the one
	 * field that decides whether Phone treats this as the phone provider. */
	tu_try_set(provider, "setIdentifier:", TU_PROVIDER_TELEPHONY);
	tu_try_set(provider, "setUUID:",
	    [[NSUUID alloc] initWithUUIDString:TU_PROVIDER_UUID]);
	tu_try_set(provider, "setLocalizedName:", @"Phone");
	tu_try_set(provider, "setBundleIdentifier:", @"com.apple.mobilephone");
	tu_try_set(provider, "setDisplayAppBundleIdentifier:", @"com.apple.mobilephone");
	tu_try_set(provider, "setSupportedHandleTypes:", handle_types);
	tu_try_set_bool(provider, "setSupportsCurrentPlatform:", YES);
	tu_try_set_bool(provider, "setSupportsAudioOnly:", YES);
	tu_try_set_bool(provider, "setSupportsAudioAndVideo:", NO);
	tu_try_set_bool(provider, "setSupportsEmergency:", YES);
	tu_try_set_bool(provider, "setSupportsVoicemail:", NO);
	tu_try_set_bool(provider, "setSupportsRecents:", YES);
	tu_try_set_bool(provider, "setSupportsRinging:", YES);
	tu_try_set_integer(provider, "setMaximumCallGroups:", 1);
	tu_try_set_integer(provider, "setMaximumCallsPerCallGroup:", 1);
	tu_try_set(provider, "setEmergencyHandles:", [NSArray arrayWithObjects:@"112", @"911", nil]);
	apphanglog("calls: provider %s identifier %s handle types %s", object_getClassName(provider),
	    [tu_provider_identifier(provider) description].UTF8String,
	    [provider respondsToSelector:@selector(supportedHandleTypes)] ?
	    [[provider performSelector:@selector(supportedHandleTypes)] description].UTF8String : "(none)");
	return provider;
}

static id
tu_provider_identifier(id provider)
{
	if (provider != nil && [provider respondsToSelector:@selector(identifier)]) {
		return ((id (*)(id, SEL))objc_msgSend)(provider, @selector(identifier));
	}
	return nil;
}

static NSDictionary *
native_providers(void)
{
	static NSDictionary *providers;

	@synchronized ([AppHangServer class]) {
		if (providers == nil) {
			id provider = tu_telephony_provider();

			providers = provider != nil ?
			    [[NSDictionary alloc] initWithObjectsAndKeys:provider, TU_PROVIDER_TELEPHONY, nil] :
			    [[NSDictionary alloc] init];
		}
	}
	return providers;
}

/* One TUHandle whose -value is the number the dial request carried. */
static id
tu_handle(NSString *number)
{
	static Class cls;
	id handle;

	if (number == nil) {
		return nil;
	}
	if (cls == Nil) {
		cls = NSClassFromString(@"TUHandle");
	}
	if (cls == Nil) {
		return nil;
	}
	handle = [[cls alloc] init];
	tu_try_set(handle, "setValue:", number);
	tu_try_set_integer(handle, "setType:", TU_HANDLE_TYPE_PHONE);
	tu_try_set(handle, "setIsoCountryCode:", [[NSLocale currentLocale] objectForKey:NSLocaleCountryCode]);
	tu_try_set(handle, "setNormalizedValue:", dial_digits(number));
	return handle;
}

/* The state this daemon keeps for the one call it tracks (the kernel's VOICE
 * client reports one call in the record the ioctl returns; a second one would
 * be a conference this shim does not model). */
struct vayu_call_state {
	BOOL up;
	unsigned call_id;
	int status;                     /* the TUCallStatus the clients were told */
	BOOL outgoing;
	id proxy;                       /* the TUProxyCall the clients hold */
	NSString *number;               /* "" when the modem did not give one */
	NSString *uid;
	uint64_t dial_started_ms;       /* f41-04: CSFB dial grace timestamp */
	BOOL dial_write_err;            /* f42-03: native_dial() write error flag */
	BOOL saw_modem_call;            /* f42-03: modem already reported >=1 call for this dial */
	uint32_t dial_record_gen;       /* f42-03: pre-dial VAYU_VOICE_IOC_RECORD generation */
	BOOL have_dial_gen;             /* f42-03: dial_record_gen valid */
};

static struct vayu_call_state g_call;
static NSMutableArray *g_call_connections;     /* NSXPCConnection *, the call service */
static NSMutableArray *g_provider_connections; /* NSXPCConnection *, the provider manager */

static NSString *
tu_status_name(int status)
{
	/* f38: dynamic TUCallStatus names */
	if (status == TU_CALL_STATUS_ACTIVE) return @"active";
	if (status == TU_CALL_STATUS_HELD) return @"held";
	if (status == TU_CALL_STATUS_DIALING) return @"dialing";
	if (status == TU_CALL_STATUS_SENDING) return @"sending";
	if (status == TU_CALL_STATUS_INCOMING) return @"incoming";
	if (status == TU_CALL_STATUS_RINGING) return @"ringing";
	if (status == TU_CALL_STATUS_DISCONNECTING) return @"disconnecting";
	if (status == TU_CALL_STATUS_DISCONNECTED) return @"disconnected";
	return @"unknown";
}

/* ------------------------------------------------------------- the push path */

/*
 * The daemon speaks to the client over the connection's remote object, whose
 * protocol is the client half of the pair (TUCallProviderManagerXPCClient,
 * TUCallServicesInterface's).  The dumps name the methods but not always the
 * protocol, and TUCallServicesInterface declares its update as the private
 * -_updateCurrentCalls: while the protocol spells it -updateCurrentCalls:, so
 * the selector is taken from the interface the client itself exported: the one
 * that matches the prefix and the argument count wins.  Nothing is guessed at
 * compile time, so a different TelephonyUtilities build still gets its own
 * selector.
 */
static BOOL
selector_matches(NSString *name, NSArray *prefixes, int arguments)
{
	NSUInteger colons = 0;

	for (NSUInteger i = 0; i < name.length; i++) {
		if ([name characterAtIndex:i] == ':') {
			colons++;
		}
	}
	if ((int)colons != arguments) {
		return NO;
	}
	for (NSString *prefix in prefixes) {
		if ([name hasPrefix:prefix]) {
			return YES;
		}
	}
	return NO;
}

/*
 * The selector a push has to use, searched through the protocol *and every protocol it
 * adopts*.  TUCallServicesXPCClient is a union protocol (`@protocol TUCallServicesXPCClient
 * <TUCallCenterXPCClient, TURouteControllerXPCClient>` with empty @required/@optional lists),
 * so its own method list is empty: a lookup that stops at the protocol itself never finds
 * -handleCurrentCallsChanged:callDisconnected: and every push is dropped with the "the client
 * protocol has no ... method" line, which is what f15y printed instead of pushing the calls.
 */
static SEL
client_selector_in(Protocol *proto, NSArray *prefixes, int arguments, int depth)
{
	unsigned int count = 0, i;
	SEL found = NULL;

	if (proto == nil || depth > 8) {
		return NULL;
	}
	for (int optional = 0; optional < 2 && found == NULL; optional++) {
		struct objc_method_description *descs =
		    protocol_copyMethodDescriptionList(proto, optional == 0 ? YES : NO, YES, &count);

		for (i = 0; i < count && found == NULL; i++) {
			if (descs[i].name == NULL) {
				continue;
			}
			if (selector_matches(NSStringFromSelector(descs[i].name), prefixes, arguments)) {
				found = descs[i].name;
			}
		}
		free(descs);
	}
	if (found == NULL) {
		Protocol *__unsafe_unretained *subs = protocol_copyProtocolList(proto, &count);

		for (i = 0; i < count && found == NULL; i++) {
			found = client_selector_in(subs[i], prefixes, arguments, depth + 1);
		}
		free(subs);
	}
	return found;
}

static SEL
client_selector(NSXPCInterface *interface, NSArray *prefixes, int arguments)
{
	Protocol *proto = interface.protocol;

	if (proto == nil) {
		return NULL;
	}
	return client_selector_in(proto, prefixes, arguments, 0);
}

/* Call -selector with the given objects on the connection's remote proxy. */
static void
tu_push_invoke(NSXPCConnection *connection, NSArray *prefixes, NSArray *arguments)
{
	SEL sel;
	NSUInteger wanted = arguments.count;
	id proxy;
	NSMethodSignature *signature;
	NSInvocation *invocation;

	if (connection == nil) {
		return;
	}
	sel = client_selector(connection.remoteObjectInterface, prefixes, (int)wanted);
	if (sel == NULL) {
		static NSMutableSet *reported;

		NSString *key = [NSString stringWithFormat:@"%@:%lu", [prefixes componentsJoinedByString:@"|"],
		    (unsigned long)wanted];
		@synchronized ([AppHangServer class]) {
			if (reported == nil) {
				reported = [[NSMutableSet alloc] init];
			}
			if (![reported containsObject:key]) {
				[reported addObject:key];
				apphanglog("calls: the client protocol has no %s method with %lu argument(s); "
				    "nothing is pushed on this connection",
				    [prefixes componentsJoinedByString:@"/"].UTF8String, (unsigned long)wanted);
			}
		}
		return;
	}
	proxy = [connection remoteObjectProxyWithErrorHandler:^(NSError *error) {
		apphanglog("calls: push %s failed: %s", sel_getName(sel),
		    error.localizedDescription.UTF8String);
	}];
	signature = [proxy methodSignatureForSelector:sel];
	if (signature == nil || signature.numberOfArguments != wanted + 2) {
		apphanglog("calls: %s: no usable signature on the client", sel_getName(sel));
		return;
	}
	invocation = [NSInvocation invocationWithMethodSignature:signature];
	[invocation setTarget:proxy];
	[invocation setSelector:sel];
	for (NSUInteger i = 0; i < wanted; i++) {
		id argument = arguments[i];

		if (argument == [NSNull null]) {
			id nil_argument = nil;

			[invocation setArgument:&nil_argument atIndex:(NSInteger)i + 2];
		} else {
			[invocation setArgument:&argument atIndex:(NSInteger)i + 2];
		}
	}
	@try {
		[invocation invoke];
	} @catch (NSException *e) {
		apphanglog("calls: %s threw %s: %s", sel_getName(sel), e.name.UTF8String,
		    e.reason.UTF8String);
	}
}

/* The provider half: what callservicesd pushes after it has read the providers. */
static void
push_providers(NSXPCConnection *connection)
{
	NSDictionary *providers = native_providers();

	if (!native_calls_enabled() || connection == nil) {
		return;
	}
	tu_push_invoke(connection, [NSArray arrayWithObjects:@"_updateProvidersByIdentifier",
	    @"updateProvidersByIdentifier", nil],
	    [NSArray arrayWithObjects:providers, providers, [NSDictionary dictionary], nil]);
}

/* The call half: the current calls, plus the one that just went away. */
static void
push_calls(NSXPCConnection *connection, id disconnected)
{
	if (!native_calls_enabled() || connection == nil) {
		return;
	}
	/*
	 * Only a client that has already completed one reply-bearing call is pushed to.  The
	 * poll thread reaches this function for every connection in g_call_connections,
	 * including one that was accepted microseconds ago, and a message encoded for a
	 * connection whose client has not finished its handshake is answered by the client
	 * with an invalidation (f15y: three clients, three immediate invalidations).
	 */
	if (!connection_is_ready(connection)) {
		return;
	}
	@synchronized ([AppHangServer class]) {
		NSArray *calls = g_call.up && g_call.proxy != nil ?
		    [NSArray arrayWithObject:g_call.proxy] : [NSArray array];
		id gone = disconnected != nil ? disconnected : (id)[NSNull null];

		/* f15y: 20F66 TUCallCenterXPCClient has only the 2-arg handleCurrentCallsChanged:callDisconnected:;
		 * drop the dead iOS-12 1-arg updateCurrentCalls: push. */
		tu_push_invoke(connection, [NSArray arrayWithObjects:@"handleCurrentCallsChanged",
		    @"updateCurrentCalls", @"_updateCurrentCalls", nil],
		    [NSArray arrayWithObjects:calls, gone, nil]);
	}
}

static void
push_calls_everywhere(id disconnected)
{
	NSArray *snapshot;

	@synchronized ([AppHangServer class]) {
		snapshot = [g_call_connections copy];
	}
	for (NSXPCConnection *connection in snapshot) {
		push_calls(connection, disconnected);
	}
}

/* --------------------------------------------------------- the call object */

/*
 * A TUProxyCall is what callservicesd hands to Phone for every call it knows
 * about: -[TUCallServicesInterface _updateCurrentCalls:] keeps them in
 * _uniqueProxyIdentifierToProxyCall (dump, re_telephonyutilities.txt:459), and
 * Phone reads -status, -provider, -handle and -uniqueProxyIdentifier from it.
 * The class carries no model of its own -- every field is set on it -- so one
 * object per call, updated in place, is the same thing the real daemon does.
 */
static id
tu_proxy_call(NSString *uid, NSString *number, BOOL outgoing, int status)
{
	static Class cls;
	id call;

	if (cls == Nil) {
		cls = NSClassFromString(@"TUProxyCall");
	}
	if (cls == Nil) {
		apphanglog("calls: TUProxyCall is absent; no call object is made");
		return nil;
	}
	call = [[cls alloc] init];
	/* -initWithUniqueProxyIdentifier: is the public one; the designated
	 * initializer of TUCall is -initWithUniqueProxyIdentifier:
	 * endpointOnCurrentDevice:notificationCenter: (dump at 0x19b84b9e0).  Both
	 * are tried, and -init plus KVC is the last resort, so the object is always
	 * a real TUProxyCall with a real unique identifier. */
	if ([call respondsToSelector:@selector(initWithUniqueProxyIdentifier:)]) {
		call = ((id (*)(id, SEL, id))objc_msgSend)(call, @selector(initWithUniqueProxyIdentifier:), uid);
	} else {
		tu_set_property(call, @"uniqueProxyIdentifier", uid);
	}
	tu_try_set(call, "setUniqueProxyIdentifier:", uid);
	tu_set_property(call, @"provider", tu_telephony_provider());
	tu_try_set(call, "setProvider:", tu_telephony_provider());
	tu_try_set(call, "setProviderIdentifier:", TU_PROVIDER_TELEPHONY);
	tu_set_property(call, @"callUUID", [[NSUUID alloc] initWithUUIDString:uid]);
	tu_try_set(call, "setCallUUID:", [[NSUUID alloc] initWithUUIDString:uid]);
	tu_try_set(call, "setHandle:", tu_handle(number));
	tu_try_set(call, "setSourceIdentifier:", @"com.apple.mobilephone");
	tu_try_set(call, "setIsoCountryCode:", [[NSLocale currentLocale] objectForKey:NSLocaleCountryCode]);
	tu_try_set_bool(call, "setOutgoing:", outgoing);
	tu_try_set_bool(call, "setHostedOnCurrentDevice:", YES);
	tu_try_set_bool(call, "setVoicemail:", NO);
	tu_try_set_bool(call, "setIsVideo:", NO);
	tu_try_set_bool(call, "setSendingVideo:", NO);
	tu_try_set_bool(call, "setSendingAudio:", YES);
	tu_try_set_bool(call, "setUsingBaseband:", YES);
	tu_try_set_bool(call, "setBlocked:", NO);
	tu_try_set_bool(call, "setEmergency:", [number isEqualToString:@"112"] || [number isEqualToString:@"911"]);
	tu_try_set_bool(call, "setSupportsEmergencyFallback:", NO);
	tu_try_set_bool(call, "setUplinkMuted:", NO);
	tu_try_set_bool(call, "setDownlinkMuted:", NO);
	tu_try_set_bool(call, "setNeedsManualInCallSounds:", NO);
	tu_try_set_integer(call, "setTtyType:", 0);
	/* -setStartTime: takes an NSDate in this class; the ivar pair the dump
	 * shows is _dateCreated/_dateStartedConnecting/_dateConnected/_dateEnded,
	 * so all of them are set through their own keys. */
	tu_try_set(call, "setDateCreated:", [NSDate date]);
	tu_try_set(call, "setDateStartedConnecting:", [NSDate date]);
	tu_set_status(call, status);
	return call;
}

/* -status is the one field Phone's call UI branches on.  TUProxyCall stores it
 * in _callStatus and decodes it from the "callStatus" key, so the setter is
 * used when it exists and the key when it does not. */
static void
tu_set_status(id call, int status)
{
	if (call == nil) {
		return;
	}
	if ([call respondsToSelector:@selector(setStatus:)]) {
		((void (*)(id, SEL, int))objc_msgSend)(call, @selector(setStatus:), status);
	} else if ([call respondsToSelector:@selector(setCallStatus:)]) {
		((void (*)(id, SEL, int))objc_msgSend)(call, @selector(setCallStatus:), status);
	} else {
		tu_set_property(call, @"callStatus", [NSNumber numberWithInt:status]);
	}
	if (status == TU_CALL_STATUS_ACTIVE) {
		tu_try_set(call, "setDateConnected:", [NSDate date]);
		tu_try_set_bool(call, "setNeedsManualInCallSounds:", YES);
	}
	if (status == TU_CALL_STATUS_DISCONNECTED) {
		tu_try_set(call, "setDateEnded:", [NSDate date]);
	}
}

static int
tu_status_from_state(uint8_t state)
{
	switch (state) {
	case VAYU_VOICE_STATE_ORIGINATION:
	case VAYU_VOICE_STATE_SETUP:
		return TU_CALL_STATUS_DIALING;
	case VAYU_VOICE_STATE_CC_IN_PROGRESS:
	case VAYU_VOICE_STATE_ALERTING:
		return TU_CALL_STATUS_SENDING;
	case VAYU_VOICE_STATE_INCOMING:
	case VAYU_VOICE_STATE_WAITING:
		return TU_CALL_STATUS_INCOMING;
	case VAYU_VOICE_STATE_CONVERSATION:
		return TU_CALL_STATUS_ACTIVE;
	case VAYU_VOICE_STATE_HOLD:
		return TU_CALL_STATUS_HELD;
	case VAYU_VOICE_STATE_DISCONNECTING:
		return TU_CALL_STATUS_DISCONNECTING;
	case VAYU_VOICE_STATE_END:
		return TU_CALL_STATUS_DISCONNECTED;
	default:
		return TU_CALL_STATUS_DIALING;
	}
}

/* ------------------------------------------------------- the kernel's record */

/* voice_record_call_id() answers with the id and nothing else; the state machine
 * needs the whole record, so it is read again here, once per second, with no
 * logging unless the ioctl itself fails in a way that is not "not this kernel". */
static BOOL
voice_read_record(struct vayu_voice_record *record)
{
	const char *path = voice_device_path().UTF8String;
	int fd;

	fd = open(path, O_RDWR);
	if (fd < 0) {
		return NO;
	}
	memset(record, 0, sizeof(*record));
	if (ioctl(fd, VAYU_VOICE_IOC_RECORD, record) < 0) {
		close(fd);
		return NO;
	}
	close(fd);
	if (record->magic != VAYU_VOICE_RECORD_MAGIC || record->version != VAYU_VOICE_RECORD_VERSION) {
		return NO;
	}
	return YES;
}

/* Tell the clients what the modem says, and only when it changed. */
static void
call_apply(const struct vayu_voice_call *call)
{
	int status;

	if (call == NULL || call->state == VAYU_VOICE_STATE_END) {
		return;
	}
	status = tu_status_from_state(call->state);
	@synchronized ([AppHangServer class]) {
		if (!g_call.up) {
			NSString *uid = [NSString stringWithFormat:@"%08X-0000-4000-8000-%012X",
			    (unsigned)(0x7A000000u | (call->id & 0xffu)), (unsigned long long)call->id];

			g_call.up = YES;
			g_call.call_id = call->id;
			g_call.outgoing = call->direction == VAYU_VOICE_DIRECTION_MO;
			g_call.number = [NSString stringWithUTF8String:call->number];
			g_call.uid = uid;
			g_call.proxy = tu_proxy_call(uid, g_call.number, g_call.outgoing, status);
			g_call.status = status;
			g_call.saw_modem_call = YES;
			g_call.dial_write_err = NO;
			apphanglog("calls: call %u from the modem: %s, %s, number %lu digit(s), status %s",
			    call->id, g_call.outgoing ? "outgoing" : "incoming",
			    call->type == VAYU_VOICE_TYPE_VOICE_IP ? "VoLTE" : "CS",
			    (unsigned long)g_call.number.length, tu_status_name(status).UTF8String);
			push_calls_everywhere(nil);
			return;
		}
		if (g_call.call_id != call->id) {
			if (g_call.outgoing && g_call.status == TU_CALL_STATUS_DIALING) {
				apphanglog("calls: adopting modem call_id %u (was %u while dialing)", call->id, g_call.call_id);
				g_call.call_id = call->id;
			} else {
				return;
			}
		}
		/* f42-03: modem reported active call */
		g_call.saw_modem_call = YES;
		if (g_call.status != status) {
			g_call.status = status;
			tu_set_status(g_call.proxy, status);
			apphanglog("calls: call %u now %s", call->id, tu_status_name(status).UTF8String);
			push_calls_everywhere(nil);
		}
	}
}

static void
call_ended(unsigned call_id, const char *why)
{
	id gone = nil;

	@synchronized ([AppHangServer class]) {
		if (!g_call.up || (call_id != 0 && g_call.call_id != call_id)) {
			return;
		}
		gone = g_call.proxy;
		tu_set_status(gone, TU_CALL_STATUS_DISCONNECTED);
		apphanglog("calls: call %u is over (%s)", g_call.call_id, why);
		push_calls_everywhere(gone);
		g_call.up = NO;
		g_call.proxy = nil;
		g_call.number = nil;
		g_call.uid = nil;
		g_call.call_id = 0;
		g_call.status = 0;
		g_call.dial_started_ms = 0;
		g_call.dial_write_err = NO;
		g_call.saw_modem_call = NO;
		g_call.dial_record_gen = 0;
		g_call.have_dial_gen = NO;
	}
}

/* One thread for the whole daemon: the record is the only source of truth for
 * "what is the modem doing", and the kernel's own indications fill it. */
static void
voice_poll_start(void)
{
	dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{
		struct vayu_voice_record record;
		BOOL seen = NO;

		for (;;) {
			sleep(1);
			if (!native_calls_enabled() || !voice_read_record(&record)) {
				if (seen) {
					apphanglog("calls: %s went away; the poll stops reporting",
					    voice_device_path().UTF8String);
					seen = NO;
					call_ended(0, "the device went away");
				}
				continue;
			}
			if (!seen) {
				apphanglog("calls: %s is readable: %u call(s)", voice_device_path().UTF8String,
				    record.calls);
				seen = YES;
			}
			if (record.calls == 0) {
				@synchronized ([AppHangServer class]) {
					if (vayu_f42_apphang_should_end_call(apphang_voice_f41_enabled() ? true : false,
					    g_call.up ? true : false, g_call.outgoing ? true : false,
					    g_call.status == TU_CALL_STATUS_DIALING,
					    apphang_uptime_ms(), g_call.dial_started_ms, 0U,
					    g_call.dial_write_err ? true : false,
					    g_call.saw_modem_call ? true : false,
					    g_call.have_dial_gen ? true : false,
					    g_call.dial_record_gen, record.generation)) {
						call_ended(0, g_call.dial_write_err ? "dial write failed" : "the modem reports no call");
					}
				}
				continue;
			}
			for (uint32_t i = 0; i < record.calls && i < VAYU_VOICE_CALLS; i++) {
				call_apply(&record.call[i]);
			}
		}
	});
}

/* ------------------------------------------------------------ the commands */

static id
native_dial(NSString *number, NSString **failure)
{
	NSString *error = nil;
	BOOL allowed;
	unsigned call_id = 1;
	id call;

	*failure = nil;
	if (number == nil || number.length == 0) {
		*failure = @"the dial request carries no number";
		return nil;
	}
	allowed = dial_any_enabled() || [number isEqualToString:@"0500"];
	if (!allowed) {
		*failure = @"this build dials only the approved number (APPHANG_DIAL_ANY lifts it)";
		apphanglog("calls: a %lu-digit destination, masked; only 0500 is dialled",
		    (unsigned long)number.length);
		return nil;
	}
	if (getenv("APPHANG_DIAL_DRYRUN") != NULL) {
		apphanglog("calls: dial (dry run, the device is not touched)");
		*failure = @"dry run";
		return nil;
	}
	struct vayu_voice_record pre_dial_rec;
	BOOL have_pre_gen = voice_read_record(&pre_dial_rec);
	if (!voice_write_line([NSString stringWithFormat:@"dial %@", number], &error)) {
		apphanglog("calls: dial: %s", error.UTF8String);
		@synchronized ([AppHangServer class]) {
			if (g_call.up) {
				g_call.dial_write_err = YES;
			}
		}
		*failure = error;
		return nil;
	}
	apphanglog("calls: dial (%s) %lu digit(s): written to %s",
	    dial_any_enabled() ? "any number the kernel allows" : "0500 only",
	    (unsigned long)number.length, voice_device_path().UTF8String);
	@synchronized ([AppHangServer class]) {
		if (g_call.up && g_call.proxy != nil) {
			/* The modem takes one call; the previous one is hung up first. */
			call_ended(g_call.call_id, "a second dial");
		}
		call_id = voice_record_call_id(NO);
		g_call.up = YES;
		g_call.call_id = call_id;
		g_call.outgoing = YES;
		g_call.number = number;
		g_call.uid = [NSString stringWithFormat:@"%08X-0000-4000-8000-%012X",
		    (unsigned)(0x7A000000u | (call_id & 0xffu)), (unsigned long long)call_id];
		g_call.status = TU_CALL_STATUS_DIALING;
		g_call.dial_started_ms = apphang_uptime_ms();
		g_call.dial_write_err = NO;
		g_call.saw_modem_call = NO;
		g_call.have_dial_gen = have_pre_gen;
		g_call.dial_record_gen = have_pre_gen ? pre_dial_rec.generation : 0U;
		g_call.proxy = tu_proxy_call(g_call.uid, number, YES, TU_CALL_STATUS_DIALING);
		call = g_call.proxy;
	}
	push_calls_everywhere(nil);
	return call;
}

static void
native_answer(unsigned call_id, const char *why)
{
	NSString *error = nil;

	if (getenv("APPHANG_DIAL_DRYRUN") != NULL) {
		apphanglog("answer %u (%s): dry run, the device is not touched", call_id, why);
		return;
	}
	if (voice_write_line([NSString stringWithFormat:@"answer %u", call_id], &error)) {
		apphanglog("answer %u (%s): written to %s", call_id, why, voice_device_path().UTF8String);
	} else {
		apphanglog("answer %u (%s): %s", call_id, why, error.UTF8String);
	}
}

static void
native_end(unsigned call_id, const char *why)
{
	NSString *error = nil;

	if (getenv("APPHANG_DIAL_DRYRUN") != NULL) {
		apphanglog("end %u (%s): dry run, the device is not touched", call_id, why);
		return;
	}
	if (voice_write_line([NSString stringWithFormat:@"end %u", call_id], &error)) {
		apphanglog("end %u (%s): written to %s", call_id, why, voice_device_path().UTF8String);
		call_ended(call_id, why);
	} else {
		apphanglog("end %u (%s): %s", call_id, why, error.UTF8String);
	}
}

/* The DTMF grammar of the kernel device: `dtmf <id> <one digit>`. */
static void
native_dtmf(unsigned call_id, NSString *key)
{
	NSString *error = nil;
	NSString *digit = dial_digits(key);

	if (digit.length != 1) {
		apphanglog("dtmf: the key is not one digit; nothing is sent");
		return;
	}
	if (voice_write_line([NSString stringWithFormat:@"dtmf %u %@", call_id, digit], &error)) {
		apphanglog("dtmf %u %s: written to %s", call_id, digit.UTF8String,
		    voice_device_path().UTF8String);
	} else {
		apphanglog("dtmf %u %s: %s", call_id, digit.UTF8String, error.UTF8String);
	}
}

/* The route the owner picks on the in-call screen: the device's `route' verb,
 * which moves the call's DSP path between the receiver, the loudspeaker and the
 * 3.5 mm jack (vayu_voice.h, VAYU_VOICE_ROUTE_*). */
static void
native_route(NSString *where, const char *why)
{
	NSString *error = nil;

	if (voice_write_line([NSString stringWithFormat:@"route %@", where], &error)) {
		apphanglog("route %s (%s): written to %s", where.UTF8String, why,
		    voice_device_path().UTF8String);
	} else {
		apphanglog("route %s (%s): %s", where.UTF8String, why, error.UTF8String);
	}
}

/* ------------------------------------------------------- the two entry points */

/* The dial reply is (TUCall *, NSError *) in this TelephonyUtilities
 * (re_calls_xpc_exact.txt: the protocol's type string, and -dialWithRequest:
 * reply: is what Phone calls); a nil call with a nil error reads as "fine but
 * nothing happened", so exactly one of the two is ever set. */
static void
block_reply_call(id block, id call, id error)
{
	const char *sig = NULL, *first = NULL;
	struct block_layout *b = (struct block_layout *)block;
	int n;

	if (block == nil || b->invoke == NULL) {
		return;
	}
	n = block_argument_count(block, &sig, &first);
	apphanglog("reply %p: sig \"%s\" argc %d (call %s)", block, sig ? sig : "(none)", n,
	    call != nil ? object_getClassName(call) : "none");
	if (n >= 2) {
		((void (*)(void *, void *, void *))b->invoke)(block, call, error);
		return;
	}
	block_reply(block, call, call != nil, 0);
}

/*
 * -dialWithRequest:reply: -- the call button.  The request is a TUDialRequest:
 * its number is -destinationID on some builds and -handle.value (a TUHandle) on
 * others (dial_destination reads both), and it also carries -provider and
 * -video, which this shim ignores because the kernel's VOICE client takes one
 * kind of call.
 *
 * The call object is made *before* the modem is asked, so Phone's in-call
 * screen opens on a real TUProxyCall in TUCallStatusDialing and the poller then
 * walks it through Sending -> Active -> Disconnected as the modem reports.
 */
static void
handle_dial_request(NSString *service, NSString *selector, id request, id reply)
{
	NSString *destination = nil;
	NSString *digits = nil;
	NSString *failure = nil;
	id call = nil;

	@try {
		destination = dial_destination(request);
	} @catch (NSException *e) {
		apphanglog("%s: %s: reading the destination failed: %s: %s",
		    service.UTF8String, selector.UTF8String, e.name.UTF8String, e.reason.UTF8String);
	}
	digits = destination != nil ? dial_digits(destination) : nil;
	if (!native_calls_enabled()) {
		apphanglog("%s: %s: native calls are off (APPHANG_NATIVE_CALLS); the old path",
		    service.UTF8String, selector.UTF8String);
		block_reply_call(reply, nil, dial_failure_error());
		return;
	}
	if (digits.length == 0) {
		apphanglog("%s: %s: no destination this shim can read; nothing is dialled",
		    service.UTF8String, selector.UTF8String);
		block_reply_call(reply, nil, dial_failure_error());
		return;
	}
	call = native_dial(digits, &failure);
	if (call == nil) {
		id error = [NSError errorWithDomain:@"com.vayu.apphang" code:2 userInfo:
		    [NSDictionary dictionaryWithObject:(failure != nil ? failure :
			@"the modem did not accept the call") forKey:NSLocalizedDescriptionKey]];

		apphanglog("%s: %s -> (no call: %s)", service.UTF8String, selector.UTF8String,
		    failure != nil ? failure.UTF8String : "unspecified");
		block_reply_call(reply, nil, error);
		return;
	}
	apphanglog("%s: %s -> %s (status %s)", service.UTF8String, selector.UTF8String,
	    object_getClassName(call), tu_status_name(g_call.status).UTF8String);
	block_reply_call(reply, call, nil);
}

/* Answer, hang up, DTMF and the audio route: the four verbs the kernel device
 * has.  The call is the one this daemon tracks; a second one is not modelled,
 * which matches the kernel's one-call record. */
static void
handle_call_selector(NSString *service, NSString *selector, NSInvocation *inv)
{
	BOOL answer = [selector hasPrefix:@"answerCall"] || [selector hasPrefix:@"acceptCall"] ||
	    [selector hasPrefix:@"answerIncomingCall"];
	BOOL end = [selector hasPrefix:@"disconnectCall"] || [selector hasPrefix:@"disconnectAllCalls"] ||
	    [selector hasPrefix:@"disconnectCurrentCall"] || [selector hasPrefix:@"endCall"];
	BOOL dtmf = [selector rangeOfString:@"DTMF"].location != NSNotFound ||
	    [selector rangeOfString:@"DTMFTone"].location != NSNotFound;
	BOOL route = [selector rangeOfString:@"AudioOutput"].location != NSNotFound ||
	    [selector rangeOfString:@"AudioRoute"].location != NSNotFound ||
	    [selector rangeOfString:@"Speaker"].location != NSNotFound ||
	    (apphang_calls_fix_enabled() &&
	     [selector hasPrefix:@"pickRouteWithUniqueIdentifier"]);
	unsigned call_id;
	BOOL up;

	@synchronized ([AppHangServer class]) {
		up = g_call.up;
		call_id = g_call.up ? g_call.call_id : voice_record_call_id(answer);
	}
	if (answer) {
		native_answer(call_id, selector.UTF8String);
		return;
	}
	if (end) {
		native_end(call_id, selector.UTF8String);
		return;
	}
	if (dtmf) {
		NSString *key = nil;

		for (NSUInteger i = 2; i < inv.methodSignature.numberOfArguments; i++) {
			const char *type = [inv.methodSignature getArgumentTypeAtIndex:i];
			__unsafe_unretained id argument = nil;

			if (type == NULL || type[0] != '@') {
				continue;
			}
			[inv getArgument:&argument atIndex:i];
			if ([argument isKindOfClass:[NSString class]] && dial_digits(argument).length == 1) {
				key = argument;
			}
		}
		if (key != nil) {
			native_dtmf(call_id, key);
		} else {
			apphanglog("%s: %s: no single-digit key in the request", service.UTF8String,
			    selector.UTF8String);
		}
		return;
	}
	if (route) {
		/* The knob the in-call screen has: the loudspeaker is the one choice
		 * this shim can act on without reading the device's own route field. */
		NSString *where = [selector rangeOfString:@"Speaker"].location != NSNotFound ?
		    @"speaker" : @"earpiece";
		BOOL known_route = [selector rangeOfString:@"Speaker"].location != NSNotFound;
		for (NSUInteger ri = 2; ri < inv.methodSignature.numberOfArguments; ri++) {
			const char *rtype = [inv.methodSignature getArgumentTypeAtIndex:ri];
			__unsafe_unretained id rarg = nil;
			NSString *lower;
			if (rtype == NULL || rtype[0] != '@' || rtype[1] == '?') continue;
			[inv getArgument:&rarg atIndex:ri];
			if (![rarg isKindOfClass:[NSString class]]) continue;
			lower = [rarg lowercaseString];
			if ([lower rangeOfString:@"speaker"].location != NSNotFound ||
			    [lower rangeOfString:@"loudspeaker"].location != NSNotFound) {
				where = @"speaker"; known_route = YES; break;
			}
			if ([lower rangeOfString:@"headphone"].location != NSNotFound ||
			    [lower rangeOfString:@"headset"].location != NSNotFound ||
			    [lower rangeOfString:@"jack"].location != NSNotFound) {
				where = @"headset"; known_route = YES; break;
			}
			if ([lower rangeOfString:@"receiver"].location != NSNotFound ||
			    [lower rangeOfString:@"earpiece"].location != NSNotFound) {
				where = @"earpiece"; known_route = YES; break;
			}
		}
		if (!known_route &&
		    [selector rangeOfString:@"setCurrentAudioOutputDevice"].location != NSNotFound) {
			apphanglog("%s: %s: audio output UID not speaker/headset/receiver; keeping current route",
			    service.UTF8String, selector.UTF8String);
			return;
		}

		if (up) {
			native_route(where, selector.UTF8String);
		}
		return;
	}
	apphanglog("%s: %s: no device verb for this selector", service.UTF8String,
	    selector.UTF8String);
}

/* A connection that has completed one reply-bearing call: only such a client may be pushed
 * to.  A push sent to a connection that has not answered anything yet is what f15y saw as an
 * instant invalidation, so every push path asks this set first. */
static NSMutableSet *g_ready_connections;

static BOOL
connection_is_ready(NSXPCConnection *connection)
{
	BOOL ready;

	if (connection == nil) {
		return NO;
	}
	@synchronized ([AppHangServer class]) {
		ready = g_ready_connections != nil && [g_ready_connections containsObject:connection];
	}
	return ready;
}

static void
connection_set_ready(NSXPCConnection *connection)
{
	if (connection == nil) {
		return;
	}
	@synchronized ([AppHangServer class]) {
		if (g_ready_connections == nil) {
			g_ready_connections = [[NSMutableSet alloc] init];
		}
		[g_ready_connections addObject:connection];
	}
}

/* A connection that went away: it must not be reached again, neither by a push nor by the
 * "N connection(s) known" count. */
static void
unregister_connection(NSXPCConnection *connection)
{
	if (connection == nil) {
		return;
	}
	@synchronized ([AppHangServer class]) {
		if (g_ready_connections != nil) {
			[g_ready_connections removeObject:connection];
		}
		if (g_call_connections != nil) {
			[g_call_connections removeObjectIdenticalTo:connection];
		}
		if (g_provider_connections != nil) {
			[g_provider_connections removeObjectIdenticalTo:connection];
		}
	}
}

/* Every connection of the two call services is kept so a state change can be
 * pushed to all of them: Phone, InCallService and SpringBoard all hold one. */
static void
register_connection(NSXPCConnection *connection, BOOL call_service)
{
	if (!native_calls_enabled()) {
		return;
	}
	@synchronized ([AppHangServer class]) {
		NSMutableArray *list = call_service ? g_call_connections : g_provider_connections;

		if (list == nil) {
			list = [[NSMutableArray alloc] init];
			if (call_service) {
				g_call_connections = list;
			} else {
				g_provider_connections = list;
			}
		}
		[list addObject:connection];
		apphanglog("calls: %lu %s connection(s) known", (unsigned long)list.count,
		    call_service ? "call" : "provider");
	}
	/*
	 * No push here.  register_connection() runs before [connection resume], and a message
	 * encoded for a client that has not answered anything yet is what the f15y run lost
	 * three connections to; the provider push is made from -forwardInvocation: after the
	 * client's own first reply-bearing call instead.
	 */
}

/* --------------------------------------------------------------- the answers */

static id
capabilities_state(void)
{
	Class cls = NSClassFromString(@"TUCallCapabilitiesState");
	id state;

	if (cls == Nil) {
		return nil;
	}
	state = [[cls alloc] init];
	@try {
		/* Telephony is present through ctshimd; FaceTime/relay are not.  The class
		 * exposes these as setters (dump: TUCallCapabilitiesState @0x1e206d800). */
		[state setSupportsBasebandCalling:YES];
		[state setSupportsPrimaryCalling:YES];
		[state setSupportsDisplayingTelephonyCalls:YES];
		[state setSupportsCellularData:YES];
		[state setCtCapabilitiesValid:YES];
		[state setSupportsDisplayingFaceTimeAudioCalls:NO];
		[state setSupportsDisplayingFaceTimeVideoCalls:NO];
		[state setFaceTimeAudioAvailable:NO];
		[state setFaceTimeVideoAvailable:NO];
		[state setRelayCallingEnabled:NO];
		[state setSupportsRelayCalling:NO];
		[state setSupportsTelephonyRelayCalling:NO];
		[state setSupportsFaceTimeAudioRelayCalling:NO];
		[state setSupportsFaceTimeVideoRelayCalling:NO];
		[state setEmergencyCallbackModeEnabled:NO];
	} @catch (__unused NSException *e) {
	}
	return state;
}

static id
result_for(NSString *service, NSString *sel, BOOL *valid)
{
	*valid = NO;

	if ([service rangeOfString:@"callcapabilities"].location != NSNotFound &&
	    [sel hasPrefix:@"callCapabilitiesState"]) {
		id state = capabilities_state();
		*valid = state != nil;
		return state;
	}
	if ([service rangeOfString:@"callprovidermanager"].location != NSNotFound &&
	    [sel hasPrefix:@"providersByIdentifier"]) {
		/* The telephony provider itself, not @{}: without it Phone's call
		 * button has no provider to dial with (that was f15u). */
		*valid = YES;
		return native_calls_enabled() ? native_providers() : (id)@{};
	}
	if ([service rangeOfString:@"callstatecontroller"].location != NSNotFound &&
	    [sel hasPrefix:@"requestInitialState"]) {
		*valid = YES;
		if (native_calls_enabled()) {
			@synchronized ([AppHangServer class]) {
				id call = g_call.up ? g_call.proxy : nil;

				return call != nil ? [NSArray arrayWithObject:call] : (id)@[];
			}
		}
		return @[];
	}
	if (([service rangeOfString:@"callhistorymanager"].location != NSNotFound ||
	     [service rangeOfString:@"callhistorycontroller"].location != NSNotFound) &&
	    ([sel hasPrefix:@"recentCalls"] || [sel hasPrefix:@"callHistory"])) {
		*valid = YES;
		return @[];
	}
	/* Every other selector is answered with (nil[, nil]) by the caller; a reply block
	 * that exists is still invoked, so no client waits for a daemon that is not there. */
	return nil;
}

/*
 * APPHANG_SELECTORS=1: one line per accepted connection saying how many selectors the
 * exported protocol really resolves to in this process.  A client that calls a selector of a
 * protocol the runtime did not register is answered "selector not found" by NSXPC, and
 * nothing else in this file would say so: the failure looks exactly like the trace of f15y
 * (accept, then invalidation, no forwardInvocation: line at all).
 */
static unsigned int
protocol_selector_count(Protocol *proto, int depth)
{
	unsigned int count = 0, total = 0, i;
	struct objc_method_description *descs;
	Protocol *__unsafe_unretained *subs;

	if (proto == NULL || depth > 8) {
		return 0;
	}
	for (int optional = 0; optional < 2; optional++) {
		descs = protocol_copyMethodDescriptionList(proto, optional == 0 ? YES : NO, YES, &count);
		total += count;
		free(descs);
	}
	subs = protocol_copyProtocolList(proto, &count);
	for (i = 0; i < count; i++) {
		total += protocol_selector_count(subs[i], depth + 1);
	}
	free(subs);
	return total;
}

@interface AppHangServer : NSObject {
@public
	NSXPCConnection *connection;    /* the connection this object answers on */
	Protocol        *exportedProtocol; /* what this connection exports, for -conformsToProtocol: */
	BOOL             pushed;        /* the first call push has been sent */
}
@property (nonatomic, copy) NSString *serviceName;
@end

/*
 * NSXPC's exported-object path asks the object it exports whether it is the thing the
 * interface says it is.  This object answers every selector of the protocol through
 * -forwardInvocation:, so the honest answer is "yes, for that protocol and the ones it
 * adopts" - and "no" for anything else, including the client half of the pair, which the
 * flat map used to hand out as well.
 */
static BOOL
conforms_to_protocol(Protocol *proto, Protocol *wanted, int depth)
{
	unsigned int count = 0, i;
	BOOL answer = NO;

	if (proto == NULL || wanted == NULL || depth > 8) {
		return NO;
	}
	if (protocol_isEqual(proto, wanted)) {
		return YES;
	}
	Protocol *__unsafe_unretained *subs = protocol_copyProtocolList(proto, &count);

	for (i = 0; i < count && !answer; i++) {
		answer = conforms_to_protocol(subs[i], wanted, depth + 1);
	}
	free(subs);
	return answer;
}

@implementation AppHangServer

- (BOOL)conformsToProtocol:(Protocol *)protocol
{
	if (exportedProtocol != NULL && conforms_to_protocol(exportedProtocol, protocol, 0)) {
		return YES;
	}
	return [super conformsToProtocol:protocol];
}

- (BOOL)respondsToSelector:(SEL)sel
{
	if (g_method_types[NSStringFromSelector(sel)] != nil) {
		return YES;
	}
	return [super respondsToSelector:sel];
}

- (NSMethodSignature *)methodSignatureForSelector:(SEL)sel
{
	NSString *types = g_method_types[NSStringFromSelector(sel)];

	if (types != nil) {
		return [NSMethodSignature signatureWithObjCTypes:types.UTF8String];
	}
	return [super methodSignatureForSelector:sel];
}

- (void)forwardInvocation:(NSInvocation *)inv
{
	NSString *sel = NSStringFromSelector([inv selector]);
	NSMethodSignature *sig = [inv methodSignature];
	NSUInteger count = [sig numberOfArguments];
	id reply = nil;
	id result;
	BOOL valid = NO;

	for (NSUInteger i = 2; i < count; i++) {
		const char *type = [sig getArgumentTypeAtIndex:i];
		if (type != NULL && type[0] == '@' && type[1] == '?') {
			__unsafe_unretained id block = nil;
			[inv getArgument:&block atIndex:i];
			reply = block;
			break;
		}
	}

	/* Phone's call button: -dialWithRequest:reply:.  handle_dial_request reads
	 * the TUDialRequest, asks the modem through /dev/vayu-voice and replies
	 * with a real TUProxyCall in TUCallStatusDialing. */
	if ([self.serviceName rangeOfString:@"callstatecontroller"].location != NSNotFound &&
	    [sel hasPrefix:@"dialWithRequest"]) {
		__unsafe_unretained id request = nil;

		if (count > 2) {
			[inv getArgument:&request atIndex:2];
		}
		handle_dial_request(self.serviceName, sel, request, reply);
		return;
	}

	/* The green button, the red button, the keypad and the route knob: the
	 * selectors of TUCallServicesXPCServer / TUCallCenterXPCServer that have a
	 * verb on the kernel's device.  handle_call_selector matches them by
	 * prefix, so the exact spelling of this TelephonyUtilities is what it
	 * uses. */
	if ([self.serviceName rangeOfString:@"callstatecontroller"].location != NSNotFound &&
	    native_calls_enabled()) {
		handle_call_selector(self.serviceName, sel, inv);
	}

	if (reply == nil) {
		/* A void method without a reply block: give the invocation a defined
		 * zero return value so NSXPC's automatic reply is well formed. */
		NSUInteger length = [sig methodReturnLength];
		if (length > 0) {
			void *zero = calloc(1, length);
			if (zero != NULL) {
				[inv setReturnValue:zero];
				free(zero);
			}
		}
		@synchronized ([AppHangServer class]) {
			static NSMutableSet *seen;
			NSString *key = [NSString stringWithFormat:@"%@: %@", self.serviceName, sel];
			if (seen == nil) {
				seen = [[NSMutableSet alloc] init];
			}
			if (![seen containsObject:key]) {
				[seen addObject:key];
				apphanglog("%s: %s (no reply block)", self.serviceName.UTF8String, sel.UTF8String);
			}
		}
		return;
	}
	@try {
		result = result_for(self.serviceName, sel, &valid);
		apphanglog("%s: %s -> %s", self.serviceName.UTF8String, sel.UTF8String,
		    valid ? object_getClassName(result) : "(nil)");
		block_reply(reply, result, valid, 0);
		/*
		 * The client has now completed a round trip on this connection, so a push can no
		 * longer land before its handshake.  What the handshake is, and what is pushed once
		 * it has been seen, is the pair's own business:
		 *
		 *   callstatecontroller  -requestInitialState:  -> the calls that are up
		 *   callprovidermanager  -providersByIdentifier: -> the providers (the real daemon
		 *                          pushes them because the client does not read the reply)
		 */
		if (connection != nil) {
			BOOL call_service =
			    [self.serviceName rangeOfString:@"callstatecontroller"].location != NSNotFound;
			BOOL prov_service =
			    [self.serviceName rangeOfString:@"callprovidermanager"].location != NSNotFound;

			connection_set_ready(connection);
			if (!pushed && call_service && [sel hasPrefix:@"requestInitialState"]) {
				pushed = YES;
				push_calls(connection, nil);
			} else if (!pushed && prov_service && [sel hasPrefix:@"providersByIdentifier"]) {
				pushed = YES;
				push_providers(connection);
			}
		}
	} @catch (NSException *e) {
		apphanglog("%s: %s exception %s: %s; replying nil",
		    self.serviceName.UTF8String, sel.UTF8String,
		    e.name.UTF8String, e.reason.UTF8String);
		block_reply(reply, nil, NO, 0);
	}
}

@end

/* ------------------------------------------------------- connection counting */

/* A client that gets an NSXPC error does not back off: in d1081c3 the error-only
 * identityservicesd.embedded.auth was accepted 36 113 times in nine minutes.  There are
 * no error-only names left, but a protocol client can still loop; this prints the first
 * 20 events of each kind and then every 1000th, so the console (and the run log) survives
 * a loop while still showing that it happens. */
static NSMutableDictionary *g_connection_counts;

static NSUInteger
count_connection_event(NSString *service, const char *event)
{
	NSString *key = [NSString stringWithFormat:@"%@:%s", service, event];
	NSUInteger count;

	@synchronized (g_connection_counts) {
		count = [g_connection_counts[key] unsignedIntegerValue] + 1;
		g_connection_counts[key] = [NSNumber numberWithUnsignedInteger:count];
	}
	return count;
}

static BOOL
connection_event_is_printed(NSUInteger count)
{
	return count <= 20 || (count % 1000) == 0;
}

@interface AppHangNoService : NSObject <NSXPCListenerDelegate>
@property (nonatomic, copy) NSString *serviceName;
@end

@implementation AppHangNoService

- (BOOL)listener:(NSXPCListener *)listener shouldAcceptNewConnection:(NSXPCConnection *)connection
{
	BOOL refuse = getenv("APPHANG_REFUSE") != NULL;
	NSString *protocol_name = nil;
	NSString *server_iface_sel = nil;
	NSString *client_iface_sel = nil;
	Protocol *proto = nil;
	NSUInteger accepts;

	if (refuse) {
		accepts = count_connection_event(self.serviceName, "accept");
		if (connection_event_is_printed(accepts)) {
			apphanglog("%s: connection from pid %d refused (no service)",
			    self.serviceName.UTF8String, connection.processIdentifier);
		}
		return NO;
	}

	if ([self.serviceName rangeOfString:@"callcapabilities"].location != NSNotFound) {
		protocol_name = @"TUCallCapabilitiesXPCServer";
		server_iface_sel = @"callCapabilitiesServerXPCInterface";
		client_iface_sel = @"callCapabilitiesClientXPCInterface";
	} else if ([self.serviceName rangeOfString:@"callprovidermanager"].location != NSNotFound) {
		protocol_name = @"TUCallProviderManagerXPCServer";
		server_iface_sel = @"callProviderManagerServerXPCInterface";
		client_iface_sel = @"callProviderManagerClientXPCInterface";
	} else if ([self.serviceName rangeOfString:@"callstatecontroller"].location != NSNotFound) {
		/* f15y/f37b: 20F66 callstatecontroller serves TUCallServicesXPCServer via callServicesServerXPCInterface. */
		protocol_name = @"TUCallServicesXPCServer";
		server_iface_sel = @"callServicesServerXPCInterface";
		client_iface_sel = @"callServicesClientXPCInterface";
	} else if ([self.serviceName rangeOfString:@"callhistorymanager"].location != NSNotFound) {
		protocol_name = @"TUCallHistoryManagerXPCServer";
		server_iface_sel = @"callHistoryManagerServerXPCInterface";
		client_iface_sel = @"callHistoryManagerClientXPCInterface";
	} else if ([self.serviceName rangeOfString:@"callhistorycontroller"].location != NSNotFound) {
		protocol_name = @"TUCallHistoryControllerXPCServer";
		server_iface_sel = @"callHistoryControllerServerXPCInterface";
		client_iface_sel = @"callHistoryControllerClientXPCInterface";
	} else if ([self.serviceName rangeOfString:@"conversationmanager"].location != NSNotFound) {
		protocol_name = @"TUConversationManagerXPCServer";
		server_iface_sel = @"conversationManagerServerXPCInterface";
		client_iface_sel = @"conversationManagerClientXPCInterface";
	} else if ([self.serviceName rangeOfString:@"momentscontroller"].location != NSNotFound) {
		protocol_name = @"TUMomentsControllerXPCServer";
	} else if ([self.serviceName rangeOfString:@"reportingcontroller"].location != NSNotFound) {
		protocol_name = @"TUReportingControllerXPCServer";
	} else if ([self.serviceName rangeOfString:@"usernotificationprovider"].location != NSNotFound) {
		protocol_name = @"TUUserNotificationsProviderXPCServer";
	} else if ([self.serviceName rangeOfString:@"neighborhood-activities"].location != NSNotFound) {
		protocol_name = @"TUNeighborhoodActivityConduitXPCServer";
	}
	if (protocol_name != nil) {
		proto = NSProtocolFromString(protocol_name);
	}

	@try {
		NSString *srv_src = nil;
		NSXPCInterface *apple_srv = apple_tu_xpc_interface(server_iface_sel, &srv_src);
		if (apple_srv == nil && protocol_name != nil) {
			NSString *fb = [protocol_name isEqualToString:@"TUCallServicesXPCServer"] ?
			    @"TUCallCenterXPCServer" : nil;
			apple_srv = apple_tu_xpc_interface_for_protocol(protocol_name, fb, &srv_src);
		}
		if (apple_srv != nil && apple_srv.protocol != nil) {
			proto = apple_srv.protocol;
		}
		if (proto != nil) {
			NSXPCInterface *interface = apple_srv;
			AppHangServer *server = [[AppHangServer alloc] init];
			__unsafe_unretained NSXPCConnection *watched = connection;
			NSString *service = self.serviceName;
			NSString *cli_src = @"none";

			if (interface == nil) {
				interface = [NSXPCInterface interfaceWithProtocol:proto];
				configure_argument_classes(interface);
				srv_src = @"manual";
			}
			if (getenv("APPHANG_SELECTORS") != NULL) {
				apphanglog("%s: %s resolves to %u selector(s) here (%lu in the map)",
				    self.serviceName.UTF8String, protocol_name.UTF8String,
				    protocol_selector_count(proto, 0), (unsigned long)g_method_types.count);
			}
			server.serviceName = self.serviceName;
			server->connection = connection;
			server->exportedProtocol = proto;
			connection.exportedInterface = interface;
			connection.exportedObject = server;
			/* The other direction: the daemon pushes providers and calls
			 * over the connection's remote object, whose protocol is the
			 * client half of the pair.  Prefer Apple's native *ClientXPCInterface
			 * when available so every client-side NSSecureCoding class matches. */
			if (native_calls_enabled() || client_iface_sel != nil) {
				NSString *apple_cli_src = nil;
				NSXPCInterface *remote = apple_tu_xpc_interface(client_iface_sel, &apple_cli_src);
				if (remote == nil && apphang_calls_fix_enabled()) {
					NSString *cli_proto = nil;
					NSString *cli_fb = nil;
					if ([self.serviceName rangeOfString:@"callstatecontroller"].location != NSNotFound) {
						cli_proto = @"TUCallServicesXPCClient";
						cli_fb = @"TUCallCenterXPCClient";
					} else if ([self.serviceName rangeOfString:@"callprovidermanager"].location != NSNotFound) {
						cli_proto = @"TUCallProviderManagerXPCClient";
					} else if ([self.serviceName rangeOfString:@"callcapabilities"].location != NSNotFound) {
						cli_proto = @"TUCallCapabilitiesXPCClient";
					} else if ([self.serviceName rangeOfString:@"neighborhood-activities"].location != NSNotFound) {
						cli_proto = @"TUNeighborhoodActivityConduitXPCClient";
					}
					if (cli_proto != nil) {
						remote = apple_tu_xpc_interface_for_protocol(cli_proto, cli_fb, &apple_cli_src);
					}
				}

				if (remote != nil) {
					connection.remoteObjectInterface = remote;
					cli_src = apple_cli_src;
				} else if (native_calls_enabled()) {
					NSString *client_name = nil;

					if ([self.serviceName rangeOfString:@"callprovidermanager"].location != NSNotFound) {
						client_name = @"TUCallProviderManagerXPCClient";
					} else if ([self.serviceName rangeOfString:@"callstatecontroller"].location != NSNotFound) {
						client_name = @"TUCallServicesXPCClient";
					}
					if (client_name != nil) {
						Protocol *client = NSProtocolFromString(client_name);
						Protocol *pair = client != nil ? client :
						    NSProtocolFromString(@"TUCallCenterXPCClient");

						if (pair != nil) {
							remote = [NSXPCInterface interfaceWithProtocol:pair];
							configure_argument_classes(remote);
							connection.remoteObjectInterface = remote;
							cli_src = @"manual";
						} else {
							apphanglog("%s: no client protocol; the push is off",
							    self.serviceName.UTF8String);
						}
					}
				}
			}
			accepts = count_connection_event(service, "accept");
			if (connection_event_is_printed(accepts)) {
				apphanglog("%s: serving %s (pid %d, srv=%s, cli=%s)", service.UTF8String,
				    protocol_name.UTF8String, connection.processIdentifier,
				    srv_src.UTF8String, cli_src.UTF8String);
			} else if (accepts == 21) {
				apphanglog("%s: more than 20 connections; further accepts and "
				    "invalidations are counted, not printed (every 1000th)",
				    service.UTF8String);
			}
			if ([self.serviceName rangeOfString:@"callstatecontroller"].location != NSNotFound) {
				register_connection(connection, YES);
			} else if ([self.serviceName rangeOfString:@"callprovidermanager"].location != NSNotFound) {
				register_connection(connection, NO);
			}
			[connection setInvalidationHandler:^{
				NSUInteger invalidations =
				    count_connection_event(service, "invalidate");

				/*
				 * The connection is dropped from both lists and from the handshake set: a dead
				 * connection that stays in g_call_connections is walked by the poll thread on
				 * every call-state change for the rest of the boot (and "calls: N call
				 * connection(s) known" then counts clients that are long gone).
				 */
				unregister_connection(watched);
				if (connection_event_is_printed(invalidations)) {
					apphanglog("%s: connection from pid %d invalidated",
					    service.UTF8String, watched.processIdentifier);
				}
			}];
			/* An interruption is a dead peer that may come back; it is worth a line because
			 * it is the one event that explains a client which reconnects in a loop. */
			[connection setInterruptionHandler:^{
				apphanglog("%s: connection from pid %d interrupted", service.UTF8String,
				    watched.processIdentifier);
			}];
		} else {
			/* No TU protocol for this name.  In d1081c3 an error-only interface made
			 * the clients reconnect 34 times a second; an absent service is cheaper. */
			accepts = count_connection_event(self.serviceName, "no-protocol");
			if (connection_event_is_printed(accepts)) {
				apphanglog("%s: no TU protocol; connection from pid %d refused",
				    self.serviceName.UTF8String, connection.processIdentifier);
			}
			return NO;
		}
		[connection resume];
		return YES;
	} @catch (NSException *e) {
		apphanglog("%s: exception while accepting pid %d: %s: %s",
		    self.serviceName.UTF8String, connection.processIdentifier,
		    e.name.UTF8String, e.reason.UTF8String);
		return NO;
	}
}

@end

static NSString *const kNoServiceNames[] = {
	/* Only names whose server protocol is in TelephonyUtilities and whose launch-time
	 * questions this daemon can answer with valid objects.  d1081c3 showed that an
	 * "error-only" name is worse than an absent one: the clients reconnect in a tight
	 * loop (36 113 accepts/35 433 invalidations for identityservicesd.embedded.auth in
	 * nine minutes).  Every other name is deliberately left to "No such process". */
	@"com.apple.telephonyutilities.callservicesdaemon.callcapabilities",
	@"com.apple.telephonyutilities.callservicesdaemon.callstatecontroller",
	@"com.apple.telephonyutilities.callservicesdaemon.callprovidermanager",
	@"com.apple.telephonyutilities.callservicesdaemon.conversationmanager",
	@"com.apple.telephonyutilities.callservicesdaemon.callhistorymanager",
	@"com.apple.telephonyutilities.callservicesdaemon.callhistorycontroller",
	@"com.apple.telephonyutilities.callservicesdaemon.momentscontroller",
	@"com.apple.telephonyutilities.callservicesdaemon.reportingcontroller",
	@"com.apple.telephonyutilities.callservicesdaemon.usernotificationprovider",
	@"com.apple.telephonyutilities.callservicesdaemon.neighborhood-activities",
};

int
main(int argc, char **argv)
{
	@autoreleasepool {
		NSMutableArray *listeners = [NSMutableArray array];
		NSMutableArray *delegates = [NSMutableArray array];
		void *tu;

		apphanglog("start: pid %d, %u no-service names",
		    getpid(), (unsigned)(sizeof(kNoServiceNames) / sizeof(kNoServiceNames[0])));

		g_method_types = [NSMutableDictionary dictionary];
		g_connection_counts = [[NSMutableDictionary alloc] init];
		tu = dlopen("/System/Library/PrivateFrameworks/TelephonyUtilities.framework/TelephonyUtilities",
		    RTLD_NOW);
		apphanglog("TelephonyUtilities: %s", tu != NULL ? "loaded" : dlerror());
		if (tu != NULL) {
			/*
			 * The server half only.  The map answers -respondsToSelector: and
			 * -methodSignatureForSelector: for the object the connection exports, so adding a
			 * *client* protocol here made AppHangServer claim methods it can never receive
			 * (-handleCurrentCallsChanged:callDisconnected: and friends).  The selector of a
			 * push is looked up in the client protocol itself (client_selector_in), which needs
			 * no map at all and now walks the adopted protocols.
			 */
			const char *protocols[] = {
				"TUCallCapabilitiesXPCServer", "TUCallProviderManagerXPCServer",
				"TUCallCenterXPCServer", "TUCallServicesXPCServer",
				"TUCallHistoryManagerXPCServer",
				"TUCallHistoryControllerXPCServer", "TUConversationManagerXPCServer",
				"TUMomentsControllerXPCServer", "TUReportingControllerXPCServer",
				"TUUserNotificationsProviderXPCServer",
				"TUNeighborhoodActivityConduitXPCServer",
			};
			for (unsigned i = 0; i < sizeof(protocols) / sizeof(protocols[0]); i++) {
				Protocol *p = NSProtocolFromString([NSString stringWithUTF8String:protocols[i]]);
				if (p != nil) {
					add_protocol_methods(p);
				} else {
					apphanglog("protocol %s: not found", protocols[i]);
				}
			}
			/* f37b: Pre-populate g_method_types from Apple's native *ServerXPCInterface
			 * protocols before listeners start so background XPC queues read a frozen map. */
			const char *srv_ifaces[] = {
				"callServicesServerXPCInterface",
				"callProviderManagerServerXPCInterface",
				"callCapabilitiesServerXPCInterface",
				"callHistoryControllerServerXPCInterface",
				"callHistoryManagerServerXPCInterface",
				"conversationManagerServerXPCInterface",
			};
			for (unsigned i = 0; i < sizeof(srv_ifaces) / sizeof(srv_ifaces[0]); i++) {
				NSString *src = nil;
				NSXPCInterface *iface = apple_tu_xpc_interface(
				    [NSString stringWithUTF8String:srv_ifaces[i]], &src);
				if (iface != nil && iface.protocol != nil) {
					add_protocol_methods(iface.protocol);
					apphanglog("apple-iface: %s -> %s", src.UTF8String,
					    protocol_getName(iface.protocol));
				}
			}
			apple_tu_discover_interfaces();
			tu_status_probe_runtime();
		}
		apphanglog("protocol map: %lu selectors", (unsigned long)g_method_types.count);
		{
			const char *voice = voice_device_path().UTF8String;

			apphanglog("voice: %s %s; dial 0500 %s; hold %d s", voice,
			    access(voice, W_OK) == 0 ? "present and writable" :
			    "absent (a dial will fail fast, the reply still comes)",
			    getenv("APPHANG_DIAL_DRYRUN") != NULL ? "dry run" : "enabled",
			    dial_hold_seconds());
		}
		apphanglog("calls: native TelephonyUtilities %s; %s", native_calls_enabled() ?
		    "on (APPHANG_NATIVE_CALLS): a real provider, real TUProxyCall objects, "
		    "the kernel's record polled every 1 s" : "off: providers @{} and an error at the dial",
		    dial_any_enabled() ? "any number the kernel allows may be dialled (APPHANG_DIAL_ANY)" :
		    "only the approved number is dialled");
		voice_poll_start();
		/* Fill the class set once, on this thread, before any listener can accept:
		 * NSXPC calls the delegates on its own queues and the set is read-only after. */
		apphanglog("argument classes: %lu", (unsigned long)telephony_classes().count);

		for (unsigned i = 0; i < sizeof(kNoServiceNames) / sizeof(kNoServiceNames[0]); i++) {
			NSString *name = kNoServiceNames[i];
			AppHangNoService *delegate = [[AppHangNoService alloc] init];
			NSXPCListener *listener = ((id (*)(id, SEL, id))objc_msgSend)([NSXPCListener alloc],
			    sel_registerName("initWithMachServiceName:"), name);

			delegate.serviceName = name;
			if (listener == nil) {
				apphanglog("%s: listener could not be created", name.UTF8String);
				continue;
			}
			listener.delegate = delegate;
			[delegates addObject:delegate];
			[listeners addObject:listener];
			[listener resume];
			apphanglog("%s: listener is up", name.UTF8String);
		}

		if (listeners.count == 0) {
			apphanglog("no listener could be created; exiting so launchd retries");
			return 1;
		}

		for (;;) {
			@autoreleasepool {
				[[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode
							 beforeDate:[NSDate dateWithTimeIntervalSinceNow:3600]];
			}
		}
	}
	return 0;
}
