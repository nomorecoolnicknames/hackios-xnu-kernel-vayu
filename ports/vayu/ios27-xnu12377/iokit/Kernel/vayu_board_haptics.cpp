/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 */
/*
 * vayu.board_haptics.cpp -- AHSFirmwareReadyNotifier: the IOKit service iOS's haptic server waits for, for iOS 27.
 *
 * Adapted from oosexgang/hakios-xnu-kernel drivers/iokit/BoardHaptics.cpp (in this round's reference tree:
 * ref-upstream/oosex-kernel/drivers/iokit/BoardHaptics.cpp, 74 lines). The service, its one class and its two calls
 * are that file's; what is different is how it is started, how it is gated, and what it is called (below).
 *
 * Why it is needed. On a phone whose haptics are "closed-loop" (MobileGestalt's DeviceSupportsClosedLoopHaptics, the
 * device tree's /product/haptics: what makes iOS play its haptics as waveforms on the audio device "Actuator", which
 * is ours: components/audio/audio_plugin.c), audiomxd starts its haptic server -- the listener of
 * com.apple.audio.hapticd, AudioToolbox's -[AVHapticServer init] -- only once the haptics' VAD is routed to the
 * actuator AND an IOKit service whose class is AHSFirmwareReadyNotifier is there (HapticServerManager::Initialize,
 * inside _AudioToolboxServerInit: an IOServiceMatching("AHSFirmwareReadyNotifier") notification, then a check for one
 * already registered). Apple's haptics driver publishes it when the Taptic Engine's firmware is up; on vayu there is
 * no such firmware and no such driver, so the wait never ends and every haptic of iOS 27 goes nowhere: CoreHaptics'
 * engines fail to connect (NSCocoaErrorDomain 4099), and the system sounds' vibrations come with '!itl' (the server
 * not made). Matching goes by class name and by nothing else, so the service is a class of this name with nothing in
 * it.
 *
 * What is this tree's:
 *
 *  vayu_haptic27_ready=1   the switch, and the only one (0, the default: this file publishes nothing and the tree
 *                          behaves exactly as it did). It is the operator's word that the actuator path works --
 *                          bsd/dev/vayu_haptic.c at vayu_haptic27=3 (the motor at /dev/hakios-haptic) and the audio
 *                          plugin's Actuator VAD -- because nothing here can tell a motor that plays from one that
 *                          does not, and an iOS told of ready firmware that plays nothing is worse than an iOS that
 *                          waits: CoreHaptics then reports its engines as connected and the phone stays silent.
 *
 *  a VAYU_HOOK, not a call from a haptic driver. The reference publishes when the motor plays, from haptic.c; vayu's
 *  motor is bsd/dev/vayu_haptic.c, whose setup is written only when iOS first writes a sample, i.e. after the server
 *  that wants this service would have started. So the service is published at VAYU_PHASE_AFTER_DEVFS
 *  (bsd/sys/vayu_12377_abi.h), which is before launchd and so before hapticd, and once.
 *
 *  the names. The class name cannot change -- it is the match -- but nothing else here keeps the reference's:
 *  HakiosHapticsReady()/HakiosHapticsGone() are vayu_haptics27_ready()/vayu_haptics27_gone() (an extern "C" name in
 *  the one kernel image, where a second port of the same reference file would collide with it), the entry point is
 *  vayu_haptics27_start(), and the class is only ever *published*, never looked up by name, so a tree that ports the
 *  reference file as it is must keep one of the two out of iokit/conf/files (a second OSMetaClass of one name).
 *
 * The class is registered with OSMetaClass at load whether the switch is on or not -- that is a name in the class
 * table, and no service of it exists, so IOServiceMatching("AHSFirmwareReadyNotifier") finds nothing and the
 * notification never fires: with the switch at 0 this file is invisible to iOS, as it must be.
 *
 * Built for iOS 27's tree only (it needs bsd/sys/vayu_12377_abi.h for the hook and vayu_arg()); iOS 16.5's tree has
 * neither, and its haptic server is a different one.
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>

#include "../../bsd/sys/vayu_12377_abi.h"

class AHSFirmwareReadyNotifier : public IOService
{
	OSDeclareDefaultStructors(AHSFirmwareReadyNotifier);
};

OSDefineMetaClassAndStructors(AHSFirmwareReadyNotifier, IOService);

/* The one service of it, while it is published (a second call publishes nothing: the first one still stands). */
static AHSFirmwareReadyNotifier * vayuHaptics27Notifier;

/*
 * Publish it: a service of this class under the platform expert, registered -- the state hapticd checks for and the
 * notification it waits on. False (with the reason in the log) when the platform expert or the service cannot be had,
 * which leaves the phone as it was: the server waits, nothing plays.
 */
extern "C" bool
vayu_haptics27_ready(void)
{
	AHSFirmwareReadyNotifier * made;
	IOService * platform;

	if (vayuHaptics27Notifier != NULL) {
		return true;
	}
	if ((platform = IOService::getPlatform()) == NULL) {
		IOLog("HakiosHaptics: vayu_haptic27_ready=1, but the platform expert is not up: "
		    "AHSFirmwareReadyNotifier is not published, iOS's haptic server will not start\n");
		return false;
	}
	made = OSTypeAlloc(AHSFirmwareReadyNotifier);
	if (made == NULL || !made->init()) {
		OSSafeReleaseNULL(made);
		IOLog("HakiosHaptics: vayu_haptic27_ready=1, but AHSFirmwareReadyNotifier cannot be made: "
		    "iOS's haptic server will not start\n");
		return false;
	}
	if (!made->attach(platform)) {
		made->release();
		IOLog("HakiosHaptics: AHSFirmwareReadyNotifier cannot be attached to the platform expert\n");
		return false;
	}
	made->setName("AHSFirmwareReadyNotifier");
	if (!made->start(platform)) {
		made->detach(platform);
		made->release();
		IOLog("HakiosHaptics: AHSFirmwareReadyNotifier did not start\n");
		return false;
	}
	made->registerService();
	vayuHaptics27Notifier = made;
	IOLog("HakiosHaptics: AHSFirmwareReadyNotifier registered (vayu_haptic27_ready=1): "
	    "iOS's haptic server (com.apple.audio.hapticd) may start\n");
	return true;
}

/*
 * Take it away again: the motor given up on (a fault of the chip's, or a run that ends), so that iOS is not told of
 * ready firmware while nothing plays. The port of the reference's HakiosHapticsGone().
 */
extern "C" void
vayu_haptics27_gone(void)
{
	if (vayuHaptics27Notifier != NULL) {
		vayuHaptics27Notifier->terminate(kIOServiceSynchronous);
		OSSafeReleaseNULL(vayuHaptics27Notifier);
		IOLog("HakiosHaptics: AHSFirmwareReadyNotifier taken away: the actuator is given up on\n");
	}
}

/*
 * The hook's entry (VAYU_HOOK at the end of the file, VAYU_PHASE_AFTER_DEVFS): the switch, and then the service.
 * Nothing at all without vayu_haptic27_ready=1 -- not a line in the log, not a service in the registry.
 */
void
vayu_haptics27_start(void)
{
	if (!vayu_arg("vayu_haptic27_ready")) {
		return;
	}
	(void) vayu_haptics27_ready();
}

/* bsd/dev/vayu_board.c runs every hook of the phase, in link order (bsd/kern/bsd_init.c calls it). */
VAYU_HOOK(VAYU_PHASE_AFTER_DEVFS, haptics27, vayu_haptics27_start);
