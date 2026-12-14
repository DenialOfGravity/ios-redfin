/*
 * NET-07: In-kernel IOHIDResource, IOHIDResourceUserClient and IOHIDUserDevice.
 *
 * Implements the Apple IOHIDFamily user-device ABI expected by iOS 16.7 IOKit.framework
 * (IOHIDUserDeviceCreateWithOptions / HandleReport / GetReport / SetReport) so bluetoothd
 * creates real HID services for paired Bluetooth keyboards, mice and game controllers and
 * backboardd / GameController.framework receive their events natively with zero changes
 * to Apple binaries.
 */
#ifndef _IOKIT_HID_IOHIDRESOURCE_H
#define _IOKIT_HID_IOHIDRESOURCE_H

#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOSharedDataQueue.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOCommandGate.h>
#include "IOHIDEventService.h"

enum {
	kIOHIDResourceUserClientMethodCreate             = 0,
	kIOHIDResourceUserClientMethodTerminate          = 1,
	kIOHIDResourceUserClientMethodHandleReport       = 2,
	kIOHIDResourceUserClientMethodPostReportResponse = 3,
	kIOHIDResourceUserClientMethodReserved4          = 4,
	kIOHIDResourceUserClientMethodReleaseMemory      = 5,
	kIOHIDResourceUserClientNumMethods               = 6
};

enum {
	kIOHIDResourceReportDirectionIn  = 0, /* GetReport */
	kIOHIDResourceReportDirectionOut = 1  /* SetReport */
};

/*
 * Exact 24-byte wire header read by iOS 16.7 IOKit.framework __IOHIDUserDeviceQueueCallback:
 *   entry->data[0x00] (u32): direction (0=GetReport, 1=SetReport)
 *   entry->data[0x04] (u32): reportType (0=Input, 1=Output, 2=Feature)
 *   entry->data[0x08] (u32): (reportID << 8) | flags (bit 0 = OOL)
 *   entry->data[0x0c] (u32): length
 *   entry->data[0x10] (u64): token (unaligned 8-byte token echoed back via selector 3)
 *   entry->data[0x18...]:    inline report payload for SetReport
 */
struct __attribute__((packed)) IOHIDResourceDataQueueHeader {
	uint32_t direction;
	uint32_t type;
	uint32_t flagsAndReportID;
	uint32_t length;
	uint64_t token;
};

#define kIOHIDUserMaxFields     192
#define kIOHIDUserMaxOutFields  32
#define kIOHIDUserMaxKeys       32
#define kIOHIDUserMaxAppPairs   8

struct SweetHidField {
	uint8_t  reportID;
	uint16_t bitOffset;
	uint8_t  bitSize;
	uint16_t count;
	uint16_t usagePage;
	uint32_t usageMin;
	uint32_t usageMax;
	int32_t  logicalMin;
	int32_t  logicalMax;
	uint8_t  isRelative;
	uint8_t  isArray;
	uint8_t  isConst;
	uint8_t  isSigned;
	uint16_t appUsagePage;
	uint16_t appUsage;
};

struct SweetHidKeyState {
	uint8_t  reportID;
	uint16_t usagePage;
	uint32_t usage;
};

class IOHIDResourceUserClient;

class IOHIDUserDevice : public IOHIDEventService
{
	OSDeclareDefaultStructors(IOHIDUserDevice);

public:
	bool initWithProperties(OSDictionary *properties, IOHIDResourceUserClient *uc, uint32_t options);
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;

	virtual IOReturn setProperties(OSObject *properties) APPLE_KEXT_OVERRIDE;
	virtual IOReturn setElementValue(UInt32 usagePage, UInt32 usage, UInt32 value) APPLE_KEXT_OVERRIDE;

	virtual UInt32 getPrimaryUsagePage() APPLE_KEXT_OVERRIDE;
	virtual UInt32 getPrimaryUsage() APPLE_KEXT_OVERRIDE;
	virtual OSString *getTransport() APPLE_KEXT_OVERRIDE;
	virtual OSString *getProduct() APPLE_KEXT_OVERRIDE;
	virtual UInt32 getVendorID() APPLE_KEXT_OVERRIDE;
	virtual UInt32 getProductID() APPLE_KEXT_OVERRIDE;
	virtual UInt32 getReportInterval() APPLE_KEXT_OVERRIDE;

	IOReturn handleReport(uint64_t timestamp, const uint8_t *data, size_t len);
	IOReturn getReport(uint32_t reportType, uint8_t reportID, uint8_t *buf, size_t *len, uint32_t timeoutMs);
	IOReturn setReport(uint32_t reportType, uint8_t reportID, const uint8_t *data, size_t len, uint32_t timeoutMs);
	void     detachUserClient(void);

private:
	void parseReportDescriptor(const uint8_t *desc, size_t len);
	void dispatchKeyboardReport(uint64_t ts, uint8_t reportID, const uint8_t *payload, size_t plen);
	void dispatchPointerReport(uint64_t ts, uint8_t reportID, const uint8_t *payload, size_t plen);
	void dispatchGamepadReport(uint64_t ts, uint8_t reportID, const uint8_t *payload, size_t plen);

	OSDictionary            *_initProps;
	IOHIDResourceUserClient *_uc;
	IOLock                  *_stateLock;
	uint32_t                 _createOptions;
	uint32_t                 _vendorID;
	uint32_t                 _productID;
	uint32_t                 _primaryUsagePage;
	uint32_t                 _primaryUsage;
	uint32_t                 _reportInterval;
	uint32_t                 _requestTimeoutMs;
	bool                     _hasReportIDs;
	bool                     _isKeyboard;
	bool                     _isPointer;
	bool                     _isGamepad;

	SweetHidField            _fields[kIOHIDUserMaxFields];
	uint32_t                 _numFields;
	SweetHidField            _outFields[kIOHIDUserMaxOutFields];
	uint32_t                 _numOutFields;

	uint16_t                 _appPages[kIOHIDUserMaxAppPairs];
	uint16_t                 _appUsages[kIOHIDUserMaxAppPairs];
	uint32_t                 _numAppPairs;

	SweetHidKeyState         _pressedKeys[kIOHIDUserMaxKeys];
	uint32_t                 _numPressedKeys;
	uint32_t                 _prevButtons;
	uint8_t                  _ledState;
};

class IOHIDResource : public IOService
{
	OSDeclareDefaultStructors(IOHIDResource);

public:
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
	    OSDictionary *properties, IOUserClient **handler) APPLE_KEXT_OVERRIDE;
};

class IOHIDResourceUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(IOHIDResourceUserClient);

public:
	virtual bool initWithTask(task_t owningTask, void *securityID, UInt32 type) APPLE_KEXT_OVERRIDE;
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;

	virtual IOService *getService(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn setProperties(OSObject *properties) APPLE_KEXT_OVERRIDE;
	virtual IOReturn registerNotificationPort(mach_port_t port, UInt32 type, UInt32 refCon) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
	    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) APPLE_KEXT_OVERRIDE;

	IOReturn enqueueReportRequest(uint32_t direction, uint32_t reportType, uint8_t reportID,
	    const uint8_t *outData, size_t outLen, uint8_t *inBuf, size_t *inLen, uint32_t timeoutMs);

public:
	static IOReturn _createDevice(IOHIDResourceUserClient *target, void *ref, IOExternalMethodArguments *args);
	static IOReturn _terminateDevice(IOHIDResourceUserClient *target, void *ref, IOExternalMethodArguments *args);
	static IOReturn _handleReport(IOHIDResourceUserClient *target, void *ref, IOExternalMethodArguments *args);
	static IOReturn _postReportResponse(IOHIDResourceUserClient *target, void *ref, IOExternalMethodArguments *args);
	static IOReturn _noop(IOHIDResourceUserClient *target, void *ref, IOExternalMethodArguments *args);

private:
	void terminateOwnedDevice(void);

	IOHIDResource      *_owner;
	IOHIDUserDevice    *_device;
	IOSharedDataQueue  *_queue;
	IOWorkLoop         *_workLoop;
	IOCommandGate      *_gate;
	IOLock             *_reqLock;
	mach_port_t         _notifyPort;

	/* Pending synchronous GetReport/SetReport request */
	bool                _reqPending;
	bool                _reqDone;
	uint64_t            _reqToken;
	IOReturn            _reqStatus;
	uint8_t            *_reqInBuf;
	size_t              _reqInCap;
	size_t              _reqInGot;
	uint64_t            _nextToken;
};

#endif /* _IOKIT_HID_IOHIDRESOURCE_H */
