/*
 * 1270 redfin (venus-iommu): the IOKit half of /dev/vmmu (bsd/dev/sweet_vmmu.c): pins the pages Venus maps.
 *   user range: IOMemoryDescriptor::withAddressRange + prepare() in the caller's task, as SweetAccelerator's
 *               NativeAdrenoMethodBoImport (read/write first, then read-only pages for reading)
 *   IOSurface:  the SweetSurface retained by id; its memory descriptor (kernel buffer, wired by the surface) is used
 *               directly, so a camera/decoder surface needs no mapping in the video daemon
*   physical:  a range outside XNU RAM (VMMU_MAP flags bit 2), e.g. window memory hyp-assigned to a CP VM
 * sweet_vmmu_pa() = physical address of the 4 KB page at an offset (0 = none).
 */
#include <pexpert/arm64/board_config.h>
#if defined(ARM64_BOARD_CONFIG_SWEET)
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include "SweetSurface.h"

struct SweetVmmuPin {
	IOMemoryDescriptor *md;
	SweetSurface *surface;
	uint64_t offset;        /* the surface's byte 0 in md */
	bool prepared;
};

extern "C" void *
sweet_vmmu_pin_user(task_t task, uint64_t addr, uint64_t len, int *err)
{
	IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRange(addr, len, kIODirectionInOut, task);
	if (md != NULL && md->prepare() != kIOReturnSuccess) {
		md->release();
		md = IOMemoryDescriptor::withAddressRange(addr, len, kIODirectionOut, task);
		if (md != NULL && md->prepare() != kIOReturnSuccess) {
			md->release();
			md = NULL;
		}
	}
	if (md == NULL) {
		*err = 14;      /* EFAULT */
		return NULL;
	}
	SweetVmmuPin *p = IONew(SweetVmmuPin, 1);
	if (p == NULL) {
		md->complete();
		md->release();
		*err = 12;      /* ENOMEM */
		return NULL;
	}
	p->md = md;
	p->surface = NULL;
	p->offset = 0;
	p->prepared = true;
	return p;
}

/* a physical range that is not XNU RAM (the 1057 window, a carve-out): a descriptor only, nothing to wire */
extern "C" void *
sweet_vmmu_pin_phys(uint64_t pa, uint64_t len, int *err)
{
	IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress((IOPhysicalAddress)pa, (IOByteCount)len,
	    kIODirectionInOut);
	SweetVmmuPin *p = md != NULL ? IONew(SweetVmmuPin, 1) : NULL;
	if (p == NULL) {
		OSSafeReleaseNULL(md);
		*err = 12;
		return NULL;
	}
	if (md->prepare() != kIOReturnSuccess) {
		md->release();
		IODelete(p, SweetVmmuPin, 1);
		*err = 14;      /* EFAULT */
		return NULL;
	}
	p->md = md;
	p->surface = NULL;
	p->offset = 0;
	p->prepared = true;
	return p;
}

extern "C" void *
sweet_vmmu_pin_surface(uint32_t id, uint64_t *len, uint32_t info[4], int *err)
{
	SweetSurface *s = sweet_surface_copy(id);
	if (s == NULL || s->memory == NULL) {
		OSSafeReleaseNULL(s);
		*err = 2;       /* ENOENT */
		return NULL;
	}
	SweetVmmuPin *p = IONew(SweetVmmuPin, 1);
	if (p == NULL) {
		s->release();
		*err = 12;
		return NULL;
	}
	if (s->memory->prepare() != kIOReturnSuccess) {
		s->release();
		IODelete(p, SweetVmmuPin, 1);
		*err = 14;      /* EFAULT */
		return NULL;
	}
	p->md = s->memory;
	p->surface = s;         /* the retain keeps md alive */
	p->offset = 0;
	p->prepared = true;
	*len = p->md->getLength();
	info[0] = s->width;
	info[1] = s->height;
	info[2] = s->bytesPerRow;
	info[3] = s->pixelFormat;
	return p;
}

extern "C" uint64_t
sweet_vmmu_pa(void *pin, uint64_t off)
{
	SweetVmmuPin *p = (SweetVmmuPin *)pin;
	IOByteCount seg = 0;
	addr64_t pa = p->md->getPhysicalSegment(p->offset + off, &seg, kIOMemoryMapperNone);
	return pa;
}

extern "C" void
sweet_vmmu_unpin(void *pin)
{
	SweetVmmuPin *p = (SweetVmmuPin *)pin;
	if (p == NULL) {
		return;
	}
	if (p->prepared) {
		p->md->complete();
	}
	if (p->surface != NULL) {
		p->surface->release();
	} else {
		p->md->release();
	}
	IODelete(p, SweetVmmuPin, 1);
}
#endif /* ARM64_BOARD_CONFIG_SWEET */
