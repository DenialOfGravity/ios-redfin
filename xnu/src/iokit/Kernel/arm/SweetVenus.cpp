/*
 * KMV-01: IOKit service and IOUserClient for the kernel Venus video codec driver.
 *
 * Publishes IOService "SweetVenus" on IOService::getResourceService() with
 * kIOUserClientClassKey = "SweetVenusUserClient". Clients open a connection
 * via IOServiceOpen(); when kern.sweet_venus_kernel == 0, initWithTask() fails
 * so VideoToolbox plug-ins transparently fall back to userland venusd.
 *
 * Kill safety: if a client process crashes or is SIGKILLed, XNU calls
 * clientClose(), which wakes blocked callers and signals bsd/dev/sweet_venus.c
 * to cleanly abort/close any owned HFI session, unmap VMMU buffers, and
 * release retained SweetSurface references before the slot is recycled.
 */
#include <pexpert/arm64/board_config.h>
#if defined(ARM64_BOARD_CONFIG_SWEET)
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOKitKeys.h>
#include <sys/errno.h>

extern "C" {
#include "../../../bsd/dev/sweet_venus_abi.h"
}

class SweetVenus : public IOService {
	OSDeclareDefaultStructors(SweetVenus);

public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(SweetVenus, IOService);

bool
SweetVenus::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setProperty(kIOUserClientClassKey, "SweetVenusUserClient");
	registerService();
	return true;
}

class SweetVenusUserClient : public IOUserClient {
	OSDeclareDefaultStructors(SweetVenusUserClient);
	task_t fTask;
	int    fCid;

public:
	bool initWithTask(task_t owningTask, void *securityID, UInt32 type) APPLE_KEXT_OVERRIDE;
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(SweetVenusUserClient, IOUserClient);

bool
SweetVenusUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type)) {
		return false;
	}
	fTask = owningTask;
	fCid = -1;
	int cid = -1;
	if (sweet_venus_uc_open(&cid) != 0) {
		return false;
	}
	fCid = cid;
	return true;
}

IOReturn
SweetVenusUserClient::clientClose(void)
{
	int cid = __atomic_exchange_n(&fCid, -1, __ATOMIC_ACQ_REL);
	if (cid >= 0) {
		sweet_venus_uc_close(cid);
	}
	terminate();
	return kIOReturnSuccess;
}

static IOReturn
sv_errno_to_ior(int err)
{
	switch (err) {
	case 0:
		return kIOReturnSuccess;
	case ETIMEDOUT:
		return kIOReturnTimeout;
	case ENOSPC:
		return kIOReturnNoSpace;
	case EINVAL:
		return kIOReturnBadArgument;
	case ENOMEM:
		return kIOReturnNoMemory;
	case EBUSY:
		return kIOReturnBusy;
	case EPIPE:
	case ECANCELED:
	case EINTR:
		return kIOReturnAborted;
	case ENODEV:
		return kIOReturnNotReady;
	case EFAULT:
		return kIOReturnVMError;
	default:
		return kIOReturnError;
	}
}

IOReturn
SweetVenusUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    __unused IOExternalMethodDispatch *dispatch, __unused OSObject *target, __unused void *reference)
{
	int cid = __atomic_load_n(&fCid, __ATOMIC_ACQUIRE);
	if (cid < 0) {
		return kIOReturnNotOpen;
	}

	switch (selector) {
	case SVENUS_SEL_SEND: {
		if (args->structureInput == NULL ||
		    args->structureInputSize != sizeof(struct sweet_venus_msg)) {
			return kIOReturnBadArgument;
		}
		uint64_t uaddr = (args->scalarInput && args->scalarInputCount >= 1) ? args->scalarInput[0] : 0;
		uint32_t ulen  = (args->scalarInput && args->scalarInputCount >= 2) ? (uint32_t)args->scalarInput[1] : 0;
		uint32_t tmo   = (args->scalarInput && args->scalarInputCount >= 3) ? (uint32_t)args->scalarInput[2] : 2000u;
		const struct sweet_venus_msg *m = (const struct sweet_venus_msg *)args->structureInput;
		if (ulen != m->len || ulen > SV_MAX_AU || (ulen > 0 && uaddr == 0)) {
			return kIOReturnBadArgument;
		}
		int err = sweet_venus_uc_send(cid, m, uaddr, ulen, tmo);
		return sv_errno_to_ior(err);
	}
	case SVENUS_SEL_RECV: {
		if (args->structureOutput == NULL ||
		    args->structureOutputSize < sizeof(struct sweet_venus_msg)) {
			return kIOReturnBadArgument;
		}
		uint64_t uaddr = (args->scalarInput && args->scalarInputCount >= 1) ? args->scalarInput[0] : 0;
		uint32_t ucap  = (args->scalarInput && args->scalarInputCount >= 2) ? (uint32_t)args->scalarInput[1] : 0;
		uint32_t tmo   = (args->scalarInput && args->scalarInputCount >= 3) ? (uint32_t)args->scalarInput[2] : 250u;
		struct sweet_venus_msg out;
		bzero(&out, sizeof(out));
		uint32_t needed = 0;
		int err = sweet_venus_uc_recv(cid, &out, uaddr, ucap, tmo, &needed);
		if (args->scalarOutput && args->scalarOutputCount >= 1) {
			args->scalarOutput[0] = needed;
		}
		if (err == ENOSPC) {
			/* XNU IOUserClient skips scalarOutput copyout on error returns; signal needed size via structureOutputSize=0. */
			args->structureOutputSize = 0;
			return kIOReturnSuccess;
		}
		if (err == 0) {
			memcpy(args->structureOutput, &out, sizeof(out));
			args->structureOutputSize = sizeof(out);
		}
		return sv_errno_to_ior(err);
	}
	case SVENUS_SEL_SHUTDOWN:
		sweet_venus_uc_shutdown(cid);
		return kIOReturnSuccess;
	case SVENUS_SEL_INFO: {
		if (args->structureOutput == NULL ||
		    args->structureOutputSize < sizeof(struct sweet_venus_info)) {
			return kIOReturnBadArgument;
		}
		struct sweet_venus_info info;
		bzero(&info, sizeof(info));
		sweet_venus_uc_info(&info);
		memcpy(args->structureOutput, &info, sizeof(info));
		args->structureOutputSize = sizeof(info);
		return kIOReturnSuccess;
	}
	default:
		return kIOReturnUnsupported;
	}
}

extern "C" void
sweet_venus_publish(void)
{
	IOService *res = IOService::getResourceService();
	SweetVenus *s = OSTypeAlloc(SweetVenus);
	if (res == NULL || s == NULL || !s->init()) {
		OSSafeReleaseNULL(s);
		return;
	}
	if (!s->attach(res)) {
		s->release();
		return;
	}
	if (!s->start(res)) {
		s->detach(res);
		s->release();
		return;
	}
	IOLog("SWEET VENUS: SweetVenus IOService published\n");
}
#endif /* ARM64_BOARD_CONFIG_SWEET */
