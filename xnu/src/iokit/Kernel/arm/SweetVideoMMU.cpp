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
	if (s == NULL) {
		*err = 2;       /* ENOENT */
		return NULL;
	}
	OSIncrementAtomic(&s->pinCount);
	IOMemoryDescriptor *md = s->memory;
	if (md != NULL) {
		md->retain();
	}
	if (md == NULL) {
		OSDecrementAtomic(&s->pinCount);
		s->release();
		*err = 2;       /* ENOENT */
		return NULL;
	}
	SweetVmmuPin *p = IONew(SweetVmmuPin, 1);
	if (p == NULL) {
		md->release();
		OSDecrementAtomic(&s->pinCount);
		s->release();
		*err = 12;
		return NULL;
	}
	if (md->prepare() != kIOReturnSuccess) {
		md->release();
		OSDecrementAtomic(&s->pinCount);
		s->release();
		IODelete(p, SweetVmmuPin, 1);
		*err = 14;      /* EFAULT */
		return NULL;
	}
	p->md = md;
	p->surface = s;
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
	p->md->release();
	if (p->surface != NULL) {
		OSDecrementAtomic(&p->surface->pinCount);
		p->surface->release();
	}
	IODelete(p, SweetVmmuPin, 1);
}

extern "C" void *
sweet_vmmu_alloc_kbuf(uint64_t len, void **kva_out, int *err)
{
	if (!len || len > (256ULL << 20)) {
		if (err) *err = 22;     /* EINVAL */
		return NULL;
	}
	uint64_t alen = (len + 0x3fffULL) & ~0x3fffULL;
	IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::inTaskWithOptions(
	    kernel_task, kIODirectionInOut, (mach_vm_size_t)alen, page_size);
	if (md == NULL) {
		if (err) *err = 12;     /* ENOMEM */
		return NULL;
	}
	void *kva = md->getBytesNoCopy();
	if (kva == NULL) {
		md->release();
		if (err) *err = 12;
		return NULL;
	}
	bzero(kva, (size_t)alen);
	if (md->prepare() != kIOReturnSuccess) {
		md->release();
		if (err) *err = 14;     /* EFAULT */
		return NULL;
	}
	SweetVmmuPin *p = IONew(SweetVmmuPin, 1);
	if (p == NULL) {
		md->complete();
		md->release();
		if (err) *err = 12;
		return NULL;
	}
	p->md = md;
	p->surface = NULL;
	p->offset = 0;
	p->prepared = true;
	if (kva_out) {
		*kva_out = kva;
	}
	return p;
}

struct sweet_venus_surf_info {
	void *handle;
	uint8_t *kva;
	uint32_t width, height, pixel_format, alloc_size, plane_count;
	struct {
		uint32_t width, height, bytes_per_row, offset, size;
	} plane[2];
};

extern "C" int
sweet_venus_surf_acquire(uint32_t id, struct sweet_venus_surf_info *out)
{
	if (out == NULL || id == 0) {
		return 22;      /* EINVAL */
	}
	bzero(out, sizeof(*out));
	SweetSurface *s = sweet_surface_copy(id);
	if (s == NULL || s->memory == NULL) {
		OSSafeReleaseNULL(s);
		return 2;       /* ENOENT */
	}
	uintptr_t kva = s->kernelAddress();
	if (kva == 0) {
		s->release();
		return 12;      /* ENOMEM */
	}
	out->handle = s;
	out->kva = (uint8_t *)kva;
	out->width = s->width;
	out->height = s->height;
	out->pixel_format = s->pixelFormat;
	out->alloc_size = s->allocSize;
	out->plane_count = s->planeCount;
	for (uint32_t i = 0; i < 2 && i < s->planeCount; i++) {
		out->plane[i].width = s->planes[i].width;
		out->plane[i].height = s->planes[i].height;
		out->plane[i].bytes_per_row = s->planes[i].bytesPerRow;
		out->plane[i].offset = s->planes[i].offset;
		out->plane[i].size = s->planes[i].size;
	}
	return 0;
}

extern "C" void
sweet_venus_surf_lock(void *handle, bool read_only)
{
	SweetSurface *s = (SweetSurface *)handle;
	if (s == NULL) {
		return;
	}
	sweet_surface_coh_lock(s, read_only ? 1u : 0u);
}

extern "C" void
sweet_venus_surf_unlock(void *handle, bool read_only)
{
	SweetSurface *s = (SweetSurface *)handle;
	if (s == NULL) {
		return;
	}
	sweet_surface_coh_unlock(s, read_only);
	if (!read_only && s->state != NULL) {
		uint8_t *st = (uint8_t *)s->state->getBytesNoCopy();
		if (st != NULL) {
			OSIncrementAtomic((volatile SInt32 *)(st + 0xc));
		}
	}
}

extern "C" void
sweet_venus_surf_release(void *handle)
{
	SweetSurface *s = (SweetSurface *)handle;
	if (s != NULL) {
		s->release();
	}
}
#endif /* ARM64_BOARD_CONFIG_SWEET */
