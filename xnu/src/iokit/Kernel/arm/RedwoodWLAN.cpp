/*
 * RedwoodWLAN: the registry entries by which iOS finds the Wi-Fi interface.
 *
 * en0 is made with the BSD interface KPI (bsd/dev/redwood_net.c) and has no IOKit object behind
 * it of its own; iOS looks for two, as IO80211Family would have made them:
 *
 *   - wifid's device is whatever service has the property IO80211InterfaceRole =
 *     "Infrastructure", and IO80211.framework binds to an interface through a service whose
 *     IOInterfaceName is the interface's name. The service has no user client, on purpose:
 *     the framework's attempt to open one fails, it says "Falling back to IOCTL path", and
 *     from then on every request is an ioctl on a socket, which bsd/dev/redwood_apple80211.c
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

extern "C" void RedwoodWLANStart(const char * interface, const uint8_t * address);
extern "C" void RedwoodWLANStartVirtual(const char * interface, const uint8_t * address, const char * role);
extern "C" void RedwoodWLANStopVirtual(void);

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

class RedwoodWLAN : public IONetworkInterface
{
	OSDeclareDefaultStructors(RedwoodWLAN);

public:
	virtual IOReturn newUserClient(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties,
	    IOUserClient ** handler) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(RedwoodWLAN, IONetworkInterface);

class IO80211VirtualInterface : public IOService
{
	OSDeclareDefaultStructors(IO80211VirtualInterface);

public:
	virtual IOReturn newUserClient(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties,
	    IOUserClient ** handler) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(IO80211VirtualInterface, IOService);

IOReturn
IO80211VirtualInterface::newUserClient(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties, IOUserClient ** handler)
{
	return kIOReturnUnsupported;
}

/* There is none (see the top); that somebody asked shows that the service was found. */
IOReturn
RedwoodWLAN::newUserClient(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties, IOUserClient ** handler)
{
	static unsigned said;

	if (said++ < 8) {
		IOLog("RedwoodWLAN: a user client of type %u is asked for: there is none\n", (unsigned) type);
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

static IO80211Controller * g_controller = NULL;
static IO80211VirtualInterface * g_virtual_ap = NULL;

/* Once, when the interface of a radio exists. */
void
RedwoodWLANStart(const char * interface, const uint8_t * address)
{
	IOService * platform = IOService::getPlatform();
	IO80211Controller * controller = OSTypeAlloc(IO80211Controller);
	RedwoodWLAN * wlan = OSTypeAlloc(RedwoodWLAN);
	OSData * mac;
	OSNumber * number;

	if (platform == NULL || controller == NULL || wlan == NULL || !controller->init() || !wlan->init()) {
		OSSafeReleaseNULL(controller);
		OSSafeReleaseNULL(wlan);
		IOLog("RedwoodWLAN: cannot create the services\n");
		return;
	}
	if ((mac = OSData::withBytes(address, 6)) != NULL) {
		controller->setProperty("IOMACAddress", mac);
		mac->release();
	}
	controller->setProperty("IOBuiltin", true);
	if ((controller = (IO80211Controller *) publish(controller, platform, "RedwoodWLANController")) == NULL) {
		wlan->release();
		IOLog("RedwoodWLAN: the controller did not start\n");
		return;
	}
	g_controller = controller; /* keep retained reference for virtual interfaces */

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
	if (publish(wlan, controller, "RedwoodWLAN") == NULL) {
		IOLog("RedwoodWLAN: the service did not start\n");
	} else {
		wlan->release();
	}
}

/* TEL-08: publish virtual SoftAP interface (ap1) under IO80211Controller. */
void
RedwoodWLANStartVirtual(const char * interface, const uint8_t * address, const char * role)
{
	if (g_controller == NULL) {
		IOLog("RedwoodWLAN: cannot create virtual %s without controller\n", interface);
		return;
	}
	if (g_virtual_ap != NULL) {
		return;
	}
	IO80211VirtualInterface * vap = OSTypeAlloc(IO80211VirtualInterface);
	OSData * mac;
	OSNumber * number;

	if (vap == NULL || !vap->init()) {
		OSSafeReleaseNULL(vap);
		IOLog("RedwoodWLAN: cannot alloc virtual %s\n", interface);
		return;
	}
	vap->setProperty("IOInterfaceName", interface);
	vap->setProperty("BSD Name", interface);
	vap->setProperty("IOInterfaceNamePrefix", "ap");
	if ((number = OSNumber::withNumber(6ULL, 32)) != NULL) {        /* IFT_ETHER */
		vap->setProperty("IOInterfaceType", number);
		number->release();
	}
	if ((number = OSNumber::withNumber(1ULL, 32)) != NULL) {
		vap->setProperty("IOInterfaceUnit", number);
		number->release();
	}
	if ((mac = OSData::withBytes(address, 6)) != NULL) {
		vap->setProperty("IOMACAddress", mac);
		mac->release();
	}
	vap->setProperty("IOBuiltin", true);
	vap->setProperty("IO80211InterfaceRole", "AP");
	vap->setProperty("IO80211VirtualInterfaceRole", role != NULL ? role : "SoftAP");
	if (publish(vap, g_controller, "RedwoodWLANAP") == NULL) {
		IOLog("RedwoodWLAN: virtual %s did not start\n", interface);
	} else {
		g_virtual_ap = vap; /* keep retained reference until StopVirtual */
		IOLog("RedwoodWLAN: published virtual %s (role=%s)\n", interface, role != NULL ? role : "SoftAP");
	}
}

void
RedwoodWLANStopVirtual(void)
{
	if (g_virtual_ap != NULL) {
		g_virtual_ap->terminate(kIOServiceSynchronous);
		g_virtual_ap->release();
		g_virtual_ap = NULL;
	}
}
