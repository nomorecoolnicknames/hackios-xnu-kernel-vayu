/*
 * inject_bt_mac_kc_f45.m -- HakiOS macOS 13.4 bluetoothd keychain + BlueTool shim (F45-02)
 *
 * Injected ONLY into /usr/sbin/bluetoothd when macos_bt_kc=1.
 * Preserves 100% of f24 functionality:
 *   1. Rewrites invalid/serial BT_HCI_TRANSPORT to H4:POSIX:/dev/cu.bluetooth,115200.
 *   2. Intercepts com.apple.BlueTool XPC service in-process, waits boundedly for kernel
 *      vayu-bt step 9 (kern.vayu_bt_ready), and answers result=0, firmware=crbtfw21,
 *      manufacturer=29 so bluetoothd completes controller init cleanly.
 *   3. Interposes SecItemCopyMatching / SecItemAdd / SecItemUpdate / SecItemDelete via
 *      __DATA,__interpose with root-only 0600 atomic /var/db/bluetooth_kc.plist fallback.
 *
 * F45-02 Bug #2 Fixes (eliminates blocking SecurityAgent modal "Keychain 'System' cannot be
 * found to store 'Identity Root.'" AND prevents 120s bluetoothd main-thread freeze):
 *   A. Calls SecKeychainSetUserInteractionAllowed(false) in constructor AND prior to real
 *      SecItem* calls so Security.framework NEVER spawns SecurityAgent UI on a system daemon.
 *   B. Injects kSecUseAuthenticationUI = kSecUseAuthenticationUIFail into a cloned query/attrs
 *      dictionary passed to real SecItem* APIs (belt-and-suspenders non-interactive guard).
 *   C. Expands hk_is_fallback_error() to handle errSecNoSuchKeychain (-25294),
 *      errSecInvalidKeychain (-25295), errSecNoDefaultKeychain (-25307),
 *      errSecInteractionNotAllowed (-25308), errSecAuthFailed (-25293),
 *      errSecUserCanceled (-128), and errSecIO (-36) in addition to -50 / -25291 / -34018.
 *
 * Build (on build VM with xnu-clang + MacOSX13.3.sdk):
 *   xnu-clang -arch arm64 -target arm64-apple-macos13.4 -isysroot "$MACOS_SDK" -O2 \
 *     -Wall -Wextra -Werror -Wno-deprecated-declarations -dynamiclib -fno-common -fno-objc-arc \
 *     -framework Security -framework CoreFoundation \
 *     -Wl,-install_name,/redwood/lib/libbt_mac_kc.dylib -Wl,-adhoc_codesign \
 *     -o libbt_mac_kc.dylib inject_bt_mac_kc_f45.m
 */
#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>
#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <limits.h>
#include <os/log.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <unistd.h>
#include <xpc/xpc.h>

#define HK_KC_PATH_PRIMARY  "/var/db/bluetooth_kc.plist"
#define HK_KC_PATH_FALLBACK "/tmp/bluetooth_kc.plist"
#define HK_BT_TRANSPORT_VAL "H4:POSIX:/dev/cu.bluetooth,115200"

enum {
	hkErrIO                  = -36,
	hkErrParam               = -50,
	hkErrUserCanceled        = -128,
	hkErrNotAvailable        = -25291,
	hkErrAuthFailed          = -25293,
	hkErrNoSuchKeychain      = -25294,
	hkErrInvalidKeychain     = -25295,
	hkErrItemNotFound        = -25300,
	hkErrNoDefaultKeychain   = -25307,
	hkErrInteractionNotAllow = -25308,
	hkErrMissingEntitlement  = -34018
};

static pthread_mutex_t g_kcLock = PTHREAD_MUTEX_INITIALIZER;
static bool g_kcLoaded;
static CFMutableArrayRef g_kcItems;
static char g_kcPath[PATH_MAX];

static void hk_log_line(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void hk_log_line(const char *fmt, ...) {
	char buf[512];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	fprintf(stderr, "%s\n", buf);
	os_log(OS_LOG_DEFAULT, "%{public}s", buf);
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_CLOEXEC);
	if (fd >= 0) {
		(void)dprintf(fd, "%s\n", buf);
		close(fd);
	}
}

/* ---- F45-02: Non-interactive Security.framework enforcement ---- */

static void hk_disable_kc_ui(void) {
#if defined(__MAC_OS_X_VERSION_MIN_REQUIRED)
	(void)SecKeychainSetUserInteractionAllowed(false);
#endif
}

static CFDictionaryRef hk_copy_noninteractive_dict(CFDictionaryRef src) {
	if (src == NULL) return NULL;
	CFMutableDictionaryRef copy = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, src);
	if (copy == NULL) return CFRetain(src);
	/* Prevent SecurityAgent modal dialogs on missing/locked System.keychain */
	CFDictionarySetValue(copy, kSecUseAuthenticationUI, kSecUseAuthenticationUIFail);
	return copy;
}

static bool hk_is_fallback_error(OSStatus st) {
	switch (st) {
	case hkErrParam:
	case hkErrNotAvailable:
	case hkErrMissingEntitlement:
	case hkErrNoSuchKeychain:
	case hkErrInvalidKeychain:
	case hkErrNoDefaultKeychain:
	case hkErrInteractionNotAllow:
	case hkErrAuthFailed:
	case hkErrUserCanceled:
	case hkErrIO:
		return true;
	default:
		return false;
	}
}

/* ---- Plist fallback keychain store ---- */

static const char *hk_kc_path_locked(void) {
	if (g_kcPath[0] != '\0') return g_kcPath;
	int fd = open(HK_KC_PATH_PRIMARY, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
	if (fd >= 0) {
		(void)fchmod(fd, 0600);
		(void)fchown(fd, 0, 0);
		close(fd);
		strlcpy(g_kcPath, HK_KC_PATH_PRIMARY, sizeof(g_kcPath));
	} else {
		strlcpy(g_kcPath, HK_KC_PATH_FALLBACK, sizeof(g_kcPath));
	}
	return g_kcPath;
}

static bool hk_key_is_control(CFStringRef key) {
	char buf[64];
	if (key == NULL || CFGetTypeID(key) != CFStringGetTypeID()) return true;
	if (!CFStringGetCString(key, buf, sizeof(buf), kCFStringEncodingUTF8)) return true;
	if (buf[0] != '\0' && buf[1] == '_' &&
	    (buf[0] == 'r' || buf[0] == 'm' || buf[0] == 'u')) return true;
	if (strcmp(buf, "v_Ref") == 0 || strcmp(buf, "v_PRef") == 0 ||
	    strcmp(buf, "nleg") == 0 || strcmp(buf, "musr") == 0) return true;
	if (CFEqual(key, kSecUseDataProtectionKeychain) ||
	    CFEqual(key, kSecUseAuthenticationUI) ||
	    CFEqual(key, kSecAttrAccessControl) ||
	    CFEqual(key, kSecValueRef) ||
	    CFEqual(key, kSecValuePersistentRef)) return true;
	return false;
}

static bool hk_key_ignored_for_match(CFStringRef key) {
	if (hk_key_is_control(key)) return true;
	if (CFEqual(key, kSecValueData) ||
	    CFEqual(key, kSecAttrAccessGroup) ||
	    CFEqual(key, kSecAttrAccessible) ||
	    CFEqual(key, kSecAttrSynchronizable) ||
	    CFEqual(key, kSecAttrSyncViewHint) ||
	    CFEqual(key, kSecAttrCreationDate) ||
	    CFEqual(key, kSecAttrModificationDate)) return true;
	char buf[64];
	if (CFStringGetCString(key, buf, sizeof(buf), kCFStringEncodingUTF8)) {
		if (strcmp(buf, "tomb") == 0 || strcmp(buf, "vwht") == 0 ||
		    strcmp(buf, "nleg") == 0 || strcmp(buf, "pdmn") == 0 ||
		    strcmp(buf, "agrp") == 0 || strcmp(buf, "sync") == 0) return true;
	}
	return false;
}

static void hk_kc_load_file_locked(const char *path) {
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) return;
	struct stat st;
	if (fstat(fd, &st) != 0 || st.st_size <= 0 || st.st_size > 4 * 1024 * 1024) {
		close(fd);
		return;
	}
	CFMutableDataRef raw = CFDataCreateMutable(kCFAllocatorDefault, 0);
	if (raw == NULL) { close(fd); return; }
	UInt8 buf[4096];
	ssize_t n;
	while ((n = read(fd, buf, sizeof(buf))) > 0)
		CFDataAppendBytes(raw, buf, (CFIndex)n);
	close(fd);

	CFErrorRef err = NULL;
	CFPropertyListRef plist = NULL;
	if (CFDataGetLength(raw) > 0)
		plist = CFPropertyListCreateWithData(kCFAllocatorDefault, (CFDataRef)raw,
		                                     kCFPropertyListImmutable, NULL, &err);
	CFRelease(raw);
	if (err != NULL) CFRelease(err);

	if (plist != NULL) {
		if (CFGetTypeID(plist) == CFArrayGetTypeID()) {
			CFArrayRef arr = (CFArrayRef)plist;
			CFIndex i, count = CFArrayGetCount(arr);
			for (i = 0; i < count; i++) {
				CFTypeRef v = CFArrayGetValueAtIndex(arr, i);
				if (v != NULL && CFGetTypeID(v) == CFDictionaryGetTypeID()) {
					CFMutableDictionaryRef m =
					    CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0,
					                                  (CFDictionaryRef)v);
					if (m != NULL) {
						CFArrayAppendValue(g_kcItems, m);
						CFRelease(m);
					}
				}
			}
		}
		CFRelease(plist);
	}
}

static void hk_kc_load_locked(void) {
	if (g_kcLoaded) return;
	g_kcLoaded = true;
	g_kcItems = CFArrayCreateMutable(kCFAllocatorDefault, 0, &kCFTypeArrayCallBacks);
	if (g_kcItems == NULL) return;
	const char *p = hk_kc_path_locked();
	hk_kc_load_file_locked(p);
	if (CFArrayGetCount(g_kcItems) == 0 && strcmp(p, HK_KC_PATH_FALLBACK) == 0) {
		hk_kc_load_file_locked(HK_KC_PATH_PRIMARY);
	}
}

static OSStatus hk_kc_write_atomic(const char *path, const UInt8 *p, CFIndex len) {
	char tmp[PATH_MAX];
	snprintf(tmp, sizeof(tmp), "%s.tmp.%d", path, (int)getpid());
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (fd < 0) return hkErrIO;
	(void)fchmod(fd, 0600);
	(void)fchown(fd, 0, 0);
	CFIndex off = 0;
	int failed = 0;
	while (off < len) {
		ssize_t w = write(fd, p + off, (size_t)(len - off));
		if (w <= 0) { failed = 1; break; }
		off += w;
	}
	(void)fsync(fd);
	close(fd);
	if (failed || rename(tmp, path) != 0) {
		unlink(tmp);
		return hkErrIO;
	}
	(void)chmod(path, 0600);
	(void)chown(path, 0, 0);
	return 0;
}

static OSStatus hk_kc_save_locked(void) {
	if (g_kcItems == NULL) return hkErrIO;
	CFDataRef data = CFPropertyListCreateData(kCFAllocatorDefault, (CFPropertyListRef)g_kcItems,
	                                          kCFPropertyListXMLFormat_v1_0, 0, NULL);
	if (data == NULL) return hkErrIO;
	const UInt8 *p = CFDataGetBytePtr(data);
	CFIndex len = CFDataGetLength(data);
	const char *path = hk_kc_path_locked();
	OSStatus rc = hk_kc_write_atomic(path, p, len);
	if (rc != 0 && strcmp(path, HK_KC_PATH_FALLBACK) != 0) {
		strlcpy(g_kcPath, HK_KC_PATH_FALLBACK, sizeof(g_kcPath));
		rc = hk_kc_write_atomic(g_kcPath, p, len);
	}
	CFRelease(data);
	return rc;
}

static bool hk_is_bt_request(CFDictionaryRef a, CFDictionaryRef b) {
	return (a != NULL || b != NULL);
}

static bool hk_query_bool(CFDictionaryRef q, CFStringRef key) {
	if (q == NULL) return false;
	CFTypeRef v = CFDictionaryGetValue(q, key);
	return v != NULL && CFGetTypeID(v) == CFBooleanGetTypeID() &&
	       CFBooleanGetValue((CFBooleanRef)v);
}

static bool hk_item_matches(CFDictionaryRef query, CFDictionaryRef item) {
	CFIndex i, n;
	const void **keys, **vals;
	bool ok = true;
	n = CFDictionaryGetCount(query);
	if (n <= 0) return true;
	keys = (const void **)malloc(sizeof(void *) * (size_t)n);
	vals = (const void **)malloc(sizeof(void *) * (size_t)n);
	if (keys == NULL || vals == NULL) { free(keys); free(vals); return false; }
	CFDictionaryGetKeysAndValues(query, keys, vals);
	for (i = 0; i < n; i++) {
		CFStringRef k = (CFStringRef)keys[i];
		if (hk_key_ignored_for_match(k)) continue;
		CFTypeRef iv = CFDictionaryGetValue(item, k);
		if (iv == NULL || !CFEqual(iv, vals[i])) { ok = false; break; }
	}
	free(keys); free(vals);
	return ok;
}

static bool hk_is_plist_safe(CFTypeRef v) {
	if (v == NULL) return false;
	CFTypeID tid = CFGetTypeID(v);
	return tid == CFStringGetTypeID() || tid == CFDataGetTypeID() ||
	       tid == CFNumberGetTypeID() || tid == CFBooleanGetTypeID() ||
	       tid == CFDateGetTypeID();
}

static void hk_copy_attrs(CFMutableDictionaryRef dst, CFDictionaryRef src) {
	CFIndex i, n;
	const void **keys, **vals;
	if (src == NULL) return;
	n = CFDictionaryGetCount(src);
	if (n <= 0) return;
	keys = (const void **)malloc(sizeof(void *) * (size_t)n);
	vals = (const void **)malloc(sizeof(void *) * (size_t)n);
	if (keys == NULL || vals == NULL) { free(keys); free(vals); return; }
	CFDictionaryGetKeysAndValues(src, keys, vals);
	for (i = 0; i < n; i++) {
		CFStringRef k = (CFStringRef)keys[i];
		if (hk_key_is_control(k)) continue;
		if (!hk_is_plist_safe((CFTypeRef)vals[i])) continue;
		CFDictionarySetValue(dst, k, vals[i]);
	}
	free(keys); free(vals);
}

static CFTypeRef hk_format_item(CFDictionaryRef item, CFDictionaryRef query) {
	bool retData = hk_query_bool(query, kSecReturnData);
	bool retAttrs = hk_query_bool(query, kSecReturnAttributes);
	CFTypeRef vdata = CFDictionaryGetValue(item, kSecValueData);

	if (retAttrs) {
		CFMutableDictionaryRef out =
		    CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, item);
		if (out != NULL) {
			if (!retData) CFDictionaryRemoveValue(out, kSecValueData);
			else if (vdata != NULL) CFDictionarySetValue(out, kSecValueData, vdata);
		}
		return out;
	}
	if (retData) {
		return vdata != NULL ? CFRetain(vdata) : NULL;
	}
	return NULL;
}

static OSStatus hk_kc_copy_fallback(CFDictionaryRef query, CFTypeRef *result) {
	if (result != NULL) *result = NULL;
	if (query == NULL) return hkErrParam;

	pthread_mutex_lock(&g_kcLock);
	hk_kc_load_locked();
	if (g_kcItems == NULL) { pthread_mutex_unlock(&g_kcLock); return hkErrItemNotFound; }

	CFTypeRef lim = CFDictionaryGetValue(query, kSecMatchLimit);
	bool wantAll = (lim != NULL && CFEqual(lim, kSecMatchLimitAll));
	CFMutableArrayRef matches = wantAll ?
	    CFArrayCreateMutable(kCFAllocatorDefault, 0, &kCFTypeArrayCallBacks) : NULL;
	CFTypeRef single = NULL;
	bool found = false;

	CFIndex i, count = CFArrayGetCount(g_kcItems);
	for (i = 0; i < count; i++) {
		CFDictionaryRef item = (CFDictionaryRef)CFArrayGetValueAtIndex(g_kcItems, i);
		if (item == NULL || !hk_item_matches(query, item)) continue;
		found = true;
		CFTypeRef fmt = hk_format_item(item, query);
		if (wantAll) {
			if (matches != NULL && fmt != NULL) CFArrayAppendValue(matches, fmt);
			if (fmt != NULL) CFRelease(fmt);
		} else {
			single = fmt;
			break;
		}
	}
	pthread_mutex_unlock(&g_kcLock);

	if (!found) {
		if (matches != NULL) CFRelease(matches);
		return hkErrItemNotFound;
	}
	if (wantAll) {
		if (result != NULL) *result = matches;
		else if (matches != NULL) CFRelease(matches);
	} else {
		if (result != NULL) *result = single;
		else if (single != NULL) CFRelease(single);
	}
	return 0;
}

static OSStatus hk_kc_add_fallback(CFDictionaryRef attrs, CFTypeRef *result) {
	if (result != NULL) *result = NULL;
	if (attrs == NULL) return hkErrParam;

	pthread_mutex_lock(&g_kcLock);
	hk_kc_load_locked();
	if (g_kcItems == NULL) { pthread_mutex_unlock(&g_kcLock); return hkErrIO; }

	CFMutableDictionaryRef item = CFDictionaryCreateMutable(
	    kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	if (item == NULL) { pthread_mutex_unlock(&g_kcLock); return hkErrIO; }
	hk_copy_attrs(item, attrs);

	bool replaced = false;
	CFIndex i, count = CFArrayGetCount(g_kcItems);
	for (i = 0; i < count; i++) {
		CFDictionaryRef existing = (CFDictionaryRef)CFArrayGetValueAtIndex(g_kcItems, i);
		if (existing != NULL && hk_item_matches(item, existing)) {
			CFArraySetValueAtIndex(g_kcItems, i, item);
			replaced = true;
			break;
		}
	}
	if (!replaced) CFArrayAppendValue(g_kcItems, item);

	OSStatus st = hk_kc_save_locked();
	if (st == 0 && result != NULL) {
		*result = hk_format_item(item, attrs);
	}
	CFRelease(item);
	pthread_mutex_unlock(&g_kcLock);
	return st;
}

static OSStatus hk_kc_update_fallback(CFDictionaryRef query, CFDictionaryRef attrsToUpdate) {
	if (query == NULL || attrsToUpdate == NULL) return hkErrParam;
	pthread_mutex_lock(&g_kcLock);
	hk_kc_load_locked();
	if (g_kcItems == NULL) { pthread_mutex_unlock(&g_kcLock); return hkErrItemNotFound; }

	bool updated = false;
	CFIndex i, count = CFArrayGetCount(g_kcItems);
	for (i = 0; i < count; i++) {
		CFMutableDictionaryRef existing =
		    (CFMutableDictionaryRef)CFArrayGetValueAtIndex(g_kcItems, i);
		if (existing != NULL && hk_item_matches(query, existing)) {
			hk_copy_attrs(existing, attrsToUpdate);
			updated = true;
		}
	}
	OSStatus st = updated ? hk_kc_save_locked() : hkErrItemNotFound;
	pthread_mutex_unlock(&g_kcLock);
	return st;
}

static OSStatus hk_kc_delete_fallback(CFDictionaryRef query) {
	if (query == NULL) return hkErrParam;
	pthread_mutex_lock(&g_kcLock);
	hk_kc_load_locked();
	if (g_kcItems == NULL) { pthread_mutex_unlock(&g_kcLock); return hkErrItemNotFound; }

	bool removed = false;
	CFIndex i, count = CFArrayGetCount(g_kcItems);
	for (i = count - 1; i >= 0; i--) {
		CFDictionaryRef existing = (CFDictionaryRef)CFArrayGetValueAtIndex(g_kcItems, i);
		if (existing != NULL && hk_item_matches(query, existing)) {
			CFArrayRemoveValueAtIndex(g_kcItems, i);
			removed = true;
		}
	}
	OSStatus st = removed ? hk_kc_save_locked() : hkErrItemNotFound;
	pthread_mutex_unlock(&g_kcLock);
	return st;
}

/* ---- Preserved f24: In-process com.apple.BlueTool XPC responder ---- */

static dispatch_once_t g_bluetoolOnce;
static dispatch_queue_t g_bluetoolQueue;
static xpc_connection_t g_bluetoolListener;
static xpc_endpoint_t g_bluetoolEndpoint;

static void hk_wait_vayu_bt_ready(void) {
	int ready = 0;
	size_t len = sizeof(ready);
	if (sysctlbyname("kern.vayu_bt_ready", &ready, &len, NULL, 0) == 0 && ready > 0) {
		return;
	}
	hk_log_line("HakiOS bluetool_mac: waiting for kernel vayu-bt step 9 (kern.vayu_bt_ready)...");
	for (int i = 0; i < 60; i++) {
		ready = 0;
		len = sizeof(ready);
		if (sysctlbyname("kern.vayu_bt_ready", &ready, &len, NULL, 0) == 0 && ready > 0) {
			break;
		}
		usleep(250000);
	}
	hk_log_line("HakiOS bluetool_mac: kernel vayu-bt wait done (ready=%d)", ready);
}

static void hk_bluetool_setup_once(void) {
	dispatch_once(&g_bluetoolOnce, ^{
		g_bluetoolQueue = dispatch_queue_create("com.hakios.bluetool.inproc", DISPATCH_QUEUE_SERIAL);
		g_bluetoolListener = xpc_connection_create(NULL, g_bluetoolQueue);
		if (g_bluetoolListener == NULL) {
			hk_log_line("HakiOS bluetool_mac: ERROR xpc_connection_create(NULL) returned NULL");
			return;
		}
		xpc_connection_set_event_handler(g_bluetoolListener, ^(xpc_object_t peer) {
			if (xpc_get_type(peer) != XPC_TYPE_CONNECTION) return;
			xpc_connection_set_target_queue((xpc_connection_t)peer, g_bluetoolQueue);
			xpc_connection_set_event_handler((xpc_connection_t)peer, ^(xpc_object_t msg) {
				if (xpc_get_type(msg) != XPC_TYPE_DICTIONARY) return;
				char *desc = xpc_copy_description(msg);
				if (desc != NULL) {
					hk_log_line("HakiOS bluetool_mac: request: %.300s", desc);
					free(desc);
				}
				hk_wait_vayu_bt_ready();
				xpc_object_t reply = xpc_dictionary_create_reply(msg);
				if (reply == NULL) {
					hk_log_line("HakiOS bluetool_mac: request wanted no reply");
					return;
				}
				xpc_dictionary_set_int64(reply, "result", 0);
				xpc_dictionary_set_string(reply, "firmware", "crbtfw21");
				xpc_dictionary_set_int64(reply, "manufacturer", 29);
				xpc_connection_send_message((xpc_connection_t)peer, reply);
				xpc_release(reply);
				hk_log_line("HakiOS bluetool_mac: answered result=0, firmware=crbtfw21, manufacturer=29");
			});
			xpc_connection_resume((xpc_connection_t)peer);
		});
		xpc_connection_resume(g_bluetoolListener);
		g_bluetoolEndpoint = xpc_endpoint_create(g_bluetoolListener);
		hk_log_line("HakiOS bluetool_mac: in-process com.apple.BlueTool endpoint ready");
	});
}

static xpc_connection_t hk_xpc_connection_create_mach_service(
    const char *name, dispatch_queue_t targetq, uint64_t flags) {
	if (name != NULL && strcmp(name, "com.apple.BlueTool") == 0) {
		hk_log_line("HakiOS bluetool_mac: intercepted com.apple.BlueTool (flags=0x%llx) -> inproc endpoint",
		            (unsigned long long)flags);
		hk_bluetool_setup_once();
		if (g_bluetoolEndpoint != NULL) {
			xpc_connection_t conn = xpc_connection_create_from_endpoint(g_bluetoolEndpoint);
			if (conn != NULL && targetq != NULL) {
				xpc_connection_set_target_queue(conn, targetq);
			}
			return conn;
		}
	}
	return xpc_connection_create_mach_service(name, targetq, flags);
}

/* ---- Constructor + SecItem* interposition ---- */

__attribute__((constructor))
static void hk_bt_kc_ctor(void) {
	/* F45-02: Never allow Security.framework to spawn SecurityAgent modal UI inside bluetoothd */
	hk_disable_kc_ui();

	const char *cur = getenv("BT_HCI_TRANSPORT");
	if (cur == NULL || strstr(cur, "/dev/cu.bluetooth") == NULL) {
		setenv("BT_HCI_TRANSPORT", HK_BT_TRANSPORT_VAL, 1);
		hk_log_line("HakiOS bt_kc f45: rewrote BT_HCI_TRANSPORT '%s' -> '%s'",
		            cur != NULL ? cur : "(null)", HK_BT_TRANSPORT_VAL);
	} else {
		hk_log_line("HakiOS bt_kc f45: kept BT_HCI_TRANSPORT='%s'", cur);
	}

	pthread_mutex_lock(&g_kcLock);
	const char *p = hk_kc_path_locked();
	pthread_mutex_unlock(&g_kcLock);
	hk_log_line("HakiOS bt_kc f45: loaded into bluetoothd pid=%d (non-interactive + fallback %s + BlueTool inproc XPC + /dev/cu.bluetooth)",
	            (int)getpid(), p);
}

static OSStatus hk_SecItemCopyMatching(CFDictionaryRef query, CFTypeRef *result) {
	if (result != NULL) *result = NULL;
	if (hk_is_bt_request(query, NULL)) {
		OSStatus fb = hk_kc_copy_fallback(query, result);
		if (fb == 0) {
			return 0;
		}
	}
	hk_disable_kc_ui();
	CFDictionaryRef safeQuery = hk_copy_noninteractive_dict(query);
	OSStatus st = SecItemCopyMatching(safeQuery != NULL ? safeQuery : query, result);
	if (safeQuery != NULL) CFRelease(safeQuery);
	if (st == 0) return 0;
	if (hk_is_bt_request(query, NULL) &&
	    (hk_is_fallback_error(st) || st == hkErrItemNotFound)) {
		return hkErrItemNotFound;
	}
	return st;
}

static OSStatus hk_SecItemAdd(CFDictionaryRef attrs, CFTypeRef *result) {
	if (result != NULL) *result = NULL;
	hk_disable_kc_ui();
	CFDictionaryRef safeAttrs = hk_copy_noninteractive_dict(attrs);
	OSStatus st = SecItemAdd(safeAttrs != NULL ? safeAttrs : attrs, result);
	if (safeAttrs != NULL) CFRelease(safeAttrs);
	if (st == 0) return 0;
	if (!hk_is_bt_request(attrs, NULL)) return st;
	if (!hk_is_fallback_error(st)) return st;
	OSStatus fb = hk_kc_add_fallback(attrs, result);
	hk_log_line("HakiOS bt_kc f45: Add real=%d -> plist rc=%d", (int)st, (int)fb);
	return fb;
}

static OSStatus hk_SecItemUpdate(CFDictionaryRef query, CFDictionaryRef attrsToUpdate) {
	hk_disable_kc_ui();
	CFDictionaryRef safeQuery = hk_copy_noninteractive_dict(query);
	OSStatus st = SecItemUpdate(safeQuery != NULL ? safeQuery : query, attrsToUpdate);
	if (safeQuery != NULL) CFRelease(safeQuery);
	if (st == 0) return 0;
	if (!hk_is_bt_request(query, attrsToUpdate)) return st;
	if (!hk_is_fallback_error(st) && st != hkErrItemNotFound) return st;
	OSStatus fb = hk_kc_update_fallback(query, attrsToUpdate);
	if (fb == 0) return 0;
	return hkErrItemNotFound;
}

static OSStatus hk_SecItemDelete(CFDictionaryRef query) {
	hk_disable_kc_ui();
	CFDictionaryRef safeQuery = hk_copy_noninteractive_dict(query);
	OSStatus st = SecItemDelete(safeQuery != NULL ? safeQuery : query);
	if (safeQuery != NULL) CFRelease(safeQuery);
	if (st == 0) return 0;
	if (!hk_is_bt_request(query, NULL)) return st;
	if (!hk_is_fallback_error(st) && st != hkErrItemNotFound) return st;
	return hk_kc_delete_fallback(query);
}

__attribute__((used, section("__DATA,__interpose")))
static const struct {
	const void *replacement;
	const void *replacee;
} hk_sec_interpose[] = {
	{ (const void *)hk_SecItemCopyMatching,                (const void *)SecItemCopyMatching                },
	{ (const void *)hk_SecItemAdd,                         (const void *)SecItemAdd                         },
	{ (const void *)hk_SecItemUpdate,                      (const void *)SecItemUpdate                      },
	{ (const void *)hk_SecItemDelete,                      (const void *)SecItemDelete                      },
	{ (const void *)hk_xpc_connection_create_mach_service, (const void *)xpc_connection_create_mach_service },
};
