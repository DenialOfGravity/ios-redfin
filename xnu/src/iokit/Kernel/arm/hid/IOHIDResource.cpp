/*
 * NET-07: In-kernel IOHIDResource, IOHIDResourceUserClient and IOHIDUserDevice.
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOKitKeys.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSCollectionIterator.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSerialize.h>
#include <libkern/c++/OSString.h>
#include <libkern/OSAtomic.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>

#include "IOHIDResource.h"
#include "IOHIDEvent.h"
#include "IOHIDKeys.h"
#include "IOHIDDeviceKeys.h"
#include "IOHIDDeviceTypes.h"
#include "IOHIDPrivateKeys.h"
#include "IOHIDUsageTables.h"

extern "C" uint64_t mach_absolute_time(void);

static struct {
	volatile SInt64 created;
	volatile SInt64 active;
	volatile SInt64 reports;
	volatile SInt64 kbd_events;
	volatile SInt64 ptr_events;
	volatile SInt64 scroll_events;
	volatile SInt64 gc_events;
	volatile SInt64 req_sent;
	volatile SInt64 req_done;
} gHidResStats;

extern "C" {
static int
sysctl_hid_resource_stats SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[256];
	int n = snprintf(buf, sizeof(buf),
	    "created=%lld active=%lld reports=%lld kbd=%lld ptr=%lld scroll=%lld gc=%lld req=%lld/%lld",
	    (long long)gHidResStats.created, (long long)gHidResStats.active,
	    (long long)gHidResStats.reports, (long long)gHidResStats.kbd_events,
	    (long long)gHidResStats.ptr_events, (long long)gHidResStats.scroll_events,
	    (long long)gHidResStats.gc_events, (long long)gHidResStats.req_sent,
	    (long long)gHidResStats.req_done);
	return SYSCTL_OUT(req, buf, (size_t)n + 1);
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_hid_resource_stats, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, sysctl_hid_resource_stats, "A", "NET-07: IOHIDResource / IOHIDUserDevice counters");
}

/* ---- Bitfield extraction & HID descriptor helpers ---- */

static int32_t
hid_extract_bits(const uint8_t *buf, size_t byteLen, uint32_t bitOffset, uint32_t bitSize, bool isSigned)
{
	if (bitSize == 0 || bitSize > 32) {
		return 0;
	}
	uint32_t endBit = bitOffset + bitSize;
	if ((endBit + 7u) / 8u > byteLen) {
		return 0;
	}
	uint32_t val = 0;
	for (uint32_t i = 0; i < bitSize; i++) {
		uint32_t b = bitOffset + i;
		if (buf[b >> 3] & (1u << (b & 7u))) {
			val |= (1u << i);
		}
	}
	if (isSigned && bitSize < 32 && (val & (1u << (bitSize - 1u)))) {
		val |= (~0u << bitSize);
	}
	return (int32_t)val;
}

static int32_t
hid_item_signed(uint32_t raw, uint8_t size)
{
	if (size == 1 && (raw & 0x80u)) {
		return (int32_t)(raw | 0xffffff00u);
	}
	if (size == 2 && (raw & 0x8000u)) {
		return (int32_t)(raw | 0xffff0000u);
	}
	return (int32_t)raw;
}

static IOFixed
hid_norm_signed(int32_t val, int32_t lmin, int32_t lmax, bool invert)
{
	if (lmax <= lmin) {
		return 0;
	}
	if (val < lmin) {
		val = lmin;
	}
	if (val > lmax) {
		val = lmax;
	}
	int64_t range = (int64_t)lmax - (int64_t)lmin;
	int64_t shifted = ((int64_t)val - (int64_t)lmin) * 2 - range; /* [-range, +range] */
	int64_t fixed = (shifted * 0x10000LL) / range;
	if (invert) {
		fixed = -fixed;
	}
	if (fixed > 0x10000LL) {
		fixed = 0x10000LL;
	}
	if (fixed < -0x10000LL) {
		fixed = -0x10000LL;
	}
	return (IOFixed)fixed;
}

static IOFixed
hid_norm_unsigned(int32_t val, int32_t lmin, int32_t lmax)
{
	if (lmax <= lmin) {
		return 0;
	}
	if (val < lmin) {
		val = lmin;
	}
	if (val > lmax) {
		val = lmax;
	}
	int64_t range = (int64_t)lmax - (int64_t)lmin;
	int64_t fixed = (((int64_t)val - (int64_t)lmin) * 0x10000LL) / range;
	if (fixed > 0x10000LL) {
		fixed = 0x10000LL;
	}
	if (fixed < 0) {
		fixed = 0;
	}
	return (IOFixed)fixed;
}

/* ============================================================================
 * IOHIDUserDevice
 * ============================================================================ */

#define super IOHIDEventService
OSDefineMetaClassAndStructors(IOHIDUserDevice, IOHIDEventService);

bool
IOHIDUserDevice::initWithProperties(OSDictionary *properties, IOHIDResourceUserClient *uc, uint32_t options)
{
	if (!super::init()) {
		return false;
	}
	_initProps = properties ? (OSDictionary *)properties->copyCollection() : OSDictionary::withCapacity(4);
	if (!_initProps) {
		return false;
	}
	_stateLock = IOLockAlloc();
	if (!_stateLock) {
		OSSafeReleaseNULL(_initProps);
		return false;
	}
	_uc = uc;
	_createOptions = options;
	_reportInterval = 8000;
	_requestTimeoutMs = 5000;

	OSNumber *num;
	if ((num = OSDynamicCast(OSNumber, _initProps->getObject(kIOHIDVendorIDKey)))) {
		_vendorID = num->unsigned32BitValue();
	}
	if ((num = OSDynamicCast(OSNumber, _initProps->getObject(kIOHIDProductIDKey)))) {
		_productID = num->unsigned32BitValue();
	}
	if ((num = OSDynamicCast(OSNumber, _initProps->getObject(kIOHIDPrimaryUsagePageKey)))) {
		_primaryUsagePage = num->unsigned32BitValue();
	}
	if ((num = OSDynamicCast(OSNumber, _initProps->getObject(kIOHIDPrimaryUsageKey)))) {
		_primaryUsage = num->unsigned32BitValue();
	}
	if ((num = OSDynamicCast(OSNumber, _initProps->getObject(kIOHIDReportIntervalKey)))) {
		uint32_t ri = num->unsigned32BitValue();
		if (ri > 0) {
			_reportInterval = ri;
		}
	}
	if ((num = OSDynamicCast(OSNumber, _initProps->getObject("RequestTimeout")))) {
		uint32_t us = num->unsigned32BitValue();
		if (us >= 1000) {
			_requestTimeoutMs = us / 1000;
		}
	}

	OSData *desc = OSDynamicCast(OSData, _initProps->getObject(kIOHIDReportDescriptorKey));
	if (desc && desc->getLength() > 0 && desc->getBytesNoCopy()) {
		parseReportDescriptor((const uint8_t *)desc->getBytesNoCopy(), desc->getLength());
	}

	if (_primaryUsagePage == 0 && _numAppPairs > 0) {
		_primaryUsagePage = _appPages[0];
		_primaryUsage = _appUsages[0];
	}
	if (_primaryUsagePage == kHIDPage_GenericDesktop) {
		if (_primaryUsage == kHIDUsage_GD_Keyboard || _primaryUsage == kHIDUsage_GD_Keypad) {
			_isKeyboard = true;
		} else if (_primaryUsage == kHIDUsage_GD_Mouse || _primaryUsage == kHIDUsage_GD_Pointer) {
			_isPointer = true;
		} else if (_primaryUsage == kHIDUsage_GD_GamePad || _primaryUsage == kHIDUsage_GD_Joystick) {
			_isGamepad = true;
		}
	} else if (_primaryUsagePage == kHIDPage_Consumer) {
		_isKeyboard = true;
	}
	return true;
}

void
IOHIDUserDevice::parseReportDescriptor(const uint8_t *desc, size_t len)
{
	struct GlobalState {
		uint16_t usagePage;
		int32_t  logicalMin;
		int32_t  logicalMax;
		uint32_t reportSize;
		uint32_t reportCount;
		uint8_t  reportID;
	};
	GlobalState stack[8];
	int sp = 0;
	bzero(&stack[0], sizeof(stack[0]));

	uint32_t localUsages[64];
	uint32_t numLocalUsages = 0;
	uint32_t usageMin = 0, usageMax = 0;
	bool hasUsageRange = false;

	uint16_t curAppPage = 0, curAppUsage = 0;
	int colDepth = 0;

	/* Bit offsets per report ID (track up to 16 distinct report IDs) */
	uint8_t  inIDs[16];
	uint32_t inBits[16];
	uint32_t nInIDs = 0;
	uint8_t  outIDs[16];
	uint32_t outBits[16];
	uint32_t nOutIDs = 0;

	auto getBitOff = [](uint8_t *ids, uint32_t *bits, uint32_t *cnt, uint8_t rid) -> uint32_t * {
		for (uint32_t i = 0; i < *cnt; i++) {
			if (ids[i] == rid) {
				return &bits[i];
			}
		}
		if (*cnt < 16) {
			ids[*cnt] = rid;
			bits[*cnt] = 0;
			return &bits[(*cnt)++];
		}
		return &bits[0];
	};

	size_t pos = 0;
	while (pos < len) {
		uint8_t b = desc[pos++];
		if (b == 0xFEu) {
			/* Long item */
			if (pos + 2 > len) {
				break;
			}
			uint8_t dsz = desc[pos];
			pos += 2u + dsz;
			continue;
		}
		uint8_t sizeCode = b & 0x03u;
		uint8_t dsz = (sizeCode == 3u) ? 4u : sizeCode;
		uint8_t type = (b >> 2) & 0x03u;
		uint8_t tag = (b >> 4) & 0x0Fu;
		if (pos + dsz > len) {
			break;
		}
		uint32_t val = 0;
		for (uint8_t i = 0; i < dsz; i++) {
			val |= ((uint32_t)desc[pos + i]) << (8u * i);
		}
		pos += dsz;

		GlobalState &g = stack[sp];
		if (type == 1) {
			/* Global */
			switch (tag) {
			case 0x0: g.usagePage = (uint16_t)val; break;
			case 0x1: g.logicalMin = hid_item_signed(val, dsz); break;
			case 0x2: g.logicalMax = (g.logicalMin < 0) ? hid_item_signed(val, dsz) : (int32_t)val; break;
			case 0x7: g.reportSize = val; break;
			case 0x8: g.reportID = (uint8_t)val; _hasReportIDs = true; break;
			case 0x9: g.reportCount = val; break;
			case 0xA: /* Push */
				if (sp + 1 < 8) {
					stack[sp + 1] = stack[sp];
					sp++;
				}
				break;
			case 0xB: /* Pop */
				if (sp > 0) {
					sp--;
				}
				break;
			default: break;
			}
		} else if (type == 2) {
			/* Local */
			switch (tag) {
			case 0x0: /* Usage */
				if (numLocalUsages < 64) {
					uint32_t u = (dsz == 4) ? val : (((uint32_t)g.usagePage << 16) | (val & 0xFFFFu));
					localUsages[numLocalUsages++] = u;
				}
				break;
			case 0x1: /* Usage Minimum */
				usageMin = (dsz == 4) ? (val & 0xFFFFu) : val;
				hasUsageRange = true;
				break;
			case 0x2: /* Usage Maximum */
				usageMax = (dsz == 4) ? (val & 0xFFFFu) : val;
				hasUsageRange = true;
				break;
			default: break;
			}
		} else if (type == 0) {
			/* Main */
			if (tag == 0xA) {
				/* Collection */
				if (val == 0x01 && colDepth == 0) {
					/* Top-level Application Collection */
					uint16_t ap = g.usagePage;
					uint16_t au = 0;
					if (numLocalUsages > 0) {
						ap = (uint16_t)(localUsages[0] >> 16);
						au = (uint16_t)(localUsages[0] & 0xFFFFu);
					}
					curAppPage = ap;
					curAppUsage = au;
					bool dup = false;
					for (uint32_t i = 0; i < _numAppPairs; i++) {
						if (_appPages[i] == ap && _appUsages[i] == au) {
							dup = true;
							break;
						}
					}
					if (!dup && _numAppPairs < kIOHIDUserMaxAppPairs) {
						_appPages[_numAppPairs] = ap;
						_appUsages[_numAppPairs] = au;
						_numAppPairs++;
					}
					if (ap == kHIDPage_GenericDesktop) {
						if (au == kHIDUsage_GD_Keyboard || au == kHIDUsage_GD_Keypad) {
							_isKeyboard = true;
						} else if (au == kHIDUsage_GD_Mouse || au == kHIDUsage_GD_Pointer) {
							_isPointer = true;
						} else if (au == kHIDUsage_GD_GamePad || au == kHIDUsage_GD_Joystick) {
							_isGamepad = true;
						}
					} else if (ap == kHIDPage_Consumer) {
						_isKeyboard = true;
					}
				}
				colDepth++;
			} else if (tag == 0xC) {
				/* End Collection */
				if (colDepth > 0) {
					colDepth--;
				}
				if (colDepth == 0) {
					curAppPage = 0;
					curAppUsage = 0;
				}
			} else if (tag == 0x8 || tag == 0x9) {
				/* Input (0x8) or Output (0x9) */
				bool isInput = (tag == 0x8);
				bool isConst = (val & 0x01u) != 0;
				bool isVar   = (val & 0x02u) != 0;
				bool isRel   = (val & 0x04u) != 0;
				uint32_t *bitOff = isInput ?
				    getBitOff(inIDs, inBits, &nInIDs, g.reportID) :
				    getBitOff(outIDs, outBits, &nOutIDs, g.reportID);
				uint32_t startBit = *bitOff;
				*bitOff += g.reportSize * g.reportCount;

				if (!isConst && g.reportSize > 0 && g.reportCount > 0) {
					SweetHidField *arr = isInput ? _fields : _outFields;
					uint32_t *numF = isInput ? &_numFields : &_numOutFields;
					uint32_t maxF = isInput ? kIOHIDUserMaxFields : kIOHIDUserMaxOutFields;

					if (isVar && numLocalUsages > 0) {
						/* One field per item (or group by individual usage) */
						for (uint32_t i = 0; i < g.reportCount && *numF < maxF; i++) {
							uint32_t fullU = localUsages[i < numLocalUsages ? i : (numLocalUsages - 1)];
							SweetHidField &f = arr[(*numF)++];
							f.reportID = g.reportID;
							f.bitOffset = (uint16_t)(startBit + i * g.reportSize);
							f.bitSize = (uint8_t)g.reportSize;
							f.count = 1;
							f.usagePage = (uint16_t)(fullU >> 16);
							f.usageMin = fullU & 0xFFFFu;
							f.usageMax = f.usageMin;
							f.logicalMin = g.logicalMin;
							f.logicalMax = g.logicalMax;
							f.isRelative = isRel ? 1 : 0;
							f.isArray = 0;
							f.isConst = 0;
							f.isSigned = (g.logicalMin < 0) ? 1 : 0;
							f.appUsagePage = curAppPage;
							f.appUsage = curAppUsage;
						}
					} else if (*numF < maxF) {
						SweetHidField &f = arr[(*numF)++];
						f.reportID = g.reportID;
						f.bitOffset = (uint16_t)startBit;
						f.bitSize = (uint8_t)g.reportSize;
						f.count = (uint16_t)g.reportCount;
						f.usagePage = g.usagePage;
						f.usageMin = hasUsageRange ? usageMin : 0;
						f.usageMax = hasUsageRange ? usageMax : (usageMin + g.reportCount - 1);
						f.logicalMin = g.logicalMin;
						f.logicalMax = g.logicalMax;
						f.isRelative = isRel ? 1 : 0;
						f.isArray = isVar ? 0 : 1;
						f.isConst = 0;
						f.isSigned = (g.logicalMin < 0) ? 1 : 0;
						f.appUsagePage = curAppPage;
						f.appUsage = curAppUsage;
					}
				}
			}
			/* Reset Local state after every Main item */
			numLocalUsages = 0;
			usageMin = usageMax = 0;
			hasUsageRange = false;
		}
	}
}

bool
IOHIDUserDevice::start(IOService *provider)
{
	if (!super::start(provider)) {
		return false;
	}
	/* External device by default (unless creation dictionary explicitly specifies Built-In) */
	setProperty(kIOHIDBuiltInKey, kOSBooleanFalse);

	/* Copy all creation properties onto our registry entry */
	if (_initProps) {
		OSCollectionIterator *it = OSCollectionIterator::withCollection(_initProps);
		if (it) {
			OSSymbol *k;
			while ((k = OSDynamicCast(OSSymbol, it->getNextObject())) != NULL) {
				OSObject *v = _initProps->getObject(k);
				if (v) {
					setProperty(k, v);
				}
			}
			it->release();
		}
	}

	/* Ensure PrimaryUsagePage / PrimaryUsage / DeviceUsagePairs reflect parsed descriptor */
	setProperty(kIOHIDPrimaryUsagePageKey, _primaryUsagePage, 32);
	setProperty(kIOHIDPrimaryUsageKey, _primaryUsage, 32);
	if (_numAppPairs > 0 && !_initProps->getObject(kIOHIDDeviceUsagePairsKey)) {
		OSArray *pairs = OSArray::withCapacity(_numAppPairs);
		if (pairs) {
			for (uint32_t i = 0; i < _numAppPairs; i++) {
				OSDictionary *d = OSDictionary::withCapacity(2);
				OSNumber *p = OSNumber::withNumber(_appPages[i], 32);
				OSNumber *u = OSNumber::withNumber(_appUsages[i], 32);
				if (d && p && u) {
					d->setObject(kIOHIDDeviceUsagePageKey, p);
					d->setObject(kIOHIDDeviceUsageKey, u);
					pairs->setObject(d);
				}
				OSSafeReleaseNULL(d);
				OSSafeReleaseNULL(p);
				OSSafeReleaseNULL(u);
			}
			setProperty(kIOHIDDeviceUsagePairsKey, pairs);
			pairs->release();
		}
	}

	OSIncrementAtomic64(&gHidResStats.created);
	OSIncrementAtomic64(&gHidResStats.active);
	IOLog("SWEET HIDRES: IOHIDUserDevice started (VID %#x PID %#x page %#x usage %#x fields %u/%u rid %d kbd=%d ptr=%d gc=%d)\n",
	    _vendorID, _productID, _primaryUsagePage, _primaryUsage,
	    _numFields, _numOutFields, _hasReportIDs ? 1 : 0,
	    _isKeyboard ? 1 : 0, _isPointer ? 1 : 0, _isGamepad ? 1 : 0);
	return true;
}

void
IOHIDUserDevice::stop(IOService *provider)
{
	/* Release any held keys cleanly */
	IOLockLock(_stateLock);
	uint32_t n = _numPressedKeys;
	SweetHidKeyState held[kIOHIDUserMaxKeys];
	if (n > 0) {
		memcpy(held, _pressedKeys, n * sizeof(SweetHidKeyState));
		_numPressedKeys = 0;
	}
	uint32_t btns = _prevButtons;
	_prevButtons = 0;
	IOLockUnlock(_stateLock);

	uint64_t ts = mach_absolute_time();
	for (uint32_t i = 0; i < n; i++) {
		IOHIDEvent *ev = IOHIDEvent::keyboardEvent(ts, held[i].usagePage, held[i].usage, false);
		if (ev) {
			dispatchEvent(ev);
			ev->release();
		}
	}
	if (btns != 0) {
		IOHIDEvent *ev = IOHIDEvent::relativePointerEvent(ts, 0, 0, 0, 0, btns);
		if (ev) {
			dispatchEvent(ev);
			ev->release();
		}
	}
	OSDecrementAtomic64(&gHidResStats.active);
	super::stop(provider);
}

void
IOHIDUserDevice::free(void)
{
	OSSafeReleaseNULL(_initProps);
	if (_stateLock) {
		IOLockFree(_stateLock);
		_stateLock = NULL;
	}
	super::free();
}

void
IOHIDUserDevice::detachUserClient(void)
{
	IOLockLock(_stateLock);
	_uc = NULL;
	IOLockUnlock(_stateLock);
}

UInt32 IOHIDUserDevice::getPrimaryUsagePage() { return _primaryUsagePage ? _primaryUsagePage : kHIDPage_GenericDesktop; }
UInt32 IOHIDUserDevice::getPrimaryUsage()     { return _primaryUsage; }
UInt32 IOHIDUserDevice::getVendorID()         { return _vendorID; }
UInt32 IOHIDUserDevice::getProductID()        { return _productID; }
UInt32 IOHIDUserDevice::getReportInterval()   { return _reportInterval; }

OSString *
IOHIDUserDevice::getTransport()
{
	OSString *s = _initProps ? OSDynamicCast(OSString, _initProps->getObject(kIOHIDTransportKey)) : NULL;
	if (s) {
		s->retain();
		return s;
	}
	return OSString::withCString("Bluetooth");
}

OSString *
IOHIDUserDevice::getProduct()
{
	OSString *s = _initProps ? OSDynamicCast(OSString, _initProps->getObject(kIOHIDProductKey)) : NULL;
	if (s) {
		s->retain();
		return s;
	}
	return OSString::withCString("Bluetooth HID Device");
}

IOReturn
IOHIDUserDevice::setProperties(OSObject *properties)
{
	OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
	if (dict) {
		OSCollectionIterator *it = OSCollectionIterator::withCollection(dict);
		if (it) {
			OSSymbol *k;
			while ((k = OSDynamicCast(OSSymbol, it->getNextObject())) != NULL) {
				OSObject *v = dict->getObject(k);
				if (v) {
					setProperty(k, v);
				}
			}
			it->release();
		}
	}
	return super::setProperties(properties);
}

IOReturn
IOHIDUserDevice::setElementValue(UInt32 usagePage, UInt32 usage, UInt32 value)
{
	if (usagePage == kHIDPage_LEDs && _numOutFields > 0) {
		/* Update LED bitmask and send Output report asynchronously (timeout=0 so backboardd never blocks) */
		uint8_t rid = 0;
		bool found = false;
		uint8_t bit = 0;
		for (uint32_t i = 0; i < _numOutFields; i++) {
			const SweetHidField &f = _outFields[i];
			if (f.usagePage == kHIDPage_LEDs && usage >= f.usageMin && usage <= f.usageMax) {
				rid = f.reportID;
				bit = (uint8_t)(f.bitOffset + (usage - f.usageMin) * f.bitSize);
				found = true;
				break;
			}
		}
		if (found && bit < 8) {
			IOLockLock(_stateLock);
			if (value) {
				_ledState |= (uint8_t)(1u << bit);
			} else {
				_ledState &= (uint8_t)~(1u << bit);
			}
			uint8_t led = _ledState;
			IOLockUnlock(_stateLock);
			uint8_t rep[2];
			size_t rlen = 0;
			if (_hasReportIDs && rid != 0) {
				rep[0] = rid;
				rep[1] = led;
				rlen = 2;
			} else {
				rep[0] = led;
				rlen = 1;
			}
			(void)setReport(kIOHIDReportTypeOutput, rid, rep, rlen, 0);
		}
	}
	return kIOReturnSuccess;
}

IOReturn
IOHIDUserDevice::getReport(uint32_t reportType, uint8_t reportID, uint8_t *buf, size_t *len, uint32_t timeoutMs)
{
	IOLockLock(_stateLock);
	IOHIDResourceUserClient *uc = _uc;
	if (uc) {
		uc->retain();
	}
	IOLockUnlock(_stateLock);
	if (!uc) {
		return kIOReturnOffline;
	}
	IOReturn ret = uc->enqueueReportRequest(kIOHIDResourceReportDirectionIn, reportType, reportID,
	    NULL, 0, buf, len, timeoutMs ? timeoutMs : _requestTimeoutMs);
	uc->release();
	return ret;
}

IOReturn
IOHIDUserDevice::setReport(uint32_t reportType, uint8_t reportID, const uint8_t *data, size_t len, uint32_t timeoutMs)
{
	IOLockLock(_stateLock);
	IOHIDResourceUserClient *uc = _uc;
	if (uc) {
		uc->retain();
	}
	IOLockUnlock(_stateLock);
	if (!uc) {
		return kIOReturnOffline;
	}
	IOReturn ret = uc->enqueueReportRequest(kIOHIDResourceReportDirectionOut, reportType, reportID,
	    data, len, NULL, NULL, timeoutMs);
	uc->release();
	return ret;
}

IOReturn
IOHIDUserDevice::handleReport(uint64_t timestamp, const uint8_t *data, size_t len)
{
	if (!data || len == 0) {
		return kIOReturnBadArgument;
	}
	if (timestamp == 0) {
		timestamp = mach_absolute_time();
	}
	OSIncrementAtomic64(&gHidResStats.reports);

	uint8_t reportID = 0;
	const uint8_t *payload = data;
	size_t plen = len;
	if (_hasReportIDs) {
		reportID = data[0];
		payload = data + 1;
		plen = len - 1;
	}

	if (_isGamepad) {
		dispatchGamepadReport(timestamp, reportID, payload, plen);
	}
	if (_isPointer) {
		dispatchPointerReport(timestamp, reportID, payload, plen);
	}
	if (_isKeyboard || (!_isGamepad && !_isPointer)) {
		dispatchKeyboardReport(timestamp, reportID, payload, plen);
	}
	return kIOReturnSuccess;
}

void
IOHIDUserDevice::dispatchKeyboardReport(uint64_t ts, uint8_t reportID, const uint8_t *payload, size_t plen)
{
	SweetHidKeyState newKeys[kIOHIDUserMaxKeys];
	uint32_t nNew = 0;
	bool matchedAnyField = false;

	auto addKey = [&](uint16_t page, uint32_t usage) {
		if (usage == 0) {
			return;
		}
		if (page == kHIDPage_KeyboardOrKeypad && usage <= 3) {
			return; /* ErrorRollOver / POSTFail / ErrorUndefined */
		}
		for (uint32_t i = 0; i < nNew; i++) {
			if (newKeys[i].usagePage == page && newKeys[i].usage == usage) {
				return;
			}
		}
		if (nNew < kIOHIDUserMaxKeys) {
			newKeys[nNew].reportID = reportID;
			newKeys[nNew].usagePage = page;
			newKeys[nNew].usage = usage;
			nNew++;
		}
	};

	for (uint32_t fi = 0; fi < _numFields; fi++) {
		const SweetHidField &f = _fields[fi];
		if (f.reportID != reportID) {
			continue;
		}
		bool isKeyPage = (f.usagePage == kHIDPage_KeyboardOrKeypad ||
		    f.usagePage == kHIDPage_Consumer ||
		    (f.usagePage == kHIDPage_GenericDesktop && f.usageMin >= 0x81 && f.usageMin <= 0x83));
		if (!isKeyPage) {
			continue;
		}
		/* Skip Consumer AC Pan (horizontal scroll handled by pointer) */
		if (f.usagePage == kHIDPage_Consumer && f.usageMin == kHIDUsage_Csmr_ACPan) {
			continue;
		}
		matchedAnyField = true;

		if (f.isArray) {
			for (uint32_t c = 0; c < f.count; c++) {
				int32_t v = hid_extract_bits(payload, plen, f.bitOffset + c * f.bitSize, f.bitSize, false);
				if (v > 0) {
					uint32_t u = (f.usagePage == kHIDPage_KeyboardOrKeypad) ? (uint32_t)v :
					    ((uint32_t)v >= f.usageMin && (uint32_t)v <= f.usageMax ? (uint32_t)v :
					    (f.usageMin + (uint32_t)(v - f.logicalMin)));
					addKey(f.usagePage, u);
				}
			}
		} else {
			for (uint32_t c = 0; c < f.count; c++) {
				int32_t v = hid_extract_bits(payload, plen, f.bitOffset + c * f.bitSize, f.bitSize, false);
				if (v != 0) {
					uint32_t u = f.usageMin + c;
					if (u <= f.usageMax) {
						addKey(f.usagePage, u);
					}
				}
			}
		}
	}

	if (!matchedAnyField) {
		return;
	}

	SweetHidKeyState toRelease[kIOHIDUserMaxKeys];
	SweetHidKeyState toPress[kIOHIDUserMaxKeys];
	uint32_t nRel = 0, nPrs = 0;

	IOLockLock(_stateLock);
	/* Find keys in _pressedKeys for this reportID that are no longer pressed */
	uint32_t keep = 0;
	for (uint32_t i = 0; i < _numPressedKeys; i++) {
		if (_pressedKeys[i].reportID != reportID) {
			_pressedKeys[keep++] = _pressedKeys[i];
			continue;
		}
		bool stillDown = false;
		for (uint32_t j = 0; j < nNew; j++) {
			if (_pressedKeys[i].usagePage == newKeys[j].usagePage &&
			    _pressedKeys[i].usage == newKeys[j].usage) {
				stillDown = true;
				break;
			}
		}
		if (stillDown) {
			_pressedKeys[keep++] = _pressedKeys[i];
		} else if (nRel < kIOHIDUserMaxKeys) {
			toRelease[nRel++] = _pressedKeys[i];
		}
	}
	/* Find newly pressed keys */
	for (uint32_t j = 0; j < nNew; j++) {
		bool wasDown = false;
		for (uint32_t i = 0; i < keep; i++) {
			if (_pressedKeys[i].reportID == reportID &&
			    _pressedKeys[i].usagePage == newKeys[j].usagePage &&
			    _pressedKeys[i].usage == newKeys[j].usage) {
				wasDown = true;
				break;
			}
		}
		if (!wasDown) {
			if (keep < kIOHIDUserMaxKeys) {
				_pressedKeys[keep++] = newKeys[j];
			}
			if (nPrs < kIOHIDUserMaxKeys) {
				toPress[nPrs++] = newKeys[j];
			}
		}
	}
	_numPressedKeys = keep;
	IOLockUnlock(_stateLock);

	for (uint32_t i = 0; i < nRel; i++) {
		IOHIDEvent *ev = IOHIDEvent::keyboardEvent(ts, toRelease[i].usagePage, toRelease[i].usage, false);
		if (ev) {
			dispatchEvent(ev);
			ev->release();
			OSIncrementAtomic64(&gHidResStats.kbd_events);
		}
	}
	for (uint32_t i = 0; i < nPrs; i++) {
		IOHIDEvent *ev = IOHIDEvent::keyboardEvent(ts, toPress[i].usagePage, toPress[i].usage, true);
		if (ev) {
			dispatchEvent(ev);
			ev->release();
			OSIncrementAtomic64(&gHidResStats.kbd_events);
		}
	}
}

void
IOHIDUserDevice::dispatchPointerReport(uint64_t ts, uint8_t reportID, const uint8_t *payload, size_t plen)
{
	int32_t dx = 0, dy = 0, wheelY = 0, wheelX = 0;
	uint32_t buttons = 0;
	bool sawPointer = false;

	for (uint32_t fi = 0; fi < _numFields; fi++) {
		const SweetHidField &f = _fields[fi];
		if (f.reportID != reportID) {
			continue;
		}
		if (f.usagePage == kHIDPage_GenericDesktop) {
			if (f.usageMin == kHIDUsage_GD_X && f.isRelative) {
				dx = hid_extract_bits(payload, plen, f.bitOffset, f.bitSize, f.isSigned);
				sawPointer = true;
			} else if (f.usageMin == kHIDUsage_GD_Y && f.isRelative) {
				dy = hid_extract_bits(payload, plen, f.bitOffset, f.bitSize, f.isSigned);
				sawPointer = true;
			} else if (f.usageMin == kHIDUsage_GD_Wheel) {
				wheelY = hid_extract_bits(payload, plen, f.bitOffset, f.bitSize, f.isSigned);
				sawPointer = true;
			}
		} else if (f.usagePage == kHIDPage_Consumer && f.usageMin == kHIDUsage_Csmr_ACPan) {
			wheelX = hid_extract_bits(payload, plen, f.bitOffset, f.bitSize, f.isSigned);
			sawPointer = true;
		} else if (f.usagePage == kHIDPage_Button) {
			sawPointer = true;
			for (uint32_t c = 0; c < f.count; c++) {
				uint32_t u = f.usageMin + c;
				if (u >= 1 && u <= 32) {
					int32_t v = hid_extract_bits(payload, plen, f.bitOffset + c * f.bitSize, f.bitSize, false);
					if (v) {
						buttons |= (1u << (u - 1u));
					}
				}
			}
		}
	}

	if (!sawPointer) {
		return;
	}

	IOLockLock(_stateLock);
	uint32_t oldButtons = _prevButtons;
	_prevButtons = buttons;
	IOLockUnlock(_stateLock);

	if (dx != 0 || dy != 0 || buttons != oldButtons) {
		IOHIDEvent *ev = IOHIDEvent::relativePointerEvent(ts, dx, dy, 0, buttons, oldButtons);
		if (ev) {
			dispatchEvent(ev);
			ev->release();
			OSIncrementAtomic64(&gHidResStats.ptr_events);
		}
	}
	if (wheelY != 0 || wheelX != 0) {
		IOHIDEvent *ev = IOHIDEvent::scrollEvent(ts, wheelY, wheelX, 0);
		if (ev) {
			dispatchEvent(ev);
			ev->release();
			OSIncrementAtomic64(&gHidResStats.scroll_events);
		}
	}
}

void
IOHIDUserDevice::dispatchGamepadReport(uint64_t ts, uint8_t reportID, const uint8_t *payload, size_t plen)
{
	IOFixed dpadUp = 0, dpadDown = 0, dpadLeft = 0, dpadRight = 0;
	IOFixed faceX = 0, faceY = 0, faceA = 0, faceB = 0;
	IOFixed l1 = 0, r1 = 0, l2 = 0, r2 = 0;
	IOFixed joyX = 0, joyY = 0, joyZ = 0, joyRz = 0;
	bool haveZ = false, haveRz = false, haveTrig = false;
	bool sawGamepad = false;
	uint32_t btnMask = 0;

	for (uint32_t fi = 0; fi < _numFields; fi++) {
		const SweetHidField &f = _fields[fi];
		if (f.reportID != reportID) {
			continue;
		}
		if (f.usagePage == kHIDPage_GenericDesktop) {
			int32_t raw = hid_extract_bits(payload, plen, f.bitOffset, f.bitSize, f.isSigned);
			switch (f.usageMin) {
			case kHIDUsage_GD_X:
				joyX = hid_norm_signed(raw, f.logicalMin, f.logicalMax, false);
				sawGamepad = true;
				break;
			case kHIDUsage_GD_Y:
				joyY = hid_norm_signed(raw, f.logicalMin, f.logicalMax, true);
				sawGamepad = true;
				break;
			case kHIDUsage_GD_Z:
				joyZ = hid_norm_signed(raw, f.logicalMin, f.logicalMax, false);
				haveZ = true;
				sawGamepad = true;
				break;
			case kHIDUsage_GD_Rz:
				joyRz = hid_norm_signed(raw, f.logicalMin, f.logicalMax, true);
				haveRz = true;
				sawGamepad = true;
				break;
			case kHIDUsage_GD_Rx:
				if (!haveZ && _vendorID != 0x054c) {
					joyZ = hid_norm_signed(raw, f.logicalMin, f.logicalMax, false);
				} else if (!haveTrig) {
					l2 = hid_norm_unsigned(raw, f.logicalMin, f.logicalMax);
					haveTrig = true;
				}
				sawGamepad = true;
				break;
			case kHIDUsage_GD_Ry:
				if (!haveRz && _vendorID != 0x054c) {
					joyRz = hid_norm_signed(raw, f.logicalMin, f.logicalMax, true);
				} else {
					r2 = hid_norm_unsigned(raw, f.logicalMin, f.logicalMax);
				}
				sawGamepad = true;
				break;
			case kHIDUsage_GD_Hatswitch: {
				int32_t dir = raw - f.logicalMin;
				if (dir >= 0 && dir <= 7) {
					if (dir == 0 || dir == 1 || dir == 7) dpadUp = 0x10000;
					if (dir == 1 || dir == 2 || dir == 3) dpadRight = 0x10000;
					if (dir == 3 || dir == 4 || dir == 5) dpadDown = 0x10000;
					if (dir == 5 || dir == 6 || dir == 7) dpadLeft = 0x10000;
				}
				sawGamepad = true;
				break;
			}
			case kHIDUsage_GD_DPadUp:    if (raw) dpadUp = 0x10000; sawGamepad = true; break;
			case kHIDUsage_GD_DPadDown:  if (raw) dpadDown = 0x10000; sawGamepad = true; break;
			case kHIDUsage_GD_DPadRight: if (raw) dpadRight = 0x10000; sawGamepad = true; break;
			case kHIDUsage_GD_DPadLeft:  if (raw) dpadLeft = 0x10000; sawGamepad = true; break;
			default: break;
			}
		} else if (f.usagePage == kHIDPage_Simulation) {
			int32_t raw = hid_extract_bits(payload, plen, f.bitOffset, f.bitSize, f.isSigned);
			if (f.usageMin == kHIDUsage_Sim_Brake) {
				l2 = hid_norm_unsigned(raw, f.logicalMin, f.logicalMax);
				haveTrig = true;
				sawGamepad = true;
			} else if (f.usageMin == kHIDUsage_Sim_Accelerator) {
				r2 = hid_norm_unsigned(raw, f.logicalMin, f.logicalMax);
				haveTrig = true;
				sawGamepad = true;
			}
		} else if (f.usagePage == kHIDPage_Button) {
			sawGamepad = true;
			for (uint32_t c = 0; c < f.count; c++) {
				uint32_t u = f.usageMin + c;
				if (u >= 1 && u <= 32) {
					int32_t v = hid_extract_bits(payload, plen, f.bitOffset + c * f.bitSize, f.bitSize, false);
					if (v) {
						btnMask |= (1u << (u - 1u));
					}
				}
			}
		}
	}

	if (!sawGamepad) {
		return;
	}

	if (_vendorID == 0x045e) {
		/* Microsoft Xbox Wireless BT HID layout */
		if (btnMask & (1u << 0)) faceA = 0x10000;
		if (btnMask & (1u << 1)) faceB = 0x10000;
		if (btnMask & (1u << 3)) faceX = 0x10000;
		if (btnMask & (1u << 4)) faceY = 0x10000;
		if (btnMask & (1u << 6)) l1 = 0x10000;
		if (btnMask & (1u << 7)) r1 = 0x10000;
	} else if (_vendorID == 0x054c) {
		/* Sony DualShock 4 / DualSense BT HID layout */
		if (btnMask & (1u << 0)) faceX = 0x10000;
		if (btnMask & (1u << 1)) faceA = 0x10000;
		if (btnMask & (1u << 2)) faceB = 0x10000;
		if (btnMask & (1u << 3)) faceY = 0x10000;
		if (btnMask & (1u << 4)) l1 = 0x10000;
		if (btnMask & (1u << 5)) r1 = 0x10000;
		if (!haveTrig && (btnMask & (1u << 6))) l2 = 0x10000;
		if (!haveTrig && (btnMask & (1u << 7))) r2 = 0x10000;
	} else {
		/* Generic / Apple MFi HID GamePad layout */
		if (btnMask & (1u << 0)) faceA = 0x10000;
		if (btnMask & (1u << 1)) faceB = 0x10000;
		if (btnMask & (1u << 2)) faceX = 0x10000;
		if (btnMask & (1u << 3)) faceY = 0x10000;
		if (btnMask & (1u << 4)) l1 = 0x10000;
		if (btnMask & (1u << 5)) r1 = 0x10000;
		if (!haveTrig && (btnMask & (1u << 6))) l2 = 0x10000;
		if (!haveTrig && (btnMask & (1u << 7))) r2 = 0x10000;
	}

	IOHIDEvent *ev = IOHIDEvent::extendedGameControllerEvent(ts,
	    dpadUp, dpadDown, dpadLeft, dpadRight,
	    faceX, faceY, faceA, faceB,
	    l1, r1, l2, r2,
	    joyX, joyY, joyZ, joyRz);
	if (ev) {
		dispatchEvent(ev);
		ev->release();
		OSIncrementAtomic64(&gHidResStats.gc_events);
	}
}

/* ============================================================================
 * IOHIDResource
 * ============================================================================ */

#undef super
#define super IOService
OSDefineMetaClassAndStructors(IOHIDResource, IOService);

bool
IOHIDResource::start(IOService *provider)
{
	if (!super::start(provider)) {
		return false;
	}
	setProperty("IOUserClientClass", "IOHIDResourceUserClient");
	registerService();
	IOLog("SWEET HIDRES: IOHIDResource registered\n");
	return true;
}

IOReturn
IOHIDResource::newUserClient(task_t owningTask, void *securityID, UInt32 type,
    OSDictionary *properties __unused, IOUserClient **handler)
{
	IOHIDResourceUserClient *uc = OSTypeAlloc(IOHIDResourceUserClient);
	if (!uc) {
		return kIOReturnNoMemory;
	}
	if (!uc->initWithTask(owningTask, securityID, type) || !uc->attach(this)) {
		uc->release();
		return kIOReturnError;
	}
	if (!uc->start(this)) {
		uc->detach(this);
		uc->release();
		return kIOReturnError;
	}
	*handler = uc;
	return kIOReturnSuccess;
}

/* ============================================================================
 * IOHIDResourceUserClient
 * ============================================================================ */

#undef super
#define super IOUserClient
OSDefineMetaClassAndStructors(IOHIDResourceUserClient, IOUserClient);

static const IOExternalMethodDispatch sResourceMethods[kIOHIDResourceUserClientNumMethods] = {
	{ /* 0: CreateDevice */
		(IOExternalMethodAction)&IOHIDResourceUserClient::_createDevice,
		1, kIOUCVariableStructureSize, 0, 0
	},
	{ /* 1: TerminateDevice */
		(IOExternalMethodAction)&IOHIDResourceUserClient::_terminateDevice,
		0, 0, 0, 0
	},
	{ /* 2: HandleReport */
		(IOExternalMethodAction)&IOHIDResourceUserClient::_handleReport,
		1, kIOUCVariableStructureSize, 0, 0
	},
	{ /* 3: PostReportResponse */
		(IOExternalMethodAction)&IOHIDResourceUserClient::_postReportResponse,
		2, kIOUCVariableStructureSize, 0, 0
	},
	{ /* 4: Reserved */
		(IOExternalMethodAction)&IOHIDResourceUserClient::_noop,
		kIOUCVariableStructureSize, kIOUCVariableStructureSize,
		kIOUCVariableStructureSize, kIOUCVariableStructureSize
	},
	{ /* 5: ReleaseMemory */
		(IOExternalMethodAction)&IOHIDResourceUserClient::_noop,
		1, 0, 0, 0
	},
};

bool
IOHIDResourceUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type)
{
	if (!super::initWithTask(owningTask, securityID, type)) {
		return false;
	}
	_reqLock = IOLockAlloc();
	if (!_reqLock) {
		return false;
	}
	_nextToken = 1;
	return true;
}

bool
IOHIDResourceUserClient::start(IOService *provider)
{
	if (!super::start(provider)) {
		return false;
	}
	_owner = OSDynamicCast(IOHIDResource, provider);
	if (!_owner) {
		return false;
	}
	_workLoop = IOWorkLoop::workLoop();
	_gate = IOCommandGate::commandGate(this);
	_queue = IOSharedDataQueue::withCapacity(16384);
	if (!_workLoop || !_gate || !_queue || _workLoop->addEventSource(_gate) != kIOReturnSuccess) {
		return false;
	}
	return true;
}

void
IOHIDResourceUserClient::terminateOwnedDevice(void)
{
	IOLockLock(_reqLock);
	if (_reqPending) {
		_reqStatus = kIOReturnAborted;
		_reqDone = true;
		thread_wakeup(&_reqDone);
	}
	IOHIDUserDevice *dev = _device;
	_device = NULL;
	IOLockUnlock(_reqLock);

	if (dev) {
		dev->detachUserClient();
		dev->terminate(kIOServiceRequired);
		dev->release();
	}
}

void
IOHIDResourceUserClient::stop(IOService *provider)
{
	terminateOwnedDevice();
	if (_workLoop && _gate) {
		_workLoop->removeEventSource(_gate);
	}
	if (_notifyPort != MACH_PORT_NULL) {
		releaseNotificationPort(_notifyPort);
		_notifyPort = MACH_PORT_NULL;
	}
	super::stop(provider);
}

void
IOHIDResourceUserClient::free(void)
{
	terminateOwnedDevice();
	OSSafeReleaseNULL(_queue);
	OSSafeReleaseNULL(_gate);
	OSSafeReleaseNULL(_workLoop);
	if (_reqLock) {
		IOLockFree(_reqLock);
		_reqLock = NULL;
	}
	super::free();
}

IOService *
IOHIDResourceUserClient::getService(void)
{
	return _device ? (IOService *)_device : (IOService *)_owner;
}

IOReturn
IOHIDResourceUserClient::clientClose(void)
{
	terminateOwnedDevice();
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

IOReturn
IOHIDResourceUserClient::setProperties(OSObject *properties)
{
	return _device ? _device->setProperties(properties) : kIOReturnNotReady;
}

IOReturn
IOHIDResourceUserClient::registerNotificationPort(mach_port_t port, UInt32 type __unused, UInt32 refCon __unused)
{
	if (_notifyPort != MACH_PORT_NULL) {
		releaseNotificationPort(_notifyPort);
	}
	_notifyPort = port;
	if (_queue) {
		_queue->setNotificationPort(port);
	}
	return kIOReturnSuccess;
}

IOReturn
IOHIDResourceUserClient::clientMemoryForType(UInt32 type __unused, IOOptionBits *options, IOMemoryDescriptor **memory)
{
	if (!_queue) {
		return kIOReturnNoMemory;
	}
	IOMemoryDescriptor *md = _queue->getMemoryDescriptor();
	if (!md) {
		return kIOReturnNoMemory;
	}
	md->retain();
	*options = 0;
	*memory = md;
	return kIOReturnSuccess;
}

IOReturn
IOHIDResourceUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference)
{
	if (selector >= kIOHIDResourceUserClientNumMethods) {
		return kIOReturnUnsupported;
	}
	dispatch = (IOExternalMethodDispatch *)&sResourceMethods[selector];
	target = this;
	return super::externalMethod(selector, arguments, dispatch, target, reference);
}

IOReturn
IOHIDResourceUserClient::_createDevice(IOHIDResourceUserClient *target, void *ref __unused,
    IOExternalMethodArguments *args)
{
	if (!target || !target->_owner || !args->structureInput || args->structureInputSize == 0) {
		return kIOReturnBadArgument;
	}
	if (target->_device != NULL) {
		return kIOReturnExclusiveAccess;
	}

	OSObject *obj = OSUnserializeXML((const char *)args->structureInput, args->structureInputSize);
	OSDictionary *props = OSDynamicCast(OSDictionary, obj);
	if (!props) {
		OSSafeReleaseNULL(obj);
		return kIOReturnBadArgument;
	}

	IOHIDUserDevice *dev = OSTypeAlloc(IOHIDUserDevice);
	if (!dev) {
		obj->release();
		return kIOReturnNoMemory;
	}
	uint32_t opts = (uint32_t)args->scalarInput[0];
	if (!dev->initWithProperties(props, target, opts)) {
		dev->release();
		obj->release();
		return kIOReturnError;
	}
	obj->release();

	if (!dev->attach(target->_owner)) {
		dev->release();
		return kIOReturnError;
	}
	if (!dev->start(target->_owner)) {
		dev->detach(target->_owner);
		dev->release();
		return kIOReturnError;
	}

	IOLockLock(target->_reqLock);
	target->_device = dev; /* holds 1 ref owned by user client */
	IOLockUnlock(target->_reqLock);

	dev->registerService();
	return kIOReturnSuccess;
}

IOReturn
IOHIDResourceUserClient::_terminateDevice(IOHIDResourceUserClient *target, void *ref __unused,
    IOExternalMethodArguments *args __unused)
{
	if (target) {
		target->terminateOwnedDevice();
	}
	return kIOReturnSuccess;
}

IOReturn
IOHIDResourceUserClient::_handleReport(IOHIDResourceUserClient *target, void *ref __unused,
    IOExternalMethodArguments *args)
{
	if (!target || !args->structureInput || args->structureInputSize == 0) {
		return kIOReturnBadArgument;
	}
	IOLockLock(target->_reqLock);
	IOHIDUserDevice *dev = target->_device;
	if (dev) {
		dev->retain();
	}
	IOLockUnlock(target->_reqLock);
	if (!dev) {
		return kIOReturnNotReady;
	}

	IOReturn ret = dev->handleReport(args->scalarInput[0],
	    (const uint8_t *)args->structureInput, args->structureInputSize);
	dev->release();

	if (args->asyncWakePort != MACH_PORT_NULL) {
		sendAsyncResult64(args->asyncReference, ret, NULL, 0);
	}
	return ret;
}

IOReturn
IOHIDResourceUserClient::_postReportResponse(IOHIDResourceUserClient *target, void *ref __unused,
    IOExternalMethodArguments *args)
{
	if (!target) {
		return kIOReturnBadArgument;
	}
	IOReturn status = (IOReturn)args->scalarInput[0];
	uint64_t token = args->scalarInput[1];

	IOLockLock(target->_reqLock);
	if (target->_reqPending && target->_reqToken == token) {
		target->_reqStatus = status;
		if (status == kIOReturnSuccess && target->_reqInBuf && args->structureInput && args->structureInputSize > 0) {
			size_t cp = args->structureInputSize < target->_reqInCap ? args->structureInputSize : target->_reqInCap;
			memcpy(target->_reqInBuf, args->structureInput, cp);
			target->_reqInGot = cp;
		}
		target->_reqDone = true;
		OSIncrementAtomic64(&gHidResStats.req_done);
		thread_wakeup(&target->_reqDone);
	}
	IOLockUnlock(target->_reqLock);
	return kIOReturnSuccess;
}

IOReturn
IOHIDResourceUserClient::_noop(IOHIDResourceUserClient *target __unused, void *ref __unused,
    IOExternalMethodArguments *args __unused)
{
	return kIOReturnSuccess;
}

IOReturn
IOHIDResourceUserClient::enqueueReportRequest(uint32_t direction, uint32_t reportType, uint8_t reportID,
    const uint8_t *outData, size_t outLen, uint8_t *inBuf, size_t *inLen, uint32_t timeoutMs)
{
	if (!_queue || isInactive()) {
		return kIOReturnOffline;
	}
	size_t payloadLen = (direction == kIOHIDResourceReportDirectionOut && outData) ? outLen : 0;
	if (payloadLen > 1024) {
		return kIOReturnMessageTooLarge;
	}
	size_t total = sizeof(IOHIDResourceDataQueueHeader) + payloadLen;
	uint8_t msg[sizeof(IOHIDResourceDataQueueHeader) + 1024];

	IOLockLock(_reqLock);
	uint64_t token = _nextToken++;
	if (timeoutMs > 0) {
		if (_reqPending) {
			IOLockUnlock(_reqLock);
			return kIOReturnBusy;
		}
		_reqPending = true;
		_reqDone = false;
		_reqToken = token;
		_reqStatus = kIOReturnTimeout;
		_reqInBuf = inBuf;
		_reqInCap = inLen ? *inLen : 0;
		_reqInGot = 0;
	}

	IOHIDResourceDataQueueHeader *hdr = (IOHIDResourceDataQueueHeader *)msg;
	hdr->direction = direction;
	hdr->type = reportType;
	hdr->flagsAndReportID = ((uint32_t)reportID << 8);
	hdr->length = (uint32_t)((direction == kIOHIDResourceReportDirectionIn && inLen) ? *inLen : payloadLen);
	hdr->token = token;
	if (payloadLen > 0) {
		memcpy(msg + sizeof(*hdr), outData, payloadLen);
	}

	bool ok = _queue->enqueue(msg, (UInt32)total);
	if (!ok) {
		if (timeoutMs > 0) {
			_reqPending = false;
		}
		IOLockUnlock(_reqLock);
		return kIOReturnNoSpace;
	}
	OSIncrementAtomic64(&gHidResStats.req_sent);

	if (timeoutMs == 0) {
		IOLockUnlock(_reqLock);
		return kIOReturnSuccess;
	}

	uint64_t dl;
	clock_interval_to_deadline(timeoutMs, NSEC_PER_MSEC, &dl);
	while (!_reqDone) {
		wait_result_t wr = IOLockSleepDeadline(_reqLock, &_reqDone, dl, THREAD_ABORTSAFE);
		if (wr == THREAD_TIMED_OUT || wr == THREAD_INTERRUPTED) {
			break;
		}
	}
	IOReturn ret = _reqDone ? _reqStatus : kIOReturnTimeout;
	if (ret == kIOReturnSuccess && inLen) {
		*inLen = _reqInGot;
	}
	_reqPending = false;
	_reqInBuf = NULL;
	IOLockUnlock(_reqLock);
	return ret;
}
