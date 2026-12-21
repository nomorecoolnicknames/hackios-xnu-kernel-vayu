/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 */
/*
 * The built-in biometric-sensor service of VAYU: AppleBiometricServices, the IOResources service Apple's biometric
 * daemon (biometrickitd, through AppleMesaLib's MesaPlugIn) opens with client type 1. The sensor on this phone is the
 * side Goodix of bsd/dev/vayu_fp.c; that file posts every event it sees and this one hands them to the client.
 *
 * The service is in the registry only with vayu27=1 vayu_fp_real=N != 0 (the same gate, read from the same argument):
 * without it start() refuses before registerService(), so IOServiceMatching("AppleBiometricServices") finds nothing,
 * exactly as in the base. The personality is in iokit/KernelConfigTables.cpp.
 *
 * What answers here, and with what:
 *   Open (3)          a handle (1), one user client at a time
 *   Close (4)         that handle given back, the finger detect disarmed
 *   Reset (5)         whether the SE answered the probe; the reset line itself is GPIO 37 and is pulsed only by
 *                     /dev/vayu-fp with vayu_fp_rst=1, never from here
 *   GetStatus (9)     the probe's record (struct vayu_fp_status, bsd/sys/vayu_fp.h) -- the one answer that is data
 *   SetPower (15)     the state the probe found and nothing else: the sensor's LDO (pm8150_l17, 3.0 V in the vendor's
 *                     driver) is the loader's or Android's, and this file writes no PMIC
 *   StartFingerDetect (24), Stop (7), Pause (8)
 *                     a real finger detect: with the interrupt line watched (vayu_fp_irq_poll=, and vayu_fp_irq_tile=
 *                     for GPIO 120) every edge of that line reaches the client as its asynchronous callback 21, on the
 *                     wake port and reference of whichever of its calls carried them. Without the watch these answer
 *                     kIOReturnNotReady and say what is missing
 *   StartCapture (6)  with the trusted app's channel open (vayu_fp_real=3 vayu_fp_qsee=1) and its capture dispatch
 *                     code named (vayu_fp_qsee_cap=): the call is handed to the app through QSEECOM
 *                     (vayu_fp_ta_send(), bsd/dev/vayu_fp_ta.c) -- the client's structure input is the request's
 *                     payload, its structure output the answer's -- and the app's own status comes back in the
 *                     header. Without the code it answers kIOReturnNotReady and says which argument is missing: the
 *                     app's command table is not in this tree (reports/P/BIO-FINGERPRINT-STUDY.md records it as
 *                     unknown), so no frame and no template is invented here.
 *   Provision (14), SetParameters (16)
 *                     kIOReturnNotReady / kIOReturnUnsupported: they carry fingerprint data of their own, and their
 *                     commands are not known either; nothing of them is guessed at the secure world.
 *
 * With the channel open, the service's first log line carries the app's id, QSEECOM's version and how many commands
 * have gone out (struct vayu_fp_status' qsee_* fields), so one boot says whether the secure half is there.
 *
 * What this file adds to a boot that carries vayu_fp_selftest=1: the read-only self-test's verdict, logged twice --
 * once when the service starts, once when the test's event reaches the service -- so one iOS boot shows both halves,
 * AppleBiometricServices in the registry and the physical QUP SE3 answering (bsd/dev/vayu_fp.c, VAYU_FP_IOC_SELFTEST).
 * Nothing of that event goes to the client: it is not a finger.
 *
 * The selectors are the ones read off AppleMesaLib of 20F66 (the same study). The record GetStatus answers with is
 * this port's own, because Apple's layout is unknown: a caller whose output buffer is another size gets
 * kIOReturnBadArgument instead of a guess.
 */
#include <pexpert/arm64/board_config.h>

#if defined(ARM64_BOARD_CONFIG_VAYU)

#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/OSMessageNotification.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include "../../../bsd/sys/vayu_12377_abi.h"
#include "../../../bsd/sys/vayu_fp.h"
#include "../../../bsd/sys/vayu_fp_ta.h"             /* vayu_fp_ta_send(), vayu_fp_ta_capture_code() */

/* The Mesa user-client selectors of AppleMesaLib (reports/P/BIO-FINGERPRINT-STUDY.md: the offsets it calls them at). */
enum {
	kABSOpen                = 3,
	kABSClose               = 4,
	kABSReset               = 5,
	kABSStartCapture        = 6,
	kABSStop                = 7,
	kABSPause               = 8,
	kABSGetStatus           = 9,
	kABSProvision           = 14,
	kABSSetPower            = 15,
	kABSSetParameters       = 16,
	kABSStartFingerDetect   = 24,
};

/* The asynchronous callback number this service sends: the interrupt (a finger arrived or left). */
#define ABS_CALLBACK_INTERRUPT  21

/* The handle Open answers with; one user client at a time is what takeClient() enforces. */
#define ABS_HANDLE              1

class AppleBiometricServices;

class AppleBiometricServicesUserClient : public IOUserClient {
	OSDeclareDefaultStructors(AppleBiometricServicesUserClient);

public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	IOReturn registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon) APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) APPLE_KEXT_OVERRIDE;

	/* from AppleBiometricServices, on the thread that produced the event in bsd/dev/vayu_fp.c */
	void eventArrived(const struct vayu_fp_event *event);
	/* the service is going away: give the async reference back and forget each other */
	void serviceStopped(void);

private:
	AppleBiometricServices *fOwner = nullptr;
	IOLock *fLock = nullptr;
	OSAsyncReference64 fAsyncRef;
	bool fAsyncValid = false;
	bool fOpen = false;
	bool fDetect = false;
	uint64_t fLogged[4] = { 0, 0, 0, 0 };

	void takeAsyncReference(IOExternalMethodArguments *args);
	void forgetAsyncReferenceLocked(void);
	void forgetAsyncReference(void);
	void setOpen(bool open);
	void setDetect(bool detect);
	bool opened(void);
	void logSelector(uint32_t selector, IOReturn result);
};

class AppleBiometricServices : public IOService {
	OSDeclareDefaultStructors(AppleBiometricServices);

public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;

	/* the user client's own registration; one at a time */
	IOReturn takeClient(AppleBiometricServicesUserClient *client);
	void dropClient(AppleBiometricServicesUserClient *client);

private:
	static void watched(void *context, const struct vayu_fp_event *event);
	void eventArrived(const struct vayu_fp_event *event);
	/* the read-only self-test's verdict (bsd/sys/vayu_fp.h), in this file's log */
	void logSelftest(const char *when);

	IOLock *fLock = nullptr;
	AppleBiometricServicesUserClient *fClient = nullptr;
	int fWatchToken = -1;
};

OSDefineMetaClassAndStructors(AppleBiometricServices, IOService);
OSDefineMetaClassAndStructors(AppleBiometricServicesUserClient, IOUserClient);

/* ---- the service ------------------------------------------------------------------------------------------ */

bool
AppleBiometricServices::start(IOService *provider)
{
	uint32_t level = 0;

	if (!IOService::start(provider)) {
		return false;
	}
	/*
	 * The whole service is behind the fingerprint path's own argument, on top of vayu27=1 (which every new path of
	 * this port needs). Without it: refuse before registerService(), so the registry is as it is in the base.
	 */
	/* F43-07: vayu_bio27_hw safe read-only alias (default 0; vayu_bio27=1 alone never touches QSEECOM) */
	{
		uint32_t bio27_hw = 0;
		level = 0;
		bool has_real = PE_parse_boot_argn("vayu_fp_real", &level, sizeof(level)) && level != 0;
		if (!has_real && PE_parse_boot_argn("vayu_bio27_hw", &bio27_hw, sizeof(bio27_hw)) && bio27_hw != 0) {
			level = 1;
		}
	}
	if (!vayu27_enabled() || level == 0) {
		IOLog("VAYU FP: AppleBiometricServices not registered (vayu27=1 and vayu_fp_real=N or vayu_bio27_hw=1 are needed)\n");
		return false;
	}
	fLock = IOLockAlloc();
	if (fLock == nullptr) {
		IOLog("VAYU FP: no lock, so the service is not registered\n");
		return false;
	}
	fWatchToken = vayu_fp_watch(watched, this);
	if (fWatchToken < 0) {
		IOLog("VAYU FP: the event stream is taken (%d), so the service is not registered\n", fWatchToken);
		IOLockFree(fLock);
		fLock = nullptr;
		return false;
	}
	setProperty(kIOUserClientClassKey, "AppleBiometricServicesUserClient");
	registerService();
	IOLog("VAYU FP: AppleBiometricServices registered (vayu_fp_real=%u; the sensor is /dev/vayu-fp, its data "
	    "selectors answer not-ready until the gfvayu app's protocol is ported)\n", level);
	logSelftest("start");
	{
		struct vayu_fp_status status;

		if (vayu_fp_get_status(&status) == 0 && (status.flags & VAYU_FP_FLAG_QSEE) != 0) {
			IOLog("VAYU FP: the trusted app's channel is open: application %#x, QSEECOM version %#x, %u "
			    "command(s) so far\n", status.qsee_app, status.qsee_version, status.qsee_calls);
		} else {
			IOLog("VAYU FP: the trusted app's channel is closed (vayu_fp_real=3 vayu_fp_qsee=1 open it, and "
			    "vayu_fp_qsee_cap= is StartCapture's dispatch code)\n");
		}
	}
	return true;
}

void
AppleBiometricServices::stop(IOService *provider)
{
	if (fWatchToken >= 0) {
		vayu_fp_unwatch(fWatchToken);   /* waits for a watcher that is running: no event after this returns */
		fWatchToken = -1;
	}
	if (fLock == nullptr) {
		IOService::stop(provider);
		return;
	}
	IOLockLock(fLock);
	if (fClient != nullptr) {
		fClient->serviceStopped();
		fClient = nullptr;
	}
	IOLockUnlock(fLock);
	IOService::stop(provider);
}

void
AppleBiometricServices::free(void)
{
	if (fLock != nullptr) {
		IOLockFree(fLock);
		fLock = nullptr;
	}
	IOService::free();
}

IOReturn
AppleBiometricServices::takeClient(AppleBiometricServicesUserClient *client)
{
	IOReturn result = kIOReturnSuccess;

	IOLockLock(fLock);
	if (fClient != nullptr && fClient != client) {
		result = kIOReturnBusy;
	} else {
		fClient = client;
	}
	IOLockUnlock(fLock);
	return result;
}

void
AppleBiometricServices::dropClient(AppleBiometricServicesUserClient *client)
{
	if (fLock == nullptr) {
		return;
	}
	IOLockLock(fLock);
	if (fClient == client) {
		fClient = nullptr;
	}
	IOLockUnlock(fLock);
}

/* bsd/dev/vayu_fp.c calls this on the thread that produced the event, under its own watch lock. */
void
AppleBiometricServices::watched(void *context, const struct vayu_fp_event *event)
{
	AppleBiometricServices *service = (AppleBiometricServices *)context;

	service->eventArrived(event);
}

/*
 * The read-only self-test's record (bsd/dev/vayu_fp.c, vayu_fp_selftest=1): the one line that says, in a single boot,
 * whether the physical SE3 answered, whether its wrapper did, what the two device-tree pins read as and whether
 * TrustZone answers IS_CALL_AVAILABLE. Without a run it says so, and names the arguments that would make one.
 */
void
AppleBiometricServices::logSelftest(const char *when)
{
	struct vayu_fp_selftest selftest;

	if (vayu_fp_get_selftest(&selftest) != 0) {
		return;
	}
	if (selftest.flags == 0) {
		IOLog("VAYU FP: %s: the read-only self-test has not run (vayu_fp_real=1 vayu_fp_selftest=1 run it)\n", when);
		return;
	}
	IOLog("VAYU FP: %s: self-test %s, %s, reset pin %#x/%#x%s, interrupt pin %#x/%#x%s, SCM %d answer %#llx (%s "
	    "convention), SE3 %#x protocol %u, wrapper %#x, at %llu us\n", when,
	    (selftest.flags & VAYU_FP_ST_SE) != 0 ? "SE3 answers" : "SE3 silent",
	    (selftest.flags & VAYU_FP_ST_QUP) != 0 ? "the wrapper answers" : "the wrapper silent",
	    selftest.rst_cfg, selftest.rst_io, (selftest.flags & VAYU_FP_ST_RST_PIN) != 0 ? "" : " (not read)",
	    selftest.irq_cfg, selftest.irq_io, (selftest.flags & VAYU_FP_ST_IRQ_PIN) != 0 ? "" : " (not read)",
	    selftest.scm_result, (unsigned long long)selftest.scm_answer,
	    selftest.scm_convention == 64 ? "64-bit" : "32-bit", selftest.se_fw_revision, selftest.se_protocol,
	    selftest.qup_hw_ver, (unsigned long long)selftest.uptime_us);
}

void
AppleBiometricServices::eventArrived(const struct vayu_fp_event *event)
{
	if (event->kind == VAYU_FP_EVENT_SELFTEST) {
		logSelftest("the self-test finished");
		return;                 /* not a finger: nothing of it goes to the client */
	}
	if (fLock == nullptr) {
		return;
	}
	IOLockLock(fLock);
	if (fClient != nullptr) {
		/*
		 * The event goes to the client while the lock is held, so a client cannot be dropped between the two. The
		 * client takes its own lock inside; that order (service, then client) is the only one either of them
		 * takes, and clientClose() gives the client's lock back before it calls dropClient().
		 */
		fClient->eventArrived(event);
	}
	IOLockUnlock(fLock);
}

/* ---- the user client -------------------------------------------------------------------------------------- */

bool
AppleBiometricServicesUserClient::start(IOService *provider)
{
	AppleBiometricServices *owner = OSDynamicCast(AppleBiometricServices, provider);
	IOReturn result;

	if (!IOService::start(provider)) {
		return false;
	}
	if (owner == nullptr) {
		IOLog("VAYU FP: the biometric user client was given another provider\n");
		return false;
	}
	fLock = IOLockAlloc();
	if (fLock == nullptr) {
		IOLog("VAYU FP: no lock, so the biometric user client is not started\n");
		return false;
	}
	bzero(&fAsyncRef, sizeof(fAsyncRef));
	result = owner->takeClient(this);
	if (result != kIOReturnSuccess) {
		/*
		 * IOService turns a refusing start() into kIOReturnUnsupported for the caller: the second open is
		 * refused, and this line is where its reason is.
		 */
		IOLog("VAYU FP: a biometric user client is already open (0x%x): this one is refused\n", result);
		IOLockFree(fLock);
		fLock = nullptr;
		return false;
	}
	fOwner = owner;
	return true;
}

void
AppleBiometricServicesUserClient::free(void)
{
	AppleBiometricServices *owner = fOwner;

	if (fLock != nullptr) {
		forgetAsyncReference();
		IOLockFree(fLock);
		fLock = nullptr;
	}
	fOwner = nullptr;
	if (owner != nullptr) {
		owner->dropClient(this);
	}
	IOUserClient::free();
}

IOReturn
AppleBiometricServicesUserClient::clientClose(void)
{
	AppleBiometricServices *owner = fOwner;

	if (fLock != nullptr) {
		forgetAsyncReference();
		setOpen(false);
	}
	fOwner = nullptr;
	if (owner != nullptr) {
		owner->dropClient(this);
	}
	terminate();
	return kIOReturnSuccess;
}

void
AppleBiometricServicesUserClient::serviceStopped(void)
{
	fOwner = nullptr;
	if (fLock != nullptr) {
		forgetAsyncReference();
		setOpen(false);
	}
}

/*
 * The client's state, each change under its own lock: closing forgets the finger detect with the open handle, so an
 * edge of the interrupt line can never be delivered to a client that has closed.
 */
void
AppleBiometricServicesUserClient::setOpen(bool open)
{
	IOLockLock(fLock);
	fOpen = open;
	if (!open) {
		fDetect = false;
	}
	IOLockUnlock(fLock);
}

void
AppleBiometricServicesUserClient::setDetect(bool detect)
{
	IOLockLock(fLock);
	fDetect = detect;
	IOLockUnlock(fLock);
}

bool
AppleBiometricServicesUserClient::opened(void)
{
	bool open;

	IOLockLock(fLock);
	open = fOpen;
	IOLockUnlock(fLock);
	return open;
}

/*
 * The asynchronous path: the client's wake port and reference arrive with whichever of its calls carries them (any
 * IOConnectCallAsync*Method does). Each one holds a reference to that port, which is given back before it is replaced
 * and when the client goes: nothing is sent on a reference that was released.
 */
void
AppleBiometricServicesUserClient::takeAsyncReference(IOExternalMethodArguments *args)
{
	if (args->asyncWakePort == MACH_PORT_NULL || args->asyncReference == nullptr ||
	    args->asyncReferenceCount < kOSAsyncRef64Count) {
		return;
	}
	IOLockLock(fLock);
	forgetAsyncReferenceLocked();
	for (unsigned i = 0; i < kOSAsyncRef64Count; i++) {
		fAsyncRef[i] = args->asyncReference[i];
	}
	fAsyncValid = true;
	IOLockUnlock(fLock);
}

/* The reference is given back exactly once: before it is replaced, and when the client goes. */
void
AppleBiometricServicesUserClient::forgetAsyncReferenceLocked(void)
{
	if (!fAsyncValid) {
		return;
	}
	(void)IOUserClient::releaseAsyncReference64(fAsyncRef);
	fAsyncValid = false;
	bzero(&fAsyncRef, sizeof(fAsyncRef));
}

void
AppleBiometricServicesUserClient::forgetAsyncReference(void)
{
	if (fLock == nullptr) {
		return;
	}
	IOLockLock(fLock);
	forgetAsyncReferenceLocked();
	IOLockUnlock(fLock);
}

IOReturn
AppleBiometricServicesUserClient::registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon)
{
	return IOUserClient::registerNotificationPort(port, type, refCon);
}

/* The event itself, on the client's own wake port: which callback, its sequence, its time, and its flags. */
void
AppleBiometricServicesUserClient::eventArrived(const struct vayu_fp_event *event)
{
	io_user_reference_t out[4];
	bool send = false;

	if (fLock == nullptr || event->kind != VAYU_FP_EVENT_IRQ) {
		return;
	}
	IOLockLock(fLock);
	if (fAsyncValid && fOpen && fDetect) {
		out[0] = ABS_CALLBACK_INTERRUPT;
		out[1] = (io_user_reference_t)event->seq;
		out[2] = (io_user_reference_t)event->uptime_us;
		out[3] = (io_user_reference_t)event->flags;
		(void)IOUserClient::sendAsyncResult64(fAsyncRef, kIOReturnSuccess, out, 4);
		send = true;
	}
	IOLockUnlock(fLock);
	if (send) {
		IOLog("VAYU FP: interrupt callback 21 sent (line %s, %llu us)\n", event->flags != 0 ? "high" : "low",
		    (unsigned long long)event->uptime_us);
	}
}

/* The first call of each selector is logged with its caller and its answer; the rest stay quiet. */
void
AppleBiometricServicesUserClient::logSelector(uint32_t selector, IOReturn result)
{
	char name[32];

	proc_selfname(name, sizeof(name));
	IOLog("VAYU FP: %s selector %u -> 0x%x%s\n", name, selector, result,
	    result == kIOReturnNotReady ? " (the gfvayu app's data path is not ported; nothing is invented)" : "");
}

/* The caller's input structure, inband or through the memory descriptor it arrived in, and either one's length. */
static uint64_t
abs_struct_in_length(IOExternalMethodArguments *args)
{
	return args->structureInputDescriptor != NULL ? args->structureInputDescriptor->getLength() :
	       args->structureInputSize;
}

static uint64_t
abs_struct_out_length(IOExternalMethodArguments *args)
{
	return args->structureOutputDescriptor != NULL ? args->structureOutputDescriptor->getLength() :
	       args->structureOutputSize;
}

static IOReturn
abs_struct_in(IOExternalMethodArguments *args, void *buf, uint32_t len)
{
	if (args->structureInputDescriptor == NULL) {
		if (args->structureInput == NULL || len > args->structureInputSize) {
			return kIOReturnBadArgument;
		}
		memcpy(buf, args->structureInput, len);
		return kIOReturnSuccess;
	}
	{
		IOMemoryDescriptor *in = args->structureInputDescriptor;
		IOReturn result;

		if (len > in->getLength()) {
			return kIOReturnBadArgument;
		}
		result = in->prepare();
		if (result == kIOReturnSuccess) {
			in->readBytes(0, buf, len);
			in->complete();
		}
		return result;
	}
}

/* Copy len bytes to the caller's output structure, inband or through the memory descriptor it arrived in. */
static IOReturn
abs_struct_out(IOExternalMethodArguments *args, const void *buf, uint32_t len)
{
	if (args->structureOutputDescriptor != NULL) {
		IOMemoryDescriptor *out = args->structureOutputDescriptor;
		IOReturn result;

		if (len > out->getLength()) {
			return kIOReturnNoSpace;
		}
		result = out->prepare();
		if (result == kIOReturnSuccess) {
			out->writeBytes(0, buf, len);
			out->complete();
			args->structureOutputDescriptorSize = len;
		}
		return result;
	}
	if (args->structureOutput == NULL || len > args->structureOutputSize) {
		return kIOReturnNoSpace;
	}
	memcpy(args->structureOutput, buf, len);
	args->structureOutputSize = len;
	return kIOReturnSuccess;
}

/*
 * vayu_fp_getstatus_scalar=1 (default 0: the structure alone, as this file has answered since i27-f12): GetStatus also
 * answers the ready flag as the call's scalar -- the second half of selector 9 in the 20F66 study, which the 16.5 line's
 * copy of this service had (f13-f15y) and this one dropped. A caller that asks for no scalar gets none: the arity is
 * its own request's, and with the argument off nothing about the answer changes.
 */
static bool
abs_status_scalar(void)
{
	static int on = -1;

	if (on < 0) {
		uint32_t v = 0;

		on = (PE_parse_boot_argn("vayu_fp_getstatus_scalar", &v, sizeof(v)) && v != 0) ? 1 : 0;
	}
	return on == 1;
}

IOReturn
AppleBiometricServicesUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    __unused IOExternalMethodDispatch *dispatch, __unused OSObject *target, __unused void *reference)
{
	struct vayu_fp_status status;
	IOReturn result = kIOReturnSuccess;
	bool first = false;

	/* the client's asynchronous reference comes with whichever of its calls carries one */
	takeAsyncReference(args);

	switch (selector) {
	case kABSOpen:
		if (fOwner == nullptr || args->scalarOutputCount < 1) {
			result = kIOReturnNotReady;
			break;
		}
		setOpen(true);
		args->scalarOutput[0] = ABS_HANDLE;
		args->scalarOutputCount = 1;
		break;

	case kABSClose:
		setOpen(false);
		args->scalarOutputCount = 0;
		break;

	case kABSReset:
		/* the reset line is GPIO 37 and belongs to /dev/vayu-fp with vayu_fp_rst=1: here it is the SE's answer */
		if (vayu_fp_get_status(&status) != 0) {
			result = kIOReturnNotReady;
			break;
		}
		result = (status.flags & VAYU_FP_FLAG_SE_READY) != 0 ? kIOReturnSuccess : kIOReturnNotReady;
		args->scalarOutputCount = 0;
		break;

	case kABSGetStatus: {
		uint32_t room = args->scalarOutputCount;
		bool ready;

		if (vayu_fp_get_status(&status) != 0) {
			result = kIOReturnNotReady;
			break;
		}
		if (args->structureOutputDescriptor != NULL ?
		    args->structureOutputDescriptor->getLength() != sizeof(status) :
		    args->structureOutputSize != sizeof(status)) {
			/* Apple's own layout is not in this tree: another size is refused, not guessed at */
			result = kIOReturnBadArgument;
			break;
		}
		args->scalarOutputCount = 0;
		result = abs_struct_out(args, &status, sizeof(status));
		if (result == kIOReturnSuccess && room > 0 && abs_status_scalar()) {
			ready = (status.flags & VAYU_FP_FLAG_SE_READY) != 0;
			args->scalarOutput[0] = ready ? 1ull : 0ull;
			args->scalarOutputCount = 1;
		}
		break;
	}

	case kABSSetPower: {
		uint64_t wanted = args->scalarInputCount > 0 ? args->scalarInput[0] : 0;

		if (vayu_fp_get_status(&status) != 0) {
			result = kIOReturnNotReady;
			break;
		}
		/*
		 * The sensor's LDO (pm8150_l17, 3.0 V in the vendor's driver) is the loader's or Android's: this file
		 * writes no PMIC at all. The state the probe found is what is answered -- "on" only while the SE
		 * answers -- and never a claim that something was switched.
		 */
		result = ((status.flags & VAYU_FP_FLAG_SE_READY) != 0) == (wanted != 0) ? kIOReturnSuccess :
		    kIOReturnUnsupported;
		args->scalarOutputCount = 0;
		break;
	}

	case kABSStartFingerDetect:
		if (!opened()) {
			result = kIOReturnNotOpen;      /* the sensor is opened (3) before it is armed */
			break;
		}
		if (vayu_fp_get_status(&status) != 0) {
			result = kIOReturnNotReady;
			break;
		}
		if ((status.flags & VAYU_FP_FLAG_IRQ_POLL) == 0) {
			/* the line is watched only with vayu_fp_irq_poll= and vayu_fp_irq_tile=: say so, do not pretend */
			IOLog("VAYU FP: finger detect needs vayu_fp_irq_poll= and vayu_fp_irq_tile= (GPIO %u)\n",
			    status.gpio_irq);
			result = kIOReturnNotReady;
			break;
		}
		setDetect(true);
		args->scalarOutputCount = 0;
		break;

	case kABSStop:
	case kABSPause:
		setDetect(false);
		args->scalarOutputCount = 0;
		break;

	case kABSStartCapture: {
		uint32_t code = vayu_fp_ta_capture_code();
		uint64_t in_length = abs_struct_in_length(args), out_length = abs_struct_out_length(args);
		uint32_t got = 0, app_status = 0;
		void *payload = NULL, *answer = NULL;
		int error;

		if (!opened()) {
			result = kIOReturnNotOpen;      /* the sensor is opened (3) before a frame is asked for */
			args->scalarOutputCount = 0;
			break;
		}
		if (!vayu_fp_ta_ready() || code == 0) {
			/*
			 * The frame itself is the trusted app's to produce: without the channel and its capture dispatch
			 * code there is nothing to send, and no frame is made up here.
			 */
			IOLog("VAYU FP: StartCapture needs vayu_fp_real=3 vayu_fp_qsee=1 vayu_fp_qsee_cap=: the channel is "
			    "%s and its capture code is %#x\n", vayu_fp_ta_ready() ? "open" : "closed", code);
			result = kIOReturnNotReady;
			args->scalarOutputCount = 0;
			break;
		}
		if (in_length > VAYU_FP_QSEE_PAYLOAD_MAX || out_length > VAYU_FP_QSEE_PAYLOAD_MAX) {
			IOLog("VAYU FP: StartCapture carries %llu bytes in and %llu out; the page holds %u\n",
			    (unsigned long long)in_length, (unsigned long long)out_length,
			    (uint32_t)VAYU_FP_QSEE_PAYLOAD_MAX);
			result = kIOReturnBadArgument;
			args->scalarOutputCount = 0;
			break;
		}
		if (in_length != 0) {
			payload = IOMalloc((vm_size_t)in_length);
		}
		if (out_length != 0) {
			answer = IOMalloc((vm_size_t)out_length);
		}
		if ((in_length != 0 && payload == NULL) || (out_length != 0 && answer == NULL)) {
			result = kIOReturnNoMemory;
			args->scalarOutputCount = 0;
			break;
		}
		result = in_length != 0 ? abs_struct_in(args, payload, (uint32_t)in_length) : kIOReturnSuccess;
		if (result == kIOReturnSuccess) {
			error = vayu_fp_ta_send(code, payload, (uint32_t)in_length, answer, (uint32_t)out_length, &got,
			    &app_status);
			result = error == 0 ? kIOReturnSuccess : (error == ENOTCONN ? kIOReturnNotReady :
			    error == EINVAL ? kIOReturnBadArgument : kIOReturnIOError);
			if (error == 0 && got != 0) {
				result = abs_struct_out(args, answer, got);
			}
			IOLog("VAYU FP: StartCapture code %#x: %u bytes in, %u out, the app's status %#x\n", code,
			    (uint32_t)in_length, got, app_status);
		}
		if (answer != NULL) {
			IOFree(answer, (vm_size_t)out_length);
		}
		if (payload != NULL) {
			IOFree(payload, (vm_size_t)in_length);
		}
		args->scalarOutputCount = 0;
		break;
	}

	case kABSProvision:
		/*
		 * The app's provisioning command is not known, so nothing is sent: an enroll through this service cannot
		 * pretend to have a template, and VAYU_FP_IOC_QSEE is where an operator drives the app directly.
		 */
		IOLog("VAYU FP: Provision: the app's provisioning command is not in this tree; /dev/vayu-fp's "
		    "VAYU_FP_IOC_QSEE takes one from the caller\n");
		result = kIOReturnNotReady;
		args->scalarOutputCount = 0;
		break;

	case kABSSetParameters:
		/* Apple's parameter layout is unknown too: refused rather than answered with a guess. */
		result = kIOReturnUnsupported;
		args->scalarOutputCount = 0;
		break;

	default:
		result = kIOReturnUnsupported;
		args->scalarOutputCount = 0;
		break;
	}

	if (selector < 256) {
		if ((fLogged[selector >> 6] & (1ULL << (selector & 63))) == 0) {
			fLogged[selector >> 6] |= 1ULL << (selector & 63);
			first = true;
		}
	} else {
		first = true;
	}
	if (first) {
		logSelector(selector, result);
	}
	return result;
}

#endif /* ARM64_BOARD_CONFIG_VAYU */
