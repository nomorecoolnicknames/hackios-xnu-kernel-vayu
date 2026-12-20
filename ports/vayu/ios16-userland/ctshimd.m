/*
 * ctshimd — a userland CoreTelephony server for the vayu port.
 *
 * It owns the two Mach services that carry the telephony state to SpringBoard and to
 * Settings, and answers them from the kernel's 152-byte /dev/vayu-cell record:
 *
 *   com.apple.commcenter.coretelephony.xpc  NSXPC, the CTXPCService*<Interface> protocols.
 *                                           CoreTelephony.framework's CoreTelephonyClient
 *                                           is the client (Settings, SpringBoard, ...).
 *   com.apple.commcenter.xpc                the older CTServerConnection dictionary protocol
 *                                           (CTServerConnectionGetRadioModuleIsDead and
 *                                           friends). Raw XPC; requests carry "kRequest".
 *
 * Nothing is written to the modem: the only source is the record the kernel's QMI UIM/NAS
 * client leaves on /dev/vayu-cell. No ICCID/IMSI/phone number is read out of it (the record
 * has only masked tails, and this file never names them).
 *
 * Built for iOS 16.5/arm64 with the port's xnu-clang; see scripts/build-artifacts.sh.
 *
 * The calls (CTSHIM_VOICE=1, default off): the call a CoreTelephony client asks for is the kernel
 * VOICE client's (bsd/dev/vayu_voice.c, /dev/vayu-voice, QMI VOICE 0x09).  A selector that dials,
 * answers, ends or sends tones reaches the modem through that device, and the call id comes from the
 * kernel's record (ioctl VAYU_VOICE_IOC_RECORD, vayu_voice_real=1) so an answer or an end names the
 * call the UI meant.  No CTCall/CTCallState/TUCall object is fabricated -- those initialisers are not
 * evidence of this port, and a reply of the wrong class makes the client fail to decode it -- so a
 * call selector is still answered nil, as before, and the state of every call is one console line per
 * change, from the record.  The kill switch is the environment: without CTSHIM_VOICE=1 this daemon is
 * the daemon it was, and it never opens /dev/vayu-voice.
 * Protocol facts (all verified against the 20F66 binaries, see REPORT.md):
 *   - CommCenter's __objc_protolist has the 30 CTXPCService*Interface protocols and the
 *     aggregate CTXPCServiceInterface, whose protocol list is exactly those 30 + NSObject.
 *   - The same 30 protocols are in CoreTelephony.framework with identical method type
 *     encodings, so the server takes the protocol objects from the framework at runtime and
 *     NSXPC's encoding is symmetric with the client's by construction.
 *   - Every CTXPC reply is a block; its signature is not in the protocol, so the number of
 *     arguments is taken from the block itself (libsystem_blocks' _Block_signature), the same
 *     way the port's status-bar code calls Apple's private blocks.
 * CTSHIM_SMS=1 (default 0: every answer is the base's, byte for byte) is the part of the phone
 * the stock screen has to be told about and this file could only guess before:
 *   - the operator name, the PLMN and the signal bars come from the /dev/vayu-cell record alone.
 *     Without the argument a missing or empty field is filled with the provisioned name/level (see
 *     cell_provisioned()); with it nothing is filled in, so the status bar shows what the modem
 *     reported and stays empty while it reports nothing.  The SIM's presence and readiness reach
 *     CTXPCServiceSubscriptionContext the same way, from the record.
 *   - the SMS side is named, not guessed: the selector names the framework's own protocols carry
 *     (the CTXPCService*Interface aggregate and CoreTelephonyClientSMSDelegate) are logged once
 *     with their type encodings, the selectors a client registers are logged as it registers
 *     them, and the kernel's inbox is read every two seconds so a new message is visible in the
 *     log with its sequence, its length and its kind -- never its sender or its text.  A message
 *     the kernel marks as a WAP push (an MMS notification: the UDH named the push port, see
 *     sys/vayu_sms.h) is called out as a notification with its port and its payload's size, and
 *     counted, because that is the class of message Messages has to hand to its MMS side; the
 *     payload itself is left to /redwood/bin/sms ("sms mms SEQ"), which is where the WBXML is
 *     parsed.  Nothing is sent under this client's name and no CTMessage is made up: as of this
 *     stage the reply classes of the SMS XPC calls are not in the tree
 *     (reports/T/TEL-R4-SMS-STACK.md, item 2).
 */

#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <stdlib.h>                     /* getenv: CTSHIM_SMS */
#include <sys/ioctl.h>                  /* the ioctls of /dev/vayu-sms below */

/*
 * /dev/vayu-sms and its ioctls: the same header the kernel side (bsd/dev/vayu_sms.c) and the sms
 * tool use, so the structures and the ioctl numbers cannot drift apart.
 */
#include "vayu_sms.h"

/*
 * The iPhoneOS 16.5 SDK on this host has no <xpc/xpc.h> and no libxpc.tbd.  The declarations
 * below are the stable subset this file needs; tools/libxpc.tbd supplies the link-time
 * exports and the binary carries LC_LOAD_DYLIB /usr/lib/system/libxpc.dylib.
 */
typedef void *xpc_object_t;
typedef void *xpc_connection_t;
typedef const void *xpc_type_t;
extern const struct _xpc_type_s _xpc_type_connection;
extern const struct _xpc_type_s _xpc_type_error;
extern const struct _xpc_type_s _xpc_type_dictionary;
#define XPC_TYPE_CONNECTION ((xpc_type_t)&_xpc_type_connection)
#define XPC_TYPE_ERROR      ((xpc_type_t)&_xpc_type_error)
#define XPC_TYPE_DICTIONARY ((xpc_type_t)&_xpc_type_dictionary)
#define XPC_ERROR_KEY_DESCRIPTION "XPCErrorDescription"
#define XPC_CONNECTION_MACH_SERVICE_LISTENER 1
extern xpc_connection_t xpc_connection_create_mach_service(const char *name, dispatch_queue_t queue, uint64_t flags);
extern void xpc_connection_set_event_handler(xpc_connection_t connection, void (^handler)(xpc_object_t event));
extern void xpc_connection_resume(xpc_connection_t connection);
extern pid_t xpc_connection_get_pid(xpc_connection_t connection);
extern void xpc_retain(xpc_object_t object);
extern void xpc_connection_send_message(xpc_connection_t connection, xpc_object_t message);
extern void xpc_release(xpc_object_t object);
extern xpc_object_t xpc_dictionary_create(const void *keys, const void *values, size_t count);
extern void xpc_dictionary_set_bool(xpc_object_t dictionary, const char *key, bool value);
extern void xpc_dictionary_set_int64(xpc_object_t dictionary, const char *key, int64_t value);
extern void xpc_dictionary_set_string(xpc_object_t dictionary, const char *key, const char *value);
extern const char *xpc_dictionary_get_string(xpc_object_t dictionary, const char *key);
extern bool xpc_dictionary_get_bool(xpc_object_t dictionary, const char *key);
extern xpc_object_t xpc_dictionary_get_value(xpc_object_t dictionary, const char *key);
extern xpc_type_t xpc_get_type(xpc_object_t object);
extern char *xpc_copy_description(xpc_object_t object);

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/sysctl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "vayu_voice.h"
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include "vayu_street_net_power_logic.h"
#include "vayu_f42_03_logic.h"
extern char **environ;
/* ------------------------------------------------------------------ logging */

static void
ctlog(const char *fmt, ...)
{
	va_list ap;

	fprintf(stderr, "ctshim: ");
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	fflush(stderr);
}

/* ------------------------------------------------------- /dev/vayu-cell record */

#define VAYU_CELL_MAGIC          0x43454c4cu
#define VAYU_CELL_VERSION        1
#define VAYU_CELL_SIZE           152
#define VAYU_CELL_OPERATOR_MAX   64

#define VAYU_CELL_FLAG_CARD_STATUS 0x00000001u
#define VAYU_CELL_FLAG_SERVING   0x00000002u
#define VAYU_CELL_FLAG_SIGNAL    0x00000004u
#define VAYU_CELL_FLAG_OPERATOR  0x00000020u

enum {
	VAYU_CELL_SIM_ABSENT = 1,
	VAYU_CELL_SIM_PRESENT = 2,
	VAYU_CELL_SIM_PIN_REQUIRED = 3,
	VAYU_CELL_SIM_READY = 4,
};

enum {
	VAYU_CELL_REG_NOT_REGISTERED = 0,
	VAYU_CELL_REG_REGISTERED = 1,
	VAYU_CELL_REG_SEARCHING = 2,
	VAYU_CELL_REG_DENIED = 3,
};

struct vayu_cell_record {
	uint32_t magic;
	uint32_t version;
	uint32_t size;
	uint32_t seq;
	uint64_t updated_ms;
	uint32_t iccid_length;
	uint32_t imsi_length;
	int32_t  signal_dbm;
	int32_t  rsrq_db;
	int32_t  snr_tenth_db;
	uint32_t lac;
	uint32_t cid;
	uint16_t mcc;
	uint16_t mnc;
	uint8_t  sim_state;
	uint8_t  card_state;
	uint8_t  app_state;
	uint8_t  pin_state;
	uint8_t  pin_retries;
	uint8_t  reg_state;
	uint8_t  radio;
	uint8_t  roam;
	uint32_t flags;
	char     operator_name[VAYU_CELL_OPERATOR_MAX];
	char     iccid_tail[8];
	char     imsi_tail[8];
	uint32_t reserved;
};

typedef struct {
	int valid;              /* the record was read and its header matched */
	int sim_known;          /* the modem answered the card status this round */
	int serving_known;      /* the modem answered Get Serving System this round */
	int sim_present;
	int sim_ready;
	int registered;
	int searching;
	int denied;
	int roaming;
	int radio;              /* QMI NasRadioInterface: 8 LTE, 0xc NR, 5 UMTS, ... */
	int signal_dbm;         /* INT32_MIN when there is no reading */
	int has_signal;
	int mcc, mnc;
	char operator_name[VAYU_CELL_OPERATOR_MAX];
	uint32_t seq;
} cell_state;

static int
cell_read(cell_state *out)
{
	struct vayu_cell_record rec;
	int fd, saved;
	ssize_t n;

	memset(out, 0, sizeof(*out));
	out->signal_dbm = INT32_MIN;
	fd = open("/dev/vayu-cell", O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		return -errno;
	}
	n = read(fd, &rec, sizeof(rec));
	saved = errno;
	close(fd);
	if (n != (ssize_t)sizeof(rec)) {
		return n < 0 ? -saved : -EIO;
	}
	if (rec.magic != VAYU_CELL_MAGIC || rec.version != VAYU_CELL_VERSION || rec.size != VAYU_CELL_SIZE) {
		return -EINVAL;
	}
	out->valid = 1;
	out->sim_known = (rec.flags & VAYU_CELL_FLAG_CARD_STATUS) != 0;
	out->serving_known = (rec.flags & VAYU_CELL_FLAG_SERVING) != 0;
	out->sim_present = rec.sim_state == VAYU_CELL_SIM_READY || rec.sim_state == VAYU_CELL_SIM_PRESENT ||
	    rec.sim_state == VAYU_CELL_SIM_PIN_REQUIRED;
	out->sim_ready = rec.sim_state == VAYU_CELL_SIM_READY;
	out->registered = rec.reg_state == VAYU_CELL_REG_REGISTERED;
	out->searching = rec.reg_state == VAYU_CELL_REG_SEARCHING;
	out->denied = rec.reg_state == VAYU_CELL_REG_DENIED;
	out->roaming = rec.roam == 1;
	out->radio = rec.radio;
	out->mcc = rec.mcc;
	out->mnc = rec.mnc;
	out->seq = rec.seq;
	if ((rec.flags & VAYU_CELL_FLAG_SIGNAL) != 0 && rec.signal_dbm != INT32_MIN) {
		out->has_signal = 1;
		out->signal_dbm = rec.signal_dbm;
	}
	if ((rec.flags & VAYU_CELL_FLAG_OPERATOR) != 0 && rec.mcc != 0) {
		/* The kernel only fills this when the serving PLMN description is public. */
		snprintf(out->operator_name, sizeof(out->operator_name), "%s", rec.operator_name);
	}
	return 0;
}

static int g_ct_lte = 0;                /* ct_lte=1 (default 0): f14 native LTE status bar + signal bars fixes */
static int g_ct_policy = 0;             /* ct_policy=1 (default 0): f15 kCUPolicyGet/kPacketContextName + honest native LTE bar */
static int g_ct_rat_fix = 0;            /* ct_rat_fix=1 (default 0): B06 correct QMI radio enum + honest unknown RAT */
static int g_ct_tether = 0;             /* ct_tether=1 (default 0): f16 CTTetheringStatus answers for misd */
static int g_ct_tether_hosts = 1;       /* ct_tether_hosts=N: misPdpMaxHosts, one tethered host by default */
static int g_hotspot_fix = 0;           /* f38 (vayu_hotspot_fix=1): userAuthenticated=1, pdp_ip0 IPv4 check & delegate notify */
static int g_sms_fix = 0;               /* f38 (vayu_sms_fix=1): getSmsReadyState / getSmscAddress replies */

static bool
wifi_en0_has_ipv4(void)
{
	struct ifaddrs *ifa = NULL, *p;
	bool active = false;
	if (getifaddrs(&ifa) != 0 || ifa == NULL) return false;
	for (p = ifa; p != NULL; p = p->ifa_next) {
		if (p->ifa_name == NULL || strcmp(p->ifa_name, "en0") != 0) continue;
		if ((p->ifa_flags & IFF_UP) == 0 || (p->ifa_flags & IFF_RUNNING) == 0) continue;
		if (p->ifa_addr == NULL || p->ifa_addr->sa_family != AF_INET) continue;
		struct sockaddr_in *sin = (struct sockaddr_in *)p->ifa_addr;
		uint32_t a = ntohl(sin->sin_addr.s_addr);
		if (a != 0 && (a >> 24) != 127 && (a >> 16) != 0xa9fe) {
			active = true;
			break;
		}
	}
	freeifaddrs(ifa);
	return active;
}

/*
 * vayu_ctshim_idle=1 (default 0: the daemon is the daemon it was).
 *
 * The state timer is the only thing this process does all day, and a tick of it is not free: one
 * open/read/close of /dev/vayu-cell, two sysctlbyname() calls and one getifaddrs() (a route socket,
 * a NET_RT_IFLIST dump and a malloc of the whole interface list) -- per second, for ever, whether
 * or not a CoreTelephony client is there to be told.  That tick is what `ps` reports as this
 * daemon's 6.2 % on the live phone (1:21.44 of CPU time), and the process is in the "U" state when
 * it is sampled: it is blocked inside the tick's own kernel calls, it is not spinning here.
 *
 * With the argument on:
 *   - the two sysctls and the interface dump are read only while a client is registered (nobody
 *     else can consume their result), and the interface answer is cached and invalidated by
 *     notifyd's own network-change event instead of being re-derived every second;
 *   - the timer keeps its 1 s grid only while a client is registered, /dev/vayu-cell is still
 *     missing, or a call is up; otherwise it runs one tick every VAYU_CTSHIM_IDLE_DIVISOR seconds;
 *   - a tick that overlaps the previous one is skipped, and a tick that costs 20 ms or more is
 *     printed with the split between the record read and everything else, so the next run says
 *     where the time goes instead of leaving it to be guessed from `ps`;
 *   - a request that is answered is logged at most once per second per selector: a client that
 *     polls a getter in a loop (misd asks getTetheringStatus:connectionType: and re-registers on
 *     the same connection, klog_hotspot.txt) otherwise writes a console line per request;
 *   - the same registration arriving again is not logged again.
 * The kernel hands every one of those back-ends nothing new while no client is registered, so the
 * answers a client gets are the same ones; only the work done with nobody listening goes away.
 */
#define VAYU_CTSHIM_IDLE_DIVISOR 30     /* vayu_ctshim_idle=1: one tick every 30 s with nobody to tell */

static int g_ctshim_idle = 0;
static volatile int g_state_tick_busy = 0;
static volatile int g_wifi_en0_cache = -1;      /* -1: not read yet, 0/1: the last answer */
static int g_voice_call_up = 0;                 /* the kernel's record lists a call */

static uint64_t
ct_now_ms(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
		return 0;
	}
	return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000);
}

/* notifyd: the event the system itself posts when an interface's address changes. */
extern uint32_t notify_register_dispatch(const char *name, int *token, dispatch_queue_t queue,
    void (^handler)(int token));

static void
wifi_change_watch_start(void)
{
	static int token = 0;

	if (!g_ctshim_idle) {
		return;
	}
	if (notify_register_dispatch("com.apple.system.config.network_change", &token,
	    dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^(int unused) {
		(void)unused;
		g_wifi_en0_cache = -1;          /* re-read once, on the next tick that needs it */
	}) != 0) {
		ctlog("idle: com.apple.system.config.network_change is not available; en0 is read every tick");
	}
}

static int
wifi_en0_has_ipv4_cached(void)
{
	if (!g_ctshim_idle) {
		return wifi_en0_has_ipv4() ? 1 : 0;
	}
	if (g_wifi_en0_cache < 0) {
		g_wifi_en0_cache = wifi_en0_has_ipv4() ? 1 : 0;
	}
	return g_wifi_en0_cache;
}

/* One line per selector per second (the names are copied: the caller's is an autoreleased string). */
static int
ct_reply_log_allowed(const char *sel)
{
	static struct { char name[64]; uint64_t ms; } seen[32];
	static int n = 0;
	uint64_t now;
	int i;

	if (!g_ctshim_idle || sel == NULL) {
		return 1;
	}
	now = ct_now_ms();
	for (i = 0; i < n; i++) {
		if (strcmp(seen[i].name, sel) == 0) {
			if (now - seen[i].ms < 1000) {
				return 0;
			}
			seen[i].ms = now;
			return 1;
		}
	}
	if (n < 32) {
		strlcpy(seen[n].name, sel, sizeof(seen[n].name));
		seen[n].ms = now;
		n++;
	}
	return 1;
}

static NSString *g_reg_home = @"kCTRegistrationStatusRegisteredHome";
static NSString *g_reg_roam = @"kCTRegistrationStatusRegisteredRoaming";
static NSString *g_reg_search = @"kCTRegistrationStatusSearching";
static NSString *g_reg_denied = @"kCTRegistrationStatusDenied";
static NSString *g_reg_notreg = @"kCTRegistrationStatusNotRegistered";

#define CT_BOOTARGS_MOST	8192

static size_t
ct_boot_read(char *out, size_t size)
{
	size_t sz = 0;

	if (out == NULL || size == 0) {
		return 0;
	}
	out[0] = 0;
	if (sysctlbyname("kern.bootargs", NULL, &sz, NULL, 0) != 0 || sz == 0) {
		return 0;
	}
	if (sz > size - 1) {
		static int said;
		if (!said) {
			said = 1;
			ctlog("bootargs: kern.bootargs is %zu bytes, clamped to %zu", sz, size - 1);
		}
		sz = size - 1;
	}
	if (sysctlbyname("kern.bootargs", out, &sz, NULL, 0) != 0) {
		out[0] = 0;
		return 0;
	}
	out[sz < size ? sz : size - 1] = 0;
	return sz;
}

static int
ct_boot_flag_int(const char *key)
{
	char buf[CT_BOOTARGS_MOST];
	size_t klen = strlen(key);
	const char *p = buf;

	if (ct_boot_read(buf, sizeof(buf)) == 0) return 0;
	while ((p = strstr(p, key)) != NULL) {
		if ((p == buf || p[-1] == ' ') && p[klen] == '=' && p[klen + 1] >= '1' && p[klen + 1] <= '9') {
			return p[klen + 1] - '0';
		}
		p += klen;
	}
	return 0;
}

static int
ct_boot_arg_int(const char *key)
{
	char buf[CT_BOOTARGS_MOST];
	size_t klen = strlen(key);
	const char *p = buf;

	if (ct_boot_read(buf, sizeof(buf)) == 0) {
		return -1;
	}
	while ((p = strstr(p, key)) != NULL) {
		if ((p == buf || p[-1] == ' ') && p[klen] == '=' &&
		    p[klen + 1] >= '0' && p[klen + 1] <= '9') {
			return p[klen + 1] - '0';
		}
		p += klen;
	}
	return -1;
}

/*
 * The value of a kern.bootargs string argument (vayu_cell_apn=<name>), empty when it is absent.
 * ct_boot_flag_int() above reads one digit; the APN is a word.
 */
static void
ct_boot_arg_string(const char *key, char *out, size_t size)
{
	char buf[CT_BOOTARGS_MOST];
	size_t klen = strlen(key);
	const char *p;

	if (out == NULL || size == 0) {
		return;
	}
	out[0] = 0;
	if (ct_boot_read(buf, sizeof(buf)) == 0) {
		return;
	}
	p = buf;
	while ((p = strstr(p, key)) != NULL) {
		if ((p == buf || p[-1] == ' ') && p[klen] == '=') {
			const char *value = p + klen + 1;
			size_t n = strcspn(value, " ");

			if (n >= size) {
				n = size - 1;
			}
			memcpy(out, value, n);
			out[n] = 0;
			return;
		}
		p += klen;
	}
}

static void
ct_resolve_reg_strings(void *ct)
{
	if (ct == NULL) return;
	struct { const char *sym; NSString **dst; } items[] = {
		{ "kCTRegistrationStatusRegisteredHome",    &g_reg_home },
		{ "kCTRegistrationStatusRegisteredRoaming", &g_reg_roam },
		{ "kCTRegistrationStatusSearching",         &g_reg_search },
		{ "kCTRegistrationStatusDenied",            &g_reg_denied },
		{ "kCTRegistrationStatusNotRegistered",     &g_reg_notreg },
	};
	for (unsigned i = 0; i < sizeof(items) / sizeof(items[0]); i++) {
		CFStringRef *ptr = (CFStringRef *)dlsym(ct, items[i].sym);
		if (ptr != NULL && *ptr != NULL) {
			*items[i].dst = (NSString *)(*ptr);
		}
	}
	ctlog("ct_lte=%d reg_home=%s", g_ct_lte, g_reg_home ? g_reg_home.UTF8String : "(nil)");
}

/* iOS's five-bar curve, the same thresholds the port's status-bar shim uses. */
static int
cell_bars(const cell_state *s)
{
	int dbm = s->signal_dbm;

	if (!s->has_signal) {
		return 0;
	}
	if (s->radio == 8 || s->radio == 0x0c) {          /* LTE / NR: RSRP */
		if (g_ct_lte) {
			if (dbm >= -95) return 4;
			if (dbm >= -105) return 3;
			if (dbm >= -112) return 2;
			if (dbm >= -122) return 1;
			return (s->registered && dbm > -140) ? 1 : 0;
		}
		if (dbm >= -80) return 4;
		if (dbm >= -90) return 3;
		if (dbm >= -100) return 2;
		if (dbm >= -110) return 1;
		return 0;
	}
	/* GSM/UMTS RSSI */
	if (dbm >= -75) return 4;
	if (dbm >= -85) return 3;
	if (dbm >= -95) return 2;
	if (dbm >= -105) return 1;
	return (g_ct_lte && s->registered) ? 1 : 0;
}

static const char *
cell_rat_name(int radio)
{
	if (g_ct_rat_fix) {
		switch (radio) {
		case 1: return "CTRadioAccessTechnologyCDMA1x";
		case 2: return "CTRadioAccessTechnologyCDMAEVDO";
		case 4: return "CTRadioAccessTechnologyGSM";
		case 5: return "CTRadioAccessTechnologyUTRAN";
		case 8: return "CTRadioAccessTechnologyLTE";
		case 9: return "CTRadioAccessTechnologyTDSCDMA";
		case 0x0c: return "CTRadioAccessTechnologyNR";
		default: return "CTRadioAccessTechnologyUnknown";
		}
	}
	switch (radio) {
	case 1: return "CTRadioAccessTechnologyGSM";
	case 2: return "CTRadioAccessTechnologyUTRAN";
	case 3: return "CTRadioAccessTechnologyGSM";
	case 4: return "CTRadioAccessTechnologyCDMA1x";
	case 5: return "CTRadioAccessTechnologyUTRAN";
	case 6: return "CTRadioAccessTechnologyCDMAEVDO";
	case 7: return "CTRadioAccessTechnologyCDMAHybrid";
	case 8: return "CTRadioAccessTechnologyLTE";
	case 9: return "CTRadioAccessTechnologyTDSCDMA";
	case 10: return "CTRadioAccessTechnologyeHRPD";
	case 0x0c: return "CTRadioAccessTechnologyNR";
	default: return "CTRadioAccessTechnologyUnknown";
	}
}

/*
 * The stock screen must never see this phone as "not registered": SpringBoard keeps a
 * registration cookie across boots (SBNetworkRegistrationCookie) and, when the first
 * answer of a boot is NotRegistered/Searching/Denied, posts the stock "Your selected
 * cellular network is no longer available" alert (NETWORK_LOST_TEXT) on the home screen
 * and over Settings.  In d-1081c6 that is exactly what happened: /dev/vayu-cell did not
 * exist until [17:29] and ctshimd answered "no service" until then (run.log:4057).
 *
 * Until the kernel's record has a serving-system answer, the display state is a
 * provisioned LTE state (registered, no operator name: the name is only ever the one the
 * modem gives); once the record is there, its real values win.  If the modem reports searching/denied, the screen still stays on
 * RegisteredHome (the record and the override are logged) so the alert cannot appear.
 */
static void
cell_provisioned(cell_state *s)
{
	memset(s, 0, sizeof(*s));
	s->valid = 1;
	s->sim_known = 1;
	s->serving_known = g_ct_policy ? 0 : 1;
	s->sim_present = 1;
	s->sim_ready = 1;
	s->registered = 1;
	s->radio = g_ct_policy ? 0 : 8; /* honest: no LTE until modem answers */
	s->signal_dbm = g_ct_policy ? 0 : -85;
	s->has_signal = g_ct_policy ? 0 : 1;
	s->mcc = g_ct_policy ? 0 : 250;
	s->mnc = g_ct_policy ? 0 : 2;
}

static void
cell_effective(const cell_state *raw, cell_state *out)
{
	if (!raw->valid) {
		cell_provisioned(out);
		return;
	}
	*out = *raw;

	/* SIM_UNKNOWN=0 is "UIM has not answered yet", not "no card"; SIM_ABSENT=1 is a
	 * real answer from the slot and is kept. */
	if (!raw->sim_known) {
		out->sim_present = 1;
		out->sim_ready = 1;
	}
	if (out->sim_present) {
		/* Never tell SpringBoard/Settings that the selected network is gone. */
		out->registered = 1;
		out->searching = 0;
		out->denied = 0;
	} else {
		out->registered = 0;
	}
	if (out->roaming != 1) {
		out->roaming = 0;
	}
	if (!g_ct_rat_fix && (out->radio == 0 || out->radio == 0xff)) {
		out->radio = 8;
	}
	if (out->mcc == 0) {
		out->mcc = 250;
		out->mnc = 2;
	}
	if (!g_ct_policy && !out->has_signal && out->sim_present) {
		out->has_signal = 1;
		out->signal_dbm = -85;
	}
}

/* ------------------------------------------------------------------ the calls */

/*
 * The calls are the kernel VOICE client's (bsd/dev/vayu_voice.c, QMI VOICE 0x09) and its device is
 * /dev/vayu-voice, not /dev/vayu-cell: the cell record has no call in it.  Two things are used here,
 * and nothing else is invented:
 *
 *   - the text protocol of sys/vayu_voice.h -- "dial <number>", "answer <id>", "end <id>",
 *     "dtmf <id> <keys>", "flash <id>" -- whose gates (vayu_call=2, vayu_call_dial=1, the one number
 *     of vayu_call_allow) are the kernel's, so this daemon cannot place a call the owner did not
 *     allow, and a refusal comes back as an ERR line the console log shows;
 *   - the record (ioctl VAYU_VOICE_IOC_RECORD, vayu_voice_real=1): the modem's calls as fields, so
 *     an answer or an end can name the call the UI meant instead of the hard-coded id 1.  Without
 *     vayu_voice_real=1 the ioctl is ENOTTY and the id is 1, which is what the kernel numbers the
 *     first call anyway.
 *
 * What this daemon does NOT do: it does not hand a client a CTCall, a CTCallState or a TUCall.  Those
 * classes' initialisers are not part of the port's evidence, and an NSXPC reply of the wrong class
 * makes the *client* fail to decode the answer -- so every call selector that asks for an object is
 * still answered nil, exactly as before this change, and the state of the call is written to the
 * console from the record instead.  What changes for a client is the side effect: a selector that
 * dials, answers, ends or sends tones now reaches the modem.
 *
 * The selectors are matched by name at runtime, because the names come from CoreTelephony's own
 * protocols in this very process (build_method_map above).  Every match is logged with the selector
 * the client used, so a run shows which names this iOS actually sends; CTSHIM_VOICE=1 is what turns
 * the whole path on (default: off, the daemon is what it was).
 */

static int g_voice_fd = -1;
static int g_voice_enabled;
static int g_voice_logged_missing;
static uint32_t g_voice_generation;
static int g_voice_record_checked;
static struct vayu_voice_record g_voice_record;

/*
 * Read the full kernel command line (up to 4096+ chars from /chosen hakios-bootargs) and
 * return 1 iff the last occurrence of `key=VALUE` has VALUE == "1". Matches PE_parse_boot_argn()
 * last-wins token semantics; returns 0 if absent, unreadable, or any value other than 1.
 */
static int
bootarg_eq_one(const char *key)
{
	char args[CT_BOOTARGS_MOST];
	size_t klen = strlen(key);
	int result = 0;
	const char *p;

	if (ct_boot_read(args, sizeof(args)) == 0) {
		return 0;
	}
	for (p = args; *p != 0;) {
		const char *tok;
		size_t tlen;

		while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
			p++;
		}
		if (*p == 0) {
			break;
		}
		tok = p;
		while (*p != 0 && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') {
			p++;
		}
		tlen = (size_t)(p - tok);
		if (tlen > klen + 1 && strncmp(tok, key, klen) == 0 && tok[klen] == '=') {
			result = (tlen == klen + 2 && tok[klen + 1] == '1') ? 1 : 0;
		}
	}
	return result;
}

static const char *
voice_state_name(uint32_t state)
{
	switch (state) {
	case VAYU_VOICE_STATE_ORIGINATION: return "originating";
	case VAYU_VOICE_STATE_INCOMING: return "incoming";
	case VAYU_VOICE_STATE_CONVERSATION: return "conversation";
	case VAYU_VOICE_STATE_CC_IN_PROGRESS: return "cc-in-progress";
	case VAYU_VOICE_STATE_ALERTING: return "alerting";
	case VAYU_VOICE_STATE_HOLD: return "hold";
	case VAYU_VOICE_STATE_WAITING: return "waiting";
	case VAYU_VOICE_STATE_DISCONNECTING: return "disconnecting";
	case VAYU_VOICE_STATE_END: return "end";
	case VAYU_VOICE_STATE_SETUP: return "setup";
	default: return "unknown";
	}
}

static int
voice_open(void)
{
	const char *path = getenv("CTSHIM_VOICE_DEVICE");
	int saved;

	if (g_voice_fd >= 0) {
		return g_voice_fd;
	}
	if (path == NULL) {
		path = "/dev/" VAYU_VOICE_DEVICE;
	}
	g_voice_fd = open(path, O_RDWR);
	if (g_voice_fd < 0) {
		saved = errno;
		if (!g_voice_logged_missing) {
			ctlog("calls: %s: %s (vayu_call=1|2 or vayu_voice_real=1 creates it after modem init)",
			    path, strerror(saved));
			g_voice_logged_missing = 1;
		}
		return -1;
	}
	g_voice_logged_missing = 0;
	ctlog("calls: %s is open; the dialling gates are the kernel's (vayu_call, vayu_call_dial, "
	    "vayu_call_allow)", path);
	return g_voice_fd;
}

/* The record, or -1 when the kernel was booted without vayu_voice_real=1 (the ioctl is ENOTTY). */
static int
voice_read_record(struct vayu_voice_record *record)
{
	int fd = voice_open();

	if (fd < 0) {
		return -1;
	}
	memset(record, 0, sizeof(*record));
	if (ioctl(fd, VAYU_VOICE_IOC_RECORD, record) < 0) {
		if (errno != ENOTTY && errno != EINVAL) {
			ctlog("calls: ioctl VAYU_VOICE_IOC_RECORD: %s", strerror(errno));
		}
		return -1;
	}
	if (record->magic != VAYU_VOICE_RECORD_MAGIC || record->version != VAYU_VOICE_RECORD_VERSION) {
		ctlog("calls: the record is 0x%08x version %u; this daemon knows 0x%08x version %u",
		    record->magic, record->version, VAYU_VOICE_RECORD_MAGIC, VAYU_VOICE_RECORD_VERSION);
		return -1;
	}
	return 0;
}

static BOOL
voice_write_command(NSString *line)
{
	int fd = voice_open();
	int saved;

	if (fd < 0) {
		return NO;
	}
	if (write(fd, line.UTF8String, strlen(line.UTF8String)) < 0) {
		saved = errno;
		ctlog("calls: write \"%s\": %s", line.UTF8String, strerror(saved));
		return NO;
	}
	/* (the verb only: a dial line carries the number, and the console log never does) */
	ctlog("calls: \"%s ...\" written to the kernel VOICE client",
	    [[line componentsSeparatedByString:@" "] firstObject].UTF8String);
	return YES;
}

/* The id the UI means: an incoming call when one is ringing, the only call otherwise, 1 when the
 * kernel has no record (no vayu_voice_real=1). */
static unsigned
voice_call_id(BOOL want_incoming)
{
	if (g_voice_record.magic == VAYU_VOICE_RECORD_MAGIC) {
		for (uint32_t i = 0; i < g_voice_record.calls && i < VAYU_VOICE_CALLS; i++) {
			const struct vayu_voice_call *call = &g_voice_record.call[i];

			if (want_incoming && call->direction == VAYU_VOICE_DIRECTION_MT &&
			    (call->state == VAYU_VOICE_STATE_INCOMING ||
			     call->state == VAYU_VOICE_STATE_WAITING ||
			     call->state == VAYU_VOICE_STATE_ALERTING)) {
				return call->id;
			}
			if (!want_incoming) {
				return call->id;        /* (the modem numbers its first call 1) */
			}
		}
	}
	return 1;
}

/* Keys and digits only: the kernel refuses the rest, and a log line must not carry a number. */
static NSString *
voice_digits(NSString *value, BOOL keys)
{
	if (value != nil && bootarg_eq_one("vayu_voice_f41")) {
		char buf[64];
		size_t n = vayu_f41_voice_sanitize_dial(value.UTF8String, buf, sizeof(buf), keys ? true : false);
		return n > 0 ? [NSString stringWithUTF8String:buf] : nil;
	}
	NSMutableString *out = [NSMutableString string];

	for (NSUInteger i = 0; value != nil && i < value.length; i++) {
		unichar c = [value characterAtIndex:i];

		if ((c >= '0' && c <= '9') || (keys && (c == '*' || c == '#'))) {
			[out appendFormat:@"%C", c];
		}
	}
	return out.length > 0 ? out : nil;
}

/* TUDialRequest/CT call request carry the number in -destinationID, or in a -handle whose -value it
 * is; both are read through the runtime so this file needs no TelephonyUtilities header. */
static NSString *
voice_request_number(id request)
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

static NSString *
voice_first_argument(NSInvocation *inv)
{
	NSMethodSignature *sig = [inv methodSignature];
	NSUInteger count = [sig numberOfArguments];

	for (NSUInteger i = 2; i < count; i++) {
		const char *type = [sig getArgumentTypeAtIndex:i];

		if (type != NULL && type[0] == '@' && type[1] != '?') {
			__unsafe_unretained id value = nil;

			[inv getArgument:&value atIndex:i];
			if ([value isKindOfClass:[NSString class]] && [value length] > 0) {
				return value;
			}
			if (value != nil) {
				NSString *number = voice_request_number(value);

				if (number != nil) {
					return number;
				}
			}
		}
	}
	return nil;
}

/*
 * A call selector the client used.  The verb comes from the selector's own name, so nothing here
 * invents a protocol method: if CoreTelephony has no such method, the branch is never reached.  The
 * reply is still nil (the caller's block gets the same answer it got before) and the modem's own
 * answer is on the console from the kernel client's ERR/OK lines.
 */
static BOOL
voice_handle_selector(NSString *sel, NSInvocation *inv)
{
	NSString *lower = [sel lowercaseString];
	NSString *argument;

	if (!g_voice_enabled || [lower rangeOfString:@"call"].location == NSNotFound) {
		return NO;
	}
	argument = voice_first_argument(inv);
	if ([lower rangeOfString:@"dial"].location != NSNotFound) {
		NSString *number = voice_digits(argument, NO);

		if (number == nil) {
			ctlog("calls: %s: no number this daemon can read; nothing is dialled", sel.UTF8String);
			return YES;
		}
		ctlog("calls: %s: a %lu-digit number (masked), dialling it -- the kernel allows only "
		    "vayu_call_allow", sel.UTF8String, (unsigned long)number.length);
		voice_write_command([NSString stringWithFormat:@"dial %@", number]);
		return YES;
	}
	if ([lower rangeOfString:@"answer"].location != NSNotFound ||
	    [lower rangeOfString:@"accept"].location != NSNotFound) {
		unsigned call = voice_call_id(YES);

		ctlog("calls: %s: answering call id %u", sel.UTF8String, call);
		voice_write_command([NSString stringWithFormat:@"answer %u", call]);
		return YES;
	}
	if ([lower rangeOfString:@"disconnect"].location != NSNotFound ||
	    [lower rangeOfString:@"hangup"].location != NSNotFound ||
	    [lower rangeOfString:@"hang_up"].location != NSNotFound) {
		unsigned call = voice_call_id(NO);

		ctlog("calls: %s: ending call id %u", sel.UTF8String, call);
		voice_write_command([NSString stringWithFormat:@"end %u", call]);
		return YES;
	}
	if ([lower rangeOfString:@"dtmf"].location != NSNotFound) {
		NSString *keys = voice_digits(argument, YES);
		unsigned call = voice_call_id(NO);

		if (keys == nil) {
			ctlog("calls: %s: no keys this daemon can read; nothing is sent", sel.UTF8String);
			return YES;
		}
		ctlog("calls: %s: %lu key(s) to call id %u", sel.UTF8String, (unsigned long)keys.length,
		    call);
		voice_write_command([NSString stringWithFormat:@"dtmf %u %@", call, keys]);
		return YES;
	}
	/* A call selector that is not one of the four above: the state is the record's, the answer is
	 * nil (no CTCall is fabricated), and the name is logged so a run shows what was asked. */
	if (ct_reply_log_allowed(sel.UTF8String)) {
		ctlog("calls: %s: not dial/answer/end/dtmf; answered nil (the record's state is on the console)",
		    sel.UTF8String);
	}
	return YES;
}

/*
 * The record, once a second: every change of every call is one console line, with the number masked
 * to its last four digits, plus whether the call's q6voice path is up and in which mode.  This is
 * also the daemon's only reader of /dev/vayu-voice, so a command's OK/ERR line is logged from here.
 */
static void
voice_poll(void)
{
	struct vayu_voice_record record;
	char line[VAYU_VOICE_LINE_MAX];
	int fd;

	if (!g_voice_enabled) {
		return;
	}
	if (!g_voice_record_checked && voice_open() >= 0) {
		g_voice_record_checked = 1;
		if (voice_read_record(&g_voice_record) == 0) {
			ctlog("calls: /dev/%s appeared, record readable (generation %u, %u call(s), audio %s)",
			    VAYU_VOICE_DEVICE, g_voice_record.generation, g_voice_record.calls,
			    g_voice_record.audio != 0 ? "up" : "down");
			g_voice_generation = g_voice_record.generation;
		} else {
			ctlog("calls: /dev/%s appeared, record ioctl unavailable (call id defaults to 1)",
			    VAYU_VOICE_DEVICE);
			memset(&g_voice_record, 0, sizeof(g_voice_record));
		}
	}
	if (voice_read_record(&record) == 0) {
		g_voice_call_up = (record.calls != 0) ? 1 : 0;
		if (record.generation != g_voice_generation) {
			uint32_t before = g_voice_generation;

			g_voice_record = record;
			g_voice_generation = record.generation;
			if (before != 0 || record.calls != 0) {
				ctlog("calls: generation %u, %u call(s), active %u, audio %s%s", record.generation,
				    record.calls, record.active,
				    record.audio != 0 ? "up" : "down",
				    record.audio != 0 ? (record.path == 2 ? " (VoLTE/VoIP)" : record.path == 3 ?
				    " (CS)" : "") : "");
				for (uint32_t i = 0; i < record.calls && i < VAYU_VOICE_CALLS; i++) {
					const struct vayu_voice_call *call = &record.call[i];
					/* (bounded: the array is the kernel's, and one that is not terminated must
					 * not be walked past its end) */
					size_t length = strnlen(call->number, sizeof(call->number));
					char tail[8] = "...";

					if (length > 4) {
						snprintf(tail, sizeof(tail), "...%s", call->number + length - 4);
					} else {
						tail[0] = 0;
					}
					ctlog("calls: id %u %s, %s, number %s", call->id,
					    voice_state_name(call->state),
					    call->direction == VAYU_VOICE_DIRECTION_MT ? "MT" : "MO",
					    tail[0] != 0 ? tail : "unknown");
				}
			}
		}
	}
	fd = g_voice_fd;
	if (fd < 0) {
		return;
	}
	for (;;) {
		fd_set read_set;
		struct timeval timeout = { .tv_sec = 0, .tv_usec = 0 };
		int ready;
		ssize_t got;

		FD_ZERO(&read_set);
		FD_SET(fd, &read_set);
		ready = select(fd + 1, &read_set, NULL, NULL, &timeout);
		if (ready <= 0) {
			break;
		}
		got = read(fd, line, sizeof(line) - 1);
		if (got <= 0) {
			break;
		}
		line[got] = 0;
		for (char *at = line; *at != 0;) {
			char *newline = strchr(at, '\n');

			if (newline != NULL) {
				*newline = 0;
			}
			if (*at != 0) {
				ctlog("calls: %s", at);
			}
			if (newline == NULL) {
				break;
			}
			at = newline + 1;
		}
	}
}

static void
voice_start(void)
{
	const char *enabled = getenv("CTSHIM_VOICE");
	int from_bootarg = 0;
	/*
	 * A serial queue, not the global one: the kernel's read() of /dev/vayu-voice waits up to 3000 ms
	 * for a line, and the kernel's d_select is always "ready", so a 1 s timer on a concurrent queue
	 * piles handlers up -- each one blocks in read() and the readers steal each other's lines (an
	 * incoming call's EVENT and the answer to a dial end up in different log lines, out of order).
	 */
	static dispatch_queue_t voice_queue;
	dispatch_queue_t queue;
	dispatch_source_t timer;

	if (enabled != NULL) {
		if (enabled[0] == 0 || enabled[0] == '0') {
			ctlog("calls: CTSHIM_VOICE is disabled: call selectors are answered nil, nothing is dialled");
			return;
		}
	} else {
		from_bootarg = bootarg_eq_one("vayu_voice_real");
		if (!from_bootarg) {
			ctlog("calls: CTSHIM_VOICE is not set: call selectors are answered nil, nothing is dialled");
			return;
		}
	}
	if (voice_queue == NULL) {
		voice_queue = dispatch_queue_create("com.hakios.ctshim.voice", DISPATCH_QUEUE_SERIAL);
	}
	queue = voice_queue != NULL ? voice_queue :
	    dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0);
	g_voice_enabled = 1;
	if (voice_open() >= 0) {
		g_voice_record_checked = 1;
		if (voice_read_record(&g_voice_record) == 0) {
			ctlog("calls: the record is readable (generation %u, %u call(s), audio %s); the modem's "
			    "calls are logged from here", g_voice_record.generation, g_voice_record.calls,
			    g_voice_record.audio != 0 ? "up" : "down");
			g_voice_generation = g_voice_record.generation;
		} else {
			ctlog("calls: the record ioctl is not available (vayu_voice_real=1 is what adds it): a "
			    "dial/answer/end still reaches the modem, the call id is taken as 1");
			memset(&g_voice_record, 0, sizeof(g_voice_record));
		}
	} else {
		ctlog("calls: /dev/%s is not there yet; keeping voice bridge armed and polling every 1 s "
		    "(modem starts after vayu_modem_delay)", VAYU_VOICE_DEVICE);
	}
	timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, queue);
	if (timer == NULL) {
		ctlog("calls: no timer; the record is only read when a selector arrives");
		return;
	}
	dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), NSEC_PER_SEC,
	    200 * NSEC_PER_MSEC);
	dispatch_source_set_event_handler(timer, ^{
		voice_poll();
	});
	dispatch_resume(timer);
	ctlog("calls: %s: dial/answer/end/dtmf selectors reach the kernel VOICE client "
	    "and the record is polled every second",
	    from_bootarg ? "vayu_voice_real=1" : "CTSHIM_VOICE=1");
}

/* ----------------------------------------------------- blocks: call by signature */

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

/* Arguments a block declares (the block itself not counted), -1 when unknown. */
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
	p = skip_encoding(sig);                 /* return type */
	if (p == NULL) return -1;
	/* p is at the block's self type "@?"; the first token past it is the first argument. */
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
		/* No signature: every CTXPC reply is (result, error). */
		n = 2;
		first = "@";
	}
	ctlog("reply %p: sig \"%s\" argc %d", block, sig ? sig : "(none)", n);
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
		/* The widest CTXPC reply has four values; five nils cover it and anything wider. */
		((void (*)(void *, void *, void *, void *, void *, void *))b->invoke)(block,
		    object_valid ? object : nil, nil, nil, nil, nil);
		break;
	}
}

/* --------------------------------------------------------------- the CT objects */

@interface CTXPCServiceSubscriptionContext : NSObject
- (instancetype)initWithUUID:(NSUUID *)uuid andSlot:(long long)slot;
- (void)setIsSimPresent:(BOOL)value;
- (void)setIsSimGood:(BOOL)value;
- (void)setLabelID:(NSString *)value;
- (void)setLabel:(NSString *)value;
- (void)setPhoneNumber:(NSString *)value;
- (void)setUserDataPreferred:(NSNumber *)value;
- (void)setUserDefaultVoice:(NSNumber *)value;
@end

@interface CTXPCServiceSubscriptionInfo : NSObject
- (void)setSubscriptions:(NSArray *)value;
- (void)setSubscriptionsInUse:(NSArray *)value;
- (void)setSubscriptionsValid:(NSArray *)value;
@end

@interface CTXPCContexts : NSObject
- (void)setSubscriptions:(NSArray *)value;
- (void)setDataPreferred:(NSUUID *)value;
- (void)setVoicePreferred:(NSUUID *)value;
@end

@interface CTServiceDescriptor : NSObject
- (instancetype)initWithDomain:(long long)domain instance:(NSNumber *)instance;
@end

@interface CTServiceDescriptorContainer : NSObject
- (instancetype)initWithDescriptors:(NSArray *)descriptors;
@end

@interface CTRegistrationDisplayStatus : NSObject
- (void)setRegistrationDisplayStatus:(NSString *)value;
- (void)setIsInHomeCountry:(BOOL)value;
- (void)setIsRegistrationForcedHome:(BOOL)value;
- (void)setChangedDueToSimRemoval:(BOOL)value;
@end

@interface CTSignalStrengthInfo : NSObject
- (void)setBars:(NSNumber *)value;
- (void)setDisplayBars:(NSNumber *)value;
- (void)setMaxDisplayBars:(NSNumber *)value;
@end

@interface CTNetwork : NSObject
- (void)setName:(NSString *)value;
- (void)setPlmn:(NSString *)value;
- (void)setRat:(NSString *)value;
@end

@interface CTNetworkList : NSObject
- (void)setNetworks:(NSArray *)value;
@end

@interface CTNetworkSelectionInfo : NSObject
- (void)setSelectionState:(unsigned long long)value;
- (void)setSelectionMode:(unsigned long long)value;
- (void)setSelection:(CTNetwork *)value;
@end

@interface CTDataStatus : NSObject
- (void)setAttached:(BOOL)value;
- (void)setDataSim:(BOOL)value;
- (void)setRoamAllowed:(BOOL)value;
- (void)setDataPlanSignalingReductionOverride:(BOOL)value;
- (void)setCellularDataPossible:(BOOL)value;
- (void)setInHomeCountry:(BOOL)value;
- (void)setIndicator:(int)value;
- (void)setIndicatorOverride:(int)value;
- (void)setRadioTechnology:(int)value;
- (void)setDataMode:(int)value;
- (void)setDataBearerTechnology:(int)value;
- (void)setTotalActiveContexts:(unsigned)value;
- (void)setActiveContexts:(unsigned)value;
@end

/* 20F66 CTTetheringStatus (0x1e1f4c228): the reply value of -getTetheringStatus:connectionType:.
 * Only the one setter this file calls directly is declared; the other seven values go through KVC
 * with the coder's own key names, so a class that renames one cannot turn into a crash here. */
@interface CTTetheringStatus : NSObject
- (void)setContext:(CTXPCServiceSubscriptionContext *)value;
@end

/* The two nested values of CTTetheringStatus.  Their fields are set by KVC, not by a declaration. */
@interface CTDataConnectionAvailabilityStatus : NSObject
@end

@interface CTDataConnectionStatus : NSObject
@end

@interface CTSimHardwareInfo : NSObject
- (instancetype)initWithHardwareInfo:(long long)hardwareType simLocation:(long long)simLocation;
@end

@interface CTIMSRegistrationStatus : NSObject
- (void)setIsRegisteredForVoice:(BOOL)value;
- (void)setIsRegisteredForSMS:(BOOL)value;
@end

/* --------------------------------------------------------------- the NSXPC object */

static NSMutableDictionary<NSString *, NSString *> *g_method_types;
static CTXPCServiceSubscriptionContext *g_context;
static NSString *g_uuid = @"6F2A2C2E-5C7B-4E1A-9C3D-2B7E4A1D8F60";

/*
 * One accepted CoreTelephony client.  CoreTelephonyClient registers the delegate selectors it
 * wants (registerForNotifications:) and CommCenter then calls exactly those selectors on the
 * client's exported CoreTelephonyClientDelegateProxyInterface object.  ctshimd keeps the same
 * list per connection so that the first state change after /dev/vayu-cell appears is pushed to
 * the client, not left for its next poll.
 */
@interface CTShimClient : NSObject {
@public
	NSXPCConnection *connection;
	NSSet *selectors;
	BOOL invalidated;
}
@end

@implementation CTShimClient
@end

static NSMutableArray *g_clients;
static cell_state g_last_cell;
static int g_have_cell;
static int g_have_device;

/*
 * CTSHIM_SMS=1: read /dev/vayu-sms and report the record's own operator, signal and SIM state,
 * instead of the provisioned values the stock screen was kept quiet with.  Read once in main()
 * before any client can be accepted; 0 leaves every answer and every log line as it was.
 */
static int g_sms_bridge;
/* CTSHIM_SMS=1: how many WAP push (MMS) notifications the kernel's inbox has produced. */
static uint32_t g_sms_notifications;

static void
add_protocol_methods(Protocol *p)
{
	unsigned count = 0;
	struct objc_method_description *list;

	if (p == NULL) {
		return;
	}
	list = protocol_copyMethodDescriptionList(p, YES, YES, &count);
	for (unsigned i = 0; i < count; i++) {
		if (list[i].name && list[i].types) {
			g_method_types[NSStringFromSelector(list[i].name)] =
			    [NSString stringWithUTF8String:list[i].types];
		}
	}
	free(list);
	count = 0;
	list = protocol_copyMethodDescriptionList(p, NO, YES, &count);
	for (unsigned i = 0; i < count; i++) {
		if (list[i].name && list[i].types) {
			g_method_types[NSStringFromSelector(list[i].name)] =
			    [NSString stringWithUTF8String:list[i].types];
		}
	}
	free(list);
}

static void
build_method_map(void)
{
	Protocol *aggregate;
	Protocol *__unsafe_unretained *subs;
	unsigned count = 0;

	g_method_types = [NSMutableDictionary new];
	aggregate = NSProtocolFromString(@"CTXPCServiceInterface");
	if (aggregate == nil) {
		ctlog("CTXPCServiceInterface is not registered in this process (CoreTelephony not loaded?)");
		return;
	}
	add_protocol_methods(aggregate);
	subs = protocol_copyProtocolList(aggregate, &count);
	for (unsigned i = 0; i < count; i++) {
		add_protocol_methods(subs[i]);
	}
	free(subs);
	ctlog("protocol map: %lu selectors from CTXPCServiceInterface and its %u sub-protocols",
	    (unsigned long)g_method_types.count, count);
	{
		/* Which call methods this iOS declares at all: the names come from CoreTelephony's
		 * protocols here, so a run says what a UI can ask and what CTSHIM_VOICE=1 would reach. */
		NSMutableArray *call_selectors = [NSMutableArray array];

		for (NSString *name in g_method_types) {
			if ([[name lowercaseString] rangeOfString:@"call"].location != NSNotFound) {
				[call_selectors addObject:name];
			}
		}
		ctlog("protocol map: %lu selector(s) name a call: %s%s", (unsigned long)call_selectors.count,
		    call_selectors.count > 0 ?
		    [[call_selectors componentsJoinedByString:@", "] UTF8String] : "(none)",
		    call_selectors.count > 24 ? " ..." : "");
	}
}

static CTXPCServiceSubscriptionContext *
make_context(void)
{
	if (g_context != nil) {
		if (g_ct_lte && g_have_cell) {
			[g_context setIsSimPresent:g_last_cell.sim_present ? YES : NO];
			[g_context setIsSimGood:g_last_cell.sim_ready ? YES : NO];
		}
		return g_context;
	}
	Class cls = NSClassFromString(@"CTXPCServiceSubscriptionContext");
	NSUUID *uuid = [[NSUUID alloc] initWithUUIDString:g_uuid];

	if (cls == nil) {
		ctlog("no CTXPCServiceSubscriptionContext class");
		return nil;
	}
	g_context = [[cls alloc] initWithUUID:uuid andSlot:1];
	[g_context setIsSimPresent:YES];
	[g_context setIsSimGood:YES];
	if (g_sms_bridge && g_have_cell) {
		/* CTSHIM_SMS=1: the card the kernel's UIM client reports, present or not. */
		[g_context setIsSimPresent:g_last_cell.sim_present ? YES : NO];
		[g_context setIsSimGood:g_last_cell.sim_ready ? YES : NO];
	}
	[g_context setLabelID:@"Primary"];
	if (g_ct_lte && [g_context respondsToSelector:@selector(setLabel:)]) {
		[g_context setLabel:@"Primary"];
	}
	[g_context setUserDataPreferred:@YES];
	[g_context setUserDefaultVoice:@YES];
	return g_context;
}

/*
 * CTSHIM_SMS=1: what the record itself says, with none of the filling-in cell_effective() does
 * for the stock screen (the provisioned name, the -85 dBm, the made-up 250/2).  An empty operator
 * name stays empty and a missing signal stays missing: the status bar then shows what the modem
 * reported instead of a name this file invented.  Registration is not touched -- presenting a
 * phone with a card as registered is about the stock network-lost alert, not about the name.
 */
static void
cell_from_record(const cell_state *raw, cell_state *out)
{
	out->operator_name[0] = 0;
	out->mcc = raw->mcc;
	out->mnc = raw->mnc;
	out->radio = raw->radio;
	out->has_signal = raw->has_signal;
	out->signal_dbm = raw->has_signal ? raw->signal_dbm : INT32_MIN;
	if (raw->valid && raw->operator_name[0] != 0) {
		snprintf(out->operator_name, sizeof(out->operator_name), "%s", raw->operator_name);
	}
}

static id
make_subscription_info(void)
{
	Class cls = NSClassFromString(@"CTXPCServiceSubscriptionInfo");
	CTXPCServiceSubscriptionContext *ctx = make_context();
	id info;

	if (cls == nil || ctx == nil) {
		return nil;
	}
	info = [[cls alloc] init];
	[info setSubscriptions:@[ctx]];
	[info setSubscriptionsInUse:@[ctx]];
	[info setSubscriptionsValid:@[ctx]];
	return info;
}

static NSString *
operator_name(const cell_state *cell)
{
	if (cell->valid && cell->registered && cell->mcc != 0) {
		if (cell->operator_name[0] != 0) {
			return [NSString stringWithUTF8String:cell->operator_name];
		}
		if (cell->serving_known) {
			return [NSString stringWithFormat:@"%u-%02u", cell->mcc, cell->mnc];
		}
	}
	return nil;
}

static id
make_registration_display_status(const cell_state *cell)
{
	Class cls = NSClassFromString(@"CTRegistrationDisplayStatus");
	id obj;

	if (cls == nil) {
		return nil;
	}
	obj = [[cls alloc] init];
	/* The class's value is the bare string CommCenter logs and sends
	 * ("RegisteredHome", "RegisteredRoaming", "Searching", "Denied",
	 * "NotRegistered", "EmergencyOnly"); it is not the kCTRegistrationStatus* key. */
	if (g_ct_lte) {
		[obj setRegistrationDisplayStatus:cell->registered ?
		    (cell->roaming ? g_reg_roam : g_reg_home) :
		    cell->searching ? g_reg_search : cell->denied ? g_reg_denied : g_reg_notreg];
	} else {
		[obj setRegistrationDisplayStatus:cell->registered ?
		    (cell->roaming ? @"RegisteredRoaming" : @"RegisteredHome") :
		    cell->searching ? @"Searching" : cell->denied ? @"Denied" : @"NotRegistered"];
	}
	[obj setIsInHomeCountry:!cell->roaming];
	[obj setIsRegistrationForcedHome:NO];
	[obj setChangedDueToSimRemoval:NO];
	return obj;
}

static id
make_signal_strength_info(const cell_state *cell)
{
	Class cls = NSClassFromString(@"CTSignalStrengthInfo");
	int bars;
	id obj;

	if (cls == nil) {
		return nil;
	}
	bars = cell_bars(cell);
	obj = [[cls alloc] init];
	[obj setBars:@(bars)];
	[obj setDisplayBars:@(bars)];
	[obj setMaxDisplayBars:@4];
	return obj;
}

/* CTNetworkSelectionMode: 1 = automatic, 2 = manual (CoreTelephony's own
 * CTNetworkSelectionModeToString, 0x18819f764..0x18819f78c, and CommCenter's
 * copyNetworkSelectionMode:).  The phone is never put in manual selection: that is
 * what makes SpringBoard post NETWORK_LOST_TEXT. */
#define CT_NETWORK_SELECTION_MODE_AUTOMATIC 1ull
#define CT_NETWORK_SELECTION_STATE_IDLE     1ull

static id
make_network(const cell_state *cell)
{
	Class cls = NSClassFromString(@"CTNetwork");
	NSString *name;
	id net;

	if (cls == nil) {
		return nil;
	}
	name = operator_name(cell);
	if (name == nil) {
		name = @"";
	}
	net = [[cls alloc] init];
	[net setName:name];
	[net setPlmn:[NSString stringWithFormat:@"%u%02u", cell->mcc != 0 ? cell->mcc : 250,
	    cell->mnc != 0 ? cell->mnc : 2]];
	[net setRat:[NSString stringWithUTF8String:cell_rat_name(cell->radio)]];
	return net;
}

static id
make_network_list(const cell_state *cell)
{
	Class cls = NSClassFromString(@"CTNetworkList");
	id list;
	id net;

	if (cls == nil) {
		return nil;
	}
	net = make_network(cell);
	if (net == nil) {
		return nil;
	}
	list = [[cls alloc] init];
	[list setNetworks:@[net]];
	return list;
}

static id
make_network_selection_info(const cell_state *cell)
{
	Class cls = NSClassFromString(@"CTNetworkSelectionInfo");
	id obj;

	if (cls == nil) {
		return nil;
	}
	obj = [[cls alloc] init];
	[obj setSelectionMode:CT_NETWORK_SELECTION_MODE_AUTOMATIC];
	[obj setSelectionState:CT_NETWORK_SELECTION_STATE_IDLE];
	[obj setSelection:make_network(cell)];
	return obj;
}

static bool g_cellular_data_enabled;
static int ct_sysctl_int(const char *name, int fallback);

static id
make_data_status(const cell_state *cell)
{
	Class cls = NSClassFromString(@"CTDataStatus");
	id obj;

	if (cls == nil) {
		return nil;
	}
	obj = [[cls alloc] init];
	[obj setAttached:cell->registered];
	[obj setDataSim:YES];
	[obj setRoamAllowed:NO];
	[obj setDataPlanSignalingReductionOverride:NO];
	int data_up = ct_sysctl_int("kern.vayu.cellular_data", 0);
	int data_en = ct_sysctl_int("kern.vayu.cellular_data_enabled", g_cellular_data_enabled ? 1 : 0);
	g_cellular_data_enabled = (data_en != 0);
	if (g_ct_lte) {
		static int last_logged_sig = -1;
		bool reg = cell->registered != 0 && (!g_ct_policy || cell->serving_known != 0);
		bool en = g_cellular_data_enabled;
		bool wifi_up = g_ct_policy ? wifi_en0_has_ipv4() : false;
		bool active = reg && en && (data_up != 0);
		bool show_ind = g_ct_policy ? (active && !wifi_up) :
		    (reg && en && (data_up != 0 || cell->radio == 8 || cell->radio == 5 || cell->radio == 4 || cell->radio == 0x0c));
		int ind = 0, rtech = 7, dmode = 0, dbearer = 0;
		if (g_ct_rat_fix) {
			if (cell->radio == 0x0c) {
				ind = 8; rtech = 10; dmode = 17; dbearer = 6;
			} else if (cell->radio == 5) {
				ind = 3; rtech = 2; dmode = 3; dbearer = 1;
			} else if (cell->radio == 4) {
				ind = 1; rtech = 0; dmode = 2; dbearer = 1;
			} else if (cell->radio == 8) {
				ind = 7; rtech = 7; dmode = 14; dbearer = 4;
			} else {
				ind = 0; rtech = 0; dmode = 0; dbearer = 0;
			}
		} else if (cell->radio == 0x0c) {
			ind = 8; rtech = 10; dmode = 17; dbearer = 6;   /* NR / 5G */
		} else if (cell->radio == 5 || cell->radio == 2) {
			ind = 3; rtech = 2; dmode = 3; dbearer = 1;     /* UTRAN / 3G */
		} else if (cell->radio == 4 || cell->radio == 1 || cell->radio == 3) {
			ind = 1; rtech = 0; dmode = 2; dbearer = 1;     /* GSM / 2G */
		} else {
			/* 20F66 CoreTelephony exact tables: indicator 7=4G(LTE->STType 7), radioTech 7=LTE, dataMode 14=LTE, bearer 4=LTE */
			ind = 7; rtech = 7; dmode = 14; dbearer = 4;
		}
		[obj setAttached:(reg && en)];
		[obj setCellularDataPossible:(reg && en)];
		[obj setInHomeCountry:!cell->roaming];
		[obj setIndicator:show_ind ? ind : 0];
		[obj setIndicatorOverride:0];
		[obj setRadioTechnology:reg ? rtech : 0];
		[obj setDataMode:show_ind ? dmode : 0];
		[obj setDataBearerTechnology:show_ind ? dbearer : 0];
		[obj setTotalActiveContexts:(active || show_ind) ? 1 : 0];
		[obj setActiveContexts:(active || show_ind) ? 1 : 0];
		int sig = (show_ind ? (ind << 4) : 0) | (active ? 2 : 0) | (en ? 1 : 0);
		if (sig != last_logged_sig) {
			last_logged_sig = sig;
			ctlog("CTDataStatus(ct_lte=1): %s", [[obj description] UTF8String]);
		}
		return obj;
	}
	[obj setCellularDataPossible:(cell->registered && g_cellular_data_enabled)];
	[obj setInHomeCountry:!cell->roaming];
	[obj setIndicator:(cell->registered && g_cellular_data_enabled) ? 8 : 0];
	[obj setIndicatorOverride:0];
	[obj setRadioTechnology:cell->radio];
	[obj setDataMode:data_up ? 1 : 0];
	[obj setDataBearerTechnology:(cell->radio == 8 || data_up) ? 8 : 0];
	[obj setTotalActiveContexts:data_up ? 1 : 0];
	[obj setActiveContexts:data_up ? 1 : 0];
	return obj;
}

static id
make_data_status_basic(const cell_state *cell)
{
	Class cls = NSClassFromString(@"CTDataStatusBasic");
	if (cls == nil) return nil;
	int data_up = ct_sysctl_int("kern.vayu.cellular_data", 0);
	int data_en = ct_sysctl_int("kern.vayu.cellular_data_enabled", g_cellular_data_enabled ? 1 : 0);
	g_cellular_data_enabled = (data_en != 0);
	bool reg = cell->registered != 0 && (!g_ct_policy || cell->serving_known != 0);
	bool en = g_cellular_data_enabled;
	bool wifi_up = g_ct_policy ? wifi_en0_has_ipv4() : false;
	id obj = [[cls alloc] init];
	[obj setAttached:(reg && en && (!g_ct_policy || data_up != 0))];
	[obj setHasIndicator:g_ct_policy ? (reg && en && data_up != 0 && !wifi_up) : (reg && en && (data_up != 0 || cell->radio == 8))];
	[obj setInHomeCountry:!cell->roaming];
	[obj setRoamAllowed:NO];
	[obj setCellularDataPossible:(reg && en)];
	[obj setNewRadioCoverage:(cell->radio == 0x0c)];
	return obj;
}

static NSString *
sim_status_string(const cell_state *cell)
{
	if (!cell->valid) {
		return nil;
	}
	if (!cell->sim_present) {
		return @"kCTSIMSupportSIMStatusNotInserted";
	}
	return cell->sim_ready ? @"kCTSIMSupportSIMStatusReady" : @"kCTSIMSupportSIMStatusNotReady";
}

/*
 * ------------------------------------------------ CTTetheringStatus: the hotspot answer
 *
 * misd asks -getTetheringStatus:connectionType: and reads the answer as the operator's and the
 * modem's verdict: with nil it has nothing tethering could be allowed by, and the Personal Hotspot
 * section stays dead -- every such call in ctx/logs/klog_hotspot.txt is answered nil.  20F66's
 * CTTetheringStatus is the object that call wants.  It holds exactly eight values, and the ivars
 * and the coder keys are the same eight (ctx/re/re_hotspot_ct.txt):
 *
 *   _carrierEnabled                NSNumber                           "carrierEnabled"
 *   _userAuthenticated             NSNumber                           "userAuthenticated"
 *   _asserted                      NSNumber                           "asserted"
 *   _activationFailure             NSNumber                           "activationFailure"
 *   _misPdpMaxHosts                NSNumber                           "misPdpMaxHosts"
 *   _connectionAvailabilityStatus  CTDataConnectionAvailabilityStatus "connectionAvailabilityStatus"
 *   _connectionStatus              CTDataConnectionStatus             "connectionStatus"
 *   _context                       CTXPCServiceSubscriptionContext    "context"
 *
 * -[CTTetheringStatus encodeWithCoder:] (0x18816e880) writes all eight with
 * -encodeObject:forKey: and +supportsSecureCoding (0x18816ebc8) is YES, so NSXPC has to know the
 * class before the reply can reach the wire: the two allowed-class sets further down are the other
 * half of this fix.
 *
 * Every value below is the port's own: the card state, the data call and the tethering interfaces
 * come from /dev/vayu-cell, kern.vayu.* and the kernel's interface list.  The three activation
 * codes are the strings misd keeps beside that call -- NO_ERROR / NOT_ALLOWED / AUTH_FAILURE
 * (ctx/re/re_daemon_misd.txt) -- in that order.
 */

enum {
	CT_TETHER_NO_ERROR = 0,
	CT_TETHER_NOT_ALLOWED = 1,
	CT_TETHER_AUTH_FAILURE = 2,
};

/* misd's own names for a data connection, in the order mis_pdp.c prints them. */
enum {
	CT_DATA_CONNECTION_INACTIVE = 0,
	CT_DATA_CONNECTION_ACTIVATING = 1,
	CT_DATA_CONNECTION_ACTIVE = 2,
	CT_DATA_CONNECTION_DEACTIVATING = 3,
};

static int g_tether_asserted;           /* the last value CoreTelephony was told to assert */

static void notify_tethering_clients(void);

/* F41_09_CTSHIM_WAN_SELECT: probe real active IPv4 WAN (pdp_ip0 -> en1 -> opt-in en2) */
static int g_hotspot_en2_wan = 0; /* vayu_hotspot_en2=1 (default 0): allow en2 fallback WAN */

static const char *
tether_active_wan_name(void)
{
	struct ifaddrs *ifa = NULL, *p;
	const char *found = NULL;
	int best_rank = 99;

	if (getifaddrs(&ifa) != 0 || ifa == NULL) {
		return NULL;
	}
	for (p = ifa; p != NULL; p = p->ifa_next) {
		if (p->ifa_name == NULL) continue;
		if ((p->ifa_flags & (IFF_UP | IFF_RUNNING)) != (IFF_UP | IFF_RUNNING)) continue;
		if (p->ifa_addr == NULL || p->ifa_addr->sa_family != AF_INET) continue;
		struct sockaddr_in *sin = (struct sockaddr_in *)p->ifa_addr;
		uint32_t iph = ntohl(sin->sin_addr.s_addr);
		if (iph == 0U || (iph & 0xfffffff0U) == 0xac140a00U) continue; /* reject 0 / bridge100 172.20.10.0/28 */
		int rank = 99;
		const char *cand = NULL;
		if (strcmp(p->ifa_name, "pdp_ip0") == 0) { rank = 1; cand = "pdp_ip0"; }
		else if (strcmp(p->ifa_name, "en1") == 0) { rank = 2; cand = "en1"; }
		else if (g_hotspot_en2_wan && strcmp(p->ifa_name, "en2") == 0) { rank = 3; cand = "en2"; }
		if (cand != NULL && rank < best_rank) {
			best_rank = rank;
			found = cand;
		}
	}
	freeifaddrs(ifa);
	return found;
}

static int
tether_pdp_if_ready(void)
{
	return tether_active_wan_name() != NULL ? 1 : 0;
}

static int
tether_data_call_up(void)
{
	if (ct_sysctl_int("kern.vayu.cellular_data", 0) != 0) {
		return 1;
	}
	return g_hotspot_fix ? tether_pdp_if_ready() : 0;
}

/* Only misd creates these, and only while the hotspot is on. */
/* f42-03: runtime bootpd / MobileInternetSharing re-enable state machine
 * (fixes launchd "user/501: Disabling service com.apple.bootpd" after boot). */
static struct vayu_f42_bootpd_guard g_bootpd_guard;
static dispatch_queue_t g_bootpd_queue;

static int
tether_bootpd_is_running(void)
{
	int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0 };
	size_t len = 0;
	struct kinfo_proc *procs = NULL;
	int running = 0;

	if (sysctl(mib, 3, NULL, &len, NULL, 0) != 0 || len == 0) {
		return 0;
	}
	len += sizeof(struct kinfo_proc) * 8;
	procs = (struct kinfo_proc *)malloc(len);
	if (procs == NULL) {
		return 0;
	}
	if (sysctl(mib, 3, procs, &len, NULL, 0) == 0) {
		size_t count = len / sizeof(struct kinfo_proc);
		for (size_t i = 0; i < count; i++) {
			if (strcmp(procs[i].kp_proc.p_comm, "bootpd") == 0) {
				running = 1;
				break;
			}
		}
	}
	free(procs);
	return running;
}

static int
tether_clear_disabled_plist(const char *path, const char *label, bool dry_probe)
{
	static char in_buf[16384], out_buf[16384];
	int fd = open(path, O_RDONLY);
	if (fd < 0) {
		return 0;
	}
	ssize_t got = read(fd, in_buf, sizeof(in_buf));
	close(fd);
	if (got <= 0 || (size_t)got >= sizeof(in_buf)) {
		return 0;
	}
	size_t out_len = 0;
	int rc = vayu_f42_plist_clear_disabled_buf(in_buf, (size_t)got, label,
	    out_buf, sizeof(out_buf), &out_len);
	if (rc != VAYU_F42_PLIST_CLEARED) {
		return 0;
	}
	if (dry_probe) {
		return 1;
	}
	struct stat st;
	mode_t mode = (stat(path, &st) == 0) ? (st.st_mode & 07777) : 0644;
	fd = open(path, O_WRONLY | O_TRUNC, 0);
	if (fd >= 0) {
		ssize_t wrote = write(fd, out_buf, out_len);
		close(fd);
		(void)chmod(path, mode);
		if (wrote == (ssize_t)out_len) {
			ctlog("tethering: f42-03 cleared Disabled for %s in %s", label, path);
			return 1;
		}
	}
	return 0;
}

static const char *
tether_find_launchctl(void)
{
	static const char *const paths[] = {
		"/bin/launchctl", "/usr/bin/launchctl", "/var/jb/bin/launchctl"
	};
	for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
		if (access(paths[i], X_OK) == 0) {
			return paths[i];
		}
	}
	return NULL;
}

static void
tether_run_launchctl(const char *cmd, const char *arg1, const char *arg2)
{
	const char *bin = tether_find_launchctl();
	if (bin == NULL) {
		return;
	}
	char *argv[5];
	int idx = 0;
	argv[idx++] = (char *)bin;
	argv[idx++] = (char *)cmd;
	if (arg1 != NULL) argv[idx++] = (char *)arg1;
	if (arg2 != NULL) argv[idx++] = (char *)arg2;
	argv[idx] = NULL;
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
	posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
	posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
	pid_t pid = 0;
	int err = posix_spawn(&pid, bin, &fa, NULL, argv, environ);
	posix_spawn_file_actions_destroy(&fa);
	if (err == 0 && pid > 0) {
		int status = 0;
		(void)waitpid(pid, &status, 0);
	}
}

static int tether_interface_up(void);

static void
tether_guard_bootpd_async(void)
{
	if (!g_hotspot_fix) {
		return;
	}
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		vayu_f42_bootpd_guard_init(&g_bootpd_guard);
		g_bootpd_queue = dispatch_queue_create("com.vayu.ctshim.bootpd", DISPATCH_QUEUE_SERIAL);
	});
	dispatch_async(g_bootpd_queue, ^{
		static const char *const plists[] = {
			"/private/var/db/com.apple.xpc.launchd/disabled.plist",
			"/private/var/db/com.apple.xpc.launchd/disabled.501.plist",
		};
		static const char *const labels[] = {
			"com.apple.bootpd",
			"com.apple.MobileInternetSharing",
		};
		bool asserted = g_tether_asserted != 0;
		bool wan_ready = (tether_pdp_if_ready() != 0 || tether_data_call_up() != 0);
		bool bridge_up = tether_interface_up() != 0;
		bool bootpd_up = tether_bootpd_is_running() != 0;
		bool disabled_disk = false;
		if (asserted && wan_ready) {
			for (size_t p = 0; p < 2 && !disabled_disk; p++) {
				for (size_t l = 0; l < 2 && !disabled_disk; l++) {
					if (tether_clear_disabled_plist(plists[p], labels[l], true) != 0) {
						disabled_disk = true;
					}
				}
			}
		}
		uint64_t now_ms = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000ULL;
		struct vayu_f42_bootpd_actions act = vayu_f42_bootpd_guard_step(
		    &g_bootpd_guard, true, asserted, wan_ready, bridge_up, bootpd_up, disabled_disk, now_ms);
		if (act.clear_disabled_plists) {
			for (size_t p = 0; p < 2; p++) {
				for (size_t l = 0; l < 2; l++) {
					(void)tether_clear_disabled_plist(plists[p], labels[l], false);
				}
			}
		}
		if (act.ensure_ip_forwarding) {
			int fwd = 1;
			(void)sysctlbyname("net.inet.ip.forwarding", NULL, NULL, &fwd, sizeof(fwd));
		}
		if (act.enable_launchd_domains) {
			tether_run_launchctl("enable", "system/com.apple.bootpd", NULL);
			tether_run_launchctl("enable", "user/501/com.apple.bootpd", NULL);
			tether_run_launchctl("enable", "system/com.apple.MobileInternetSharing", NULL);
			tether_run_launchctl("enable", "user/501/com.apple.MobileInternetSharing", NULL);
			ctlog("tethering: f42-03 re-enabled bootpd/MIS in launchd (asserted=%d wan=%d bridge=%d bootpd=%d)",
			    asserted ? 1 : 0, wan_ready ? 1 : 0, bridge_up ? 1 : 0, bootpd_up ? 1 : 0);
		}
		if (act.kickstart_bootpd) {
			tether_run_launchctl("kickstart", "-p", "system/com.apple.bootpd");
			ctlog("tethering: f42-03 kickstarted system/com.apple.bootpd (bridge UP, DHCP absent)");
		}
	});
}

static int
tether_interface_up(void)
{
	static const char *names[] = { "bridge100", "bridge0" };

	for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		if (if_nametoindex(names[i]) != 0) {
			return 1;
		}
	}
	return 0;
}

/*
 * asserted is what misd asked CoreTelephony to assert; the interfaces are added because they exist
 * only after misd has built the hotspot, so the answer also stays right if misd restarts.
 */
static int
tether_asserted_now(void)
{
	return g_tether_asserted != 0;
}

/* The CT classes live in CoreTelephony.framework; every one of them is looked up by name. */
static id
tether_new_object(const char *name)
{
	Class cls = NSClassFromString([NSString stringWithUTF8String:name]);

	return cls != Nil ? [[[cls alloc] init] autorelease] : nil;
}

/*
 * KVC, not a compile-time setter: the eight coder keys are the contract, and a class that does not
 * have one of them keeps its default instead of the daemon dying on an unknown selector.  The first
 * rejection of each name is logged once, so the next run says exactly which keys this iOS takes.
 */
static void
tether_set(id object, NSString *key, id value)
{
	static char seen[16][48];
	static unsigned seen_n;

	if (object == nil || value == nil) {
		return;
	}
	@try {
		[object setValue:value forKey:key];
	} @catch (NSException *e) {
		unsigned i;

		for (i = 0; i < seen_n; i++) {
			if (strcmp(seen[i], key.UTF8String) == 0) {
				return;
			}
		}
		if (seen_n < sizeof(seen) / sizeof(seen[0])) {
			snprintf(seen[seen_n], sizeof(seen[0]), "%s", key.UTF8String);
			seen_n++;
		}
		ctlog("tethering: %s does not take %s (%s); that value keeps its default",
			object_getClassName(object), key.UTF8String, e.reason.UTF8String);
	}
}

static id
make_tethering_connection_availability_status(const cell_state *cell)
{
	id status = tether_new_object("CTDataConnectionAvailabilityStatus");

	if (status == nil) {
		return nil;
	}
	/* CTDataConnectionAvailabilityStatus (20F66): only properties are available (BOOL) and csiError (int). */
	tether_set(status, @"available", @(cell->sim_ready && cell->registered));
	tether_set(status, @"csiError", @(0));
	return status;
}

#define CT_TETHER_CONN_DEFAULT	((1U << 0) | (1U << 4))

static uint32_t g_tether_conn_mask;
static int g_tether_conn_exact = -1;
static int g_tether_conn_any;
static int g_tether_conn_seen;

static int
tether_pdp_active(void)
{
	static int have_data_sysctl = -1;
	static int never = -1;

	if (never < 0) {
		never = bootarg_eq_one("ct_tether_pdp_off") ? 1 : 0;
	}
	if (never) {
		return 0;
	}
	if (have_data_sysctl < 0) {
		size_t sz = 0;
		have_data_sysctl = sysctlbyname("kern.vayu.cellular_data", NULL, &sz, NULL, 0) == 0;
		ctlog("tethering: kern.vayu.cellular_data %s; active is answered from %s",
		    have_data_sysctl ? "is present" : "is absent",
		    have_data_sysctl ? "the call" : "the assertion");
	}
	if (!have_data_sysctl) {
		return tether_asserted_now();
	}
	return tether_data_call_up();
}

static id
make_tethering_connection_status(const cell_state *cell)
{
	id status = tether_new_object("CTDataConnectionStatus");
	int pdp_ready = g_hotspot_fix ? tether_pdp_if_ready() : (if_nametoindex("pdp_ip0") != 0);
	int active = (tether_pdp_active() && (pdp_ready || if_nametoindex("pdp_ip0") != 0)) ? 1 : 0;
	int conn_state = active ? CT_DATA_CONNECTION_ACTIVE :
	    ((g_hotspot_fix && tether_asserted_now()) ? CT_DATA_CONNECTION_ACTIVATING : CT_DATA_CONNECTION_INACTIVE);
	char apn[VAYU_CELL_OPERATOR_MAX];

	(void)cell;
	if (status == nil) {
		return nil;
	}
	/* CTDataConnectionStatus (20F66): pdp, interfaceName, apnName, state, ipFamily, suspended, publicNetAllowed, contextType, transportType. */
	tether_set(status, @"state", @(conn_state));
	tether_set(status, @"pdp", @(0));
	tether_set(status, @"ipFamily", @(1));          /* IPv4 */
	tether_set(status, @"contextType", @(g_tether_conn_seen));
	tether_set(status, @"transportType", @(0));     /* cellular */
	tether_set(status, @"publicNetAllowed", @YES);
	tether_set(status, @"suspended", @NO);
	{
		static int said;

		ct_boot_arg_string("vayu_cell_apn", apn, sizeof(apn));
		if (apn[0] == 0) {
			snprintf(apn, sizeof(apn), "internet");
		}
		/* F41_09_CTSHIM_WAN_IFNAME */
		const char *wan_if = tether_active_wan_name();
		tether_set(status, @"interfaceName", wan_if ? [NSString stringWithUTF8String:wan_if] : @"pdp_ip0");
		tether_set(status, @"apnName", [NSString stringWithUTF8String:apn]);
		if (!said) {
			said = 1;
			ctlog("tethering: interfaceName pdp_ip0 (ifnet %s)", if_nametoindex("pdp_ip0") != 0 ?
			    "present" : "absent");
		}
	}
	return status;
}

static id
make_tethering_status(const cell_state *cell)
{
	id status = tether_new_object("CTTetheringStatus");
	int data_up = tether_data_call_up();
	int pdp_up = g_hotspot_fix ? tether_pdp_if_ready() : (if_nametoindex("pdp_ip0") != 0);
	int carrier_en = (cell->sim_ready && cell->registered) ? 1 : 0;
	/* f38: carrier/user entitlement is SIM+registered, NOT whether WDS finished by boot t=24s;
	 * reporting failure=2 (AUTH_FAILURE) early made misd disable com.apple.bootpd! */
	int authenticated = g_hotspot_fix ? (carrier_en || cell->sim_ready ? 1 : 0) :
	    ((cell->sim_ready && data_up && pdp_up) ? 1 : 0);
	int failure = authenticated ? CT_TETHER_NO_ERROR :
	    (g_hotspot_fix ? CT_TETHER_NOT_ALLOWED : CT_TETHER_AUTH_FAILURE);
	static int last = -1;
	int now;

	if (status == nil) {
		ctlog("tethering: CTTetheringStatus is not registered in this process");
		return nil;
	}
	tether_set(status, @"carrierEnabled", @(carrier_en ? YES : NO));
	tether_set(status, @"userAuthenticated", @(authenticated));
	tether_set(status, @"asserted", @(tether_asserted_now() ? YES : NO));
	tether_set(status, @"activationFailure", @(failure));
	tether_set(status, @"misPdpMaxHosts", @(g_ct_tether_hosts));
	tether_set(status, @"connectionAvailabilityStatus",
		make_tethering_connection_availability_status(cell));
	tether_set(status, @"connectionStatus", make_tethering_connection_status(cell));
	/* the one setter the dump shows by name: -[CTTetheringStatus setContext:] @ 0x18816ec64 */
	[status setContext:make_context()];

	now = (carrier_en << 5) | (pdp_up << 4) | (authenticated << 3) |
	    (tether_asserted_now() << 2) | (data_up << 1) | tether_interface_up();
	if (now != last) {
		last = now;
		ctlog("tethering: carrierEnabled=%d userAuthenticated=%d asserted=%d failure=%d hosts=%d "
			"data call=%s pdp_ip0=%s bridge=%s",
			carrier_en, authenticated, tether_asserted_now(), failure, g_ct_tether_hosts,
			data_up ? "up" : "down", pdp_up ? "ready" : "down",
			tether_interface_up() ? "present" : "absent");
	}
	return status;
}

/*
 * The carrier-bundle keys a client actually asks for, logged once each: a run then says which keys
 * the Personal Hotspot section reads instead of this file guessing at them.
 */
static void
carrier_key_note(NSString *key)
{
	static char seen[24][48];
	static unsigned seen_n;

	if (key == nil) {
		return;
	}
	for (unsigned i = 0; i < seen_n; i++) {
		if (strcmp(seen[i], key.UTF8String) == 0) {
			return;
		}
	}
	if (seen_n < sizeof(seen) / sizeof(seen[0])) {
		snprintf(seen[seen_n], sizeof(seen[0]), "%s", key.UTF8String);
		seen_n++;
	}
	ctlog("carrier bundle: a client asks for key %s", key.UTF8String);
}

/*
 * The tethering selectors misd and the Personal Hotspot bundle reach for.  Returns 1 when the
 * selector was answered here; 0 leaves it to result_for_selector's own order.  The names come from
 * the two dumps (-getTetheringStatus:connectionType:, -isTetheringEditingSupported:error:,
 * -setTetheringActive:) and from misd's mis_pdp.c (connection availability, connection status); a
 * name nobody predicted still shows up in the log with its type encoding.
 */
static int
tether_result_for_selector(NSString *sel, NSString *key_argument, NSUInteger *scalar_out,
	const cell_state *cell, id *object_out)
{
	*object_out = nil;
	if ([sel hasPrefix:@"getTetheringStatus"]) {
		*object_out = make_tethering_status(cell);
		return 1;
	}
	if ([sel hasPrefix:@"getConnectionAvailability"]) {
		*object_out = make_tethering_connection_availability_status(cell);
		return 1;
	}
	if ([sel hasPrefix:@"getConnectionStatus"]) {
		*object_out = make_tethering_connection_status(cell);
		return 1;
	}
	if ([sel hasPrefix:@"getTetheringInterfaceName"] ||
	    (g_hotspot_fix && ([sel hasPrefix:@"copyTetheringInterfaceName"] ||
	                       [sel hasPrefix:@"tetheringInterfaceName"]))) {
		*object_out = @"pdp_ip0";
		return 1;
	}
	if ([sel hasPrefix:@"isTetheringSupported"] || [sel hasPrefix:@"isTetheringEditingSupported"] ||
		[sel hasPrefix:@"isTetheringAvailable"] || [sel hasPrefix:@"isTetheringAllowed"] ||
		[sel hasPrefix:@"getTetheringSupported"]) {
		*scalar_out = 1;
		*object_out = @YES;
		return 1;
	}
	if ([sel hasPrefix:@"getMisPdpMaxHosts"]) {
		*scalar_out = (NSUInteger)g_ct_tether_hosts;
		*object_out = @(g_ct_tether_hosts);
		return 1;
	}
	if (key_argument != nil && [sel rangeOfString:@"CarrierBundle"].location != NSNotFound &&
		([key_argument isEqualToString:@"AllowPersonalHotspot"] ||
		 [key_argument isEqualToString:@"AllowEDGEEditing"])) {
		ctlog("carrier bundle: %s -> true (no bundle is installed)", key_argument.UTF8String);
		*object_out = @YES;
		return 1;
	}
	if (key_argument != nil && [sel rangeOfString:@"CarrierBundle"].location != NSNotFound &&
		([key_argument caseInsensitiveCompare:@"apn"] == NSOrderedSame ||
		 [key_argument caseInsensitiveCompare:@"tethering"] == NSOrderedSame ||
		 [key_argument caseInsensitiveCompare:@"tetheringAPN"] == NSOrderedSame)) {
		/* the port's own data APN, the same argument the kernel's cell client is started with */
		char apn[VAYU_CELL_OPERATOR_MAX];

		ct_boot_arg_string("vayu_cell_apn", apn, sizeof(apn));
		if (apn[0] == 0) {
			snprintf(apn, sizeof(apn), "internet");
		}
		ctlog("carrier bundle: %s -> apn \"%s\"", key_argument.UTF8String, apn);
		*object_out = @{ @"apn": [NSString stringWithUTF8String:apn] };
		return 1;
	}
	return 0;
}

/* One argument of an invocation as a boolean; -1 when that argument is not a scalar. */
static int
invocation_bool(NSInvocation *inv, NSUInteger index)
{
	const char *type = [[inv methodSignature] getArgumentTypeAtIndex:index];

	if (type == NULL) {
		return -1;
	}
	switch (type[0]) {
	case 'B': {
		BOOL value = NO;

		[inv getArgument:&value atIndex:index];
		return value ? 1 : 0;
	}
	case 'c':
	case 'C': {
		unsigned char value = 0;

		[inv getArgument:&value atIndex:index];
		return value ? 1 : 0;
	}
	case 'i': {
		int value = 0;

		[inv getArgument:&value atIndex:index];
		return value ? 1 : 0;
	}
	case 'q':
	case 'Q': {
		long long value = 0;

		[inv getArgument:&value atIndex:index];
		return value ? 1 : 0;
	}
	default:
		return -1;
	}
}

/*
 * -setTetheringActive: and its relatives.  The assertion is software state by definition -- it is
 * what "asserted" in the status above reports -- so it is kept here and pushed back to every
 * registered client as a real tetheringStatus: notification.  The hotspot itself (the PDP, the
 * bridge, the access point) is misd's work; this file does not pretend to do it.
 */
static int
invocation_int(NSInvocation *inv, NSUInteger index, int *out)
{
	const char *type = [[inv methodSignature] getArgumentTypeAtIndex:index];

	if (type == NULL || out == NULL) {
		return 0;
	}
	switch (type[0]) {
	case 'c':
	case 'C': {
		unsigned char value = 0;
		[inv getArgument:&value atIndex:index];
		*out = value;
		return 1;
	}
	case 's':
	case 'S': {
		unsigned short value = 0;
		[inv getArgument:&value atIndex:index];
		*out = value;
		return 1;
	}
	case 'l':
	case 'L': {
		long value = 0;
		[inv getArgument:&value atIndex:index];
		*out = (int)value;
		return 1;
	}
	case 'i':
	case 'I': {
		int value = 0;
		[inv getArgument:&value atIndex:index];
		*out = value;
		return 1;
	}
	case 'q':
	case 'Q': {
		long long value = 0;
		[inv getArgument:&value atIndex:index];
		*out = (int)value;
		return 1;
	}
	default:
		return 0;
	}
}

static void
tether_conn_name(char *out, size_t size)
{
	size_t at = 0;

	if (out == NULL || size == 0) {
		return;
	}
	out[0] = 0;
	if (g_tether_conn_any) {
		snprintf(out, size, "any");
		return;
	}
	for (int i = 0; i < 32 && at + 5 < size; i++) {
		int wrote;
		if ((g_tether_conn_mask & (1U << i)) == 0) {
			continue;
		}
		wrote = snprintf(out + at, size - at, "%s%d", at == 0 ? "" : ",", i);
		if (wrote <= 0) {
			break;
		}
		at += (size_t)wrote;
	}
	if (at == 0) {
		snprintf(out, size, "(none)");
	}
}

static void
tether_conn_init(void)
{
	static int done;
	char names[48];

	if (done) {
		return;
	}
	done = 1;
	g_tether_conn_exact = ct_boot_arg_int("ct_tether_conn");
	g_tether_conn_any = bootarg_eq_one("ct_tether_conn_any");
	if (g_tether_conn_exact >= 0) {
		g_tether_conn_mask = 1U << g_tether_conn_exact;
	} else if (g_tether_conn_any) {
		g_tether_conn_mask = 0xffffffffU;
	} else {
		g_tether_conn_mask = CT_TETHER_CONN_DEFAULT;
	}
	g_tether_conn_seen = (g_tether_conn_mask & 1U) != 0 ? 0 :
	    (g_tether_conn_exact >= 0 ? g_tether_conn_exact : 4);
	tether_conn_name(names, sizeof(names));
	ctlog("tethering: connection types accepted: %s (ct_tether_conn=%d ct_tether_conn_any=%d)",
	    names, g_tether_conn_exact, g_tether_conn_any);
}

static int
tether_conn_ok(int conn_type)
{
	tether_conn_init();
	if (conn_type == -2 || g_tether_conn_any) {
		return 1;
	}
	if (conn_type < 0 || conn_type >= 32) {
		return 0;
	}
	return (g_tether_conn_mask & (1U << conn_type)) != 0;
}

static void
tether_note_types(NSString *sel, NSInvocation *inv)
{
	static char seen[8][64];
	static unsigned seen_n;
	NSMethodSignature *sig = [inv methodSignature];
	NSUInteger argc = [sig numberOfArguments];
	char types[96];
	size_t at = 0;

	for (unsigned i = 0; i < seen_n; i++) {
		if (strcmp(seen[i], sel.UTF8String) == 0) return;
	}
	if (seen_n < sizeof(seen) / sizeof(seen[0])) {
		snprintf(seen[seen_n++], sizeof(seen[0]), "%s", sel.UTF8String);
	}
	types[0] = 0;
	for (NSUInteger i = 0; i < argc && at + 1 < sizeof(types); i++) {
		const char *type = [sig getArgumentTypeAtIndex:i];
		types[at++] = (type && type[0]) ? type[0] : '?';
		types[at] = 0;
	}
	ctlog("tethering: %s: argc %lu types \"%s\"", sel.UTF8String, (unsigned long)argc, types);
}

static int
tether_handle_set(NSString *sel, NSInvocation *inv)
{
	NSMethodSignature *sig = [inv methodSignature];
	NSUInteger argc = [sig numberOfArguments];
	int wanted = -1;
	int connType = -1;

	if ([sel hasPrefix:@"setAssertionForConnectionType"]) {
		if (argc < 4) return 0;
		tether_note_types(sel, inv);
		if (!invocation_int(inv, 2, &connType)) {
			connType = -2;
		}
		if (!tether_conn_ok(connType)) {
			char names[48];
			tether_conn_name(names, sizeof(names));
			ctlog("tethering: %s: connType=%d rejected (accepted: %s)",
			    sel.UTF8String, connType, names);
			return 0;
		}
		wanted = invocation_bool(inv, 3);
	} else if ([sel hasPrefix:@"setPacketContextActiveByServiceType"]) {
		int tidx = 3;
		if (argc < 5) return 0;
		tether_note_types(sel, inv);
		if (!invocation_int(inv, tidx, &connType)) {
			if (invocation_int(inv, 2, &connType)) {
				tidx = 2;
			} else {
				connType = -2;
			}
		}
		if (!tether_conn_ok(connType)) {
			char names[48];
			tether_conn_name(names, sizeof(names));
			ctlog("tethering: %s: connType=%d (idx %d) rejected (accepted: %s)",
			    sel.UTF8String, connType, tidx, names);
			return 0;
		}
		wanted = invocation_bool(inv, tidx + 1);
	} else if ([sel hasPrefix:@"setTethering"]) {
		for (NSUInteger i = 2; i < argc; i++) {
			int candidate = -1;
			if (invocation_int(inv, i, &candidate) && candidate >= 0 && candidate < 32 &&
			    tether_conn_ok(candidate)) {
				connType = candidate;
			}
			wanted = invocation_bool(inv, i);
			if (wanted >= 0) break;
		}
	} else {
		return 0;
	}
	if (wanted < 0) {
		ctlog("tethering: %s had no boolean argument", sel.UTF8String);
		return 1;
	}
	if (connType >= 0) {
		g_tether_conn_seen = connType;
	}
	ctlog("tethering: %s (connType=%d) -> %s (data call %s, tethering interface %s)",
	    sel.UTF8String, connType, wanted ? "on" : "off",
	    tether_data_call_up() ? "up" : "down",
	    tether_interface_up() ? "present" : "absent");
	g_tether_asserted = wanted;
	/* f42-03: guard bootpd on tether assert */
	if (g_hotspot_fix) {
		tether_guard_bootpd_async();
	}
	notify_tethering_clients();
	return 1;
}

static void schedule_post_subinfo_data_notify(void);

static id
result_for_selector(NSString *sel, NSString *key_argument, NSUInteger *scalar_out)
{
	cell_state raw, cell;
	NSString *name;

	if (cell_read(&raw) == 0 && raw.valid) {
		cell_effective(&raw, &cell);
		if (g_sms_bridge) {
			cell_from_record(&raw, &cell);
		}
	} else {
		cell_provisioned(&cell);
		if (g_sms_bridge && !g_ct_lte) {
			cell_from_record(&raw, &cell);
		}
	}
	name = operator_name(&cell);
	*scalar_out = 0;
	if (g_ct_tether) {
		id tether_object = nil;

		if (tether_result_for_selector(sel, key_argument, scalar_out, &cell, &tether_object)) {
			return tether_object;
		}
	}
	if ([sel hasPrefix:@"isNetworkReselectionNeeded"]) {
		*scalar_out = 0;
		return @NO;
	}
	if ([sel hasPrefix:@"copyNetworkSelectionInfo"]) {
		return make_network_selection_info(&cell);
	}
	if ([sel hasPrefix:@"copyNetworkSelectionMode"]) {
		*scalar_out = CT_NETWORK_SELECTION_MODE_AUTOMATIC;
		return @"kAutomatic";
	}
	if ([sel hasPrefix:@"copyNetworkSelectionState"]) {
		*scalar_out = CT_NETWORK_SELECTION_STATE_IDLE;
		return @"kCTRegistrationNetworkSelectionMenuStateAvailable";
	}
	if ([sel hasPrefix:@"copyNetworkSelection"]) {
		return make_network(&cell);
	}
	if ([sel hasPrefix:@"copyNetworkList"] || [sel hasPrefix:@"fetchNetworkList"]) {
		return make_network_list(&cell);
	}
	if ([sel hasPrefix:@"isNetworkSelectionMenuAvailable"]) {
		*scalar_out = 1;
		return @YES;
	}
	if ([sel hasPrefix:@"automaticallySelectNetwork"]) {
		ctlog("network selection: automatic (client asked)");
		return nil;
	}
	if ([sel hasPrefix:@"selectNetwork"]) {
		ctlog("network selection: a client asked for a manual network; "
		    "the modem stays in automatic selection");
		return nil;
	}
	if ([sel hasPrefix:@"getSubscriptionInfo"]) {
		if (g_ct_lte) { schedule_post_subinfo_data_notify(); }
		return make_subscription_info();
	}
	if ([sel hasPrefix:@"getActiveContexts"]) {
		/* The reply class is CTXPCContexts, not NSArray: the client method
		 * -getActiveContextsWithCallback: has the block
		 * v@?@"CTXPCContexts"@"NSError" (CoreTelephony __objc_methtype). */
		Class cls = NSClassFromString(@"CTXPCContexts");
		CTXPCServiceSubscriptionContext *ctx = make_context();
		NSUUID *uuid = [[NSUUID alloc] initWithUUIDString:g_uuid];
		id contexts;
		if (cls == nil || ctx == nil) {
			return nil;
		}
		contexts = [[cls alloc] init];
		[contexts setSubscriptions:@[ctx]];
		[contexts setDataPreferred:uuid];
		[contexts setVoicePreferred:uuid];
		if (g_ct_lte) { schedule_post_subinfo_data_notify(); }
		return contexts;
	}
	if ([sel hasPrefix:@"getCurrentDataSubscriptionContext"] ||
	    [sel hasPrefix:@"getPreferredDataSubscriptionContext"]) {
		return make_context();
	}
	if ([sel hasPrefix:@"getDualSimCapability"]) {
		*scalar_out = 0;
		return @NO;
	}
	if ([sel hasPrefix:@"getDescriptorsForDomain"]) {
		Class desc = NSClassFromString(@"CTServiceDescriptor");
		Class container = NSClassFromString(@"CTServiceDescriptorContainer");
		id d, c;
		if (desc == nil || container == nil) {
			return nil;
		}
		d = [[desc alloc] initWithDomain:0 instance:@1];
		c = [[container alloc] initWithDescriptors:@[d]];
		return c;
	}
	if ([sel hasPrefix:@"copyRegistrationDisplayStatus"]) {
		return make_registration_display_status(&cell);
	}
	if ([sel hasPrefix:@"copyRegistrationStatus"]) {
		if (g_ct_lte) {
			if (cell.registered) return cell.roaming ? g_reg_roam : g_reg_home;
			if (cell.searching) return g_reg_search;
			if (cell.denied) return g_reg_denied;
			return g_reg_notreg;
		}
		if (cell.registered) {
			return cell.roaming ? @"kCTRegistrationStatusRegisteredRoaming" : @"kCTRegistrationStatusRegisteredHome";
		}
		if (cell.searching) return @"kCTRegistrationStatusSearching";
		if (cell.denied) return @"kCTRegistrationStatusDenied";
		return @"kCTRegistrationStatusNotRegistered";
	}
	if ([sel hasPrefix:@"getSignalStrengthInfo"] || [sel hasPrefix:@"getPublicSignalStrength"]) {
		return make_signal_strength_info(&cell);
	}
	if ([sel hasPrefix:@"getSignalStrengthMeasurements"]) {
		Class cls = NSClassFromString(@"CTSignalStrengthMeasurements");
		id obj;
		if (cls == nil || !cell.has_signal) return nil;
		obj = [[cls alloc] init];
		@try {
			/* LTE reports RSRP; the raw RSSI slot stays nil rather than invented. */
			[obj setValue:@(cell.signal_dbm) forKey:(cell.radio == 8 || cell.radio == 0x0c) ? @"rsrp" : @"rssi"];
		} @catch (__unused NSException *e) {}
		return obj;
	}
	if (g_ct_lte) {
		if ([sel hasPrefix:@"getDataStatusBasic"] || [sel hasPrefix:@"getInternetDataStatusBasic"]) {
			return make_data_status_basic(&cell);
		}
		if ([sel hasPrefix:@"getInternetDataStatus"]) {
			return make_data_status(&cell);
		}
		if ([sel hasPrefix:@"getCurrentDataSubscriptionContext"] ||
		    [sel hasPrefix:@"getPreferredDataSubscriptionContext"] ||
		    [sel hasPrefix:@"getUserDefaultVoiceSubscriptionContext"]) {
			return make_context();
		}
	}
	if ([sel hasPrefix:@"getDataStatus"]) {
		return make_data_status(&cell);
	}
	if ([sel hasPrefix:@"getIMSRegistrationStatus"]) {
		Class cls = NSClassFromString(@"CTIMSRegistrationStatus");
		id obj;
		if (cls == nil) return nil;
		obj = [[cls alloc] init];
		[obj setIsRegisteredForVoice:NO];
		[obj setIsRegisteredForSMS:NO];
		return obj;
	}
	if (g_sms_fix && [sel hasPrefix:@"getSmsReadyState"]) {
		int ready = (cell.sim_ready && access("/dev/" VAYU_SMS_DEVICE, R_OK) == 0) ? 1 : 0;
		*scalar_out = (NSUInteger)ready;
		return @(ready ? YES : NO);
	}
	if (g_sms_fix && [sel hasPrefix:@"getSmscAddress"]) {
		return @"";
	}
	if ([sel hasPrefix:@"getSIMStatus"] || [sel hasPrefix:@"getSimStatus"]) {
		return sim_status_string(&cell);
	}
	if ([sel hasPrefix:@"getSimHardwareInfo"]) {
		Class cls = NSClassFromString(@"CTSimHardwareInfo");
		/* CTSimHardwareTypePhysical = 1, CTSimLocationFront = 1 (the card in the tray). */
		return cls != nil ? [[cls alloc] initWithHardwareInfo:1 simLocation:1] : nil;
	}
	if ([sel hasPrefix:@"getSIMTrayStatus"]) {
		*scalar_out = cell.sim_present ? 1 : 2;
		return nil;
	}
	if ([sel hasPrefix:@"isEmbeddedSIMOnlyConfig"]) {
		*scalar_out = 0;
		return @NO;
	}
	if ([sel hasPrefix:@"isAnySimReady"]) {
		*scalar_out = cell.sim_ready ? 1 : 0;
		return @(cell.sim_ready);
	}
	if ([sel hasPrefix:@"copyOperatorName"] || [sel hasPrefix:@"copyLocalizedOperatorName"] ||
	    [sel hasPrefix:@"copyServingPlmn"] || [sel hasPrefix:@"copyAbbreviatedOperatorName"] ||
	    [sel hasPrefix:@"getEnglishCarrierNameFor"]) {
		return name;
	}
	if ([sel hasPrefix:@"copyMobileCountryCode"] || [sel hasPrefix:@"copyLastKnownMobileCountryCode"]) {
		return cell.mcc != 0 ? [NSString stringWithFormat:@"%u", cell.mcc] : nil;
	}
	if ([sel hasPrefix:@"copyMobileNetworkCode"] || [sel hasPrefix:@"copyMobileSubscriberNetworkCode"]) {
		return cell.mnc != 0 ? [NSString stringWithFormat:@"%02u", cell.mnc] : nil;
	}
	if ([sel hasPrefix:@"copyMobileSubscriberCountryCode"]) {
		return cell.mcc == 250 ? @"ru" : nil;
	}
	if ([sel hasPrefix:@"copyMobileSubscriberIsoCountryCode"]) {
		return cell.mcc == 250 ? @"RU" : nil;
	}
	if ([sel hasPrefix:@"copyMobileSubscriberIso3CountryCode"]) {
		return cell.mcc == 250 ? @"RUS" : nil;
	}
	if ([sel hasPrefix:@"copyRadioAccessTechnology"] || [sel hasPrefix:@"getCurrentRat"]) {
		return [NSString stringWithUTF8String:cell_rat_name(cell.radio)];
	}
	if ([sel hasPrefix:@"copyWirelessTechnology"]) {
		return cell.radio == 8 || cell.radio == 0x0c ? @"LTE" : nil;
	}
	if ([sel hasPrefix:@"copyIsInHomeCountry"]) {
		*scalar_out = cell.roaming ? 0 : 1;
		return @(!cell.roaming);
	}
	if ([sel hasPrefix:@"copyIsDataAttached"]) {
		*scalar_out = cell.registered ? 1 : 0;
		return @(cell.registered);
	}
	if ([sel hasPrefix:@"getSupports5G"] || [sel hasPrefix:@"getSupports5GStandalone"]) {
		*scalar_out = 0;
		return @NO;
	}
	if ([sel hasPrefix:@"getInternationalDataAccess"]) {
		*scalar_out = 1;
		return @YES;
	}
	if ([sel hasPrefix:@"getSubscriptionUserFacingName"]) {
		return name != nil ? name : @"";
	}
	if ([sel hasPrefix:@"copyLabel"] || [sel hasPrefix:@"getSimLabel"] || [sel hasPrefix:@"getShortLabel"]) {
		return nil;
	}
	if ([sel hasPrefix:@"copyCarrierBundleVersion"] || [sel hasPrefix:@"copyBundleVersion"]) {
		return @"16.5";
	}
	if ([sel hasPrefix:@"copyCarrierBundleValue"] || [sel hasPrefix:@"copyCarrierBundleValues"] ||
	    [sel hasPrefix:@"copyCarrierBookmarks"]) {
		/* No carrier bundle is installed.  Only the name keys, whose value the client
		 * treats as a string, are answered; anything else must stay nil (a string where
		 * the client expects a dictionary would be worse than the default). */
		if (key_argument != nil) {
			carrier_key_note(key_argument);
			if ([key_argument isEqualToString:@"CarrierName"] ||
			    [key_argument isEqualToString:@"OperatorName"] ||
			    [key_argument isEqualToString:@"LocalizedCarrierName"] ||
			    [key_argument isEqualToString:@"ShortName"]) {
				return name != nil ? name : @"";
			}
			if ([key_argument rangeOfString:@"BundleVersion"].location != NSNotFound) {
				return @"16.5";
			}
		}
		return nil;
	}
	if ([sel hasPrefix:@"getMobileSubscriberHomeCountryList"]) {
		return cell.mcc == 250 ? @[@"RU"] : @[];
	}
	if ([sel hasPrefix:@"copySIMIdentity"] || [sel hasPrefix:@"copyMobileSubscriberIdentity"] ||
	    [sel hasPrefix:@"copyMobileEquipmentInfo"] || [sel hasPrefix:@"copyGid"]) {
		return nil;     /* not needed by the screen; identifiers are not in the record anyway */
	}
	return nil;
}

@interface CTShimServer : NSObject {
@public
	NSXPCConnection *connection;
}
@end

static CTShimClient *
client_for_connection(NSXPCConnection *conn)
{
	CTShimClient *found = nil;

	if (conn == nil || g_clients == nil) {
		return nil;
	}
	@synchronized (g_clients) {
		for (CTShimClient *c in g_clients) {
			if (c->connection == conn) {
				found = c;
				break;
			}
		}
	}
	return found;
}

/* ------------------------------------------------------- CTSHIM_SMS=1: the SMS side */

/*
 * The names, once: every selector of the framework's own CTXPCService*Interface aggregate whose
 * name mentions SMS, and every method CoreTelephonyClientSMSDelegate declares, with the type
 * encoding the framework gives it.  These are read out of the protocols the process already loads
 * -- nothing here is a guess about what CommCenter expects, and nothing is called.
 */
static void
sms_bridge_name_selectors(void)
{
	Protocol *delegate = NSProtocolFromString(@"CoreTelephonyClientSMSDelegate");

	for (NSString *name in [[g_method_types allKeys] sortedArrayUsingSelector:@selector(compare:)]) {
		if ([[name lowercaseString] rangeOfString:@"sms"].location == NSNotFound) {
			continue;
		}
		ctlog("sms: the server's protocol declares %s types %s", [name UTF8String],
		    [g_method_types[name] UTF8String]);
	}
	if (delegate == NULL) {
		ctlog("sms: CoreTelephonyClientSMSDelegate is not registered in this process");
		return;
	}
	for (int required = 0; required <= 1; required++) {
		unsigned count = 0;
		struct objc_method_description *list =
		    protocol_copyMethodDescriptionList(delegate, required, YES, &count);

		for (unsigned i = 0; i < count; i++) {
			if (list[i].name == NULL) {
				continue;
			}
			ctlog("sms: the client's delegate declares %s types %s",
			    sel_getName(list[i].name), list[i].types != NULL ? list[i].types : "(none)");
		}
		free(list);
	}
}

/* The selectors one client registered that name SMS: what a message would have to be pushed to. */
static void
sms_bridge_registration(CTShimClient *client)
{
	NSSet *set;

	if (!g_sms_bridge || client == nil) {
		return;
	}
	set = client->selectors;
	for (NSString *name in [[set allObjects] sortedArrayUsingSelector:@selector(compare:)]) {
		if ([[name lowercaseString] rangeOfString:@"sms"].location == NSNotFound) {
			continue;
		}
		ctlog("sms: pid %d registered %s", client->connection.processIdentifier, [name UTF8String]);
	}
}

/* The kernel's inbox: its counters and the messages that appeared since the last look.  Only a
 * sequence, a length and a kind are logged; the sender and the text stay in the kernel. */
static void
sms_bridge_poll(void)
{
	static uint32_t next_seq = 1;
	static int first = 1;
	struct vayu_sms_count count;
	int device;

	if (!g_sms_bridge) {
		return;
	}
	device = open("/dev/" VAYU_SMS_DEVICE, O_RDWR | O_CLOEXEC);
	if (device < 0) {
		return;                         /* no /dev/vayu-sms: nothing to say, nothing to change */
	}
	memset(&count, 0, sizeof(count));
	/* COUNT carries no magic of its own: the capacity is the ABI's own check (VAYU_SMS_INBOX). */
	if (ioctl(device, VAYU_SMS_IOC_COUNT, &count) != 0 || count.capacity != VAYU_SMS_INBOX) {
		close(device);
		return;
	}
	if (first) {
		/* the inbox as it is when the flag goes on is the baseline, not news */
		first = 0;
		next_seq = count.next_seq;
		ctlog("sms: the kernel's inbox holds %u message(s), %u unread", count.count, count.unread);
	}
	/*
	 * The inbox is a ring of VAYU_SMS_INBOX entries (sys/vayu_sms.h: "at most VAYU_SMS_INBOX of
	 * them are there"), so no sequence below next_seq - capacity can still be in it.  Starting
	 * the walk there keeps a daemon that starts after a long uptime from asking the kernel for
	 * thousands of sequences that are already gone, one ENOENT ioctl each, every two seconds.
	 */
	if (next_seq + VAYU_SMS_INBOX < count.next_seq) {
		next_seq = count.next_seq - VAYU_SMS_INBOX;
	}
	for (uint32_t seq = next_seq; seq < count.next_seq; seq++) {
		struct vayu_sms_get get;

		memset(&get, 0, sizeof(get));
		get.seq = seq;
		if (ioctl(device, VAYU_SMS_IOC_GET, &get) != 0) {
			if (errno != ENOENT) {
				break;
			}
			continue;
		}
		ctlog("sms: message %u: %u bytes of %s text, flags 0x%x%s%s%s", get.message.seq,
		    get.message.text_length,
		    get.message.alphabet == VAYU_SMS_ALPHABET_UCS2 ? "UCS-2" :
		    get.message.alphabet == VAYU_SMS_ALPHABET_GSM7 ? "GSM 7-bit" : "8-bit",
		    get.message.flags,
		    (get.message.flags & VAYU_SMS_F_JOINED) ? ", joined from its parts" :
		    (get.message.flags & VAYU_SMS_F_MULTIPART) ? ", one part of a longer message" : "",
		    (get.message.flags & VAYU_SMS_F_PORT_ADDRESSING) ? ", on an application port" : "",
		    (get.message.tag == VAYU_SMS_TAG_MT_NOT_READ) ? ", unread" : "");
		if ((get.message.flags & VAYU_SMS_F_WAP_PUSH) != 0) {
			/* An MMS notification: what Messages would hand to its own MMS path. There is
			 * no CT object to give it, so it is named, counted and left in the inbox where
			 * `sms mms SEQ` reads its WBXML. */
			g_sms_notifications++;
			ctlog("sms: notification %u: WAP push on port %u, %u bytes of payload, carrying an "
			    "MMS notification (%u so far); the document is parsed by sms mms %u, not "
			    "here", get.message.seq, get.message.dest_port, get.message.text_length,
			    g_sms_notifications, get.message.seq);
		}
	}
	next_seq = count.next_seq;
	close(device);
}

static void
sms_bridge_start(void)
{
	dispatch_queue_t queue = dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0);
	dispatch_source_t timer;

	sms_bridge_name_selectors();
	sms_bridge_poll();
	timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, queue);
	if (timer == NULL) {
		ctlog("sms: no timer; the kernel's inbox is only read when a client registers");
		return;
	}
	dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC),
	    2 * NSEC_PER_SEC, NSEC_PER_SEC);
	dispatch_source_set_event_handler(timer, ^{
		sms_bridge_poll();
	});
	dispatch_resume(timer);
}

/* The selectors are the delegate methods this client's sink implements; register exactly that
 * list so that the notifications below never call something the client does not expect. */
static void
note_registration(CTShimClient *client, id argument)
{
	NSSet *set = nil;

	if (client == nil) {
		ctlog("registerForNotifications: no client record for this connection");
		return;
	}
	if ([argument isKindOfClass:[NSSet class]]) {
		set = argument;
	} else if ([argument isKindOfClass:[NSArray class]]) {
		set = [NSSet setWithArray:argument];
	} else if ([argument isKindOfClass:[NSString class]]) {
		set = [NSSet setWithObject:argument];
	} else if (argument != nil) {
		ctlog("registerForNotifications: unexpected %s %s",
		    object_getClassName(argument), [[argument description] UTF8String]);
		return;
	}
	if (set == nil) {
		ctlog("registerForNotifications: empty selector set");
		return;
	}
	{
		/* A client that re-registers the same set (misd does, every ~25 s) has nothing new to
		 * say; the set is kept and the line is not written again. */
		BOOL same = g_ctshim_idle && client->selectors != nil &&
		    [client->selectors isEqualToSet:set];

		client->selectors = [set copy];
		if (!same) {
			NSArray *names = [[set allObjects] sortedArrayUsingSelector:@selector(compare:)];
			ctlog("registerForNotifications: pid %d registered %lu selector(s): %s",
			    client->connection.processIdentifier, (unsigned long)[set count],
			    [[names componentsJoinedByString:@", "] UTF8String]);
		}
	}
	sms_bridge_registration(client);
}

static BOOL
client_wants(CTShimClient *client, NSString *selector)
{
	return client->selectors != nil && [client->selectors containsObject:selector];
}

static void
notify_one_client(CTShimClient *client, const cell_state *cell)
{
	NSXPCConnection *conn;
	NSSet *sels;
	id proxy;
	id ctx;
	NSString *name;

	if (client == nil) return;
	@synchronized (g_clients) {
		if (client->invalidated || client->connection == nil) return;
		conn = [client->connection retain];
		sels = [client->selectors retain];
	}
	[conn autorelease];
	[sels autorelease];
	if (conn == nil || sels == nil || [sels count] == 0) {
		return;
	}
	ctx = make_context();
	if (ctx == nil) {
		return;
	}
	proxy = [conn remoteObjectProxyWithErrorHandler:^(NSError *error) {
		ctlog("notification to pid %d failed: %s",
		    conn.processIdentifier, [[error localizedDescription] UTF8String]);
	}];
	if (proxy == nil) {
		return;
	}
	name = operator_name(cell);

	if (client_wants(client, @"subscriptionInfoDidChange")) {
		ctlog("notify pid %d: subscriptionInfoDidChange", conn.processIdentifier);
		((void (*)(id, SEL))objc_msgSend)(proxy, sel_registerName("subscriptionInfoDidChange"));
	}
	if (client_wants(client, @"activeSubscriptionsDidChange")) {
		ctlog("notify pid %d: activeSubscriptionsDidChange", conn.processIdentifier);
		((void (*)(id, SEL))objc_msgSend)(proxy, sel_registerName("activeSubscriptionsDidChange"));
	}
	if (client_wants(client, @"signalStrengthChanged:info:")) {
		id info = make_signal_strength_info(cell);
		if (info != nil) {
			ctlog("notify pid %d: signalStrengthChanged:info: (bars %d)",
			    conn.processIdentifier, cell_bars(cell));
			((void (*)(id, SEL, id, id))objc_msgSend)(proxy,
			    sel_registerName("signalStrengthChanged:info:"), ctx, info);
		}
	}
	if (name != nil && client_wants(client, @"operatorNameChanged:name:")) {
		ctlog("notify pid %d: operatorNameChanged:name:", conn.processIdentifier);
		((void (*)(id, SEL, id, id))objc_msgSend)(proxy,
		    sel_registerName("operatorNameChanged:name:"), ctx, name);
	}
	if (client_wants(client, @"displayStatusChanged:status:")) {
		id status = make_registration_display_status(cell);
		if (status != nil) {
			ctlog("notify pid %d: displayStatusChanged:status:", conn.processIdentifier);
			((void (*)(id, SEL, id, id))objc_msgSend)(proxy,
			    sel_registerName("displayStatusChanged:status:"), ctx, status);
		}
	}
	if (client_wants(client, @"networkSelected:success:mode:")) {
		ctlog("notify pid %d: networkSelected:success:mode: (kAutomatic)", conn.processIdentifier);
		((void (*)(id, SEL, id, BOOL, id))objc_msgSend)(proxy,
		    sel_registerName("networkSelected:success:mode:"), ctx, YES, @"kAutomatic");
	}
	if (client_wants(client, @"dataStatus:dataStatusInfo:")) {
		id data = make_data_status(cell);
		if (data != nil) {
			ctlog("notify pid %d: dataStatus:dataStatusInfo:", conn.processIdentifier);
			((void (*)(id, SEL, id, id))objc_msgSend)(proxy,
			    sel_registerName("dataStatus:dataStatusInfo:"), ctx, data);
		}
	}
	if (g_ct_lte) {
		if (client_wants(client, @"currentDataSimChanged:")) {
			ctlog("notify pid %d: currentDataSimChanged:", conn.processIdentifier);
			((void (*)(id, SEL, id))objc_msgSend)(proxy, sel_registerName("currentDataSimChanged:"), ctx);
		}
		if (!g_ct_policy && client_wants(client, @"preferredDataSimChanged:")) {
			ctlog("notify pid %d: preferredDataSimChanged:", conn.processIdentifier);
			((void (*)(id, SEL, id))objc_msgSend)(proxy, sel_registerName("preferredDataSimChanged:"), ctx);
		}
		if (client_wants(client, @"internetDataStatus:")) {
			id data = make_data_status(cell);
			if (data != nil) {
				ctlog("notify pid %d: internetDataStatus:", conn.processIdentifier);
				((void (*)(id, SEL, id))objc_msgSend)(proxy, sel_registerName("internetDataStatus:"), data);
			}
		}
		if (client_wants(client, @"internetDataStatusBasic:")) {
			id basic = make_data_status_basic(cell);
			if (basic != nil) {
				ctlog("notify pid %d: internetDataStatusBasic:", conn.processIdentifier);
				((void (*)(id, SEL, id))objc_msgSend)(proxy, sel_registerName("internetDataStatusBasic:"), basic);
			}
		}
		if (client_wants(client, @"dataStatusBasic:dataStatusInfo:")) {
			id basic = make_data_status_basic(cell);
			if (basic != nil) {
				ctlog("notify pid %d: dataStatusBasic:dataStatusInfo:", conn.processIdentifier);
				((void (*)(id, SEL, id, id))objc_msgSend)(proxy, sel_registerName("dataStatusBasic:dataStatusInfo:"), ctx, basic);
			}
		}
	}
	if (g_ct_tether && client_wants(client, @"tetheringStatus:")) {
		id status = make_tethering_status(cell);

		if (status != nil) {
			ctlog("notify pid %d: tetheringStatus:", conn.processIdentifier);
			((void (*)(id, SEL, id))objc_msgSend)(proxy,
			    sel_registerName("tetheringStatus:"), status);
		}
	}
	if (client_wants(client, @"simStatusDidChange:status:")) {
		NSString *status = sim_status_string(cell);
		if (status != nil) {
			ctlog("notify pid %d: simStatusDidChange:status:", conn.processIdentifier);
			((void (*)(id, SEL, id, id))objc_msgSend)(proxy,
			    sel_registerName("simStatusDidChange:status:"), ctx, status);
		}
	}
}

static void
notify_clients(const cell_state *cell)
{
	NSArray *snapshot = nil;

	if (g_clients == nil) {
		return;
	}
	@synchronized (g_clients) {
		snapshot = [g_clients copy];
	}
	for (CTShimClient *client in snapshot) {
		@autoreleasepool {
			@try {
				notify_one_client(client, cell);
			} @catch (NSException *e) {
				ctlog("notification exception: %s: %s",
				    e.name.UTF8String, e.reason.UTF8String);
			}
		}
	}
	[snapshot release];
}

/*
 * misd's own CoreTelephonyClientDataDelegate implements exactly two methods --
 * -tetheringStatus: and -connectionStateChanged:connection:dataConnectionStatusInfo: -- and the
 * registration in ctx/logs/klog_hotspot.txt names the same two.  This pushes the new status to
 * whichever of the two forms a client registered.
 */
static void
notify_tethering_clients(void)
{
	NSArray *snapshot = nil;
	cell_state raw, cell;

	if (!g_ct_tether || g_clients == nil) {
		return;
	}
	if (cell_read(&raw) == 0 && raw.valid) {
		cell_effective(&raw, &cell);
	} else {
		cell_provisioned(&cell);
	}
	@synchronized (g_clients) {
		snapshot = [g_clients copy];
	}
	for (CTShimClient *client in snapshot) {
		@autoreleasepool {
			@try {
				NSXPCConnection *conn = client->connection;
				id proxy;

				if (client->invalidated || conn == nil) {
					continue;
				}
				BOOL wants_tether = client_wants(client, @"tetheringStatus:");
				BOOL wants_tether_ct = client_wants(client, @"tetheringStatus:connectionType:");
				BOOL wants_conn = client_wants(client, @"connectionStateChanged:connection:dataConnectionStatusInfo:");
				if (!wants_tether && !wants_tether_ct && !wants_conn) {
					continue;
				}
				proxy = [conn remoteObjectProxyWithErrorHandler:^(NSError *error) {
					ctlog("tethering notification to pid %d failed: %s",
						conn.processIdentifier, [[error localizedDescription] UTF8String]);
				}];
				if (proxy == nil) {
					continue;
				}
				if (wants_tether) {
					id status = make_tethering_status(&cell);

					if (status != nil) {
						ctlog("notify pid %d: tetheringStatus:", conn.processIdentifier);
						((void (*)(id, SEL, id))objc_msgSend)(proxy,
							sel_registerName("tetheringStatus:"), status);
					}
				}
				if (wants_tether_ct) {
					id status = make_tethering_status(&cell);

					if (status != nil) {
						ctlog("notify pid %d: tetheringStatus:connectionType:",
							conn.processIdentifier);
						((void (*)(id, SEL, id, int))objc_msgSend)(proxy,
							sel_registerName("tetheringStatus:connectionType:"), status, g_tether_conn_seen);
					}
				}
				if (wants_conn) {
					id cstatus = make_tethering_connection_status(&cell);
					id ctx = make_context();

					if (cstatus != nil && ctx != nil) {
						ctlog("notify pid %d: connectionStateChanged:connection:%d (state=%d)",
							conn.processIdentifier, g_tether_conn_seen, tether_pdp_active() ? 2 : 0);
						((void (*)(id, SEL, id, int, id))objc_msgSend)(proxy,
							sel_registerName("connectionStateChanged:connection:dataConnectionStatusInfo:"),
							ctx, g_tether_conn_seen, cstatus);
					}
				}
			} @catch (NSException *e) {
				ctlog("tethering notification exception: %s", e.reason.UTF8String);
			}
		}
	}
	[snapshot release];
}

static void
notify_data_sim_clients(void)
{
	NSArray *snapshot = nil;
	cell_state raw, cell;
	CTXPCServiceSubscriptionContext *ctx;

	if (!g_ct_lte || g_clients == nil) {
		return;
	}
	if (cell_read(&raw) == 0 && raw.valid) {
		cell_effective(&raw, &cell);
	} else {
		cell_provisioned(&cell);
	}
	ctx = make_context();
	if (ctx == nil) {
		return;
	}
	@synchronized (g_clients) {
		snapshot = [g_clients copy];
	}
	for (CTShimClient *client in snapshot) {
		@autoreleasepool {
			@try {
				NSXPCConnection *conn = client->connection;
				id proxy = [conn remoteObjectProxyWithErrorHandler:^(NSError *err) {
					(void)err;
				}];
				if (proxy == nil) continue;
				if (client_wants(client, @"currentDataSimChanged:")) {
					ctlog("post-subinfo notify pid %d: currentDataSimChanged:", conn.processIdentifier);
					((void (*)(id, SEL, id))objc_msgSend)(proxy, sel_registerName("currentDataSimChanged:"), ctx);
				}
				if (client_wants(client, @"dataStatus:dataStatusInfo:")) {
					id data = make_data_status(&cell);
					if (data != nil) {
						((void (*)(id, SEL, id, id))objc_msgSend)(proxy, sel_registerName("dataStatus:dataStatusInfo:"), ctx, data);
					}
				}
			} @catch (NSException *e) {
				ctlog("post-subinfo notify exception: %s", e.reason.UTF8String);
			}
		}
	}
	[snapshot release];
}

static void
schedule_post_subinfo_data_notify(void)
{
	static uint64_t gen = 0;
	uint64_t my_gen;
	@synchronized (g_clients ?: (id)[NSNull null]) {
		my_gen = ++gen;
	}
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(600 * NSEC_PER_MSEC)),
	    dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{
		BOOL latest = NO;
		@synchronized (g_clients ?: (id)[NSNull null]) {
			latest = (my_gen == gen);
		}
		if (latest) {
			notify_data_sim_clients();
		}
	});
}

@implementation CTShimServer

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
	NSString *key_argument = nil;
	id object_argument = nil;
	id reply = nil;
	NSUInteger scalar = 0;
	id result;

	for (NSUInteger i = 2; i < count; i++) {
		const char *type = [sig getArgumentTypeAtIndex:i];
		if (type != NULL && type[0] == '@' && type[1] == '?') {
			__unsafe_unretained id block = nil;
			[inv getArgument:&block atIndex:i];
			reply = block;
			break;
		}
		if (type != NULL && type[0] == '@') {
			__unsafe_unretained id value = nil;
			[inv getArgument:&value atIndex:i];
			if (object_argument == nil) {
				object_argument = value;
			}
			if (key_argument == nil && [value isKindOfClass:[NSString class]]) {
				key_argument = value;
			}
		}
	}
	if (reply == nil) {
		if (g_ct_tether && tether_handle_set(sel, inv)) {
			return;
		}
		ctlog("%s: no reply block; nothing to answer", sel.UTF8String);
		return;
	}
	@try {
		if ([sel isEqualToString:@"registerForNotifications:completion:"]) {
			CTShimClient *client = client_for_connection(connection);
			note_registration(client, object_argument);
			/* CommCenter's -[CTXPCClientHandler registerForNotifications:completion:]
			 * calls the block with exactly one argument: nil on success, NSError on
			 * failure.  Replying with a non-nil object would look like an error. */
			result = nil;
		} else if (voice_handle_selector(sel, inv)) {
			/* (the modem did the work; no call object is fabricated, so the reply stays nil) */
			result = nil;
		} else if (g_ct_tether && tether_handle_set(sel, inv)) {
			/* the assertion is kept and pushed back to every client as tetheringStatus: */
			result = nil;
		} else {
			result = result_for_selector(sel, key_argument, &scalar);
		}
		if (ct_reply_log_allowed(sel.UTF8String)) {
			ctlog("%s: replied with %s", sel.UTF8String,
			    result != nil ? object_getClassName(result) : "(nil)");
		}
		block_reply(reply, result, result != nil, (long)scalar);
		if ([sel isEqualToString:@"registerForNotifications:completion:"]) {
			/* A client that registers after /dev/vayu-cell is already readable gets the
			 * current record without waiting for the next change. */
			CTShimClient *client = client_for_connection(connection);
			if (client != nil && g_have_cell) {
				cell_state snapshot = g_last_cell;
				dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 300 * NSEC_PER_MSEC),
				    dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{
					notify_one_client(client, &snapshot);
					/* f38: push initial tethering state so misd learns pdp_ip0 status immediately. */
					if (g_hotspot_fix && g_ct_tether &&
					    (client_wants(client, @"tetheringStatus:") ||
					     client_wants(client, @"tetheringStatus:connectionType:") ||
					     client_wants(client, @"connectionStateChanged:connection:dataConnectionStatusInfo:"))) {
						notify_tethering_clients();
					}
				});
			}
		}
	} @catch (NSException *e) {
		ctlog("%s: exception %s: %s; replying nil", sel.UTF8String,
		    e.name.UTF8String, e.reason.UTF8String);
		block_reply(reply, nil, NO, 0);
	}
}

@end

/*
 * The protocol's method types spell the context/keys arguments as plain "@"; CoreTelephony and
 * CommCenter both call -setClasses:forSelector:argumentIndex:ofReply: for exactly this reason
 * (both binaries have the selector).  Without it NSXPC refuses to decode the
 * CTXPCServiceSubscriptionContext the client puts in the request.
 */
static void
configure_argument_classes(NSXPCInterface *interface)
{
	NSMutableSet *classes = [NSMutableSet set];
	NSString *names[] = {
		@"CTXPCServiceSubscriptionContext", @"CTXPCServiceSubscriptionInfo",
		@"CTXPCContexts", @"CTXPCContextInfo", @"CTXPCError",
		@"CTSignalStrengthMeasurements", @"CTSignalStrengthInfo", @"CTNetworkSelectionInfo",
		@"CTRegistrationDisplayStatus", @"CTDataStatus", @"CTDataStatusBasic", @"CTDataConnectionStatus",
		@"CTTetheringStatus", @"CTDataConnectionAvailabilityStatus",
		@"CTDataSettings", @"CTIMSRegistrationStatus", @"CTSimHardwareInfo", @"CTBundle",
		@"CTNetwork", @"CTNetworkList",
		@"CTServiceDescriptor", @"CTServiceDescriptorContainer",
		@"NSArray", @"NSDictionary", @"NSSet", @"NSString", @"NSNumber", @"NSUUID",
		@"NSError", @"NSData", @"NSDate", @"NSXPCListenerEndpoint",
	};

	for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		Class cls = NSClassFromString(names[i]);
		if (cls != Nil) {
			[classes addObject:cls];
		}
	}
	for (NSString *sel_name in g_method_types) {
		NSString *types = g_method_types[sel_name];
		NSMethodSignature *signature = [NSMethodSignature signatureWithObjCTypes:types.UTF8String];
		NSUInteger count = [signature numberOfArguments];
		SEL sel = NSSelectorFromString(sel_name);

		for (NSUInteger i = 2; i < count; i++) {
			const char *type = [signature getArgumentTypeAtIndex:i];
			if (type == NULL || type[0] != '@' || type[1] == '?') {
				continue;
			}
			@try {
				[interface setClasses:classes forSelector:sel argumentIndex:i - 2 ofReply:NO];
			} @catch (__unused NSException *e) {
			}
		}
		/*
		 * The protocol spells the completion block as plain "@?", so NSXPC cannot learn
		 * the classes of the values inside it from the type encoding.  The reply block
		 * the client passes is created by NSXPC and encodes our return values; without
		 * these reply classes NSXPC refuses to encode CTXPCServiceSubscriptionInfo /
		 * CTDataStatus / CTSignalStrengthInfo and the client gets an error instead of
		 * the object.  CommCenter configures the same reply classes (the selector
		 * setClasses:forSelector:argumentIndex:ofReply: exists in both binaries).
		 */
		for (NSUInteger r = 0; r < 3; r++) {
			@try {
				[interface setClasses:classes forSelector:sel argumentIndex:r ofReply:YES];
			} @catch (__unused NSException *e) {
			}
		}
	}
}

/*
 * The client's exported object is a CoreTelephonyClientDelegateProxy: its interface is
 * CoreTelephonyClientDelegateProxyInterface, which inherits all 17 CoreTelephonyClient*Delegate
 * protocols.  ctshimd sets the same protocol as remoteObjectInterface on the accepted connection
 * and tells NSXPC which classes the object arguments of those delegate methods are, so that a
 * signal/registration/operator notification can be encoded exactly as CommCenter encodes it.
 */
static void
configure_protocol_classes(NSXPCInterface *interface, Protocol *proto, int depth)
{
	NSMutableSet *classes;
	unsigned count = 0;
	Protocol *__unsafe_unretained *subs;

	if (interface == nil || proto == nil || depth > 4) {
		return;
	}
	{
		NSString *names[] = {
			@"CTXPCServiceSubscriptionContext", @"CTXPCServiceSubscriptionInfo",
			@"CTXPCContexts", @"CTXPCContextInfo", @"CTXPCError",
			@"CTRegistrationDisplayStatus", @"CTSignalStrengthInfo", @"CTDataStatus", @"CTDataStatusBasic",
			@"CTTetheringStatus", @"CTDataConnectionStatus", @"CTDataConnectionAvailabilityStatus",
			@"CTSignalStrengthMeasurements", @"CTNetworkSelectionInfo",
			@"CTNetwork", @"CTNetworkList",
			@"CTIMSRegistrationStatus", @"CTSimHardwareInfo",
			@"CTServiceDescriptor", @"CTServiceDescriptorContainer",
			@"NSArray", @"NSDictionary", @"NSSet", @"NSString", @"NSNumber", @"NSUUID",
			@"NSError", @"NSData", @"NSDate", @"NSXPCListenerEndpoint",
		};
		classes = [NSMutableSet set];
		for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
			Class cls = NSClassFromString(names[i]);
			if (cls != Nil) {
				[classes addObject:cls];
			}
		}
	}
	for (int required = 0; required <= 1; required++) {
		struct objc_method_description *list =
		    protocol_copyMethodDescriptionList(proto, required, YES, &count);
		for (unsigned i = 0; i < count; i++) {
			NSMethodSignature *signature;
			SEL sel;

			if (list[i].name == NULL || list[i].types == NULL) {
				continue;
			}
			signature = [NSMethodSignature signatureWithObjCTypes:list[i].types];
			if (signature == nil) {
				continue;
			}
			sel = list[i].name;
			for (NSUInteger a = 2; a < [signature numberOfArguments]; a++) {
				const char *type = [signature getArgumentTypeAtIndex:a];
				if (type == NULL || type[0] != '@' || type[1] == '?') {
					continue;
				}
				@try {
					[interface setClasses:classes forSelector:sel
					    argumentIndex:a - 2 ofReply:NO];
				} @catch (__unused NSException *e) {
				}
			}
		}
		free(list);
	}
	subs = protocol_copyProtocolList(proto, &count);
	for (unsigned i = 0; i < count; i++) {
		configure_protocol_classes(interface, subs[i], depth + 1);
	}
	free(subs);
}

static void
client_path(pid_t pid, char *out, size_t size)
{
	int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PID, pid };
	struct kinfo_proc kp;
	size_t length = sizeof(kp);

	if (size == 0) {
		return;
	}
	out[0] = 0;
	memset(&kp, 0, sizeof(kp));
	if (sysctl(mib, 4, &kp, &length, NULL, 0) == 0 && length > 0) {
		snprintf(out, size, "%s", kp.kp_proc.p_comm);
	} else {
		snprintf(out, size, "?");
	}
}

@interface CTShimListenerDelegate : NSObject <NSXPCListenerDelegate>
@end

@implementation CTShimListenerDelegate

- (BOOL)listener:(NSXPCListener *)listener shouldAcceptNewConnection:(NSXPCConnection *)connection
{
	@autoreleasepool {
		@try {
		Protocol *p = NSProtocolFromString(@"CTXPCServiceInterface");
		Protocol *delegate_protocol = NSProtocolFromString(@"CoreTelephonyClientDelegateProxyInterface");
		NSXPCInterface *interface;
		NSXPCInterface *delegate_interface = nil;
		CTShimServer *server;
		CTShimClient *client;
		char name[256];

		if (p == nil) {
			ctlog("connection from pid %d refused: no CTXPCServiceInterface", connection.processIdentifier);
			return NO;
		}
		interface = [NSXPCInterface interfaceWithProtocol:p];
		configure_argument_classes(interface);
		connection.exportedInterface = interface;
		server = [[CTShimServer alloc] init];
		server->connection = connection;
		connection.exportedObject = server;

		if (delegate_protocol != nil) {
			delegate_interface = [NSXPCInterface interfaceWithProtocol:delegate_protocol];
			configure_protocol_classes(delegate_interface, delegate_protocol, 0);
			connection.remoteObjectInterface = delegate_interface;
		} else {
			ctlog("no CoreTelephonyClientDelegateProxyInterface: notifications will not be sent");
		}

		client = [[CTShimClient alloc] init];
		/* MRC: the record outlives the delegate method, keep the connection alive until
		 * the invalidation handler removes the record. */
		client->connection = [connection retain];
		@synchronized (g_clients) {
			[g_clients addObject:client];
		}
		[connection setInvalidationHandler:^{
			NSXPCConnection *drop = nil;
			@synchronized (g_clients) {
				client->invalidated = YES;
				[g_clients removeObjectIdenticalTo:client];
				drop = client->connection;
				client->connection = nil;
			}
			[drop release];
			ctlog("connection invalidated (pid %d)", connection.processIdentifier);
			/*
			 * An assertion belongs to the client that made it: misd is the only one that
			 * asserts, and when it goes away without deasserting, the hotspot it may have
			 * built is still visible as an interface.  Clearing the flag only when there is
			 * no such interface keeps a live hotspot reported as asserted.
			 */
			if (g_ct_tether && g_tether_asserted && !tether_interface_up()) {
				g_tether_asserted = 0;
				ctlog("tethering: the client that asserted went away; the assertion is cleared");
				notify_tethering_clients();
			}
		}];
		[connection setInterruptionHandler:^{
			ctlog("connection interrupted (pid %d)", connection.processIdentifier);
		}];
		[connection resume];
		client_path((pid_t)connection.processIdentifier, name, sizeof(name));
		ctlog("accepted NSXPC connection from pid %d (%s, uid %u)",
		    connection.processIdentifier, name, connection.effectiveUserIdentifier);
		return YES;
		} @catch (NSException *e) {
			ctlog("exception while accepting a connection: %s: %s", e.name.UTF8String, e.reason.UTF8String);
			return NO;
		}
	}
}

@end

/* ------------------------------------------------------- legacy CTServerConnection */

static const char *
legacy_request(xpc_object_t message)
{
	return xpc_dictionary_get_string(message, "kRequest");
}

static bool g_cellular_data_enabled = true;
static int
ct_sysctl_int(const char *name, int fallback)
{
	int v = fallback;
	size_t sz = sizeof(v);
	if (sysctlbyname(name, &v, &sz, NULL, 0) != 0) return fallback;
	return v;
}
static void
ct_set_cellular_data_enabled(bool wanted)
{
	int v = wanted ? 1 : 0;
	int rc = sysctlbyname("kern.vayu.cellular_data_enabled", NULL, NULL, &v, sizeof(v));
	ctlog("cellular_data_enabled sysctl -> %d (rc=%d, errno=%d)", v, rc, rc != 0 ? errno : 0);
}

/*
 * A kRegistrationGetProperty / kPacketGetProperty request names the property it wants
 * (the value in the request is a null placeholder) and the reply must carry the same key:
 * CoreTelephony's getters do CFDictionaryGetValue(reply, <that key>) and look at the type
 * (e.g. CTServerConnectionCopyRegistrationStatus 0x188154b7c reads "kRegistrationStatus",
 * CopyNetworkSelectionMode 0x1881cb704 reads "kRegistrationNetworkSelectionMode" and
 * defaults to the Automatic constant).  ctshimd v2 answered only kCTRegistrationStatus,
 * a different key, so SpringBoard saw no registration/selection value at all.
 */
struct legacy_property {
	const char *key;
	char kind;              /* 's' string, 'b' bool, 'i' int64 */
	const char *value;
};

static void
legacy_add_properties(xpc_object_t request, xpc_object_t reply, const cell_state *cell,
    NSString *name)
{
	static const struct legacy_property props[] = {
		{ "kRegistrationStatus",                    's', "kCTRegistrationStatusRegisteredHome" },
		{ "kRegistrationDisplayStatus",             's', "kCTRegistrationStatusRegisteredHome" },
		{ "kRegistrationNetworkSelectionMode",      's', "kCTRegistrationNetworkSelectionModeAutomatic" },
		{ "kRegistrationNetworkSelectionState",     's', "kCTRegistrationNetworkSelectionStateIdle" },
		{ "kRegistrationCurrentNetworkSelection",   's', "" },
		{ "kRegistrationAutomaticNetworkSelection", 'b', NULL },
		{ "kRegistrationMCC",                       's', "250" },
		{ "kRegistrationMNC",                       's', "02" },
		{ "kRegistrationServingPLMN",               's', "25002" },
		{ "kRegistrationISOForMCC",                 's', "RU" },
		{ "kRegistrationOperatorName",              's', "" },
		{ "kRegistrationNetworkName",               's', "" },
		{ "kRegistrationAbbreviatedOperatorName",   's', "" },
		{ "kRegistrationRAT",                       's', "CTRadioAccessTechnologyLTE" },
		{ "kRegistrationUseCarrierBundle",          'b', NULL },
		{ "kRegistrationEmergencyCallBackMode",     'b', NULL },
		{ "kRegistrationIsInHomeCountry",           'b', NULL },
		{ "kRegistrationIsForcedRegisteredHome",    'b', NULL },
		{ "kRegistrationCampOnly",                  'b', NULL },
		{ "kRegistrationDataAttached",              'b', NULL },
		{ "kRegistrationDataActive",                'b', NULL },
		{ "kRegistrationDataStatus",                's', "kCTRegistrationDataStatusAttached" },
		{ "kCellularDataHideRatIndicator",          'b', NULL },
		{ "kCellularDataEnabled",                   'b', NULL },
		{ "kCellularDataCapable",                   'b', NULL },
		{ "kCellularDataAvailable",                 'b', NULL },
		{ "kCellularDataPossible",                  'b', NULL },
		{ "kCellularDataDisallow",                  'b', NULL },
		{ "kCellularDataHideIndicator",             'b', NULL },
		{ "kAirplaneMode",                          'b', NULL },
		{ "kEnableCellularData",                    'b', NULL },
	};
	static char seen[sizeof(props) / sizeof(props[0])];
	char mcc[8], mnc[8], plmn[16];

	snprintf(mcc, sizeof(mcc), "%u", cell->mcc);
	snprintf(mnc, sizeof(mnc), "%02u", cell->mnc);
	snprintf(plmn, sizeof(plmn), "%u%02u", cell->mcc, cell->mnc);

	for (unsigned i = 0; i < sizeof(props) / sizeof(props[0]); i++) {
		const struct legacy_property *p = &props[i];
		const char *value = p->value;

		if (xpc_dictionary_get_value(request, p->key) == NULL) {
			continue;
		}
		if (p->kind == 's') {
			if (strcmp(p->key, "kRegistrationMCC") == 0) value = mcc;
			else if (strcmp(p->key, "kRegistrationMNC") == 0) value = mnc;
			else if (strcmp(p->key, "kRegistrationServingPLMN") == 0) value = plmn;
			else if (strcmp(p->key, "kRegistrationRAT") == 0 && g_ct_rat_fix) value = cell_rat_name(cell->radio);
			else if (strcmp(p->key, "kRegistrationCurrentNetworkSelection") == 0 ||
			         strcmp(p->key, "kRegistrationOperatorName") == 0 ||
			         strcmp(p->key, "kRegistrationNetworkName") == 0 ||
			         strcmp(p->key, "kRegistrationAbbreviatedOperatorName") == 0) {
				value = name != nil ? name.UTF8String : "";
			}
			if ((strcmp(p->key, "kRegistrationStatus") == 0 ||
			     strcmp(p->key, "kRegistrationDisplayStatus") == 0) && !cell->sim_present) {
				value = "kCTRegistrationStatusNotRegistered";
			}
			xpc_dictionary_set_string(reply, p->key, value != NULL ? value : "");
		} else if (p->kind == 'b') {
			bool b = true;

			if (strcmp(p->key, "kCellularDataEnabled") == 0) {
				b = g_cellular_data_enabled;
			} else if (strcmp(p->key, "kRegistrationAutomaticNetworkSelection") == 0 ||
			           strcmp(p->key, "kRegistrationUseCarrierBundle") == 0 ||
			           strcmp(p->key, "kRegistrationIsInHomeCountry") == 0 ||
			           strcmp(p->key, "kRegistrationDataAttached") == 0 ||
			           strcmp(p->key, "kRegistrationDataActive") == 0 ||
			           strcmp(p->key, "kCellularDataCapable") == 0 ||
			           strcmp(p->key, "kCellularDataAvailable") == 0 ||
			           strcmp(p->key, "kCellularDataPossible") == 0 ||
			           strcmp(p->key, "kEnableCellularData") == 0) {
				b = true;
			} else {
				b = false;
			}
			xpc_dictionary_set_bool(reply, p->key, b);
		} else {
			xpc_dictionary_set_int64(reply, p->key, 0);
		}
		if (!seen[i]) {
			seen[i] = 1;
			ctlog("legacy property: %s -> %s", p->key,
			    p->kind == 's' ? (value != NULL ? value : "(null)") :
			    p->kind == 'b' ? "bool" : "int");
		}
	}
}

static xpc_object_t
legacy_reply(xpc_object_t request)
{
	xpc_object_t reply = NULL;
	if (g_ct_lte) {
		typedef xpc_object_t (*xpc_create_reply_fn)(xpc_object_t);
		static xpc_create_reply_fn fn_create_reply;
		static int resolved;
		if (!resolved) {
			resolved = 1;
			fn_create_reply = (xpc_create_reply_fn)dlsym(RTLD_DEFAULT, "xpc_dictionary_create_reply");
			ctlog("legacy: xpc_dictionary_create_reply=%p", (void *)fn_create_reply);
		}
		if (fn_create_reply != NULL) {
			reply = fn_create_reply(request);
		}
		if (reply == NULL) {
			reply = xpc_dictionary_create(NULL, NULL, 0);
		}
	} else {
		reply = xpc_dictionary_create(NULL, NULL, 0);
	}
	if (reply == NULL) {
		return NULL;
	}
	const char *req = legacy_request(request);

	/* _CTServerConnectionSetCellularDataIsEnabled() sends the new state in the request; keep
	 * it so the getter and the Settings switch agree with each other.  No data call exists,
	 * so this is the switch's own state and nothing more.  Only a set request changes it:
	 * a get request carries the same key with a placeholder value. */
	if (req != NULL && strstr(req, "Set") != NULL &&
	    xpc_dictionary_get_value(request, "kCellularDataEnabled") != NULL) {
		bool wanted = xpc_dictionary_get_bool(request, "kCellularDataEnabled");
		if (wanted != g_cellular_data_enabled) {
			ctlog("legacy: cellular data switch -> %s (request %s)", wanted ? "on" : "off",
			    req != NULL ? req : "?");
			g_cellular_data_enabled = wanted;
			ct_set_cellular_data_enabled(wanted);
		}
	} else {
		g_cellular_data_enabled = ct_sysctl_int("kern.vayu.cellular_data_enabled", g_cellular_data_enabled ? 1 : 0) != 0;
	}
	cell_state raw, cell;
	if (cell_read(&raw) == 0) {
		cell_effective(&raw, &cell);
	} else {
		cell_provisioned(&cell);
	}
	NSString *name = operator_name(&cell);
	int bars = cell_bars(&cell);

	xpc_dictionary_set_bool(reply, "kDidSucceed", true);
	xpc_dictionary_set_bool(reply, "kRadioModuleValid", true);
	xpc_dictionary_set_bool(reply, "kRadioModuleIsDead", false);
	xpc_dictionary_set_bool(reply, "kRadioModuleReady", true);
	xpc_dictionary_set_int64(reply, "kRadioModuleState", 1);
	xpc_dictionary_set_bool(reply, "kHasBaseband", true);
	xpc_dictionary_set_bool(reply, "kCellularDataAvailable", true);
	xpc_dictionary_set_bool(reply, "kCellularDataCapable", true);
	xpc_dictionary_set_bool(reply, "kCellularDataEnabled", g_cellular_data_enabled);
	xpc_dictionary_set_bool(reply, "kCellularDataPossible", true);
	xpc_dictionary_set_bool(reply, "kCellularDataDisallow", false);
	xpc_dictionary_set_bool(reply, "kCellularDataHideIndicator", false);
	if (g_ct_lte) {
		xpc_dictionary_set_bool(reply, "kCellularDataHideRatIndicator", false);
	}
	xpc_dictionary_set_bool(reply, "kAirplaneMode", false);
	xpc_dictionary_set_bool(reply, "kCTRegistrationDataActive", ct_sysctl_int("kern.vayu.cellular_data", 0) != 0);
	xpc_dictionary_set_bool(reply, "kCTRegistrationDataAttached", cell.registered);
	if (g_ct_lte) {
		int du = ct_sysctl_int("kern.vayu.cellular_data", 0);
		bool wifi_up = g_ct_policy ? wifi_en0_has_ipv4() : false;
		bool lte_on = g_ct_policy ?
		    (cell.serving_known && cell.registered && g_cellular_data_enabled && du != 0 && !wifi_up) :
		    (cell.registered && g_cellular_data_enabled && (du != 0 || cell.radio == 8));
		xpc_dictionary_set_string(reply, "kCTRegistrationDataIndicator",
		    lte_on ? "kCTRegistrationDataIndicator4G" : "kCTRegistrationDataIndicatorNone");
	}
	if (g_ct_policy && req != NULL) {
		int du = ct_sysctl_int("kern.vayu.cellular_data", 0);
		if (strcmp(req, "kCUPolicyGet") == 0 || strcmp(req, "kCUPolicyGetEx") == 0) {
			/* 20F66 CoreTelephony 0x18814f330: 0=AlwaysAllow, 1=AllowInHome, 2=Deny */
			int64_t data_pol = g_cellular_data_enabled ? 0 : 2;
			xpc_dictionary_set_int64(reply, "kCUPolicyKeyDataAllowed", data_pol);
			xpc_dictionary_set_int64(reply, "kCUPolicyKeyWiFiAllowed", 0);
		} else if (strcmp(req, "kPacketContextName") == 0) {
			/* 20F66 CoreTelephony 0x1881df710: string key kPacketContextName -> pdp_ip0 */
			xpc_dictionary_set_string(reply, "kPacketContextName", "pdp_ip0");
		} else if (strcmp(req, "kPacketGetActiveById") == 0) {
			/* 20F66 CoreTelephony 0x18815ddd0: int64 key kPacketStatus */
			xpc_dictionary_set_int64(reply, "kPacketStatus", (g_cellular_data_enabled && du != 0) ? 1 : 0);
		} else if (strcmp(req, "kGetDataStatus") == 0) {
			/* 20F66 CoreTelephony 0x188152200: dictionary key kGetDataStatusInfo */
			xpc_object_t dinfo = xpc_dictionary_create(NULL, NULL, 0);
			if (dinfo != NULL) {
				bool act = cell.serving_known && cell.registered && g_cellular_data_enabled && du != 0;
				xpc_dictionary_set_bool(dinfo, "kCTRegistrationDataActive", act);
				xpc_dictionary_set_bool(dinfo, "kCTRegistrationDataAttached", cell.registered && g_cellular_data_enabled);
				xpc_dictionary_set_bool(dinfo, "kCellularDataPossible", cell.registered && g_cellular_data_enabled);
				xpc_dictionary_set_bool(dinfo, "kCellularDataAvailable", true);
				xpc_dictionary_set_string(dinfo, "kCTRegistrationDataIndicator",
				    act ? "kCTRegistrationDataIndicator4G" : "kCTRegistrationDataIndicatorNone");
				static void (*fn_set_val)(xpc_object_t, const char *, xpc_object_t);
				static int set_val_res;
				if (!set_val_res) {
					set_val_res = 1;
					fn_set_val = (void (*)(xpc_object_t, const char *, xpc_object_t))dlsym(RTLD_DEFAULT, "xpc_dictionary_set_value");
				}
				if (fn_set_val != NULL) fn_set_val(reply, "kGetDataStatusInfo", dinfo);
				xpc_release(dinfo);
			}
		} else if (strcmp(req, "kCUReliableNetworkFallbackGet") == 0) {
			/* 20F66 CoreTelephony 0x1882153f0: bool key kCUReliableNetworkFallbackGet */
			xpc_dictionary_set_bool(reply, "kCUReliableNetworkFallbackGet", false);
		}
	}
	xpc_dictionary_set_int64(reply, "kCTIndicatorsSignalStrength", bars);
	xpc_dictionary_set_int64(reply, "kSignalStrength", bars);
	xpc_dictionary_set_int64(reply, "kCTIndicatorsSignalStrengthDisplayValue", bars);
	xpc_dictionary_set_int64(reply, "kCTIndicatorsSignalStrengthMaxDisplayValue", 4);
	xpc_dictionary_set_int64(reply, "kCTIndicatorsGradedSignalStrength", bars);
	xpc_dictionary_set_int64(reply, "kCTIndicatorsRawSignalStrength", cell.has_signal ? cell.signal_dbm : 0);
	if (cell.registered) {
		xpc_dictionary_set_string(reply, "kCTRegistrationStatus", "kCTRegistrationStatusRegisteredHome");
		xpc_dictionary_set_string(reply, "kCTRegistrationDataStatus", "kCTRegistrationDataStatusAttached");
	} else if (cell.searching) {
		xpc_dictionary_set_string(reply, "kCTRegistrationStatus", "kCTRegistrationStatusSearching");
	} else {
		xpc_dictionary_set_string(reply, "kCTRegistrationStatus", "kCTRegistrationStatusNotRegistered");
	}
	if (name != nil) {
		xpc_dictionary_set_string(reply, "kCTRegistrationOperatorName", name.UTF8String);
		xpc_dictionary_set_string(reply, "kCTRegistrationNetworkName", name.UTF8String);
		xpc_dictionary_set_string(reply, "kCTRegistrationAbbreviatedOperatorName", name.UTF8String);
		xpc_dictionary_set_string(reply, "kRegistrationOperatorName", name.UTF8String);
		xpc_dictionary_set_string(reply, "kRegistrationNetworkName", name.UTF8String);
		xpc_dictionary_set_string(reply, "kRegistrationAbbreviatedOperatorName", name.UTF8String);
	}
	/* The same property under the two names the two generations of clients read:
	 * kRegistration* is the CTServerConnection dictionary key, kCTRegistration* is what
	 * CommCenter puts into notification payloads. */
	xpc_dictionary_set_string(reply, "kRegistrationStatus",
	    cell.registered ? "kCTRegistrationStatusRegisteredHome" : "kCTRegistrationStatusNotRegistered");
	xpc_dictionary_set_string(reply, "kRegistrationDisplayStatus",
	    cell.registered ? "kCTRegistrationStatusRegisteredHome" : "kCTRegistrationStatusNotRegistered");
	xpc_dictionary_set_string(reply, "kRegistrationNetworkSelectionMode",
	    "kCTRegistrationNetworkSelectionModeAutomatic");
	xpc_dictionary_set_string(reply, "kRegistrationNetworkSelectionState",
	    "kCTRegistrationNetworkSelectionStateIdle");
	if (cell.valid) {
		xpc_dictionary_set_string(reply, "kCTSIMSupportSIMStatus",
		    cell.sim_ready ? "kCTSIMSupportSIMStatusReady" :
		    cell.sim_present ? "kCTSIMSupportSIMStatusNotReady" : "kCTSIMSupportSIMStatusNotInserted");
	}
	if (cell.mcc != 0) {
		xpc_dictionary_set_string(reply, "kCTRegistrationMobileCountryCode",
		    [[NSString stringWithFormat:@"%u", cell.mcc] UTF8String]);
		xpc_dictionary_set_string(reply, "kCTRegistrationMobileNetworkCode",
		    [[NSString stringWithFormat:@"%02u", cell.mnc] UTF8String]);
	}
	legacy_add_properties(request, reply, &cell, name);
	if (req != NULL) {
		if (strstr(req, "RadioModuleGetProperty") != NULL) {
			/* kRadioModuleGetProperty asks for one named property; the reply is
			 * { kRadioModuleValid: true, <property>: value }.  Every property this
			 * server knows is false/zero; that is the honest answer from a modem the
			 * Apple baseband stack cannot drive. */
		}
	}
	return reply;
}

static void
legacy_peer_event(xpc_connection_t peer, xpc_object_t event)
{
	xpc_type_t type = xpc_get_type(event);

	if (type == XPC_TYPE_ERROR) {
		const char *desc = xpc_dictionary_get_string(event, XPC_ERROR_KEY_DESCRIPTION);

		ctlog("legacy peer: %s", desc != NULL ? desc : "(no description)");
		return;
	}
	if (type != XPC_TYPE_DICTIONARY) {
		ctlog("legacy peer: unexpected message type; ignored");
		return;
	}
	if (g_ct_policy) {
		const char *rname = legacy_request(event);
		static char seen_names[32][64];
		static int seen_counts[32];
		static int seen_n = 0;
		bool should_log = (rname == NULL || strstr(rname, "Set") != NULL);
		if (!should_log) {
			int idx = -1;
			for (int i = 0; i < seen_n; i++) {
				if (strcmp(seen_names[i], rname) == 0) { idx = i; break; }
			}
			if (idx < 0 && seen_n < 32) {
				idx = seen_n++;
				strlcpy(seen_names[idx], rname, sizeof(seen_names[idx]));
				seen_counts[idx] = 0;
			}
			if (idx >= 0) {
				seen_counts[idx]++;
				if (seen_counts[idx] <= 2) should_log = true;
			}
		}
		if (should_log) {
			char *desc = xpc_copy_description(event);
			ctlog("legacy request: %s", desc ? desc : "(no description)");
			free(desc);
		}
	} else {
		char *desc = xpc_copy_description(event);
		ctlog("legacy request: %s", desc ? desc : "(no description)");
		free(desc);
	}
	xpc_object_t reply = legacy_reply(event);
	if (reply != NULL) {
		xpc_connection_send_message(peer, reply);
		if (g_ct_lte) xpc_release(reply);
	}
}

static void
legacy_listener_event(xpc_connection_t listener, xpc_object_t event)
{
	xpc_type_t type = xpc_get_type(event);

	if (type == XPC_TYPE_CONNECTION) {
		/*
		 * For a listener the event object IS the new peer connection; the listener is the
		 * function's first argument.  v1 passed the listener here and called
		 * xpc_connection_resume() on it a second time: libxpc treats that as an API misuse
		 * and traps (SIGTRAP), which is why ctshimd died one second after the first legacy
		 * client appeared.
		 */
		xpc_connection_t peer = event;
		pid_t pid = xpc_connection_get_pid(peer);
		char name[256];

		client_path(pid, name, sizeof(name));
		ctlog("legacy client connected: pid %d (%s)", pid, name);
		xpc_retain(peer);
		xpc_connection_set_event_handler(peer, ^(xpc_object_t message) {
			legacy_peer_event(peer, message);
		});
		xpc_connection_resume(peer);
	} else if (type == XPC_TYPE_ERROR) {
		const char *desc = xpc_dictionary_get_string(event, XPC_ERROR_KEY_DESCRIPTION);

		ctlog("legacy listener: %s", desc != NULL ? desc : "(no description)");
	}
}

static void
start_legacy_listener(const char *name, dispatch_queue_t queue)
{
	xpc_connection_t listener = xpc_connection_create_mach_service(name, queue,
	    XPC_CONNECTION_MACH_SERVICE_LISTENER);

	if (listener == NULL) {
		ctlog("legacy listener %s: cannot be created", name);
		return;
	}
	xpc_connection_set_event_handler(listener, ^(xpc_object_t event) {
		legacy_listener_event(listener, event);
	});
	xpc_connection_resume(listener);
	ctlog("legacy listener %s is up", name);
}

/* ---------------------------------------------------------- state-change logging */

/* CommCenter posts these through notifyd when the SIM or the serving PLMN changes; clients
 * that watch them re-query their CoreTelephony connection.  Posting the same names when the
 * kernel's record changes keeps that part of the system's behaviour. */
extern int notify_post(const char *name);

static void
post_telephony_notifications(void)
{
	notify_post("com.apple.commcenter.SimStatus.changed");
	notify_post("com.apple.commcenter.Plmn.changed");
}

static int
cell_same(const cell_state *a, const cell_state *b)
{
	return a->sim_present == b->sim_present && a->sim_ready == b->sim_ready &&
	    a->registered == b->registered && a->searching == b->searching &&
	    a->denied == b->denied && a->roaming == b->roaming && a->radio == b->radio &&
	    a->has_signal == b->has_signal && a->signal_dbm == b->signal_dbm &&
	    a->mcc == b->mcc && a->mnc == b->mnc &&
	    strcmp(a->operator_name, b->operator_name) == 0;
}

/*
 * /dev/vayu-cell does not exist at boot: vayu_cell.c creates it only after the modem is up
 * (d1081c: kernel [160.50 s], while ctshimd was spawned by launchd at [~159 s]).  The v1 job
 * read the record once at start and never looked again, so even a live process would have kept
 * answering "no service".  This timer polls forever: it never exits on a missing device, logs
 * the transition once, re-reads the record for every answer, and pushes the first real state to
 * every registered CoreTelephony client.
 */
static void
poll_state(void)
{
	static int said_missing = 0;
	static int last_data_up = -1, last_data_en = -1, last_wifi_up = -1;
	cell_state raw, cell;
	uint64_t started = 0, read_done = 0;
	int clients = 1;
	int rc, device, data_up, data_en, wifi_up, data_changed;

	if (g_ctshim_idle) {
		if (g_state_tick_busy) {
			return;         /* the previous tick is still inside the kernel: do not stack them */
		}
		g_state_tick_busy = 1;
		started = ct_now_ms();
		@synchronized (g_clients) {
			clients = g_clients != nil ? (int)[g_clients count] : 0;
		}
	}
	rc = cell_read(&raw);
	if (g_ctshim_idle) {
		read_done = ct_now_ms();
	}
	device = (rc == 0 && raw.valid);
	/*
	 * The two sysctls and the interface dump exist to tell a registered client that the data or
	 * Wi-Fi state moved.  With no client there is nobody to tell, so the tick keeps the last answer
	 * (which then cannot differ) and pays one device read instead of four kernel calls.
	 */
	if (g_ct_lte && clients > 0) {
		data_up = ct_sysctl_int("kern.vayu.cellular_data", 0);
		data_en = ct_sysctl_int("kern.vayu.cellular_data_enabled", g_cellular_data_enabled ? 1 : 0);
	} else {
		data_up = g_ct_lte ? last_data_up : 0;
		data_en = g_ct_lte ? last_data_en : 1;
	}
	if (g_ct_policy) {
		wifi_up = clients > 0 ? wifi_en0_has_ipv4_cached() : last_wifi_up;
	} else {
		wifi_up = 0;
	}
	if (g_ct_lte && clients > 0) g_cellular_data_enabled = (data_en != 0);
	data_changed = (g_ct_lte && (data_up != last_data_up || data_en != last_data_en)) ||
	    (g_ct_policy && wifi_up != last_wifi_up);

	if (device) {
		cell_effective(&raw, &cell);
		said_missing = 0;
	} else {
		cell_provisioned(&cell);
		if (!said_missing) {
			ctlog("state: /dev/vayu-cell is not readable yet (%d: %s); answering the "
			    "provisioned LTE state and still polling every 1 s",
			    rc, rc < 0 ? strerror(-rc) : "invalid record");
			said_missing = 1;
		}
	}
	if (g_ct_tether) {
		static int last_tether_state = -1;
		int tether_state = (tether_asserted_now() ? 1 : 0) |
		    (tether_data_call_up() ? 2 : 0) |
		    (if_nametoindex("pdp_ip0") != 0 ? 4 : 0) |
		    (tether_interface_up() ? 8 : 0) |
		    (g_hotspot_fix && tether_pdp_if_ready() ? 16 : 0);

		if (tether_state != last_tether_state) {
			last_tether_state = tether_state;
			notify_tethering_clients();
		}
		/* f42-03: keep bootpd enabled while hotspot asserted */
		if (g_hotspot_fix && tether_asserted_now()) {
			tether_guard_bootpd_async();
		}
	}
	if (!g_have_cell || !cell_same(&g_last_cell, &cell) || device != g_have_device || data_changed) {
		if (g_ct_lte) { last_data_up = data_up; last_data_en = data_en; }
		if (g_ct_policy) { last_wifi_up = wifi_up; }
		int first = !g_have_cell;
		int appeared = device && !g_have_device;
		const char *prefix = first ? (device ? "/dev/vayu-cell appeared, " : "first answer, ") :
		    appeared ? "/dev/vayu-cell appeared, " : "";

		g_last_cell = cell;
		g_have_cell = 1;
		g_have_device = device;
		post_telephony_notifications();
		ctlog("state: %sseq %u, sim %s, registered %d, radio %d, %d dBm, %d bars, "
		    "MCC/MNC %u/%u, operator %s%s",
		    prefix,
		    cell.seq, cell.sim_ready ? "ready" : cell.sim_present ? "present" : "absent",
		    cell.registered, cell.radio, cell.has_signal ? cell.signal_dbm : 0,
		    cell_bars(&cell), cell.mcc, cell.mnc,
		    cell.operator_name[0] ? cell.operator_name : "(none)",
		    device ? "" : " (provisioned, the kernel record is not there yet)");
		if (device && (raw.searching || raw.denied || !raw.registered)) {
			ctlog("state: the modem says %s; the screen keeps RegisteredHome so the "
			    "stock network-lost alert cannot appear",
			    raw.denied ? "denied" : raw.searching ? "searching" : "not registered");
		}
		notify_clients(&cell);
	}
	if (g_ctshim_idle) {
		uint64_t done = ct_now_ms();

		g_state_tick_busy = 0;
		if (done - started >= 20) {
			ctlog("idle: a state tick took %llu ms (%llu for the record, %d client(s), "
			    "device %d, record %d)", (unsigned long long)(done - started),
			    (unsigned long long)(read_done - started), clients, device, rc);
		}
	}
}

/*
 * The 1 s grid is kept only for the states a second matters in: a registered client (its getters
 * and its notifications), a /dev/vayu-cell that is not there yet (so its appearance is seen at
 * once), or a call that is up (the record's state and the audio path).  Everything else is a slow
 * heartbeat, which is what an idle phone needs from a telephony daemon.
 */
static int
ctshim_fast_tick(void)
{
	int clients;

	if (!g_have_device || g_voice_call_up) {
		return 1;
	}
	@synchronized (g_clients) {
		clients = g_clients != nil ? (int)[g_clients count] : 0;
	}
	return clients > 0;
}

static void
start_state_timer(void)
{
	dispatch_queue_t queue = dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0);
	dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, queue);

	if (timer == NULL) {
		ctlog("state: no timer; /dev/vayu-cell will only be read per request");
		return;
	}
	dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, 500 * NSEC_PER_MSEC),
	    NSEC_PER_SEC, 200 * NSEC_PER_MSEC);
	dispatch_source_set_event_handler(timer, ^{
		static unsigned skipped = 0;

		if (g_ctshim_idle && !ctshim_fast_tick()) {
			if (++skipped < VAYU_CTSHIM_IDLE_DIVISOR) {
				return;
			}
			skipped = 0;
		}
		poll_state();
	});
	dispatch_resume(timer);
}

/* ---------------------------------------------------------------------- main */

static void
ctshim_uncaught_exception(NSException *exception)
{
	ctlog("uncaught exception %s: %s", [[exception name] UTF8String],
	    [[exception reason] UTF8String]);
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		cell_state probe;
		int rc;

		ctlog("start: pid %d", getpid());
		NSSetUncaughtExceptionHandler(ctshim_uncaught_exception);
		g_clients = [NSMutableArray new];
		rc = cell_read(&probe);
		if (rc == 0) {
			ctlog("/dev/vayu-cell: seq %u, sim %s, registered %d, radio %d, signal %d dBm, MCC/MNC %u/%u",
			    probe.seq, probe.sim_ready ? "ready" : probe.sim_present ? "present" : "absent",
			    probe.registered, probe.radio, probe.has_signal ? probe.signal_dbm : 0,
			    probe.mcc, probe.mnc);
		} else {
			ctlog("/dev/vayu-cell: not there yet (%d: %s); answering the provisioned "
			    "LTE state until the kernel creates it (never exits)",
			    rc, strerror(rc < 0 ? -rc : rc));
		}

		/* The protocol objects live in CoreTelephony.framework; load it before asking. */
		void *ct = dlopen("/System/Library/Frameworks/CoreTelephony.framework/CoreTelephony", RTLD_NOW);
		ctlog("CoreTelephony: %s", ct != NULL ? "loaded" : dlerror());
		g_ct_lte = ct_boot_flag_int("ct_lte");
		g_ct_policy = ct_boot_flag_int("ct_policy");
		g_ct_rat_fix = ct_boot_flag_int("ct_rat_fix");
		/* F41_09_CTSHIM_HOTSPOT_FLAGS: honor vayu_hotspot=1, vayu_f39_net=1, vayu_f41_conn=1 */
		int nf15 = ct_boot_flag_int("vayu_net_f15");
		int f38 = ct_boot_flag_int("vayu_f38");
		int f39 = ct_boot_flag_int("vayu_f39_net");
		int f41 = ct_boot_flag_int("vayu_f41_conn");
		int hs_arg = ct_boot_flag_int("vayu_hotspot");
		int hf = ct_boot_arg_int("vayu_hotspot_fix");
		g_hotspot_fix = (hf >= 0) ? (hf != 0) : ((f38 != 0 || f39 != 0 || f41 != 0 || hs_arg != 0) ? 1 : 0);
		g_hotspot_en2_wan = ct_boot_flag_int("vayu_hotspot_en2") != 0 ? 1 : 0;
		int sf = ct_boot_arg_int("vayu_sms_fix");
		g_sms_fix = (sf >= 0) ? (sf != 0) : (f38 != 0);
		int ct_tether_arg = ct_boot_arg_int("ct_tether");
		g_ct_tether = (ct_tether_arg >= 0) ? (ct_tether_arg != 0) : ((nf15 != 0 || g_hotspot_fix) ? 1 : 0);
		g_ct_tether_hosts = ct_boot_flag_int("ct_tether_hosts");
		if (g_ct_tether_hosts <= 0) {
			g_ct_tether_hosts = g_hotspot_fix ? 5 : 1;
		}
		g_ctshim_idle = bootarg_eq_one("vayu_ctshim_idle") || (nf15 != 0);
		ctlog("flags: ct_lte=%d ct_policy=%d ct_tether=%d (hosts %d) vayu_ctshim_idle=%d vayu_hotspot_fix=%d vayu_sms_fix=%d",
		    g_ct_lte, g_ct_policy, g_ct_tether, g_ct_tether_hosts, g_ctshim_idle, g_hotspot_fix, g_sms_fix);
		if (g_ct_tether) tether_conn_init();
		if (g_ctshim_idle) {
			ctlog("idle: one tick every %d s while no client is registered and no call is up; the "
			    "sysctls and en0 only while one is", VAYU_CTSHIM_IDLE_DIVISOR);
		}
		wifi_change_watch_start();
		ct_resolve_reg_strings(ct);
		build_method_map();
		voice_start();
		g_context = make_context();
		ctlog("subscription context: %s", g_context != nil ? "ready" : "unavailable");

		CTShimListenerDelegate *delegate = [[CTShimListenerDelegate alloc] init];
		/* -initWithMachServiceName: is marked API_UNAVAILABLE(ios) in the 16.5 SDK,
		 * but Foundation implements it (0x18121a340 in the 20F66 cache) and CommCenter's
		 * own server uses it. Send it through the runtime. */
		NSXPCListener *listener = ((id (*)(id, SEL, id))objc_msgSend)([NSXPCListener alloc],
		    sel_registerName("initWithMachServiceName:"),
		    @"com.apple.commcenter.coretelephony.xpc");
		listener.delegate = delegate;
		if (listener == nil) {
			/* iOS marks -initWithMachServiceName: unavailable for apps; if this
			 * Foundation really refuses it, +serviceListener uses the first
			 * MachServices name of the job (the plist lists coretelephony first). */
			@try {
				listener = [NSXPCListener serviceListener];
			} @catch (NSException *e) {
				listener = nil;
			}
			ctlog("initWithMachServiceName: refused; +serviceListener fallback -> %s",
			    listener != nil ? "a listener" : "nil");
		}
		if (listener == nil) {
			ctlog("NSXPC listener com.apple.commcenter.coretelephony.xpc could not be created");
		} else {
			[listener resume];
			ctlog("NSXPC listener com.apple.commcenter.coretelephony.xpc is up");
		}

		dispatch_queue_t queue = dispatch_queue_create("com.vayu.ctshim.legacy", DISPATCH_QUEUE_SERIAL);
		start_legacy_listener("com.apple.commcenter.xpc", queue);
		start_state_timer();

		{
			const char *sms = getenv("CTSHIM_SMS");
			int from_bootarg = 0;

			if (sms != NULL) {
				g_sms_bridge = strcmp(sms, "1") == 0;
			} else {
				from_bootarg = bootarg_eq_one("vayu_sms_real");
				g_sms_bridge = from_bootarg;
			}
			ctlog("CTSHIM_SMS: %d (%s%s)", g_sms_bridge,
			    from_bootarg ? "via vayu_sms_real=1: " : "",
			    g_sms_bridge ?
			    "the record's own operator, signal and SIM state; the SMS side is named" :
			    "every answer as before");
			if (g_sms_bridge) {
				sms_bridge_start();
			}
		}

		/* NSXPC, the legacy listener and the poll timer all run on dispatch queues.  The v1
		 * process sat in -[NSRunLoop runMode:beforeDate:] with no run-loop sources and spun
		 * at full speed; dispatch_main parks the main thread instead and never returns, so
		 * the job can only go away if launchd kills it. */
		ctlog("running: NSXPC + legacy + %s state poll",
		    g_ctshim_idle ? "1 s (30 s idle)" : "1 s");
		dispatch_main();
	}
	return 0;
}
