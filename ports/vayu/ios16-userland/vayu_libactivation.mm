/*
 * libhakios-activation.dylib -- the activation compatibility library for HakiOS on the POCO X3 Pro
 * (vayu, SM8150), built for arm64 (iOS 16.5) and arm64e (iOS 27).
 *
 * WHAT IT IS FOR. mobileactivationd decides two things about this phone, and on a device without a
 * Secure Enclave both answers are "no", which leaves iOS treating a working phone as unactivated:
 *
 *   1. It asks MobileGestalt for the fuse answers that only a production device with an enclave
 *      has -- CertificateProductionStatus, EffectiveProductionStatusAp, CertificateSecurityMode,
 *      EffectiveSecurityModeSEP. This phone has no production fuses and nothing sealed in an
 *      enclave, and it answers as such a device honestly does: 0 for both production statuses, 1
 *      for both security modes (the certificate is there, it is simply not enforced by hardware).
 *      Only those four keys are touched; every other question goes to MobileGestalt itself.
 *
 *   2. It asks -[DeviceType should_hactivate]. The activation shortcut is taken: activation on
 *      this port is a local question -- there is no Apple server to ask and no ticket to verify --
 *      and the daemon's answer decides whether the rest of the system is told the device is
 *      activated at all. The reply format of
 *      -[MobileActivationDaemon getActivationStateWithCompletionBlock:] is left to Apple's own
 *      code, so what the system reads is still the daemon's own dictionary.
 *
 *   3. The same paths ask Apple's bag for "absinthe-requests" (vayu_absinthe_bag.h) and get
 *      AMSFailingBagValue here; a frozen copy of the rules is returned instead. On a process whose
 *      binary has no AMS bag at all this does nothing.
 *
 * WHAT IT IS NOT. No activation record is signed, no ticket is invented and no key of Apple's is
 * used: what this library changes is what a device without an enclave says about itself, and the
 * system's own code does the rest. Nothing is written to the fuses, the PMIC or the flash.
 *
 * OFF BY DEFAULT. Every hook below does nothing unless the kernel was booted with
 * appleid_compat=1 (vayu_shim_boot_gate, from kern.bootargs). With appleid_compat=0 the constructor
 * returns before the first hook and the MobileGestalt interposer hands every question to the real
 * MGCopyAnswer, so mobileactivationd behaves exactly as it does without this library.
 *
 * INJECTION. One line of /etc/inject.conf: /redwood/lib/libhakios-activation.dylib with the name
 * mobileactivationd. The library interposes MGCopyAnswer by address, so it needs a process whose
 * import table names MobileGestalt -- mobileactivationd's does, by asking it for these very keys.
 *
 * Adapted from the BSD-2-Clause-Patent compatibility shims of brunostjohn/ios-on-switch-lmao
 * (drivers/SwitchActivation), which found these contracts in an iOS 27 userland.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <Foundation/Foundation.h>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <objc/runtime.h>
#include <os/log.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include "vayu_compat_logic.h"
#include "vayu_shim_support.h"

/*
 * MobileGestalt, by name only: the symbol is private and there is no header for it, so it is
 * declared here and bound at load against the library the process already has. MGCopyAnswer
 * returns a +1 reference, as its name says.
 */
extern "C" CFTypeRef MGCopyAnswer(CFStringRef key);

typedef CFTypeRef (*vayu_mg_copy_answer_fn)(CFStringRef key);

static vayu_mg_copy_answer_fn vayu_real_mg_copy_answer;
static int vayu_enabled;         /* appleid_compat=1, read once, before the first hook */
static BOOL vayu_is_target;      /* this process is the one that asks the activation questions */
static BOOL vayu_hactivate_hooked;

static void
vayu_resolve_mobilegestalt(void)
{
	static int resolved;
	void *handle;

	if (resolved)
		return;
	resolved = 1;
	handle = dlopen("/usr/lib/libMobileGestalt.dylib", RTLD_LAZY);
	if (handle != NULL)
		vayu_real_mg_copy_answer = (vayu_mg_copy_answer_fn)dlsym(handle, "MGCopyAnswer");
}

/*
 * The four fuse answers, and nothing else. CFStringGetCString is asked for the key because the
 * decision is written as a comparison of plain strings (vayu_activation_forced_answer_cstr), which
 * is what the host tests can exercise; a key of any other type is MobileGestalt's to answer.
 */
static CFTypeRef
vayu_copy_answer(CFStringRef key)
{
	char name[128];
	int value = 0;

	vayu_resolve_mobilegestalt();
	if (vayu_real_mg_copy_answer == NULL)
		return NULL;
	if (key != NULL && CFGetTypeID(key) == CFStringGetTypeID() &&
	    CFStringGetCString(key, name, sizeof(name), kCFStringEncodingUTF8) &&
	    vayu_activation_answer_c(name, vayu_enabled && vayu_is_target, &value))
		return CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &value);
	return vayu_real_mg_copy_answer(key);
}

/*
 * A section dyld reads at load: every reference to MGCopyAnswer in this process is pointed at the
 * wrapper above, which hands the call to the real function whenever the gate is off. Installed
 * whatever the boot arguments say; one branch, no change in behaviour when appleid_compat=0.
 */
__attribute__((used)) static const struct {
	const void *replacement;
	const void *original;
} vayu_mg_interposers[] __attribute__((section("__DATA,__interpose"))) = {
	{ reinterpret_cast<const void *>(vayu_copy_answer), reinterpret_cast<const void *>(MGCopyAnswer) },
};

/* ---- -[DeviceType should_hactivate] ----------------------------------------------------------- */

static BOOL
vayu_should_hactivate(id self, SEL selector)
{
	(void)self;
	(void)selector;
	return YES;
}

/* ---- the hooks, once per process ------------------------------------------------------------- */

static void
vayu_apply(void)
{
	static const char *const hactivate_arguments[] = { "@", ":" };
	@autoreleasepool {
		NSError *error = nil;

		if (!vayu_shim_replace_method((Class)objc_getClass("DeviceType"), "should_hactivate", "BOOL",
		        hactivate_arguments, sizeof(hactivate_arguments) / sizeof(hactivate_arguments[0]),
		        (IMP)vayu_should_hactivate, NULL, &vayu_hactivate_hooked, @"-[DeviceType should_hactivate]",
		        &error))
			vayu_shim_report(@"activation", error);
		error = nil;
		if (!vayu_bag_activate((Class)objc_getClass("ISAMSBagShim"), (Class)objc_getClass("AMSBagValue"),
		        (Class)objc_getClass("AMSFailingBagValue"), &error))
			vayu_shim_report(@"activation bag", error);
	}
}

static void
vayu_image_added(const struct mach_header *header, intptr_t slide)
{
	(void)header;
	(void)slide;
	vayu_apply();
}

__attribute__((constructor)) static void
vayu_activation_start(void)
{
	const char *name;

	/* the gate first: with appleid_compat=0 nothing below runs and the daemon is untouched */
	if (!vayu_shim_boot_gate())
		return;
	vayu_enabled = 1;
	name = getprogname();
	vayu_is_target = vayu_activation_is_target_process_c(name) ? YES : NO;
	if (!vayu_is_target) {
		vayu_enabled = 0;
		return;
	}
	os_log(OS_LOG_DEFAULT, "hakios activation: %{public}s asks the activation questions (appleid_compat=1)",
	    name != NULL ? name : "?");
	vayu_apply();
	_dyld_register_func_for_add_image(vayu_image_added);
}
