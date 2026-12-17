/*
 * HakiosWLAN: the registry entries by which iOS finds the Wi-Fi interface.
 *
 * en0 is made with the BSD interface KPI (bsd/dev/hakios.net.c) and has no IOKit object behind
 * it of its own; iOS looks for two, as IO80211Family would have made them:
 *
 *   - wifid's device is whatever service has the property IO80211InterfaceRole =
 *     "Infrastructure", and IO80211.framework binds to an interface through a service whose
 *     IOInterfaceName is the interface's name. The service has no user client, on purpose:
 *     the framework's attempt to open one fails, it says "Falling back to IOCTL path", and
 *     from then on every request is an ioctl on a socket, which bsd/dev/hakios.apple80211.c
 *     answers.
 *   - SystemConfiguration (SCNetworkInterfaceCopyAll) lists the network interfaces it finds as
 *     objects of the class IONetworkInterface, and calls one a Wi-Fi interface when its parent
 *     is of the class IO80211Controller; type, unit, name and built-in-ness are properties of
 *     the interface, the hardware address one of the controller. configd makes a network
 *     service (DHCP and the rest) for an interface it has listed, and only an interface with a
 *     service can be the one the system routes through -- which wifid waits for after a join
 *     ("failed to become routable interface") before Settings ticks the network.
 *
 * So: a controller of the class IO80211Controller under the platform, and below it one object
 * that is both, an IONetworkInterface with wifid's properties. Both classes are ours, named as
 * IO80211Family and IONetworkingFamily name theirs; neither has anything but properties.
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>

extern "C" void HakiosWLANStart(const char * interface, const uint8_t * address);
extern "C" void HakiosEthernetStart(const char * interface, const uint8_t * address);
extern "C" bool HakiosWLANHostAPStart(const char * interface, const uint8_t * address);
extern "C" void HakiosWLANHostAPStop(void);
extern "C" bool HakiosWLANAWDLStart(const char * interface, const uint8_t * address);
extern "C" void HakiosWLANAWDLStop(void);

class IO80211Controller : public IOService
{
	OSDeclareDefaultStructors(IO80211Controller);
};

OSDefineMetaClassAndStructors(IO80211Controller, IOService);

class IONetworkInterface : public IOService
{
	OSDeclareDefaultStructors(IONetworkInterface);
};

OSDefineMetaClassAndStructors(IONetworkInterface, IOService);

class HakiosWLAN : public IONetworkInterface
{
	OSDeclareDefaultStructors(HakiosWLAN);

public:
	virtual IOReturn newUserClient(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties,
	    IOUserClient ** handler) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(HakiosWLAN, IONetworkInterface);

/*
 * A wired interface (vayu's USB network, en2, bsd/dev/vayu_usbnet.c): SystemConfiguration calls an
 * IFT_ETHER interface whose parent is no radio (nor Bluetooth) plain Ethernet, and configd makes it a
 * service (DHCP) like any other. Properties only, as above.
 */
class IOEthernetController : public IOService
{
	OSDeclareDefaultStructors(IOEthernetController);
};

OSDefineMetaClassAndStructors(IOEthernetController, IOService);

class HakiosEthernet : public IONetworkInterface
{
	OSDeclareDefaultStructors(HakiosEthernet);
};

OSDefineMetaClassAndStructors(HakiosEthernet, IONetworkInterface);

class IO80211Interface : public IONetworkInterface
{
	OSDeclareDefaultStructors(IO80211Interface);
};
OSDefineMetaClassAndStructors(IO80211Interface, IONetworkInterface);

class IO80211VirtualInterface : public IO80211Interface
{
	OSDeclareDefaultStructors(IO80211VirtualInterface);
};
OSDefineMetaClassAndStructors(IO80211VirtualInterface, IO80211Interface);

class HakiosWLANHostAP : public IO80211VirtualInterface
{
	OSDeclareDefaultStructors(HakiosWLANHostAP);
public:
	virtual IOReturn newUserClient(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties,
	    IOUserClient ** handler) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(HakiosWLANHostAP, IO80211VirtualInterface);

IOReturn
HakiosWLANHostAP::newUserClient(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties,
    IOUserClient ** handler)
{
	static unsigned said;
	(void)owningTask; (void)securityID; (void)properties; (void)handler;
	if (said++ < 8) {
		IOLog("HakiosWLANHostAP: user client type %u refused (IOCTL path)\n", (unsigned)type);
	}
	return kIOReturnUnsupported;
}

class IO80211P2PInterface : public IO80211VirtualInterface
{
	OSDeclareDefaultStructors(IO80211P2PInterface);
};
OSDefineMetaClassAndStructors(IO80211P2PInterface, IO80211VirtualInterface);

class HakiosWLANAWDL : public IO80211P2PInterface
{
	OSDeclareDefaultStructors(HakiosWLANAWDL);
public:
	virtual IOReturn newUserClient(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties,
	    IOUserClient ** handler) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(HakiosWLANAWDL, IO80211P2PInterface);

IOReturn
HakiosWLANAWDL::newUserClient(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties,
    IOUserClient ** handler)
{
	static unsigned said;
	(void)owningTask; (void)securityID; (void)properties; (void)handler;
	if (said++ < 8) {
		IOLog("HakiosWLANAWDL: user client type %u refused (IOCTL path)\n", (unsigned)type);
	}
	return kIOReturnUnsupported;
}

static IOService * publish(IOService * service, IOService * provider, const char * name);
static IO80211Controller * g_hostap_controller;
static HakiosWLANHostAP * g_hostap;
static IO80211Controller * g_awdl_controller;
static HakiosWLANAWDL * g_awdl;

bool
HakiosWLANAWDLStart(const char * interface, const uint8_t * address)
{
	IOService * platform = IOService::getPlatform();
	IO80211Controller * controller;
	HakiosWLANAWDL * awdl_if;
	OSData * mac;
	OSNumber * number;

	if (interface == NULL || address == NULL || platform == NULL) {
		return false;
	}
	if (g_awdl != NULL) {
		return true;
	}
	if (g_awdl_controller == NULL) {
		controller = OSTypeAlloc(IO80211Controller);
		if (controller == NULL || !controller->init()) {
			OSSafeReleaseNULL(controller);
			return false;
		}
		if ((mac = OSData::withBytes(address, 6)) != NULL) {
			controller->setProperty("IOMACAddress", mac);
			mac->release();
		}
		controller->setProperty("IOBuiltin", true);
		if ((controller = (IO80211Controller *)publish(controller, platform, "HakiosWLANAWDLController")) == NULL) {
			return false;
		}
		g_awdl_controller = controller;
	}
	awdl_if = OSTypeAlloc(HakiosWLANAWDL);
	if (awdl_if == NULL || !awdl_if->init()) {
		OSSafeReleaseNULL(awdl_if);
		return false;
	}
	awdl_if->setProperty("IOInterfaceName", interface);
	awdl_if->setProperty("BSD Name", interface);
	awdl_if->setProperty("IOInterfaceNamePrefix", "awdl");
	if ((number = OSNumber::withNumber(6ULL, 32)) != NULL) {
		awdl_if->setProperty("IOInterfaceType", number);
		number->release();
	}
	if ((number = OSNumber::withNumber(0ULL, 32)) != NULL) {
		awdl_if->setProperty("IOInterfaceUnit", number);
		number->release();
	}
	awdl_if->setProperty("IOBuiltin", true);
	awdl_if->setProperty("IO80211InterfaceRole", "AWDL");
	awdl_if->setProperty("IO80211VirtualInterfaceRole", "AWDL");
	awdl_if->setProperty("IO80211VirtualInterfaceParent", "HakiosWLAN");
	if (publish(awdl_if, g_awdl_controller, "HakiosWLANAWDL") == NULL) {
		IOLog("HakiosWLANAWDL: %s did not start\n", interface);
		return false;
	}
	g_awdl = awdl_if;
	IOLog("HakiosWLANAWDL: %s published (IO80211P2PInterface, role AWDL)\n", interface);
	return true;
}

void
HakiosWLANAWDLStop(void)
{
	if (g_awdl != NULL) {
		g_awdl->terminate();
		OSSafeReleaseNULL(g_awdl);
	}
	if (g_awdl_controller != NULL) {
		g_awdl_controller->terminate();
		OSSafeReleaseNULL(g_awdl_controller);
	}
}

bool
HakiosWLANHostAPStart(const char * interface, const uint8_t * address)
{
	IOService * platform = IOService::getPlatform();
	IO80211Controller * controller;
	HakiosWLANHostAP * ap;
	OSData * mac;
	OSNumber * number;
	char prefix[3];
	unsigned unit = 0;
	size_t length = 0;

	if (interface == NULL || address == NULL || platform == NULL) {
		return false;
	}
	while (interface[length] != 0) {
		length++;
	}
	if (length < 3) {
		return false;
	}
	if (g_hostap != NULL) {
		return true;
	}
	prefix[0] = interface[0];
	prefix[1] = interface[1];
	prefix[2] = 0;
	for (size_t i = 2; i < length && interface[i] >= '0' && interface[i] <= '9'; i++) {
		unit = unit * 10U + (unsigned)(interface[i] - '0');
	}
	if (g_hostap_controller == NULL) {
		controller = OSTypeAlloc(IO80211Controller);
		if (controller == NULL || !controller->init()) {
			OSSafeReleaseNULL(controller);
			return false;
		}
		if ((mac = OSData::withBytes(address, 6)) != NULL) {
			controller->setProperty("IOMACAddress", mac);
			mac->release();
		}
		controller->setProperty("IOBuiltin", true);
		if ((controller = (IO80211Controller *)publish(controller, platform, "HakiosWLANHostAPController")) == NULL) {
			return false;
		}
		g_hostap_controller = controller;
	}
	ap = OSTypeAlloc(HakiosWLANHostAP);
	if (ap == NULL || !ap->init()) {
		OSSafeReleaseNULL(ap);
		return false;
	}
	ap->setProperty("IOInterfaceName", interface);
	ap->setProperty("BSD Name", interface);
	ap->setProperty("IOInterfaceNamePrefix", prefix);
	if ((number = OSNumber::withNumber(6ULL, 32)) != NULL) {
		ap->setProperty("IOInterfaceType", number);
		number->release();
	}
	if ((number = OSNumber::withNumber((unsigned long long)unit, 32)) != NULL) {
		ap->setProperty("IOInterfaceUnit", number);
		number->release();
	}
	ap->setProperty("IOBuiltin", true);
	ap->setProperty("IO80211InterfaceRole", "HostAP");
	ap->setProperty("IO80211VirtualInterfaceRole", "HostAP");
	ap->setProperty("IO80211VirtualInterfaceParent", "HakiosWLAN");
	if (publish(ap, g_hostap_controller, "HakiosWLANHostAP") == NULL) {
		IOLog("HakiosWLANHostAP: %s did not start\n", interface);
		return false;
	}
	g_hostap = ap;
	IOLog("HakiosWLANHostAP: %s published (role HostAP)\n", interface);
	return true;
}

void
HakiosWLANHostAPStop(void)
{
	if (g_hostap == NULL) {
		return;
	}
	g_hostap->terminate(kIOServiceSynchronous);
	g_hostap->release();
	g_hostap = NULL;
	IOLog("HakiosWLANHostAP: ap1 service removed\n");
}

/* There is none (see the top); that somebody asked shows that the service was found. */
IOReturn
HakiosWLAN::newUserClient(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties, IOUserClient ** handler)
{
	static unsigned said;

	if (said++ < 8) {
		IOLog("HakiosWLAN: a user client of type %u is asked for: there is none\n", (unsigned) type);
	}
	return kIOReturnUnsupported;
}

/* attach, start, register: the service, or NULL */
static IOService *
publish(IOService * service, IOService * provider, const char * name)
{
	if (service == NULL || !service->attach(provider)) {
		OSSafeReleaseNULL(service);
		return NULL;
	}
	service->setName(name);
	if (!service->start(provider)) {
		service->detach(provider);
		service->release();
		return NULL;
	}
	service->registerService();
	return service;
}

/* Once, when the interface of a radio exists. */
void
HakiosWLANStart(const char * interface, const uint8_t * address)
{
	IOService * platform = IOService::getPlatform();
	IO80211Controller * controller = OSTypeAlloc(IO80211Controller);
	HakiosWLAN * wlan = OSTypeAlloc(HakiosWLAN);
	OSData * mac;
	OSNumber * number;

	if (platform == NULL || controller == NULL || wlan == NULL || !controller->init() || !wlan->init()) {
		OSSafeReleaseNULL(controller);
		OSSafeReleaseNULL(wlan);
		IOLog("HakiosWLAN: cannot create the services\n");
		return;
	}
	if ((mac = OSData::withBytes(address, 6)) != NULL) {
		controller->setProperty("IOMACAddress", mac);
		mac->release();
	}
	controller->setProperty("IOBuiltin", true);
	if ((controller = (IO80211Controller *) publish(controller, platform, "HakiosWLANController")) == NULL) {
		wlan->release();
		IOLog("HakiosWLAN: the controller did not start\n");
		return;
	}

	wlan->setProperty("IOInterfaceName", interface);
	wlan->setProperty("BSD Name", interface);
	wlan->setProperty("IOInterfaceNamePrefix", "en");
	if ((number = OSNumber::withNumber(6ULL, 32)) != NULL) {        /* IFT_ETHER */
		wlan->setProperty("IOInterfaceType", number);
		number->release();
	}
	if ((number = OSNumber::withNumber((unsigned long long) (interface[2] - '0'), 32)) != NULL) {
		wlan->setProperty("IOInterfaceUnit", number);
		number->release();
	}
	wlan->setProperty("IOBuiltin", true);
	wlan->setProperty("IOPrimaryInterface", true);
	wlan->setProperty("IO80211InterfaceRole", "Infrastructure");
	if (publish(wlan, controller, "HakiosWLAN") == NULL) {
		IOLog("HakiosWLAN: the service did not start\n");
	} else {
		wlan->release();
	}
	controller->release();
}

/* Once, when a wired interface exists (named enN, N one digit). */
void
HakiosEthernetStart(const char * interface, const uint8_t * address)
{
	IOService * platform = IOService::getPlatform();
	IOEthernetController * controller = OSTypeAlloc(IOEthernetController);
	HakiosEthernet * ether = OSTypeAlloc(HakiosEthernet);
	OSData * mac;
	OSNumber * number;

	if (platform == NULL || controller == NULL || ether == NULL || !controller->init() || !ether->init()) {
		OSSafeReleaseNULL(controller);
		OSSafeReleaseNULL(ether);
		IOLog("HakiosEthernet: cannot create the services\n");
		return;
	}
	if ((mac = OSData::withBytes(address, 6)) != NULL) {
		controller->setProperty("IOMACAddress", mac);
		mac->release();
	}
	controller->setProperty("IOBuiltin", true);
	if ((controller = (IOEthernetController *) publish(controller, platform, "HakiosEthernetController")) == NULL) {
		ether->release();
		IOLog("HakiosEthernet: the controller did not start\n");
		return;
	}

	ether->setProperty("IOInterfaceName", interface);
	ether->setProperty("BSD Name", interface);
	ether->setProperty("IOInterfaceNamePrefix", "en");
	if ((number = OSNumber::withNumber(6ULL, 32)) != NULL) {        /* IFT_ETHER */
		ether->setProperty("IOInterfaceType", number);
		number->release();
	}
	if ((number = OSNumber::withNumber((unsigned long long) (interface[2] - '0'), 32)) != NULL) {
		ether->setProperty("IOInterfaceUnit", number);
		number->release();
	}
	ether->setProperty("IOBuiltin", true);
	if (publish(ether, controller, "HakiosEthernet") == NULL) {
		IOLog("HakiosEthernet: the service did not start\n");
	} else {
		ether->release();
		IOLog("HakiosEthernet: %s published (configd may make a service of it)\n", interface);
	}
	controller->release();
}
