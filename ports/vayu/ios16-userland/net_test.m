/*
 * net_test: bring the network interface up the way iOS itself would, and see whether iOS can
 * use it. Each step is one layer of what a stock application needs:
 *
 * usage: net_test STEP...
 *   show                  the interfaces and their addresses, as the kernel has them
 *   store [PATTERN]       what configd has in its dynamic store (default: everything under
 *                         State:/Network and Setup:/Network)
 *   dhcp IF               ask configd's IPConfiguration plugin to configure IF by DHCP
 *   waitaddr IF SECONDS   wait until IF has an IPv4 address that is not link-local (169.254.x.x)
 *   resolve NAME          getaddrinfo(): the question goes to mDNSResponder, which asks the
 *                         servers configd has told it about
 *   tcp HOST PORT         connect a socket, send an HTTP request, show the first line of the answer
 *   fetch URL             the same through CFNetwork (NSURLSession): for https this is TLS, the
 *                         system's trust store and trustd as well. The status, the length, an HTML
 *                         title if there is one, and the answer's own "x-" headers -- where Apple's
 *                         services say what they decided (X-Set-Apple-Store-Front; rc.jobs.store)
 *   reach NAME            what SCNetworkReachability says: the question applications ask first
 *   wait SECONDS
 *   wifi                  what the job com.hakios.wifi runs in every image: if the kernel was
 *                         started with wifi=1, wait for the radio's interface (en0) to appear,
 *                         and ask for it to be configured by DHCP ("dhcp en0") only if configd
 *                         has no network service of its own for it; else nothing
 *   wifi-net              the phone's Wi-Fi step: wait for en0, let Apple's addNetworkInterface
 *                         make the network service configd never made for it (IPv4 DHCP), and
 *                         fall back to "dhcp en0" if no address comes; prints the store keys
 *   watch SECONDS         for so long, say when configd's store changes what tells an interface's
 *                         state: State:/Network/Service/.../IPv4, State:/Network/Interface/en0/...,
 *                         State:/Network/Global/IPv4 (the key, whether it is there, the names in it;
 *                         no addresses)
 *   ensure IF SECONDS     wait (up to SECONDS) for IF to exist and for configd to make a network service of
 *                         its own for it; if none comes, ask for DHCP on IF ("dhcp IF"): the wifi step
 *                         below for any interface (en2, the USB Ethernet of vayu's usbnet)
 *   waitdns SECONDS       wait until configd publishes DNS servers (State:/Network/Global/DNS ServerAddresses)
 *   wifi-check [URL...]   the whole Wi-Fi path in one run: en0, a passive scan of every channel the
 *                         radio has (2.4 and 5 GHz), the report per band (access points, the strongest
 *                         one's RSSI and channel), the link and the keys from kern.vayu_wifi_sta and
 *                         kern.vayu_wifi_rsn (4-way state, group key index and cipher, its age, the
 *                         group key handshake's counters), DHCP on en0, a plain HTTP answer and a TLS
 *                         fetch (each URL given, or https://example.com/ when none is)
 *   wrongjoin             ask the radio to join the network it is on with a passphrase that is
 *                         wrong on purpose, through the request wifid uses (Apple80211's
 *                         ASSOCIATE), and say what the kernel answers: Apple80211's result number
 *                         (21: a wrong passphrase) and how long it took. The network's name is
 *                         the kernel's (its SSID request) and is not printed.
 *
 * The interface QEMU's network gives (en0, bsd/dev/hakios.net.c) has no IOKit object behind it,
 * and configd makes its network services out of those. (The phone's radio has one now:
 * iokit/Kernel/hakios.wlan.cpp, and configd makes a "Wi-Fi" service of it by itself.) But the
 * plugin that does the configuring keeps its own list
 * of interfaces, straight from the kernel, and has a Mach interface of its own, the one the
 * "ipconfig" command of macOS uses ("ipconfig set en0 DHCP"; the command itself is not part of
 * iOS). "dhcp" is one of its calls: the plugin makes a service for the interface that exists in
 * no preferences file, runs DHCP, and publishes what it learns; the rest of configd then treats
 * it like any other service.
 * (Not "ipconfig set", the first call one thinks of: the service that one makes is gone at
 * configd's next look at its configuration, half a second later at boot, and the protocol is
 * detached from the interface again. "ipconfig setservice" makes one that stays.)
 */
#import <Foundation/Foundation.h>
#include <SystemConfiguration/SCNetworkReachability.h>
#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <mach/mach.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <time.h>
#include <mach/mach_time.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <spawn.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include "vayu_street_net_power_logic.h"
#include <unistd.h>

extern char **environ;
extern int proc_listallpids(void *buffer, int buffersize);
extern int proc_name(int pid, void *buffer, uint32_t buffersize);
extern int _NSGetExecutablePath(char *buf, uint32_t *bufsize);

/* not in the iOS SDK's headers, in the libraries all the same */
extern mach_port_t bootstrap_port;
extern kern_return_t bootstrap_look_up(mach_port_t bootstrap, const char *name, mach_port_t *service);
typedef const struct __SCDynamicStore *SCDynamicStoreRef;
extern SCDynamicStoreRef SCDynamicStoreCreate(CFAllocatorRef allocator, CFStringRef name, void *callout, void *context);
extern CFArrayRef SCDynamicStoreCopyKeyList(SCDynamicStoreRef store, CFStringRef pattern);
extern CFPropertyListRef SCDynamicStoreCopyValue(SCDynamicStoreRef store, CFStringRef key);
extern Boolean SCDynamicStoreSetNotificationKeys(SCDynamicStoreRef store, CFArrayRef keys, CFArrayRef patterns);
extern CFRunLoopSourceRef SCDynamicStoreCreateRunLoopSource(CFAllocatorRef allocator, SCDynamicStoreRef store, CFIndex order);
extern Boolean SCDynamicStoreSetMultiple(SCDynamicStoreRef store, CFDictionaryRef keysToSet, CFArrayRef keysToRemove, CFArrayRef keysToNotify);
extern int SCError(void);
extern const char *SCErrorString(int status);

static double
seconds(void)
{
	static mach_timebase_info_data_t base;

	if (base.denom == 0) {
		mach_timebase_info(&base);
	}
	return (double)mach_absolute_time() * base.numer / base.denom / 1e9;
}

/* ---- show ------------------------------------------------------------------------------------------ */

static bool
show(const char *only, bool quiet)
{
	struct ifaddrs *list, *a;
	bool has_ipv4 = false;
	char text[64];

	if (getifaddrs(&list) != 0) {
		perror("net_test: getifaddrs");
		return false;
	}
	for (a = list; a != NULL; a = a->ifa_next) {
		if (a->ifa_addr == NULL || (only != NULL && strcmp(a->ifa_name, only) != 0)) {
			continue;
		}
		if (a->ifa_addr->sa_family == AF_LINK) {
			struct sockaddr_dl *dl = (struct sockaddr_dl *)a->ifa_addr;
			const unsigned char *m = (const unsigned char *)LLADDR(dl);

			if (quiet) {
				continue;
			}
			printf("net_test: %s: flags %#x%s%s, type %#x", a->ifa_name, a->ifa_flags, (a->ifa_flags & IFF_UP) ? " up" : "",
			    (a->ifa_flags & IFF_RUNNING) ? " running" : "", dl->sdl_type);
			if (dl->sdl_alen == 6) {
				printf(", address %02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
			}
			printf("\n");
		} else if (a->ifa_addr->sa_family == AF_INET) {
			struct sockaddr_in *in = (struct sockaddr_in *)a->ifa_addr, *mask = (struct sockaddr_in *)a->ifa_netmask;

			/* a link-local 169.254.x.x is no address to use (run 070520: configd's service self-assigned one before the
			 * USB handover, and nothing could be reached): only a routable one counts */
			if ((ntohl(in->sin_addr.s_addr) >> 16) != 0xa9fe) {
				has_ipv4 = true;
			}
			if (!quiet) {
				printf("net_test: %s: inet %s", a->ifa_name, inet_ntop(AF_INET, &in->sin_addr, text, sizeof(text)));
				printf(" netmask %s\n", mask ? inet_ntop(AF_INET, &mask->sin_addr, text, sizeof(text)) : "?");
			}
		} else if (a->ifa_addr->sa_family == AF_INET6 && !quiet) {
			struct sockaddr_in6 *in6 = (struct sockaddr_in6 *)a->ifa_addr;

			printf("net_test: %s: inet6 %s\n", a->ifa_name, inet_ntop(AF_INET6, &in6->sin6_addr, text, sizeof(text)));
		}
	}
	freeifaddrs(list);
	return has_ipv4;
}

/* ---- store ----------------------------------------------------------------------------------------- */

static void
store(const char *pattern)
{
	SCDynamicStoreRef session = SCDynamicStoreCreate(NULL, CFSTR("net_test"), NULL, NULL);
	NSString *wanted = pattern ? @(pattern) : @"(State|Setup):/Network/.*";
	NSArray *keys;

	if (session == NULL) {
		printf("net_test: store: no session with configd\n");
		return;
	}
	keys = CFBridgingRelease(SCDynamicStoreCopyKeyList(session, (__bridge CFStringRef)wanted));
	printf("net_test: store: %lu keys match %s\n", (unsigned long)keys.count, wanted.UTF8String);
	for (NSString *key in [keys sortedArrayUsingSelector:@selector(compare:)]) {
		id value = CFBridgingRelease(SCDynamicStoreCopyValue(session, (__bridge CFStringRef)key));
		NSString *text = [[[value description] componentsSeparatedByCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet]
		    componentsJoinedByString:@" "];

		while ([text containsString:@"  "]) {
			text = [text stringByReplacingOccurrencesOfString:@"  " withString:@" "];
		}
		printf("net_test:   %s = %s\n", key.UTF8String, text.length > 400 ? [text substringToIndex:400].UTF8String : text.UTF8String);
	}
	CFRelease(session);
}

/* ---- dhcp ------------------------------------------------------------------------------------------ */

/*
 * The one call of the plugin's interface that is needed, written out by hand (bootp's
 * ipconfig.defs, subsystem 20000, the twelfth routine):
 *   routine ipconfig_set_service(server; name : array[16] of char; method_data : ^array[] of byte;
 *                                out serviceID : array[128] of char; out status : int)
 * method_data is a property list, { ConfigMethod = DHCP }, sent out of line. Only root may ask.
 */
#pragma pack(push, 4)
struct set_request {
	mach_msg_header_t head;
	mach_msg_body_t body;
	mach_msg_ool_descriptor_t method;
	NDR_record_t ndr;
	char name[16];
	mach_msg_type_number_t method_length;
};
struct set_reply {
	mach_msg_header_t head;
	NDR_record_t ndr;
	kern_return_t result;
	char service[128];
	int status;
	mach_msg_max_trailer_t trailer;
};
#pragma pack(pop)

static void
dhcp(const char *interface)
{
	static const char *const statuses[] = { "done", "permission denied", "no such interface", "invalid parameter",
		                                "invalid operation", "allocation failed", "internal error", "not supported" };
	NSData *method = [NSPropertyListSerialization dataWithPropertyList:@{ @"ConfigMethod": @"DHCP" }
	    format:NSPropertyListBinaryFormat_v1_0 options:0 error:NULL];
	mach_port_t server = MACH_PORT_NULL, reply_port = mig_get_reply_port();
	union {
		struct set_request request;
		struct set_reply reply;
	} message;
	kern_return_t result;

	result = bootstrap_look_up(bootstrap_port, "com.apple.network.IPConfiguration", &server);
	if (result != KERN_SUCCESS) {
		printf("net_test: dhcp: configd's IPConfiguration is not there: %#x\n", result);
		return;
	}
	memset(&message, 0, sizeof(message));
	message.request.head.msgh_bits = MACH_MSGH_BITS_COMPLEX | MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
	message.request.head.msgh_size = sizeof(message.request);
	message.request.head.msgh_remote_port = server;
	message.request.head.msgh_local_port = reply_port;
	message.request.head.msgh_id = 20011;
	message.request.body.msgh_descriptor_count = 1;
	message.request.method.address = (void *)method.bytes;
	message.request.method.size = (mach_msg_size_t)method.length;
	message.request.method.deallocate = FALSE;
	message.request.method.copy = MACH_MSG_VIRTUAL_COPY;
	message.request.method.type = MACH_MSG_OOL_DESCRIPTOR;
	message.request.ndr = NDR_record;
	strlcpy(message.request.name, interface, sizeof(message.request.name));
	message.request.method_length = (mach_msg_type_number_t)method.length;
	result = mach_msg(&message.request.head, MACH_SEND_MSG | MACH_RCV_MSG, sizeof(message.request), sizeof(message), reply_port,
	    MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
	if (result != KERN_SUCCESS) {
		printf("net_test: dhcp: the message did not go through: %#x\n", result);
	} else if (message.reply.result != KERN_SUCCESS) {
		printf("net_test: dhcp: IPConfiguration does not take the message: %d\n", message.reply.result);
	} else {
		int status = message.reply.status;

		message.reply.service[sizeof(message.reply.service) - 1] = 0;
		printf("net_test: dhcp: IPConfiguration says of \"setservice %s DHCP\": %d (%s), service %s\n", interface, status,
		    status >= 0 && status < 8 ? statuses[status] : "?", message.reply.service);
	}
}

/* ---- resolve, tcp ---------------------------------------------------------------------------------- */

static bool
resolve(const char *name, char *first, size_t size)
{
	struct addrinfo hints = { .ai_socktype = SOCK_STREAM }, *list = NULL, *a;
	double start = seconds();
	int error = getaddrinfo(name, NULL, &hints, &list);
	char text[64];

	if (error != 0) {
		printf("net_test: resolve %s: %s (after %.2f s)\n", name, gai_strerror(error), seconds() - start);
		return false;
	}
	printf("net_test: resolve %s, %.2f s:", name, seconds() - start);
	for (a = list; a != NULL; a = a->ai_next) {
		void *address = a->ai_family == AF_INET ? (void *)&((struct sockaddr_in *)a->ai_addr)->sin_addr :
		    (void *)&((struct sockaddr_in6 *)a->ai_addr)->sin6_addr;

		printf(" %s", inet_ntop(a->ai_family, address, text, sizeof(text)));
		if (a->ai_family == AF_INET && first != NULL && first[0] == 0) {
			strlcpy(first, text, size);
		}
	}
	printf("\n");
	freeaddrinfo(list);
	return true;
}

static void
tcp(const char *host, const char *port)
{
	struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM }, *list = NULL;
	char request[256], answer[2048], *end;
	double start = seconds();
	ssize_t n, total = 0;
	int s, error;

	error = getaddrinfo(host, port, &hints, &list);
	if (error != 0) {
		printf("net_test: tcp %s: %s\n", host, gai_strerror(error));
		return;
	}
	s = socket(AF_INET, SOCK_STREAM, 0);
	if (s < 0 || connect(s, list->ai_addr, list->ai_addrlen) != 0) {
		printf("net_test: tcp %s port %s: %s (after %.2f s)\n", host, port, strerror(errno), seconds() - start);
		freeaddrinfo(list);
		return;
	}
	printf("net_test: tcp %s port %s: connected in %.2f s\n", host, port, seconds() - start);
	snprintf(request, sizeof(request), "GET / HTTP/1.0\r\nHost: %s\r\nUser-Agent: net_test\r\n\r\n", host);
	write(s, request, strlen(request));
	answer[0] = 0;
	while ((n = read(s, total == 0 ? answer : request, total == 0 ? sizeof(answer) - 1 : sizeof(request))) > 0) {
		if (total == 0) {
			answer[n] = 0;
		}
		total += n;
	}
	char loc[256] = "";
	const char *lp = strcasestr(answer, "\nLocation:");
	if (lp != NULL) {
		lp += 10;
		while (*lp == ' ' || *lp == '\t') lp++;
		size_t k = 0;
		while (lp[k] && lp[k] != '\r' && lp[k] != '\n' && k + 1 < sizeof(loc)) {
			loc[k] = lp[k];
			k++;
		}
		loc[k] = 0;
	}
	if ((end = strpbrk(answer, "\r\n")) != NULL) {
		*end = 0;
	}
	printf("net_test: tcp %s: %zd bytes in %.2f s, the answer begins \"%s\"%s%s\n", host, total, seconds() - start, answer,
	    loc[0] ? " Location=" : "", loc);
	close(s);
	freeaddrinfo(list);
}

/* ---- fetch, reach ---------------------------------------------------------------------------------- */

static void
fetch(const char *address)
{
	NSURL *url = [NSURL URLWithString:@(address)];
	NSURLSessionConfiguration *configuration = NSURLSessionConfiguration.ephemeralSessionConfiguration;
	dispatch_semaphore_t done = dispatch_semaphore_create(0);
	double start = seconds();

	configuration.timeoutIntervalForRequest = 25;
	[[[NSURLSession sessionWithConfiguration:configuration] dataTaskWithURL:url
	    completionHandler:^(NSData *data, NSURLResponse *response, NSError *error) {
		if (error != nil) {
			printf("net_test: fetch %s: FAILED after %.2f s: %s (%s %ld)\n", address, seconds() - start,
			    error.localizedDescription.UTF8String, error.domain.UTF8String, (long)error.code);
		} else {
			NSString *text = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
			NSRange title = [text rangeOfString:@"<title>"], close = [text rangeOfString:@"</title>"];

			NSDictionary *headers = [(NSHTTPURLResponse *)response allHeaderFields];

			printf("net_test: fetch %s: status %ld, %lu bytes in %.2f s", address,
			    (long)((NSHTTPURLResponse *)response).statusCode, (unsigned long)data.length, seconds() - start);
			if (title.location != NSNotFound && close.location != NSNotFound && close.location > title.location) {
				printf(", title \"%s\"", [text substringWithRange:NSMakeRange(NSMaxRange(title),
				    close.location - NSMaxRange(title))].UTF8String);
			}
			printf("\n");
			/* The answer's own "x-" headers, which are where Apple's services say what they decided: a bag
			   request made with no storefront comes back with X-Set-Apple-Store-Front, and that header is
			   the whole question for the App Store (see rc.jobs.store). Nothing else is printed: a header
			   of ours could carry a token. */
			for (NSString *name in headers) {
				if ([name rangeOfString:@"x-" options:NSCaseInsensitiveSearch | NSAnchoredSearch].location == 0) {
					printf("net_test: fetch %s: %s: %.200s\n", address, name.UTF8String,
					    [headers[name] description].UTF8String);
				}
			}
		}
		dispatch_semaphore_signal(done);
	}] resume];
	if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 90 * NSEC_PER_SEC)) != 0) {
		printf("net_test: fetch %s: no answer and no error in 90 s\n", address);
	}
}

static void
reach(const char *name)
{
	SCNetworkReachabilityRef target = SCNetworkReachabilityCreateWithName(NULL, name);
	SCNetworkReachabilityFlags flags = 0;

	if (target == NULL || !SCNetworkReachabilityGetFlags(target, &flags)) {
		printf("net_test: reach %s: no answer\n", name);
	} else {
		printf("net_test: reach %s: flags %#x:%s%s%s%s\n", name, flags, (flags & kSCNetworkReachabilityFlagsReachable) ?
		    " reachable" : " NOT reachable", (flags & kSCNetworkReachabilityFlagsConnectionRequired) ? ", connection required" : "",
		    (flags & kSCNetworkReachabilityFlagsIsWWAN) ? ", cellular" : "",
		    (flags & kSCNetworkReachabilityFlagsIsDirect) ? ", direct" : "");
	}
	if (target != NULL) {
		CFRelease(target);
	}
}

/*
 * With wifi=1 among the kernel's arguments: wait for en0, and for configd's own network service for
 * it ("Wi-Fi", made of the radio's IOKit objects, iokit/Kernel/hakios.wlan.cpp). That service runs
 * DHCP by itself, and it has to be the one that does: wifid takes the interface for usable only
 * when the address appears under a service whose settings name en0, and the service "dhcp en0"
 * makes has none (Settings then shows a spinner where the tick belongs). Only a kernel without
 * those IOKit objects gets the call.
 */
/*
 * An interface into use: wait up to `appear` seconds for it to exist, then up to `service` seconds for configd
 * to have a network service of its own for it (a Setup:/Network/Service/.../Interface naming it); if none
 * comes, ask for DHCP on it.
 */
static void
ensure(const char *name, double appear, double service)
{
	double start = seconds();
	bool there = false;

	while (!(there = if_nametoindex(name) != 0) && seconds() - start < appear) {
		usleep(500000);
	}
	if (!there) {
		printf("net_test: ensure %s: no %s after %.0f s\n", name, name, seconds() - start);
		return;
	}
	printf("net_test: ensure %s: %s is there after %.1f s\n", name, name, seconds() - start);
	start = seconds();
	for (;;) {
		SCDynamicStoreRef session = SCDynamicStoreCreate(NULL, CFSTR("net_test"), NULL, NULL);
		NSArray *keys = session ? CFBridgingRelease(SCDynamicStoreCopyKeyList(session, CFSTR("Setup:/Network/Service/[^/]+/Interface"))) : nil;
		bool configd_has_it = false;

		for (NSString *key in keys) {
			NSDictionary *interface = CFBridgingRelease(SCDynamicStoreCopyValue(session, (__bridge CFStringRef)key));

			configd_has_it |= [interface isKindOfClass:NSDictionary.class] &&
			    [interface[@"DeviceName"] isEqual:[NSString stringWithUTF8String:name]];
		}
		if (session != NULL) {
			CFRelease(session);
		}
		if (configd_has_it) {
			double since = seconds();

			printf("net_test: ensure %s: configd has a network service for %s after %.1f s: it configures it itself\n",
			    name, name, seconds() - start);
			/* and it has to get somewhere: an address within 300 s, else DHCP after all (run 063518: the service
			 * was there from boot, IPConfigurationBusy until the USB handover at +usbnet_delay and the lease after it) */
			while (!show(name, true) && seconds() - since < 300) {
				usleep(250000);
			}
			if (show(name, true)) {
				printf("net_test: ensure %s: an address after %.1f s\n", name, seconds() - since);
				return;
			}
			printf("net_test: ensure %s: configd's service gave no address in 300 s: DHCP asked for\n", name);
			dhcp(name);
			return;
		}
		if (seconds() - start > service) {
			break;
		}
		usleep(500000);
	}
	printf("net_test: ensure %s: configd has no network service for %s: DHCP asked for\n", name, name);
	dhcp(name);
}

static void
wifi(void)
{
	char arguments[4096] = "";
	size_t size = sizeof(arguments) - 1;
	bool wanted = false;

	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) != 0) {
		return;
	}
	for (const char *word = strtok(arguments, " "); word != NULL; word = strtok(NULL, " ")) {
		wanted |= strcmp(word, "wifi=1") == 0;
	}
	if (!wanted) {
		return;
	}
	ensure("en0", 120, 30);
}

/* DNS servers, as mDNSResponder will be told them: State:/Network/Global/DNS ServerAddresses */
static void
waitdns(double limit)
{
	double start = seconds();
	NSArray *servers = nil;

	for (;;) {
		SCDynamicStoreRef session = SCDynamicStoreCreate(NULL, CFSTR("net_test"), NULL, NULL);
		NSDictionary *dns = session ? CFBridgingRelease(SCDynamicStoreCopyValue(session, CFSTR("State:/Network/Global/DNS"))) : nil;

		if (session != NULL) {
			CFRelease(session);
		}
		servers = [dns isKindOfClass:NSDictionary.class] ? dns[@"ServerAddresses"] : nil;
		if ([servers isKindOfClass:NSArray.class] && servers.count > 0) {
			break;
		}
		if (seconds() - start > limit) {
			printf("net_test: waitdns: NO DNS servers after %.1f s\n", seconds() - start);
			return;
		}
		usleep(250000);
	}
	printf("net_test: waitdns: %s after %.1f s\n", [[servers componentsJoinedByString:@" "] UTF8String], seconds() - start);
}

/* ---- wifi-net --------------------------------------------------------------------------------------- */

/* State:/Network/Global/IPv4 PrimaryInterface == name: what configd publishes for the service whose
 * address became the system's, and the key wifid's isMainIf is read from. */
static bool
primary_is(const char *name)
{
	SCDynamicStoreRef session = SCDynamicStoreCreate(NULL, CFSTR("net_test"), NULL, NULL);
	NSDictionary *value = session != NULL ?
	    CFBridgingRelease(SCDynamicStoreCopyValue(session, CFSTR("State:/Network/Global/IPv4"))) : nil;
	bool ok = [value isKindOfClass:NSDictionary.class] &&
	    [value[@"PrimaryInterface"] isEqual:[NSString stringWithUTF8String:name]];

	if (session != NULL) {
		CFRelease(session);
	}
	return ok;
}

/* A network service in configd's settings whose Interface names this device (the key wifid
 * reads: Setup:/Network/Service/<id>/Interface DeviceName). */
static bool
has_service(const char *name)
{
	SCDynamicStoreRef session = SCDynamicStoreCreate(NULL, CFSTR("net_test"), NULL, NULL);
	NSArray *keys = session != NULL ?
	    CFBridgingRelease(SCDynamicStoreCopyKeyList(session, CFSTR("Setup:/Network/Service/[^/]+/Interface"))) : nil;
	bool found = false;

	for (NSString *key in keys) {
		NSDictionary *value = CFBridgingRelease(SCDynamicStoreCopyValue(session, (__bridge CFStringRef)key));

		found |= [value isKindOfClass:NSDictionary.class] &&
		    [value[@"DeviceName"] isEqual:[NSString stringWithUTF8String:name]];
	}
	if (session != NULL) {
		CFRelease(session);
	}
	return found;
}

/*
 * The radio's interface, which configd has no network service for.
 *
 * configd builds the list of services once, when it first opens preferences.plist.  en0 appears
 * about 23 s later than configd on this phone (the radio's firmware, calibration and MAC come
 * first, W25r), so there is no service for it, IPConfiguration never runs DHCP, and
 * State:/Network/Global/IPv4 and Global/DNS never appear -- wifid's isMainIf stays false and
 * Settings never ticks (see REPORT.md of ds-wifi5).  Nothing adds a service later: the job that
 * does that on iOS (com.apple.usb.networking.addNetworkInterface) is not in this image's
 * LaunchDaemons -- init grafts /redwood/LaunchDaemons over the system's -- and its -c list is
 * USB Ethernet controllers.
 *
 * Apple's /usr/sbin/addNetworkInterface is that same tool with a BSD name: it finds the
 * IONetworkInterface object (iokit/Kernel/hakios.wlan.cpp: IOInterfaceName/BSD Name en0),
 * creates a NetworkService (SCNetworkServiceCreate + EstablishDefaultConfiguration = IPv4 DHCP),
 * enables it, adds it to the current set and commits preferences.plist.  It carries the
 * entitlement com.apple.SystemConfiguration.SCPreferences-write-access, which this program has
 * not.  If no address comes in a minute, the plugin's own call (dhcp) is the fallback -- the
 * same one the USB Ethernet step uses.
 */
static void
wifi_net(void)
{
	double start = seconds();
	char *const args[] = { (char *)"addNetworkInterface", (char *)"-i", (char *)"en0", NULL };
	pid_t child = 0;
	int status = 0, error;

	while (if_nametoindex("en0") == 0 && seconds() - start < 300) {
		usleep(500000);
	}
	if (if_nametoindex("en0") == 0) {
		printf("net_test: wifi-net: no en0 after %.0f s\n", seconds() - start);
		return;
	}
	printf("net_test: wifi-net: en0 after %.1f s\n", seconds() - start);
	usleep(1000000);                /* (HakiosWLAN is published right after the BSD interface) */

	error = posix_spawn(&child, "/usr/sbin/addNetworkInterface", NULL, NULL, args, environ);
	if (error != 0) {
		printf("net_test: wifi-net: addNetworkInterface: %s\n", strerror(error));
	} else if (waitpid(child, &status, 0) == child) {
		printf("net_test: wifi-net: addNetworkInterface %s\n",
		    WIFEXITED(status) && WEXITSTATUS(status) == 0 ? "done" : "failed");
	}

	/* The test is State:/Network/Global/IPv4 PrimaryInterface, not "en0 has an address": the
	 * kernel's own fallback (vayu_wifi_dhcp=2) puts an address on en0 30 s after the link
	 * without a service, and that must not count -- what wifid and mDNSResponder read is the
	 * configd key. */
	start = seconds();
	while (!primary_is("en0") && seconds() - start < 60) {
		usleep(250000);
	}
	if (!primary_is("en0")) {
		if (has_service("en0")) {
			printf("net_test: wifi-net: a service for en0 is there, no Global/IPv4 yet (link down?); "
			    "waiting instead of a second DHCP\n");
		} else {
			printf("net_test: wifi-net: no service and no Global/IPv4 primary en0 after %.0f s: "
			    "DHCP asked for\n", seconds() - start);
			dhcp("en0");
		}
	}
	start = seconds();
	while (!primary_is("en0") && seconds() - start < 600) {
		usleep(250000);
	}
	printf("net_test: wifi-net: %s after %.1f s\n", primary_is("en0") ? "Global/IPv4 primary en0" :
	    "NO Global/IPv4 primary en0", seconds() - start);
	show("en0", false);
	waitdns(60);
	store("State:/Network/(Service/.*/IPv4|Interface/en0/.*|Global/IPv4|Global/DNS)");
}

/* ---- watch ------------------------------------------------------------------------------------------ */

static double watch_start;

static void
watch_changed(SCDynamicStoreRef session, CFArrayRef keys, void *info)
{
	for (CFIndex i = 0; i < CFArrayGetCount(keys); i++) {
		NSString *key = (__bridge NSString *)CFArrayGetValueAtIndex(keys, i);
		id value = CFBridgingRelease(SCDynamicStoreCopyValue(session, (__bridge CFStringRef)key));
		NSString *names = [value isKindOfClass:NSDictionary.class] ?
		    [[[(NSDictionary *)value allKeys] sortedArrayUsingSelector:@selector(compare:)] componentsJoinedByString:@" "] : @"";

		printf("net_test: watch +%.2f s: %s %s%s%s\n", seconds() - watch_start, key.UTF8String, value ? "set" : "REMOVED",
		    value ? ": " : "", names.UTF8String);
	}
}

static void
watch(double limit)
{
	SCDynamicStoreRef session = SCDynamicStoreCreate(NULL, CFSTR("net_test watch"), (void *)watch_changed, NULL);
	NSArray *patterns = @[ @"State:/Network/Service/[^/]+/IPv4", @"State:/Network/Interface/en0/.*", @"State:/Network/Global/IPv4" ];
	CFRunLoopSourceRef source;

	if (session == NULL || !SCDynamicStoreSetNotificationKeys(session, NULL, (__bridge CFArrayRef)patterns) ||
	    (source = SCDynamicStoreCreateRunLoopSource(NULL, session, 0)) == NULL) {
		printf("net_test: watch: no session with configd\n");
		return;
	}
	watch_start = seconds();
	printf("net_test: watch: for %.0f s\n", limit);
	CFRunLoopAddSource(CFRunLoopGetCurrent(), source, kCFRunLoopDefaultMode);
	CFRunLoopRunInMode(kCFRunLoopDefaultMode, limit, false);
	CFRunLoopRemoveSource(CFRunLoopGetCurrent(), source, kCFRunLoopDefaultMode);
	CFRelease(source);
	CFRelease(session);
}

/* ---- wrongjoin --------------------------------------------------------------------------------------- */

struct apple80211req {
	char name[16];
	int32_t type, value;
	uint32_t length;
	void *data __attribute__((aligned(8)));
};

#define SIOCSA80211     0x802869c8u
#define SIOCGA80211     0xc02869c9u

static void
wrongjoin(void)
{
	static const char wrong[] = "not-the-passphrase-0";     /* (a passphrase nobody has: the test is that it fails) */
	uint8_t ssid[32], assoc[592];
	struct apple80211req request = { .name = "en0" };
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	double start;
	uint32_t length;

	request.type = 1;
	request.length = sizeof(ssid);
	request.data = ssid;
	if (s < 0 || ioctl(s, SIOCGA80211, &request) != 0 || request.length == 0 || request.length > sizeof(ssid)) {
		printf("net_test: wrongjoin: no network is joined (or no radio): nothing to try\n");
		if (s >= 0) {
			close(s);
		}
		return;
	}
	length = request.length;
	/* the layout of iOS 16.5 (bsd/dev/hakios.apple80211.c of the kernel): version, mode, authentication lower and
	 * upper, the name's length and the name, the access point (none: any), the key's version, length and kind (10:
	 * a passphrase as typed), the key */
	memset(assoc, 0, sizeof(assoc));
	*(uint32_t *)(assoc + 0x00) = 1;
	*(uint16_t *)(assoc + 0x04) = 1;
	*(uint16_t *)(assoc + 0x06) = 1;
	*(uint16_t *)(assoc + 0x08) = 8;
	*(uint32_t *)(assoc + 0x0c) = length;
	memcpy(assoc + 0x10, ssid, length);
	*(uint32_t *)(assoc + 0x38) = 1;
	*(uint32_t *)(assoc + 0x3c) = sizeof(wrong) - 1;
	*(uint32_t *)(assoc + 0x40) = 10;
	memcpy(assoc + 0x48, wrong, sizeof(wrong) - 1);
	memset(&request, 0, sizeof(request));
	strlcpy(request.name, "en0", sizeof(request.name));
	request.type = 20;
	request.length = sizeof(assoc);
	request.data = assoc;
	start = seconds();
	if (ioctl(s, SIOCSA80211, &request) != 0) {
		printf("net_test: wrongjoin: the kernel refuses the request: %s\n", strerror(errno));
		close(s);
		return;
	}
	printf("net_test: wrongjoin: a join with a wrong passphrase is asked for (a name of %u bytes)\n", length);
	for (;;) {
		memset(&request, 0, sizeof(request));
		strlcpy(request.name, "en0", sizeof(request.name));
		request.type = 21;
		if (ioctl(s, SIOCGA80211, &request) != 0) {
			printf("net_test: wrongjoin: the result cannot be asked for: %s\n", strerror(errno));
			break;
		}
		if (request.value != 0 || seconds() - start > 60) {
			printf("net_test: wrongjoin: the result is %d after %.1f s%s\n", request.value, seconds() - start, request.value == 21 ?
			    " (Apple80211's \"invalid PMK\": a wrong passphrase)" : request.value == 0 ? " (NOT OVER)" : "");
			break;
		}
		usleep(200000);
	}
	close(s);
}

/* ---- wifi-check -------------------------------------------------------------------------------------- */

/*
 * One run of the whole Wi-Fi path, from the radio to a TLS answer, as an image would use it:
 *
 *   1. wait for the radio's interface (en0, iokit/Kernel/hakios.wlan.cpp);
 *   2. a passive scan of every channel the kernel says the radio has -- the list of
 *      HW_SUPPORTED_CHANNELS (254), which is the scan table of bsd/dev/vayu_wifi_scan.c and holds 2.4 GHz
 *      (2412..2472) and 5 GHz (5180..5825) -- asked the way wifid asks (SCAN_REQ 10, scan_type 2:
 *      "listening only"), then the results (SCAN_RESULT 11) read until the kernel says there are no more;
 *   3. the report per band: how many access points, how strongly the strongest is heard, on which
 *      channel, whether it has an RSN element (a WPA2 network), and which channels answered at all;
 *   4. the link and the keys: the two read-only sysctls of the kernel -- kern.vayu_wifi_sta (channel,
 *      band, RSSI, width, streams) and kern.vayu_wifi_rsn (the 4-way's state, the group key's index and
 *      cipher, how long ago it was installed, and what the group key handshake did: rekeys, a 1/2
 *      answered again, installs the firmware refused);
 *   5. DHCP: en0's own address (169.254.x.x does not count) and whether configd made the address the
 *      system's (State:/Network/Global/IPv4 PrimaryInterface);
 *   6. HTTP and TLS: a plain "GET /" over a socket, then NSURLSession for each https URL (TLS, the trust
 *      store and trustd), with example.com as the default the image's own jobs use (rc.jobs.net).
 *
 * The kernel's log gets the same facts as they happen (vayu-wifi: ... lines); this step is what a run's
 * script can read back afterwards.  It prints no name of any network: a length and the last two bytes of
 * an address only, as the kernel's own lines do.
 */

struct apple80211_channel {
	uint32_t version, channel, flags;
};

/* SUPPORTED_CHANNELS (27), HW_SUPPORTED_CHANNELS (254): 4824 bytes (bsd/dev/hakios.apple80211.c) */
struct apple80211_channels {
	uint32_t version, count;
	struct apple80211_channel channels[401];
	uint32_t unused;
};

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
	uint32_t name_count;
	uint8_t names[10][56];
	uint32_t short_ssid, unused_3;
};

/* SCAN_RESULT (11), CURRENT_NETWORK (103): 1164 bytes */
struct apple80211_scan_result {
	uint32_t version;
	struct apple80211_channel channel;
	uint16_t noise_known;
	int16_t noise, snr, rssi;
	uint16_t beacon_interval, capability;
	uint8_t bssid[6];
	uint8_t rate_count, unused_0;
	uint32_t rates[15];
	uint8_t ssid_length, ssid[32], unused_1[3];
	uint32_t age_ms;
	uint8_t flags, unused_2;
	uint16_t elements_length;
	uint8_t elements[1024];
};

_Static_assert(sizeof(struct apple80211_channels) == 4824, "the channel list as iOS 16.5 has it");
_Static_assert(sizeof(struct apple80211_scan_request) == 5456, "a scan request as iOS 16.5 has it");
_Static_assert(sizeof(struct apple80211_scan_result) == 1164, "a scan result as iOS 16.5 has it");

static int
a80211_get(int socket_fd, uint32_t type, void *data, uint32_t length, int32_t *value)
{
	struct apple80211req request;

	memset(&request, 0, sizeof(request));
	strlcpy(request.name, "en0", sizeof(request.name));
	request.type = (int32_t)type;
	request.length = length;
	request.data = data;
	if (ioctl(socket_fd, SIOCGA80211, &request) != 0) {
		return errno != 0 ? errno : EIO;
	}
	if (value != NULL) {
		*value = request.value;
	}
	return 0;
}

static int
a80211_set(int socket_fd, uint32_t type, void *data, uint32_t length)
{
	struct apple80211req request;

	memset(&request, 0, sizeof(request));
	strlcpy(request.name, "en0", sizeof(request.name));
	request.type = (int32_t)type;
	request.length = length;
	request.data = data;
	if (ioctl(socket_fd, SIOCSA80211, &request) != 0) {
		return errno != 0 ? errno : EIO;
	}
	return 0;
}

/* A read-only sysctl of the kernel as the line it is: "" when it is not there (a kernel without it). */
static const char *
sysctl_line(const char *name, char *out, size_t size)
{
	size_t length = size - 1;

	out[0] = 0;
	if (sysctlbyname(name, out, &length, NULL, 0) != 0) {
		return NULL;
	}
	out[length < size ? length : size - 1] = 0;
	while (length > 0 && (out[length - 1] == '\n' || out[length - 1] == ' ')) {
		out[--length] = 0;
	}
	return out;
}

struct band_report {
	unsigned access_points, with_rsn, channels_heard;
	int16_t strongest;
	unsigned strongest_channel;
	uint8_t strongest_bssid[6];
};

static void
band_take(struct band_report *band, const struct apple80211_scan_result *result, unsigned channel, bool rsn)
{
	band->access_points++;
	if (rsn) {
		band->with_rsn++;
	}
	if (band->access_points == 1 || result->rssi > band->strongest) {
		band->strongest = result->rssi;
		band->strongest_channel = channel;
		memcpy(band->strongest_bssid, result->bssid, sizeof(band->strongest_bssid));
	}
}

static bool
has_rsn(const struct apple80211_scan_result *result)
{
	unsigned at;

	for (at = 0; at + 2 <= result->elements_length && at + 2 + result->elements[at + 1] <= result->elements_length;
	    at += 2 + result->elements[at + 1]) {
		if (result->elements[at] == 48) {
			return true;
		}
	}
	return false;
}

static void
band_show(const char *name, const struct band_report *band)
{
	if (band->access_points == 0) {
		printf("net_test: wifi-check: %s: nothing heard\n", name);
		return;
	}
	printf("net_test: wifi-check: %s: %u access point(s), %u with RSN (WPA2), strongest %d dBm on ch %u "
	    "(bssid xx:xx:xx:xx:%02x:%02x)\n", name, band->access_points, band->with_rsn, band->strongest,
	    band->strongest_channel, band->strongest_bssid[4], band->strongest_bssid[5]);
}

static void
wifi_check(int argc, char **argv)
{
	static struct apple80211_channels list;
	static struct apple80211_scan_request scan;
	static struct apple80211_scan_result result;
	struct band_report low = { 0 }, high = { 0 };
	char line[512], address[64];
	uint8_t heard[200];
	double start;
	unsigned i, count = 0;
	int32_t value = 0, error;
	int s, found = 0;

	/* 1. the interface */
	start = seconds();
	while (if_nametoindex("en0") == 0 && seconds() - start < 120) {
		usleep(500000);
	}
	printf("net_test: wifi-check: en0 %s after %.1f s\n", if_nametoindex("en0") != 0 ? "is there" : "did NOT appear",
	    seconds() - start);
	s = socket(AF_INET, SOCK_DGRAM, 0);
	if (s < 0) {
		printf("net_test: wifi-check: no socket: %s\n", strerror(errno));
		return;
	}

	/* 2. a passive scan of the channels the kernel has */
	memset(&list, 0, sizeof(list));
	error = a80211_get(s, 254, &list, sizeof(list), NULL);
	if (error != 0) {
		printf("net_test: wifi-check: HW_SUPPORTED_CHANNELS(254): %s\n", strerror(error));
	} else {
		memset(&scan, 0, sizeof(scan));
		scan.version = 1;
		scan.scan_type = 2;             /* listening only: a passive scan */
		for (i = 0; i < list.count && i < 401 && count < 400; i++) {
			if (list.channels[i].channel != 0) {
				scan.channels[count++] = list.channels[i];
			}
		}
		scan.channel_count = count;
		printf("net_test: wifi-check: the radio has %u channel(s), %u asked for, passive (scan_type 2)\n",
		    list.count, count);
		error = a80211_set(s, 10, &scan, sizeof(scan));
		if (error != 0) {
			printf("net_test: wifi-check: SCAN_REQ(10): REFUSED: %s\n", strerror(error));
		} else {
			start = seconds();
			for (;;) {
				value = 0;
				if (a80211_get(s, 13, NULL, 0, &value) != 0 || value != 1 || seconds() - start > 30) {
					break;
				}
				usleep(200000);
			}
			printf("net_test: wifi-check: the scan %s after %.1f s (state %d)\n",
			    value == 1 ? "did NOT finish" : "is over", seconds() - start, value);
			usleep(300000);
			/* 3. what it heard */
			memset(heard, 0, sizeof(heard));
			for (;;) {
				memset(&result, 0, sizeof(result));
				result.elements_length = sizeof(result.elements);
				if (a80211_get(s, 11, &result, sizeof(result), NULL) != 0) {
					break;
				}
				found++;
				if (result.channel.channel <= 14) {
					if ((size_t)result.channel.channel < sizeof(heard)) {
						heard[result.channel.channel] = 1;
					}
					band_take(&low, &result, result.channel.channel, has_rsn(&result));
				} else {
					band_take(&high, &result, result.channel.channel, has_rsn(&result));
				}
			}
			printf("net_test: wifi-check: %d access point(s) in the answer\n", found);
			for (i = 1; i < sizeof(heard); i++) {
				low.channels_heard += heard[i] != 0;
			}
			band_show("2.4 GHz", &low);
			band_show("5 GHz", &high);
			printf("net_test: wifi-check: %u of the 2.4 GHz channels answered\n", low.channels_heard);
		}
	}

	/* 4. the link and the keys */
	if (sysctl_line("kern.vayu_wifi_sta", line, sizeof(line)) != NULL) {
		printf("net_test: wifi-check: kern.vayu_wifi_sta: %s\n", line);
	} else {
		printf("net_test: wifi-check: kern.vayu_wifi_sta: not there (a kernel without the station)\n");
	}
	if (sysctl_line("kern.vayu_wifi_rsn", line, sizeof(line)) != NULL) {
		printf("net_test: wifi-check: kern.vayu_wifi_rsn: %s\n", line);
	} else {
		printf("net_test: wifi-check: kern.vayu_wifi_rsn: not there\n");
	}

	/* 5. DHCP */
	start = seconds();
	while (!show("en0", true) && seconds() - start < 60) {
		usleep(250000);
	}
	if (show("en0", true)) {
		printf("net_test: wifi-check: DHCP: en0 has an address after %.1f s, primary interface %s\n",
		    seconds() - start, primary_is("en0") ? "en0 (configd)" : "not en0 (the kernel's own lease?)");
	} else {
		printf("net_test: wifi-check: DHCP: NO address on en0 after %.1f s\n", seconds() - start);
	}
	show("en0", false);

	/* 6. HTTP and TLS: the plain answer first, then the same through TLS */
	if (!show("en0", true)) {
		printf("net_test: wifi-check: no address: HTTP and TLS not tried\n");
		close(s);
		return;
	}
	resolve("example.com", address, sizeof(address));
	tcp("example.com", "80");
	for (int url = 0; url < argc; url++) {
		fetch(argv[url]);
	}
	if (argc == 0) {
		fetch("https://example.com/");
	}
	close(s);
}


/* ---- cell-net (native configd SCDynamicStore publisher for pdp_ip0) --------------------------------- */

static bool
bootarg_is(const char *wanted)
{
	char arguments[4096] = "";
	size_t size = sizeof(arguments) - 1;

	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) != 0) {
		return false;
	}
	arguments[size < sizeof(arguments) ? size : sizeof(arguments) - 1] = 0;
	for (char *word = strtok(arguments, " \t\r\n"); word != NULL; word = strtok(NULL, " \t\r\n")) {
		if (strcmp(word, wanted) == 0) {
			return true;
		}
	}
	return false;
}

static int
sysctl_int_val(const char *name, int fallback)
{
	int value = fallback;
	size_t size = sizeof(value);

	if (sysctlbyname(name, &value, &size, NULL, 0) != 0) {
		return fallback;
	}
	return value;
}

static NSString *
mask_ipv4_tail(NSString *ip)
{
	NSArray *parts = [ip componentsSeparatedByString:@"."];
	if (parts.count == 4) {
		return [NSString stringWithFormat:@"%@.%@.%@.x", parts[0], parts[1], parts[2]];
	}
	return @"?";
}

static void
cell_selftest_run(const char *ifname)
{
	char line[512];

	printf("net_test: cell-selftest: === BEGIN (interface %s) ===\n", ifname);
	show(NULL, false);
	store("State:/Network/(Global/(IPv4|DNS)|Service/5EE7C0DE-0000-4000-8000-000000000002/.*|Interface/pdp_ip0/.*)");
	reach("example.com");
	reach("yandex.ru");
	resolve("example.com", NULL, 0);
	resolve("yandex.ru", NULL, 0);
	resolve("captive.apple.com", NULL, 0);
	/* Unaligned (pad=1 -> 111 B IPv4) and aligned (pad=0 -> 112 B IPv4) raw TCP/HTTP tests */
	tcp("77.88.55.88", "80");
	tcp("77.88.55.242", "80");
	tcp("example.com", "80");
	/* Real NSURLSession HTTP + HTTPS (TLS + trustd + mDNSResponder + configd + multi-packet) */
	fetch("http://example.com/");
	fetch("https://lk.megafon.ru/");
	fetch("https://megafon.ru/");
	fetch("https://ya.ru/");
	if (sysctl_line("kern.vayu.cell_ipv6", line, sizeof(line)) != NULL) {
		printf("net_test: cell-selftest: %s\n", line);
	}
	if (sysctl_line("kern.vayu_ipa_dl_fix3", line, sizeof(line)) != NULL) {
		printf("net_test: cell-selftest: %s\n", line);
	}
	if (sysctl_line("kern.vayu_ipa_dl_fix5", line, sizeof(line)) != NULL) {
		printf("net_test: cell-selftest: %s\n", line);
	}
	printf("net_test: cell-selftest: === END ===\n");
}

/* ---- UTC clock sync over LTE/Wi-Fi (vayu_cell_ntp=1, default 0) ------------------------------------ */

static bool
sntp_query_ip(const char *ip_str, time_t *out_sec)
{
	int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if (s < 0) return false;
	struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

	struct sockaddr_in dst;
	memset(&dst, 0, sizeof(dst));
	dst.sin_family = AF_INET;
	dst.sin_port = htons(123);
	if (inet_pton(AF_INET, ip_str, &dst.sin_addr) != 1) {
		close(s);
		return false;
	}
	uint8_t pkt[48];
	memset(pkt, 0, sizeof(pkt));
	pkt[0] = 0x1b; /* LI=0, VN=3, Mode=3 (client) */
	ssize_t w = sendto(s, pkt, sizeof(pkt), 0, (struct sockaddr *)&dst, sizeof(dst));
	if (w != (ssize_t)sizeof(pkt)) {
		close(s);
		return false;
	}
	uint8_t rsp[48];
	ssize_t r = recvfrom(s, rsp, sizeof(rsp), 0, NULL, NULL);
	close(s);
	if (r < 48) return false;
	uint32_t ntp_sec = ((uint32_t)rsp[40] << 24) | ((uint32_t)rsp[41] << 16) |
	    ((uint32_t)rsp[42] << 8) | (uint32_t)rsp[43];
	if (ntp_sec < 2208988800u + 1735689600u) return false; /* must be >= 2025-01-01 */
	time_t unix_sec = (time_t)(ntp_sec - 2208988800u);
	if (unix_sec < 1735689600 || unix_sec > 2208988800) return false; /* 2025..2040 */
	*out_sec = unix_sec;
	return true;
}

static bool
http_date_query(const char *host, time_t *out_sec)
{
	struct addrinfo hints, *res = NULL;
	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_STREAM;
	if (getaddrinfo(host, "80", &hints, &res) != 0 || res == NULL) return false;
	int s = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
	if (s < 0) { freeaddrinfo(res); return false; }
	struct timeval tv = { .tv_sec = 3, .tv_usec = 0 };
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	bool ok = false;
	if (connect(s, res->ai_addr, res->ai_addrlen) == 0) {
		char req[256];
		int n = snprintf(req, sizeof(req), "HEAD / HTTP/1.0\r\nHost: %s\r\nConnection: close\r\n\r\n", host);
		if (n > 0 && send(s, req, (size_t)n, 0) == n) {
			char buf[1024];
			ssize_t r = recv(s, buf, sizeof(buf) - 1, 0);
			if (r > 0) {
				buf[r] = 0;
				char *p = strcasestr(buf, "\nDate:");
				if (p != NULL) {
					p += 6;
					while (*p == ' ' || *p == '\t') p++;
					char *e = strstr(p, "\r\n");
					if (e != NULL) *e = 0;
					struct tm tm;
					memset(&tm, 0, sizeof(tm));
					if (strptime(p, "%a, %d %b %Y %H:%M:%S", &tm) != NULL) {
						time_t t = timegm(&tm);
						if (t >= 1735689600 && t <= 2208988800) {
							*out_sec = t;
							ok = true;
						}
					}
				}
			}
		}
	}
	close(s);
	freeaddrinfo(res);
	return ok;
}

static bool
cell_ntp_sync_once(void)
{
	time_t now = time(NULL);
	if (now >= 1735689600) return true;

	static const char *const ntp_ips[] = {
		"162.159.200.1",   /* time.cloudflare.com */
		"162.159.200.123", /* time.cloudflare.com */
		"216.239.35.0",    /* time.google.com */
		"17.253.52.125",   /* time.apple.com */
	};
	time_t synced = 0;
	const char *src_name = NULL;
	for (unsigned i = 0; i < sizeof(ntp_ips) / sizeof(ntp_ips[0]); i++) {
		if (sntp_query_ip(ntp_ips[i], &synced)) {
			src_name = ntp_ips[i];
			break;
		}
	}
	if (synced == 0) {
		static const char *const hosts[] = { "lk.megafon.ru", "megafon.ru", "captive.apple.com", "ya.ru", "example.com" };
		for (unsigned i = 0; i < sizeof(hosts) / sizeof(hosts[0]); i++) {
			if (http_date_query(hosts[i], &synced)) {
				src_name = hosts[i];
				break;
			}
		}
	}
	if (synced == 0) return false;
	struct timeval tv = { .tv_sec = synced, .tv_usec = 0 };
	if (settimeofday(&tv, NULL) == 0) {
		struct tm g;
		gmtime_r(&synced, &g);
		printf("net_test: cell-ntp: synced UTC clock via %s -> %04d-%02d-%02d %02d:%02d:%02dZ\n",
		    src_name, g.tm_year + 1900, g.tm_mon + 1, g.tm_mday, g.tm_hour, g.tm_min, g.tm_sec);
		return true;
	}
	printf("net_test: cell-ntp: settimeofday(%ld) failed: %d (%s)\n", (long)synced, errno, strerror(errno));
	return false;
}

static bool
cell_net_wifi_sta_linked(void)
{
	char sta[384] = "";
	size_t len = sizeof(sta) - 1;
	if (sysctlbyname("kern.vayu_wifi_sta", sta, &len, NULL, 0) != 0) {
		return true; /* fallback to SCDynamicStore if sysctl absent */
	}
	sta[len < sizeof(sta) ? len : sizeof(sta) - 1] = 0;
	return strstr(sta, "state=4") != NULL;
}

static bool
cell_net_dns_all_private(NSArray *addrs)
{
	if (![addrs isKindOfClass:NSArray.class] || addrs.count == 0) {
		return false;
	}
	for (id item in addrs) {
		uint32_t ip_h = 0;
		if (![item isKindOfClass:NSString.class]) continue;
		if (!vayu_f41_parse_ipv4_host([(NSString *)item UTF8String], &ip_h) ||
		    !vayu_f41_ipv4_is_private(ip_h)) {
			return false;
		}
	}
	return true;
}

static void
cell_net(void)
{
	static NSString *const kCellSvc = @"5EE7C0DE-0000-4000-8000-000000000002";
	bool selftest = bootarg_is("vayu_cell_selftest=1");
	bool ntp_en = bootarg_is("vayu_cell_ntp=1");
	bool cell_failover_f41 = bootarg_is("vayu_cell_failover=1");
	bool lte_fix = !bootarg_is("vayu_lte_fix=0") && (bootarg_is("vayu_lte_fix=1") || bootarg_is("vayu_f38=1") || cell_failover_f41);
	bool ntp_done = false;
	double ntp_last_try = -100.0;
	bool selftest_done = false;
	bool published = false;
	bool use_rank_last = true;
	enum vayu_f41_rank f41_rank = VAYU_F41_RANK_LAST;
	NSString *lastSig = nil;
	NSString *lastIf = @"pdp_ip0";
	SCDynamicStoreRef st = NULL;

	if (!bootarg_is("vayu_cell_configd=1")) {
		printf("net_test: cell-net: skipped (vayu_cell_configd=0)\n");
		return;
	}
	printf("net_test: cell-net: active (vayu_cell_configd=1%s%s)\n",
	    selftest ? ", selftest=1" : "", ntp_en ? ", ntp=1" : "");

	for (;;) {
		@autoreleasepool {
			char ifbuf[32] = "pdp_ip0", ipbuf[64] = "", maskbuf[64] = "", gwbuf[64] = "", dnsbuf[256] = "";
			int up = sysctl_int_val("kern.vayu.cellular_data", 0);

			if (st == NULL) {
				st = SCDynamicStoreCreate(NULL, CFSTR("vayu-cell-net"), NULL, NULL);
				if (st == NULL) {
					sleep(1);
					continue;
				}
			}
			if (sysctl_line("kern.vayu.cellular_interface", ifbuf, sizeof(ifbuf)) == NULL || ifbuf[0] == 0) {
				strlcpy(ifbuf, "pdp_ip0", sizeof(ifbuf));
			}
			NSString *ifname = @(ifbuf);
			NSString *k4 = [NSString stringWithFormat:@"State:/Network/Service/%@/IPv4", kCellSvc];
			NSString *kd = [NSString stringWithFormat:@"State:/Network/Service/%@/DNS", kCellSvc];
			NSString *kif = [NSString stringWithFormat:@"State:/Network/Service/%@/Interface", kCellSvc];
			NSString *ki4 = [NSString stringWithFormat:@"State:/Network/Interface/%@/IPv4", ifname];
			NSString *kil = [NSString stringWithFormat:@"State:/Network/Interface/%@/Link", ifname];

			if (up == 1 &&
			    sysctl_line("kern.vayu.cellular_ip", ipbuf, sizeof(ipbuf)) != NULL && ipbuf[0] != 0 &&
			    show(ifbuf, true)) {
				sysctl_line("kern.vayu.cellular_netmask", maskbuf, sizeof(maskbuf));
				sysctl_line("kern.vayu.cellular_gateway", gwbuf, sizeof(gwbuf));
				sysctl_line("kern.vayu.cellular_dns", dnsbuf, sizeof(dnsbuf));

				NSString *ip = @(ipbuf);
				NSString *mask = maskbuf[0] ? @(maskbuf) : @"255.255.255.255";
				NSString *gw = gwbuf[0] ? @(gwbuf) : ip;
				NSString *dnsStr = @(dnsbuf);
				NSMutableArray *servers = [NSMutableArray array];
				for (NSString *tok in [dnsStr componentsSeparatedByCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet]) {
					if (tok.length > 0) {
						[servers addObject:tok];
					}
				}
				if (servers.count == 0) {
					[servers addObjectsFromArray:@[ @"77.88.8.8", @"8.8.8.8" ]];
				}
				/* f38/f41-04: check failover, Wi-Fi kernel link state & stale private DNS BEFORE building sig. */
				if (published) {
					NSDictionary *g4Now = CFBridgingRelease(SCDynamicStoreCopyValue(st, CFSTR("State:/Network/Global/IPv4")));
					NSDictionary *en0Link = CFBridgingRelease(SCDynamicStoreCopyValue(st, CFSTR("State:/Network/Interface/en0/Link")));
					NSDictionary *en0V4 = CFBridgingRelease(SCDynamicStoreCopyValue(st, CFSTR("State:/Network/Interface/en0/IPv4")));
					NSString *primNow = [g4Now isKindOfClass:NSDictionary.class] ? g4Now[@"PrimaryInterface"] : nil;
					BOOL en0Active = [en0Link isKindOfClass:NSDictionary.class] && [en0Link[@"Active"] boolValue];
					BOOL en0HasIp = [en0V4 isKindOfClass:NSDictionary.class] && [en0V4[@"Addresses"] isKindOfClass:NSArray.class] && ((NSArray *)en0V4[@"Addresses"]).count > 0;
					if (cell_failover_f41) {
						NSDictionary *gdNow = CFBridgingRelease(SCDynamicStoreCopyValue(st, CFSTR("State:/Network/Global/DNS")));
						NSArray *gdAddrs = [gdNow isKindOfClass:NSDictionary.class] ? gdNow[@"ServerAddresses"] : nil;
						enum vayu_f41_prim_if pif = primNow == nil ? VAYU_F41_PRIM_NONE :
						    [primNow isEqualToString:@"en0"] ? VAYU_F41_PRIM_EN0 :
						    [primNow isEqualToString:@"en2"] ? VAYU_F41_PRIM_EN2 :
						    [primNow isEqualToString:ifname] ? VAYU_F41_PRIM_PDP : VAYU_F41_PRIM_OTHER;
						bool staUp = cell_net_wifi_sta_linked();
						struct vayu_f41_failover_decision dec = vayu_f41_cell_failover_eval(
						    true, f41_rank, pif, en0Active ? true : false, en0HasIp ? true : false,
						    staUp, (uint32_t)(gdAddrs ? gdAddrs.count : 0),
						    cell_net_dns_all_private(gdAddrs), (uint32_t)servers.count);
						if (dec.force_republish || dec.target_rank != f41_rank) {
							printf("net_test: cell-net: f41 failover (prim=%s en0Act=%d en0Ip=%d staUp=%d stalePrivDNS=%d) -> rank=%d\n",
							    primNow ? primNow.UTF8String : "(none)", en0Active ? 1 : 0, en0HasIp ? 1 : 0,
							    staUp ? 1 : 0, dec.stale_private_dns_detected ? 1 : 0, (int)dec.target_rank);
							f41_rank = dec.target_rank;
							use_rank_last = (f41_rank == VAYU_F41_RANK_LAST);
							lastSig = nil;
						}
					} else {
						BOOL en0Lost = lte_fix ? (!en0Active || !en0HasIp) : !en0Active;
						if (use_rank_last && (primNow == nil || ([primNow isEqualToString:@"en0"] && en0Lost))) {
							printf("net_test: cell-net: failover triggered (prim=%s en0Active=%d en0HasIp=%d) -> promoting %s\n",
							    primNow ? primNow.UTF8String : "(none)", en0Active ? 1 : 0, en0HasIp ? 1 : 0, ifbuf);
							use_rank_last = false;
							lastSig = nil;
						} else if (!use_rank_last && en0Active && en0HasIp) {
							printf("net_test: cell-net: en0 back active with IPv4 -> restoring %s PrimaryRank=Last\n", ifbuf);
							use_rank_last = true;
							lastSig = nil;
						} else if (lte_fix && [primNow isEqualToString:ifname]) {
							NSDictionary *gdNow = CFBridgingRelease(SCDynamicStoreCopyValue(st, CFSTR("State:/Network/Global/DNS")));
							NSArray *gdAddrs = [gdNow isKindOfClass:NSDictionary.class] ? gdNow[@"ServerAddresses"] : nil;
							if (![gdAddrs isKindOfClass:NSArray.class] || gdAddrs.count == 0) {
								printf("net_test: cell-net: Global/DNS empty while %s is primary -> republishing\n", ifbuf);
								lastSig = nil;
							}
						}
					}
				}
				NSString *sig = [NSString stringWithFormat:@"%@|%@|%@|%@|%@|%d|%d",
				    ifname, ip, mask, gw, [servers componentsJoinedByString:@","], use_rank_last ? 1 : 0, (int)f41_rank];
				/* Also verify configd still holds our key (handles configd restart). */
				BOOL keyPresent = published && (CFBridgingRelease(SCDynamicStoreCopyValue(st, (__bridge CFStringRef)k4)) != nil);
				if (!keyPresent || ![sig isEqualToString:lastSig]) {
					NSMutableDictionary *ipv4 = [NSMutableDictionary dictionaryWithDictionary:@{
						@"Addresses"     : @[ ip ],
						@"SubnetMasks"   : @[ mask ],
						@"Router"        : gw,
						@"InterfaceName" : ifname,
						@"ConfigMethod"  : @"Manual",
					}];
					if (cell_failover_f41) {
						if (f41_rank == VAYU_F41_RANK_FIRST) {
							ipv4[@"PrimaryRank"] = @"First";
						} else if (f41_rank == VAYU_F41_RANK_LAST) {
							ipv4[@"PrimaryRank"] = @"Last";
						}
					} else if (use_rank_last) {
						ipv4[@"PrimaryRank"] = @"Last";
					}
					NSDictionary *payload = @{
						k4  : ipv4,
						kd  : @{ @"ServerAddresses" : servers },
						kif : @{ @"DeviceName" : ifname, @"Type" : @"Cellular", @"UserDefinedName" : @"Cellular" },
						ki4 : @{ @"Addresses" : @[ ip ], @"SubnetMasks" : @[ mask ] },
						kil : @{ @"Active" : @YES },
					};
					BOOL ok = SCDynamicStoreSetMultiple(st, (__bridge CFDictionaryRef)payload, NULL, NULL);
					if (ok) {
						published = true;
						lastSig = sig;
						lastIf = ifname;
						printf("net_test: cell-net: published %s (%s/%s, %lu DNS, rank=%s)\n",
						    ifbuf, mask_ipv4_tail(ip).UTF8String, mask.UTF8String,
						    (unsigned long)servers.count, use_rank_last ? "Last" : "default");
						/* Give IPMonitor 2 s to elect Global/IPv4 and Global/DNS; if PrimaryRank=Last
						 * prevented election while no other Global/IPv4 exists, retry without PrimaryRank. */
						sleep(2);
						NSDictionary *g4 = CFBridgingRelease(SCDynamicStoreCopyValue(st, CFSTR("State:/Network/Global/IPv4")));
						NSDictionary *gd = CFBridgingRelease(SCDynamicStoreCopyValue(st, CFSTR("State:/Network/Global/DNS")));
						NSString *prim = [g4 isKindOfClass:NSDictionary.class] ? g4[@"PrimaryInterface"] : nil;
						NSArray *gdns = [gd isKindOfClass:NSDictionary.class] ? gd[@"ServerAddresses"] : nil;
						printf("net_test: cell-net: Global/IPv4 PrimaryInterface=%s Global/DNS=%lu server(s)\n",
						    prim ? prim.UTF8String : "(none)", (unsigned long)(gdns ? gdns.count : 0));
						if (prim == nil && use_rank_last) {
							printf("net_test: cell-net: no Global/IPv4 with PrimaryRank=Last; retrying with default rank\n");
							use_rank_last = false;
							lastSig = nil;
							continue;
						}
						if (selftest && !selftest_done) {
							selftest_done = true;
							cell_selftest_run(ifbuf);
						}
					} else {
						int err = SCError();
						printf("net_test: cell-net: SCDynamicStoreSetMultiple failed: %d (%s)\n", err, SCErrorString(err));
						CFRelease(st);
						st = NULL;
					}
				}
			} else if (published) {
				NSArray *rem = @[
					[NSString stringWithFormat:@"State:/Network/Service/%@/IPv4", kCellSvc],
					[NSString stringWithFormat:@"State:/Network/Service/%@/DNS", kCellSvc],
					[NSString stringWithFormat:@"State:/Network/Service/%@/Interface", kCellSvc],
					[NSString stringWithFormat:@"State:/Network/Interface/%@/IPv4", lastIf],
					[NSString stringWithFormat:@"State:/Network/Interface/%@/Link", lastIf],
				];
				SCDynamicStoreSetMultiple(st, NULL, (__bridge CFArrayRef)rem, NULL);
				published = false;
				lastSig = nil;
				printf("net_test: cell-net: cellular down, removed %s from configd\n", lastIf.UTF8String);
			}
			if (ntp_en && !ntp_done && (published || show("en0", true))) {
				double now_s = seconds();
				if (now_s - ntp_last_try >= 10.0) {
					ntp_last_try = now_s;
					if (cell_ntp_sync_once()) {
						ntp_done = true;
					}
				}
			}
		}
		sleep(1);
	}
}


static int
take_user_bootstrap(char **argv)
{
	pid_t pid = -1, pids[2048];
	int n = proc_listallpids(pids, (int)sizeof(pids));
	mach_port_t task = MACH_PORT_NULL, bp = MACH_PORT_NULL;
	char self[1024];
	uint32_t size = sizeof(self);
	for (int k = 0; k < n && pid < 0; k++) {
		char name[64] = "";
		if (proc_name(pids[k], name, sizeof(name)) > 0 && strcmp(name, "SpringBoard") == 0) pid = pids[k];
	}
	kern_return_t tk = pid > 0 ? task_for_pid(mach_task_self(), pid, &task) : KERN_FAILURE;
	kern_return_t bk = tk == KERN_SUCCESS ? task_get_special_port(task, TASK_BOOTSTRAP_PORT, &bp) : KERN_FAILURE;
	kern_return_t sk = bk == KERN_SUCCESS ? task_set_special_port(mach_task_self(), TASK_BOOTSTRAP_PORT, bp) : KERN_FAILURE;
	if (task != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), task);
	if (sk != KERN_SUCCESS || _NSGetExecutablePath(self, &size) != 0) {
		fprintf(stderr, "net_test: --user-bootstrap failed (sb=%d tk=%#x bk=%#x sk=%#x)\n", pid, tk, bk, sk);
		return 1;
	}
	setenv("NET_TEST_USER_BOOTSTRAP", "1", 1);
	execv(self, argv);
	return 1;
}

int
main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (getenv("NET_TEST_USER_BOOTSTRAP") == NULL) {
		for (int i = 1; i < argc; i++) {
			if (strcmp(argv[i], "--user-bootstrap") == 0) return take_user_bootstrap(argv);
		}
	}
	@autoreleasepool {
		for (int i = 1; i < argc; i++) {
			const char *step = argv[i];
			if (strcmp(step, "--user-bootstrap") == 0) continue;
			if (strcmp(step, "ntp") == 0) {
				printf("net_test: ntp: %s\n", cell_ntp_sync_once() ? "ok" : "failed");
				continue;
			}

			if (strcmp(step, "show") == 0) {
				show(NULL, false);
			} else if (strcmp(step, "store") == 0) {
				store(i + 1 < argc && strchr(argv[i + 1], ':') != NULL ? argv[++i] : NULL);
			} else if (strcmp(step, "dhcp") == 0 && i + 1 < argc) {
				dhcp(argv[++i]);
			} else if (strcmp(step, "waitaddr") == 0 && i + 2 < argc) {
				const char *interface = argv[++i];
				double start = seconds(), limit = atof(argv[++i]);

				while (!show(interface, true) && seconds() - start < limit) {
					usleep(250000);
				}
				printf("net_test: waitaddr %s: %s after %.1f s\n", interface, show(interface, true) ? "an address" :
				    "NO address", seconds() - start);
				show(interface, false);
			} else if (strcmp(step, "resolve") == 0 && i + 1 < argc) {
				resolve(argv[++i], NULL, 0);
			} else if (strcmp(step, "tcp") == 0 && i + 2 < argc) {
				tcp(argv[i + 1], argv[i + 2]);
				i += 2;
			} else if (strcmp(step, "fetch") == 0 && i + 1 < argc) {
				fetch(argv[++i]);
			} else if (strcmp(step, "reach") == 0 && i + 1 < argc) {
				reach(argv[++i]);
			} else if (strcmp(step, "wait") == 0 && i + 1 < argc) {
				usleep((useconds_t)(atof(argv[++i]) * 1e6));
			} else if (strcmp(step, "wifi") == 0) {
				wifi();
			} else if (strcmp(step, "wifi-net") == 0) {
				wifi_net();
			} else if (strcmp(step, "cell-net") == 0) {
				cell_net();
			} else if (strcmp(step, "watch") == 0 && i + 1 < argc) {
				watch(atof(argv[++i]));
			} else if (strcmp(step, "ensure") == 0 && i + 2 < argc) {
				ensure(argv[i + 1], 120, atof(argv[i + 2]));
				i += 2;
			} else if (strcmp(step, "waitdns") == 0 && i + 1 < argc) {
				waitdns(atof(argv[++i]));
			} else if (strcmp(step, "wrongjoin") == 0) {
				wrongjoin();
			} else if (strcmp(step, "wifi-check") == 0) {
				int first = i + 1;

				while (i + 1 < argc && strncmp(argv[i + 1], "https://", 8) == 0) {
					i++;
				}
				wifi_check(i - first + 1, argv + first);
			} else {
				fprintf(stderr, "net_test: bad step \"%s\"\n", step);
				return 1;
			}
		}
	}
	return 0;
}
