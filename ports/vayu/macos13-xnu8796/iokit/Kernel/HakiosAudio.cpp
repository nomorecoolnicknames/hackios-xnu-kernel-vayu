/*
 * macos_audio_full=1: the PCM sink (/dev/hakios-audio, bsd/dev/hakios.audio.c) and the handset microphone's
 * capture (/dev/hakios-mic, bsd/dev/vayu_audio.c) as one IOKit user client, for the macOS audio plug-in
 * (userland/src/HakiosAudioPlugin.c). Its host process is the audio server, which the HAL's contract says may be
 * sandboxed, so the plug-in declares this service in its Info.plist and opens it by name instead of a device.
 *
 * Nothing of this exists unless the boot argument asks for it, and only in the macOS ABI's own platform expert
 * (iokit/Kernel/GenericARMPE.cpp calls HakiosAudioStart()): without the argument the service is not published,
 * the plug-in's factory finds nothing and CoreAudio sees no device of ours -- the base behaviour, unchanged.
 *
 * The path behind it is the one the character devices use, with its own protection: the sink's guard
 * (hakios.guard.c) limits peaks and the amplifiers' volume is the kernel's (hakios_audio_user_volume(), the same
 * ioctl the iOS plug-in makes). Neither call here waits: the writer is the audio server's real-time thread.
 *
 * IOKit's build has none of bsd's own headers on its include path -- only the ones bsd exports -- so the ABI and
 * the two declarations are taken by path, as iokit/Kernel/HakiosAPFSMedia.cpp takes apfs_media.h; every bsd
 * header here is declarations or macros only, and the includes are inside extern "C" so that the functions it
 * declares are the C ones bsd/dev/vayu_audio.c and bsd/dev/hakios.audio.c define.
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>

extern "C" {
#include "../../bsd/sys/hakios.audio.uc.h"
#include "../../bsd/sys/hakios.audio.h"
#include "../../bsd/sys/vayu_audio.h"
#include "../../bsd/sys/vayu_mac13_audio_f44_logic.h"
}

/* F44-06: strictly opt-in behind macos_audio_f44=1 (or individual switches, default 0). */
static bool gF44MicRefcount = false;
static bool gF44DropAcct = false;
static IOLock *gMicRefLock = NULL;
static uint32_t gMicActiveClients = 0;
static struct vayu_mac13_mic_refcount gMicRefState = { 0 };

static void
hakios_audio_f44_init_flags(void)
{
	struct vayu_mac13_f44_flags_in in;
	struct vayu_mac13_f44_flags out;

	memset(&in, 0, sizeof(in));
	in.f44_master_explicit = PE_parse_boot_argn("macos_audio_f44", &in.f44_master_arg, sizeof(in.f44_master_arg));
	in.mic_refcount_explicit = PE_parse_boot_argn("macos_audio_mic_refcount", &in.mic_refcount_arg, sizeof(in.mic_refcount_arg));
	in.drop_acct_explicit = PE_parse_boot_argn("macos_audio_drop_acct", &in.drop_acct_arg, sizeof(in.drop_acct_arg));
	out = vayu_mac13_resolve_f44_flags(&in);
	gF44MicRefcount = out.mic_refcount;
	gF44DropAcct = out.drop_acct;
	if (gMicRefLock == NULL) {
		gMicRefLock = IOLockAlloc();
	}
}

class HakiosAudioDevice : public IOService {
	OSDeclareDefaultStructors(HakiosAudioDevice);
public:
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
};

class HakiosAudioUserClient : public IOUserClient {
	OSDeclareDefaultStructors(HakiosAudioUserClient);
private:
	bool fMicWanted;
	struct vayu_mac13_mic_client fMicClient;
public:
	virtual bool initWithTask(task_t owningTask, void *securityID, UInt32 type,
	    OSDictionary *properties) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
	    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(HakiosAudioDevice, IOService);
OSDefineMetaClassAndStructors(HakiosAudioUserClient, IOUserClient);

bool
HakiosAudioDevice::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	hakios_audio_f44_init_flags();
	setProperty(kIOUserClientClassKey, HAKIOS_AUDIO_USERCLIENT);
	setName(HAKIOS_AUDIO_SERVICE);
	registerService();
	IOLog("hakios-audio: " HAKIOS_AUDIO_SERVICE " registered (macos_audio_full=1, f44_mic_refcount=%u, f44_drop_acct=%u), ABI %u, %u Hz, %u channels\n",
	    gF44MicRefcount ? 1u : 0u, gF44DropAcct ? 1u : 0u, HAKIOS_AUDIO_ABI, HAKIOS_AUDIO_RATE, HAKIOS_AUDIO_CHANNELS);
	return true;
}

bool
HakiosAudioUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type,
    OSDictionary *properties)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) {
		return false;
	}
	fMicWanted = false;
	fMicClient.mic_wanted = false;
	return true;
}

IOReturn
HakiosAudioUserClient::clientClose(void)
{
	/* F44-06 A2: only stop capture when this client actually held a mic request AND gMicActiveClients hits 0. */
	if (gF44MicRefcount) {
		enum vayu_mac13_mic_action action = VAYU_MAC13_MIC_NOOP;
		uint32_t remaining = 0;

		if (gMicRefLock != NULL) {
			IOLockLock(gMicRefLock);
		}
		if (fMicWanted) {
			action = vayu_mac13_mic_client_close(&gMicRefState, &fMicClient);
			gMicActiveClients = gMicRefState.active_clients;
			fMicWanted = fMicClient.mic_wanted;
		}
		remaining = gMicActiveClients;
		if (gMicRefLock != NULL) {
			IOLockUnlock(gMicRefLock);
		}
		if (action == VAYU_MAC13_MIC_STOP && remaining == 0) {
			vayu_audio_mic_want(false);
		}
	} else {
		/* Legacy default (macos_audio_f44=0). */
		vayu_audio_mic_want(false);
	}
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

/* The playback: whole frames, or nothing; what the sink cannot take is refused, never waited for. */
static IOReturn
hakios_audio_uc_write(IOExternalMethodArguments *arguments)
{
	IOMemoryDescriptor *input = arguments->structureInputDescriptor;
	uint64_t bytes = input != NULL ? input->getLength() : arguments->structureInputSize;
	int16_t frames[HAKIOS_AUDIO_UC_MAX_FRAMES * HAKIOS_AUDIO_CHANNELS];

	if (arguments->scalarInputCount != 0 || arguments->scalarOutputCount != 1 || arguments->structureOutputSize != 0 ||
	    arguments->structureOutputDescriptor != NULL || bytes == 0 || bytes > sizeof(frames) ||
	    bytes % HAKIOS_AUDIO_FRAME != 0 || (input == NULL && arguments->structureInput == NULL)) {
		return kIOReturnBadArgument;
	}
	if (input != NULL) {
		IOReturn status = input->prepare();
		uint64_t copied;

		if (status != kIOReturnSuccess) {
			return status;
		}
		copied = input->readBytes(0, frames, bytes);
		input->complete();
		if (copied != bytes) {
			return kIOReturnUnderrun;
		}
	} else {
		memcpy(frames, arguments->structureInput, (size_t)bytes);
	}
	uint32_t requested = (uint32_t)(bytes / HAKIOS_AUDIO_FRAME);
	uint32_t taken = requested;

	if (gF44DropAcct) {
		if (hakios_audio_user_write_ex(frames, requested, &taken) != 0) {
			return kIOReturnNotReady;
		}
		arguments->scalarOutput[0] = taken;
		return kIOReturnSuccess;
	}
	if (hakios_audio_user_write(frames, requested) != 0) {
		return kIOReturnNotReady;
	}
	arguments->scalarOutput[0] = requested;
	return kIOReturnSuccess;
}

/* The capture: what the ring holds now, never more than the caller asked for and never waiting. */
static IOReturn
hakios_audio_uc_mic_read(IOExternalMethodArguments *arguments, uint32_t wanted)
{
	int16_t samples[HAKIOS_AUDIO_UC_MAX_FRAMES];
	uint32_t frames;

	if (arguments->scalarInputCount != 1 || arguments->scalarOutputCount != 1 || arguments->structureInputSize != 0 ||
	    arguments->structureInputDescriptor != NULL || arguments->structureOutputDescriptor != NULL ||
	    arguments->structureOutput == NULL || arguments->structureOutputSize != wanted * sizeof(int16_t)) {
		return kIOReturnBadArgument;
	}
	frames = vayu_audio_mic_read(samples, wanted);
	if (frames != 0) {
		memcpy(arguments->structureOutput, samples, (size_t)frames * sizeof(int16_t));
	}
	arguments->scalarOutput[0] = frames;
	return kIOReturnSuccess;
}

IOReturn
HakiosAudioUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
    IOExternalMethodDispatch * dispatch __unused, OSObject * target __unused, void * reference __unused)
{
	if (arguments == NULL || isInactive()) {
		return kIOReturnNotReady;
	}
	switch (selector) {
	case HAKIOS_AUDIO_UC_STATUS:
		if (arguments->scalarInputCount != 0 || arguments->structureInputSize != 0 ||
		    arguments->structureInputDescriptor != NULL || arguments->structureOutputSize != 0 ||
		    arguments->structureOutputDescriptor != NULL || arguments->scalarOutputCount != 3) {
			return kIOReturnBadArgument;
		}
		arguments->scalarOutput[0] = HAKIOS_AUDIO_ABI;
		arguments->scalarOutput[1] = HAKIOS_AUDIO_RATE;
		arguments->scalarOutput[2] = HAKIOS_AUDIO_CHANNELS;
		return kIOReturnSuccess;
	case HAKIOS_AUDIO_UC_WRITE:
		return hakios_audio_uc_write(arguments);
	case HAKIOS_AUDIO_UC_VOLUME:
		if (arguments->scalarInputCount != 2 || arguments->scalarOutputCount != 0 ||
		    arguments->structureInputSize != 0 || arguments->structureInputDescriptor != NULL ||
		    arguments->structureOutputSize != 0 || arguments->structureOutputDescriptor != NULL ||
		    arguments->scalarInput[0] > 48 * 8 || arguments->scalarInput[1] > 1) {
			return kIOReturnBadArgument;
		}
		return hakios_audio_user_volume((uint32_t)arguments->scalarInput[0], (uint32_t)arguments->scalarInput[1]) == 0 ?
		    kIOReturnSuccess : kIOReturnNotReady;
	case HAKIOS_AUDIO_UC_MIC_OPEN:
		if (arguments->scalarInputCount != 1 || arguments->scalarOutputCount != 0 ||
		    arguments->structureInputSize != 0 || arguments->structureInputDescriptor != NULL ||
		    arguments->structureOutputSize != 0 || arguments->structureOutputDescriptor != NULL ||
		    arguments->scalarInput[0] > 1) {
			return kIOReturnBadArgument;
		}
		if (gF44MicRefcount) {
			bool want = arguments->scalarInput[0] != 0;
			enum vayu_mac13_mic_action action = VAYU_MAC13_MIC_NOOP;
			uint32_t remaining = 0;

			if (gMicRefLock != NULL) {
				IOLockLock(gMicRefLock);
			}
			action = vayu_mac13_mic_client_set(&gMicRefState, &fMicClient, want);
			gMicActiveClients = gMicRefState.active_clients;
			fMicWanted = fMicClient.mic_wanted;
			remaining = gMicActiveClients;
			if (gMicRefLock != NULL) {
				IOLockUnlock(gMicRefLock);
			}
			if (action == VAYU_MAC13_MIC_START) {
				vayu_audio_mic_want(true);
			} else if (action == VAYU_MAC13_MIC_STOP && remaining == 0) {
				vayu_audio_mic_want(false);
			}
		} else {
			vayu_audio_mic_want(arguments->scalarInput[0] != 0);
		}
		return kIOReturnSuccess;
	case HAKIOS_AUDIO_UC_MIC_READ:
		if (arguments->scalarInputCount != 1 || arguments->scalarInput[0] == 0 ||
		    arguments->scalarInput[0] > HAKIOS_AUDIO_UC_MAX_FRAMES) {
			return kIOReturnBadArgument;
		}
		return hakios_audio_uc_mic_read(arguments, (uint32_t)arguments->scalarInput[0]);
	default:
		return kIOReturnUnsupported;
	}
}

void
HakiosAudioStart(IOService *provider)
{
	uint32_t enabled = 0;
	HakiosAudioDevice *device;

	if (!PE_parse_boot_argn("macos_audio_full", &enabled, sizeof(enabled)) || enabled == 0) {
		return;
	}
	device = new HakiosAudioDevice;
	if (device == NULL || !device->init() || !device->attach(provider)) {
		if (device != NULL) {
			device->release();
		}
		return;
	}
	/* (as MiniAppleStockholm.cpp's publishNode(): the registry's reference is the one that keeps it) */
	if (!device->start(provider)) {
		device->detach(provider);
	}
	device->release();
}
