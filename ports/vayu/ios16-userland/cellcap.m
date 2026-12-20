/*
 * cellcap.m — minimal PSCapabilityManager gate for the stock iOS 16.5 "Cellular" row.
 *
 * Draws nothing (no synthetic row, no custom pane): strictly gated on Preferences +
 * boot-arg vayu_cell_mg=1 (default 0). Answers YES for "cellular-data" on
 * PSCapabilityManager so PreferencesUI/Settings.plist keeps the stock
 * MOBILE_DATA_SETTINGS_ID row (SettingsCellular.bundle -> PSUICellularController),
 * backed natively by ctshimd over CoreTelephony XPC.
 */
#import <Foundation/Foundation.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

static int cap_console_fd = -1;

static void
capsay(const char *fmt, ...)
{
	va_list ap;
	char line[512];
	int n;

	if (cap_console_fd < 0)
		cap_console_fd = open("/dev/console", O_WRONLY | O_CLOEXEC);
	va_start(ap, fmt);
	n = vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (n <= 0)
		return;
	if (cap_console_fd >= 0)
		dprintf(cap_console_fd, "ctshim-cap: %s\n", line);
	else
		fprintf(stderr, "ctshim-cap: %s\n", line);
}

static int
cap_boot_flag(const char *key)
{
	char buf[4096] = "";
	size_t sz = sizeof(buf) - 1;
	size_t klen = strlen(key);
	if (sysctlbyname("kern.bootargs", buf, &sz, NULL, 0) != 0)
		return 0;
	buf[sz < sizeof(buf) ? sz : sizeof(buf) - 1] = 0;
	const char *p = buf;
	while ((p = strstr(p, key)) != NULL) {
		if ((p == buf || p[-1] == ' ') && p[klen] == '=' && p[klen + 1] >= '1' && p[klen + 1] <= '9')
			return p[klen + 1] - '0';
		p += klen;
	}
	return 0;
}

static BOOL (*cap_has_original)(id, SEL, id);
static BOOL (*cap_bool_original)(id, SEL, id);
static BOOL (*cap_dataplan_original)(id, SEL);
static int cap_hooked;
static int cap_has_said, cap_bool_said, cap_plan_said;

static int
cap_str_eq(id value, const char *text)
{
	if (value == nil || ![value isKindOfClass:[NSString class]])
		return 0;
	const char *utf8 = [value UTF8String];
	return utf8 != NULL && strcmp(utf8, text) == 0;
}

static int
cap_str_has(id value, const char *needle)
{
	if (value == nil || ![value isKindOfClass:[NSString class]])
		return 0;
	const char *utf8 = [value UTF8String];
	return utf8 != NULL && strstr(utf8, needle) != NULL;
}

static int
cap_is_cellular(id value)
{
	if (cap_str_eq(value, "cellular-data"))
		return 1;
	if ([value isKindOfClass:[NSSet class]])
		value = [value allObjects];
	if ([value isKindOfClass:[NSArray class]]) {
		for (id item in (NSArray *)value) {
			if (cap_str_eq(item, "cellular-data") || cap_str_has(item, "ellular"))
				return 1;
		}
		return 0;
	}
	if (value != nil && ![value isKindOfClass:[NSString class]])
		value = [value description];
	return cap_str_has(value, "ellular");
}

static BOOL
cap_has_capabilities(id self, SEL cmd, id capabilities)
{
	if (cap_is_cellular(capabilities)) {
		if (!cap_has_said) {
			cap_has_said = 1;
			capsay("capability override: -hasCapabilities: cellular-data -> YES");
		}
		return YES;
	}
	return cap_has_original != NULL ? cap_has_original(self, cmd, capabilities) : NO;
}

static BOOL
cap_bool_answer(id self, SEL cmd, id capability)
{
	if (cap_str_eq(capability, "cellular-data")) {
		if (!cap_bool_said) {
			cap_bool_said = 1;
			capsay("capability override: -capabilityBoolAnswer: cellular-data -> YES");
		}
		return YES;
	}
	return cap_bool_original != NULL ? cap_bool_original(self, cmd, capability) : NO;
}

static BOOL
cap_dataplan(id self, SEL cmd)
{
	(void)self; (void)cmd;
	if (!cap_plan_said) {
		cap_plan_said = 1;
		capsay("capability override: -supportsPSCellularDataPlanCapability -> YES");
	}
	return YES;
}

static void
reload_root_list_main(void)
{
	Class app = objc_getClass("UIApplication");
	if (app == Nil) return;
	id application = ((id (*)(id, SEL))objc_msgSend)((id)app, sel_registerName("sharedApplication"));
	if (application == nil) return;
	id key_window = ((id (*)(id, SEL))objc_msgSend)(application, sel_registerName("keyWindow"));
	if (key_window == nil) {
		NSArray *windows = ((id (*)(id, SEL))objc_msgSend)(application, sel_registerName("windows"));
		if ([windows count] > 0) key_window = [windows objectAtIndex:0];
	}
	if (key_window == nil) return;
	id root = ((id (*)(id, SEL))objc_msgSend)(key_window, sel_registerName("rootViewController"));
	Class nav = objc_getClass("UINavigationController");
	if (nav != Nil && [root isKindOfClass:nav]) {
		NSArray *stack = ((id (*)(id, SEL))objc_msgSend)(root, sel_registerName("viewControllers"));
		root = [stack firstObject];
	}
	if (root != nil && [root respondsToSelector:sel_registerName("reloadSpecifiers")]) {
		((void (*)(id, SEL))objc_msgSend)(root, sel_registerName("reloadSpecifiers"));
		capsay("reloaded root list on main queue");
	}
}

static void
install_capability_hook(int allow_reload)
{
	if (cap_hooked) return;
	Class manager = objc_getClass("PSCapabilityManager");
	if (manager == Nil) {
		(void)dlopen("/System/Library/PrivateFrameworks/Preferences.framework/Preferences", RTLD_LAZY);
		manager = objc_getClass("PSCapabilityManager");
	}
	if (manager == Nil) return;
	unsigned int count = 0;
	Method *methods = class_copyMethodList(manager, &count);
	for (unsigned int i = 0; i < count; i++) {
		const char *name = sel_getName(method_getName(methods[i]));
		if (strcmp(name, "hasCapabilities:") == 0 && cap_has_original == NULL) {
			cap_has_original = (BOOL (*)(id, SEL, id))method_setImplementation(methods[i], (IMP)cap_has_capabilities);
		} else if (strcmp(name, "capabilityBoolAnswer:") == 0 && cap_bool_original == NULL) {
			cap_bool_original = (BOOL (*)(id, SEL, id))method_setImplementation(methods[i], (IMP)cap_bool_answer);
		} /* do not override supportsPSCellularDataPlanCapability on iPhone (triggers iPad CellularPlanDaemon UI) */
	}
	if (methods != NULL) free(methods);
	if (cap_has_original == NULL && cap_bool_original == NULL && cap_dataplan_original == NULL)
		return;
	cap_hooked = 1;
	capsay("Preferences: PSCapabilityManager hooked (has=%d bool=%d plan=%d)",
	    cap_has_original != NULL, cap_bool_original != NULL, cap_dataplan_original != NULL);
	if (allow_reload) {
		dispatch_async(dispatch_get_main_queue(), ^{ reload_root_list_main(); });
	}
}

__attribute__((constructor))
static void
cellcap_start(void)
{
	const char *prog = getprogname();
	if (prog == NULL || strcmp(prog, "Preferences") != 0)
		return;
	if (!cap_boot_flag("vayu_cell_mg"))
		return;
	/* Install eagerly before Preferences main() builds its first Settings.plist list */
	install_capability_hook(0);
	if (cap_hooked)
		return;
	dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0,
	    dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0));
	if (timer == NULL) return;
	dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC / 4),
	    NSEC_PER_SEC / 2, NSEC_PER_SEC / 4);
	dispatch_source_set_event_handler(timer, ^{
		install_capability_hook(1);
		if (cap_hooked) dispatch_source_cancel(timer);
	});
	dispatch_resume(timer);
}
