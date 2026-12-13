/*
 * Built-in IOSurface for SWEET.
 *
 * Apple's IOSurface kext is closed. IOSurface.framework (iOS 16.7) finds
 * IOServiceNameMatching("IOCoreSurfaceRoot"), opens it with type 0 and
 * talks to the user client below:
 *
 *   sel 13  limits: struct out 0x18, u16 at +0x16 must be 1 (ABI version),
 *           +0 offset alignment mask, +4 bytes-per-row alignment mask,
 *           +8 max bytesPerRow, +0xc max width, +0x10 max height (IOSurfaceGetPropertyMaximum, plane
 *           keys too), +0x14 byte: detach mode (IOSurfaceClientInitDetachModeCode then writes the
 *           surface's shared state, which is mapped read-only here: it stays 0)
 *   sel 0   create: scalar [parent id], struct in = serialized property
 *           dictionary (binary or XML), struct out = lock result (0xa68)
 *   sel 4   lookup by id: scalar [id], struct out = lock result
 *   sel 34  lookup by mach port: scalar [port name], struct out = lock result
 *   sel 35  create mach port: scalars [id, options], scalar out [port name]
 *   traps   0/1 use count +/- (id, category), 2 lock / 3 unlock
 *           (id, options, &seed), 4/5 release (id)
 *
 * The lock result tells the library where the surface lives in the
 * caller's address space: +0 pixels, +8 shared state page (registry id,
 * seed at +0xc), +0x10 timestamps, then id, sizes and geometry (layout in
 * sweet_surface_fill_result). Every surface is wired kernel memory mapped
 * into each task that creates or looks it up; mappings are counted per
 * client and dropped on release or close.
 *
 * Values, notifications, accelerators and shared events are accepted and
 * ignored (logged once per selector).
 */
#include "SweetSurface.h"

#if defined(SWEET)
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/system.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSUnserialize.h>
#include <libkern/c++/OSSerialize.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSCollectionIterator.h>
#include <libkern/c++/OSSymbol.h>
#include <sys/proc.h>
#include <sys/errno.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>

__BEGIN_DECLS
#include <mach/mach_vm.h>
#include <mach/vm_statistics.h>
#include <kern/task.h>
#include <vm/vm_map.h>
#include <vm/vm_protos.h>
extern kern_return_t mach_vm_allocate_kernel(vm_map_t map, mach_vm_offset_t *addr,
    mach_vm_size_t size, int flags, vm_tag_t tag);
extern void sweet_surf_ledger_adjust(task_t task, int ledger_tag, int no_footprint, int64_t delta_bytes);
extern kern_return_t sweet_surf_resolve_owner(mach_port_name_t port_name, int is_id_token, task_t *out_task);
extern int sweet_surf_task_alive(task_t t);
__END_DECLS

enum {
	kSweetSurfaceCreate                 = 0,
	kSweetSurfaceLookup                 = 4,
	kSweetSurfaceSetYCbCrMatrix         = 5,
	kSweetSurfaceSetValue               = 9,    /* IOSurfaceClientSetValue / SetValues */
	kSweetSurfaceCopyValue              = 10,   /* IOSurfaceClientCopyValue / SyncValues */
	kSweetSurfaceRemoveValue            = 11,   /* IOSurfaceClientRemoveValue */
	kSweetSurfaceLimits                 = 13,
	kSweetSurfaceSetPurgeable           = 20,   /* IOSurfaceClientSetPurgeable */
	kSweetSurfaceSetOwnership           = 21,   /* IOSurfaceClientSetOwnership */
	kSweetSurfaceSetBulkAttachments     = 27,   /* 0x1b: IOSurfaceClientSetBulkAttachments (struct 0x88) */
	kSweetSurfaceGetGraphicsCommPage    = 32,   /* IOSurfaceGetGraphicsCommPageAddress */
	kSweetSurfaceLookupFromPort         = 34,
	kSweetSurfaceCreatePort             = 35,
	kSweetSurfaceEventCreate            = 36,   /* -[IOSurfaceSharedEvent init] */
	kSweetSurfaceEventSignalValue       = 37,   /* -[IOSurfaceSharedEvent setSignaledValue:] */
	kSweetSurfaceEventOpen              = 38,   /* -[IOSurfaceSharedEvent initWithMachPort:] */
	kSweetSurfaceEventNotify            = 39,   /* IOSurfaceSharedEventNotify[Event]Listener */
	kSweetSurfaceEventAddListener       = 40,   /* IOSurfaceSharedEventAdd[Event]Listener (async) */
	kSweetSurfaceEventRemoveListener    = 41,   /* IOSurfaceSharedEventRemove[Event]Listener */
	kSweetSurfaceSignalEvent            = 42,   /* IOSurfaceClientSignalEvent */
	kSweetSurfaceSetDetachMode          = 43,   /* IOSurfaceClientInit/SetDetachModeCode */
	kSweetSurfaceSetOwnershipIdentity   = 44,   /* IOSurfaceClientSetOwnershipIdentity */
	kSweetSurfaceEventWait              = 45,   /* -[IOSurfaceSharedEvent waitUntilSignaledValue:timeoutMS:] */
	kSweetSurfacePoolCreate             = 46,   /* -[IOSurfaceMemoryPool initWithProperties:] */
	kSweetSurfacePoolEnsure             = 47,   /* -[IOSurfaceMemoryPool ensureMemory:] */
	kSweetSurfacePoolFlush              = 48,   /* -[IOSurfaceMemoryPool flush:] */
	kSweetSurfacePoolCopyDebug          = 49,   /* -[IOSurfaceMemoryPool copyDebugInfo] */
};

enum {
	kSweetSurfaceTrapIncrementUse   = 0,
	kSweetSurfaceTrapDecrementUse   = 1,
	kSweetSurfaceTrapLock           = 2,
	kSweetSurfaceTrapUnlock         = 3,
	kSweetSurfaceTrapDetach         = 4,
	kSweetSurfaceTrapRelease        = 5,
};

enum {
	kSweetPurgeableNonVolatile      = 0,
	kSweetPurgeableVolatile         = 1,
	kSweetPurgeableEmpty            = 2,
	kSweetPurgeableKeepCurrent      = 3,
};

#define SWEET_SURFACE_RESULT_SIZE       0xa68
#define SWEET_SURFACE_MAX_ID            4096
#define SWEET_SURFACE_MAX_DIM           16384
#define SWEET_SURFACE_MAX_ALLOC         (256u << 20)
#define SWEET_SURFACE_MAX_PROPS         (64u << 10)
#define SWEET_SURFACE_ROW_ALIGN         64
#define SWEET_SURFACE_TIMESTAMPS        0x800   /* offset in the state page */
#define SWEET_SURFACE_STATE_SEED        0xc     /* u32 in the state page */
#define kIOSurfaceLockReadOnly          0x1

static IOLock       *sweet_surface_lock;
static IOLock       *sweet_values_lock;
static IOLock       *sweet_owner_lock;
static IOLock       *sweet_event_lock;
static uint32_t      sweet_surface_align_logged;	/* 0940: planes whose rows were rounded, first 16 logged */
static SweetSurface *sweet_surface_table[SWEET_SURFACE_MAX_ID];
static uint32_t      sweet_surface_users[SWEET_SURFACE_MAX_ID];
static uint32_t      sweet_surface_next_id = 1;
static uint32_t      sweet_surface_creates_logged;
static uint64_t      sweet_surface_wired;       /* bytes of buffer surfaces */
#define SWEET_SURFACE_WIRED_MAX         (1536ull << 20)

static struct {
	volatile uint64_t purgeCalls, setVolatile, setNonVolatile, setEmpty;
	volatile uint64_t purgedExplicit, purgedPressure, purgedBytes;
	volatile uint64_t rebacked, rebackedBytes, gpuEvicted;
	volatile uint64_t ownerCalls, ownerIdCalls, ownerMoves, ownerDisowns;
	volatile uint64_t detachCalls, releaseCalls, detachRaceSkips;
	volatile uint64_t eventsCreated, eventSignals, eventListeners, eventNotifies, eventWakes, eventWaits;
	volatile uint64_t poolsCreated, poolOps;
} sweet_surf_st;

static void sweet_owner_ensure_lock(void);
static void sweet_surface_owner_clear(SweetSurface *s);

/* GPU-23: CoreAnimation's HDR output surfaces ('CA Forward DM'): the display gives them the EDR gain (SweetFramebuffer) */
static void
sweet_surface_note_name(SweetSurface *s, OSString *name)
{
	const char *n = name != NULL ? name->getCStringNoCopy() : NULL;
	if (s != NULL && n != NULL && strncmp(n, "CA Forward DM", 13) == 0) {
		__atomic_store_n(&s->edrLayer, 1, __ATOMIC_RELEASE);
	}
}

OSDefineMetaClassAndStructors(SweetSurface, OSObject);

/*
 * 0975: scanout slots (boot-arg sweetscanout=1 or 2; docs/redfin/scanout-plan.md step d). backboardd's
 * framebuffer-sized surfaces (1125x2436 'BGRA', one plane, offset 0) get physically contiguous memory below 4 GB,
 * which the display engine reads directly: its apps-SMMU bank (SMR3 0xb40/0x402 -> bank 2) has translation off
 * (r35a, p mdp smmu). Slot 0 is the splash carve-out at 0xa1400000 (where p mdp test/scale drew), slots 1-6 come from
 * RAM, each allocated on first use and kept for the next surface. Every other create, and every create once the
 * slots are taken, gets ordinary memory as before.
 */
#define SWEET_SCAN_CARVE_PA     0xa1400000ULL
extern "C" void flush_dcache64(addr64_t addr, unsigned count, int phys);
static struct {
	IOMemoryDescriptor *md;
	uint64_t            pa;
	SweetSurface       *owner;          /* not retained: SweetSurface::free gives the slot back */
} sweet_scan_slot[SWEET_SCAN_SLOTS];
static IOLock *sweet_scan_lock;
static int sweet_scan_boot = -1;
static bool sweet_scan_ram_failed;

uint32_t
sweet_surface_scan_mode(void)
{
	if (sweet_scan_boot < 0) {
		/*
		 * 1046: absent = 2 (was 0). 0 off (blit, no slots); 1 slots + direct on at AppleCLCD::start; 2 slots + direct
		 * on by itself at the first swap of a scanout-slot surface (AppleCLCD::swap, sweet_scan_auto); 3 slots only
		 * (direct off until p scanout 1: what 2 was before 1046).
		 */
		int m = 2;
		PE_parse_boot_argn("sweetscanout", &m, sizeof(m));
		sweet_scan_boot = m < 0 ? 0 : m;
	}
	return (uint32_t)sweet_scan_boot;
}

/*
 * 1111: UBWC display surfaces. boot-arg sweetubwc: 0 (absent) = everything as 1110; 1 = the scanout slots are made
 * SWEET_SCAN_SLOT_LEN_UBWC long (+128 KB each, from the GPU pool, as the slots themselves), kern.sweet_ubwc_disp
 * starts 0; 2 = the same and kern.sweet_ubwc_disp starts 1. kern.sweet_ubwc_disp (bsd/dev/sweet_gpu.c) is read at
 * each scanout-slot create: 1 makes the new surface UBWC-ready (its UBWC layout fits the slot, allocSize grows to
 * it); a ready surface turns compressed only when a GPU client asks its metadata (SweetAccelerator GetMetadata,
 * while the sysctl is still 1). With sweetubwc 0 the sysctl has no effect.
 */
static int sweet_ubwc_boot_v = -1;

uint32_t
sweet_surface_ubwc_boot(void)
{
	if (sweet_ubwc_boot_v < 0) {
		int m = 2;
		PE_parse_boot_argn("sweetubwc", &m, sizeof(m));
		sweet_ubwc_boot_v = m < 0 || m > 2 ? 2 : m;
	}
	return (uint32_t)sweet_ubwc_boot_v;
}

uint64_t
sweet_surface_scan_len(void)
{
	return sweet_surface_ubwc_boot() != 0 ? SWEET_SCAN_SLOT_LEN_UBWC : SWEET_SCAN_SLOT_LEN;
}

/*
 * 1111: the UBWC layout of a W x H RGBA8 surface, as fdl6_layout (TILE6_3, ubwc, one level) and msm_media_info's
 * COLOR_FMT_RGBA8888_UBWC both give it: 16x4-pixel blocks, one meta byte each; meta pitch align(ceil(W/16), 64),
 * meta rows align(ceil(H/4), 16), the plane 4 KB aligned; colour pitch align(W x 4, 256), rows align(H, 16).
 * Meta at 0, colour after it. Returns the total bytes.
 */
static uint64_t
sweet_ubwc_layout(SweetSurface *s)
{
	uint32_t W = s->width, H = s->height;
	uint32_t mp = (((W + 15) / 16) + 63) & ~63u, mr = (((H + 3) / 4) + 15) & ~15u;
	uint32_t msz = (mp * mr + 4095) & ~4095u;
	uint32_t dp = (W * 4 + 255) & ~255u, dr = (H + 15) & ~15u;
	s->ubwcMeta = 0;
	s->ubwcMetaPitch = mp;
	s->ubwcMetaSize = msz;
	s->ubwcData = msz;
	s->ubwcDataPitch = dp;
	return (uint64_t)msz + (((uint64_t)dp * dr + 4095) & ~4095ULL);
}

/* 1111: (with the slot claimed) a UBWC-ready layout when kern.sweet_ubwc_disp is 1; NULL or why not */
static const char *
sweet_ubwc_ready(SweetSurface *s)
{
	if (sweet_surface_ubwc_boot() == 0 || !sweet_ubwc_disp) {
		return NULL;
	}
	uint64_t total = sweet_ubwc_layout(s);
	if (total > sweet_surface_scan_len() || s->ubwcDataPitch > 0xffff || s->ubwcDataPitch < s->width * 4) {
		s->ubwcMeta = s->ubwcMetaPitch = s->ubwcMetaSize = s->ubwcData = s->ubwcDataPitch = 0;
		return "UBWC layout larger than the slot";
	}
	s->ubwcReady = 1;
	if (total > s->allocSize) {
		s->allocSize = (uint32_t)total;         /* the client's IOSurfaceGetAllocSize covers both planes */
	}
	return NULL;
}

SweetSurface *
sweet_surface_scan_find_pa(uint64_t pa)
{
	uint32_t id = 0;
	if (pa == 0 || sweet_scan_lock == NULL) {
		return NULL;
	}
	IOLockLock(sweet_scan_lock);
	for (uint32_t n = 0; n < SWEET_SCAN_SLOTS; n++) {
		if (sweet_scan_slot[n].owner != NULL && sweet_scan_slot[n].pa == pa) {
			id = sweet_scan_slot[n].owner->id;
			break;
		}
	}
	IOLockUnlock(sweet_scan_lock);
	SweetSurface *s = id != 0 ? sweet_surface_copy(id) : NULL;
	if (s != NULL && (s->scanSlot == 0 || s->scanPA != pa)) {
		s->release();
		s = NULL;
	}
	return s;
}

static void
sweet_scan_release(SweetSurface *s)
{
	uint32_t n = s->scanSlot - 1;
	if (sweet_scan_lock != NULL && n < SWEET_SCAN_SLOTS) {
		IOLockLock(sweet_scan_lock);
		if (sweet_scan_slot[n].owner == s) {
			sweet_scan_slot[n].owner = NULL;
		}
		IOLockUnlock(sweet_scan_lock);
	}
	s->scanSlot = 0;
}

/*
 * The slot's memory, made on first use: the carve-out (slot 0) or, 0979, the GPU pool: HLOS RAM below 4 GB that XNU
 * does not manage (0xc4000000.., sweet_gpu.c gpool_ranges). r36a asked XNU for contiguous RAM below 4 GB and got
 * none: on redfin XNU's RAM starts at 4 GB (mkadt.py --highmem), and SRC0_ADDR is 32 bits with the MDP's SMMU bank
 * not translating. Pool memory is unmanaged like the carve-out: mapped write-combined, no cache maintenance.
 */
extern "C" int sweet_gpu_pool_alloc(uint64_t bytes, uint64_t *pa);
static bool
sweet_scan_make_locked(uint32_t n)
{
	uint64_t pa = SWEET_SCAN_CARVE_PA;
	if (n != 0) {
		if (sweet_scan_ram_failed) {
			return false;
		}
		pa = 0;
		if (sweet_gpu_pool_alloc(sweet_surface_scan_len(), &pa) != 0 || pa == 0 || pa + sweet_surface_scan_len() > (1ULL << 32)) {
			IOLog("SWEET SURF: scanout slot %u: no %#llx bytes in the GPU pool below 4 GB (%#llx): no more RAM slots\n", n,
			    sweet_surface_scan_len(), pa);
			sweet_scan_ram_failed = true;   /* (a pool block above 4 GB would leak: the ranges are all below) */
			return false;
		}
	}
	sweet_scan_slot[n].md = IOMemoryDescriptor::withPhysicalAddress(pa, sweet_surface_scan_len(), kIODirectionInOut);
	sweet_scan_slot[n].pa = pa;
	return sweet_scan_slot[n].md != NULL;
}

static bool
sweet_scan_lock_ready(void)
{
	if (sweet_scan_lock == NULL) {
		IOLock *lock = IOLockAlloc();
		if (lock != NULL && !OSCompareAndSwapPtr(NULL, lock, (void * volatile *)&sweet_scan_lock)) {
			IOLockFree(lock);
		}
	}
	return sweet_scan_lock != NULL;
}

/*
 * 0979: the slots' memory at boot. r36a: the first RAM slot, asked for when backboardd created its second surface
 * (68 s), found no contiguous 11 MB below 4 GB any more, so CA's 2-surface chain had one surface in a slot and one not.
 * AppleCLCD::start runs before userland: slot 0 (carve-out) and RAM slots 1..sweetscanslots (default 6) now.
 */
void
sweet_surface_scan_reserve(void)
{
	uint32_t want = SWEET_SCAN_SLOTS - 1, got = 0;
	if (sweet_surface_scan_mode() == 0 || !sweet_scan_lock_ready()) {
		return;
	}
	PE_parse_boot_argn("sweetscanslots", &want, sizeof(want));
	if (sweet_surface_ubwc_boot() != 0) {
		if (sweet_surface_ubwc_boot() == 2) {
			sweet_ubwc_disp = 1;
		}
		IOLog("SWEET SURF: ubwc: boot-arg sweetubwc=%u: slots %#llx bytes, kern.sweet_ubwc_disp %d\n",
		    sweet_surface_ubwc_boot(), sweet_surface_scan_len(), sweet_ubwc_disp);
	}
	if (want > SWEET_SCAN_SLOTS - 1) {
		want = SWEET_SCAN_SLOTS - 1;
	}
	IOLockLock(sweet_scan_lock);
	for (uint32_t n = 0; n <= want; n++) {
		if (sweet_scan_slot[n].md == NULL && !sweet_scan_make_locked(n)) {
			break;
		}
		IOMemoryMap *map = n != 0 ? sweet_scan_slot[n].md->map(kIOMapWriteCombineCache) : NULL;
		if (map != NULL) {
			bzero((void *)map->getVirtualAddress(), (size_t)sweet_surface_scan_len());     /* black, not old pool data */
			__asm__ volatile ("dsb sy" ::: "memory");
			map->release();
		}
		IOLog("SWEET SURF: scanout slot %u reserved: %s PA %#llx\n", n, n == 0 ? "carve-out" : "GPU-pool RAM",
		    sweet_scan_slot[n].pa);
		got++;
	}
	IOLockUnlock(sweet_scan_lock);
	IOLog("SWEET SURF: scanout: %u slots at boot (asked 1 + %u)\n", got, want);
}

IOMemoryDescriptor *
sweet_surface_scan_md(uint32_t slot, uint64_t *pa)
{
	IOMemoryDescriptor *md = NULL;
	*pa = 0;
	if (slot < SWEET_SCAN_SLOTS && sweet_scan_lock_ready()) {
		IOLockLock(sweet_scan_lock);
		md = sweet_scan_slot[slot].md;
		*pa = sweet_scan_slot[slot].pa;
		if (md != NULL) {
			md->retain();
		}
		IOLockUnlock(sweet_scan_lock);
	}
	return md;
}

/* create(): a framebuffer-sized backboardd surface goes into a free slot (zeroed): NULL, or why not. */
static const char *
sweet_scan_claim(SweetSurface *s)
{
	char name[32];
	if (sweet_surface_scan_mode() == 0) {
		return "scanout off (boot-arg sweetscanout)";
	}
	if (s->pixelFormat != 0x42475241 || s->planeCount > 1 || s->bytesPerElement != 4 || s->elementWidth != 1 ||
	    s->elementHeight != 1) {
		return "not one-plane BGRA";
	}
	if (s->offset != 0 || (s->bytesPerRow & 63) != 0 || s->bytesPerRow > 0xffff || s->allocSize > sweet_surface_scan_len()) {
		return "offset, rows or size";
	}
	proc_selfname(name, sizeof(name));
	if (strcmp(name, "backboardd") != 0) {
		return "not backboardd's";
	}
	if (!sweet_scan_lock_ready()) {
		return "no lock";
	}
	IOLockLock(sweet_scan_lock);
	uint32_t n;
	for (n = 0; n < SWEET_SCAN_SLOTS; n++) {
		if (sweet_scan_slot[n].owner == NULL && (sweet_scan_slot[n].md != NULL || sweet_scan_make_locked(n))) {
			break;
		}
	}
	if (n == SWEET_SCAN_SLOTS) {
		IOLockUnlock(sweet_scan_lock);
		return "slots full (or no memory for another)";
	}
	sweet_scan_slot[n].owner = s;
	sweet_scan_slot[n].md->retain();
	s->memory = sweet_scan_slot[n].md;
	s->scanSlot = n + 1;
	s->scanPA = sweet_scan_slot[n].pa;
	IOLockUnlock(sweet_scan_lock);
	const char *notUbwc = sweet_ubwc_ready(s);      /* 1111 */
	if (sweet_surface_ubwc_boot() != 0) {
		IOLog("SWEET SURF: ubwc: %ux%u surface in slot %u: %s (meta %#x pitch %u size %#x, colour %#x pitch %u, alloc %#x, "
		    "kern.sweet_ubwc_disp %d)\n", s->width, s->height, n, s->ubwcReady ? "UBWC-ready" : notUbwc != NULL ? notUbwc : "linear",
		    s->ubwcMeta, s->ubwcMetaPitch, s->ubwcMetaSize, s->ubwcData, s->ubwcDataPitch, s->allocSize, sweet_ubwc_disp);
	}
	IOBufferMemoryDescriptor *b = OSDynamicCast(IOBufferMemoryDescriptor, s->memory);
	if (b != NULL) {
		s->mapCache = kIOMapDefaultCache;       /* as every surface; the scanout cleans CPU-written frames */
		bzero(b->getBytesNoCopy(), (size_t)sweet_surface_scan_len());
		flush_dcache64((addr64_t)(uintptr_t)b->getBytesNoCopy(), (unsigned)sweet_surface_scan_len(), FALSE);
	} else {
		s->mapCache = kIOMapWriteCombineCache;  /* as the panel's own surface */
		uintptr_t va = s->kernelAddress();
		if (va != 0) {
			bzero((void *)va, (size_t)sweet_surface_scan_len());
			__asm__ volatile ("dsb sy" ::: "memory");
		}
	}
	IOLog("SWEET SURF: scanout slot %u (%s, PA %#llx) for a %ux%u surface, %u-byte rows\n", n, n != 0 ? "pool RAM" : "carve-out",
	    s->scanPA, s->width, s->height, s->bytesPerRow);
	return NULL;
}

SweetSurface *
sweet_surface_scan_copy(uint32_t slot, uint64_t *pa)
{
	uint32_t id = 0;
	*pa = 0;
	if (slot >= SWEET_SCAN_SLOTS || sweet_scan_lock == NULL) {
		return NULL;
	}
	IOLockLock(sweet_scan_lock);
	if (sweet_scan_slot[slot].owner != NULL) {
		id = sweet_scan_slot[slot].owner->id;
	}
	*pa = sweet_scan_slot[slot].pa;
	IOLockUnlock(sweet_scan_lock);
	SweetSurface *s = id != 0 ? sweet_surface_copy(id) : NULL;
	if (s != NULL && s->scanSlot != slot + 1) {
		s->release();
		s = NULL;
	}
	return s;
}

void
SweetSurface::free()
{
	sweet_surface_owner_clear(this);
	if (scanSlot != 0) {
		sweet_scan_release(this);       /* 0975: the slot's memory stays allocated for the next surface */
	} else if (isBuffer && memory != NULL) {
		OSAddAtomic64(-(SInt64)allocSize, (volatile SInt64 *)&sweet_surface_wired);
	}
	OSSafeReleaseNULL(kernelMap);
	OSSafeReleaseNULL(memory);
	OSSafeReleaseNULL(values);
	OSSafeReleaseNULL(valuesBin);
	OSSafeReleaseNULL(state);
	OSObject::free();
}

uintptr_t
SweetSurface::kernelAddress()
{
	IOLockLock(sweet_surface_lock);
	IOMemoryDescriptor *mem = memory;
	IOBufferMemoryDescriptor *buffer = OSDynamicCast(IOBufferMemoryDescriptor, mem);
	if (buffer != NULL) {
		uintptr_t va = (uintptr_t)buffer->getBytesNoCopy();
		IOLockUnlock(sweet_surface_lock);
		return va;
	}
	if (kernelMap == NULL && mem != NULL) {
		kernelMap = mem->map(kIOMapWriteCombineCache);
	}
	uintptr_t va = kernelMap != NULL ? (uintptr_t)kernelMap->getVirtualAddress() : 0;
	IOLockUnlock(sweet_surface_lock);
	return va;
}

static uint32_t *
sweet_surface_seed(SweetSurface *s)
{
	return (uint32_t *)((uint8_t *)s->state->getBytesNoCopy() + SWEET_SURFACE_STATE_SEED);
}

/*
 * Give the surface an id and a table slot; the table holds one retain and a
 * user count (creators, client mappings, kernel holders). Lock held.
 */
static bool
sweet_surface_insert_locked(SweetSurface *s)
{
	for (uint32_t n = 0; n < SWEET_SURFACE_MAX_ID - 1; n++) {
		uint32_t id = sweet_surface_next_id;
		sweet_surface_next_id = id + 1 < SWEET_SURFACE_MAX_ID ? id + 1 : 1;
		if (sweet_surface_table[id] == NULL) {
			s->id = id;
			s->retain();
			sweet_surface_table[id] = s;
			sweet_surface_users[id] = 1;
			*(uint64_t *)s->state->getBytesNoCopy() = id;   /* registry id */
			return true;
		}
	}
	return false;
}

/* Add a user to a surface that may have left the table (port lookups). */
static bool
sweet_surface_get(SweetSurface *s)
{
	bool ok = true;
	IOLockLock(sweet_surface_lock);
	if (sweet_surface_table[s->id] == s) {
		sweet_surface_users[s->id]++;
	} else if (sweet_surface_table[s->id] == NULL) {
		s->retain();
		sweet_surface_table[s->id] = s;
		sweet_surface_users[s->id] = 1;
	} else {
		ok = false;
	}
	IOLockUnlock(sweet_surface_lock);
	return ok;
}

/* Drop a user; the last one removes the surface from the table. */
static void
sweet_surface_put(SweetSurface *s)
{
	bool drop = false;
	IOLockLock(sweet_surface_lock);
	if (sweet_surface_table[s->id] == s && --sweet_surface_users[s->id] == 0) {
		sweet_surface_table[s->id] = NULL;
		drop = true;
	}
	IOLockUnlock(sweet_surface_lock);
	if (drop) {
		s->release();
	}
}

SweetSurface *
sweet_surface_copy(uint32_t id)
{
	SweetSurface *s = NULL;
	if (id == 0 || id >= SWEET_SURFACE_MAX_ID || sweet_surface_lock == NULL) {
		return NULL;
	}
	IOLockLock(sweet_surface_lock);
	s = sweet_surface_table[id];
	if (s != NULL) {
		s->retain();
	}
	IOLockUnlock(sweet_surface_lock);
	return s;
}

/* The table lock; the framebuffer may publish a surface before the root starts. */
static void
sweet_surface_init_lock(void)
{
	if (sweet_surface_lock == NULL) {
		IOLock *lock = IOLockAlloc();
		if (!OSCompareAndSwapPtr(NULL, lock, &sweet_surface_lock)) {
			IOLockFree(lock);
		}
	}
}

static SweetSurface *
sweet_surface_alloc(void)
{
	sweet_surface_init_lock();
	SweetSurface *s = OSTypeAlloc(SweetSurface);
	if (s == NULL || !s->init()) {
		OSSafeReleaseNULL(s);
		return NULL;
	}
	s->state = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
	    kIODirectionInOut | kIOMemoryKernelUserShared, page_size, page_size);
	if (s->state == NULL) {
		s->release();
		return NULL;
	}
	bzero(s->state->getBytesNoCopy(), page_size);
	return s;
}

static bool
sweet_surface_publish(SweetSurface *s)
{
	bool ok;
	IOLockLock(sweet_surface_lock);
	ok = sweet_surface_insert_locked(s);
	IOLockUnlock(sweet_surface_lock);
	return ok;
}

SweetSurface *
sweet_surface_create_physical(uint64_t phys, uint32_t width, uint32_t height,
    uint32_t bytesPerRow, uint32_t pixelFormat)
{
	SweetSurface *s = sweet_surface_alloc();
	if (s == NULL) {
		return NULL;
	}
	s->width = width;
	s->height = height;
	s->bytesPerRow = bytesPerRow;
	s->bytesPerElement = 4;
	s->elementWidth = s->elementHeight = 1;
	s->pixelFormat = pixelFormat;
	s->allocSize = (uint32_t)round_page(bytesPerRow * height);
	s->memory = IOMemoryDescriptor::withPhysicalAddress(phys, s->allocSize, kIODirectionInOut);
	s->mapCache = kIOMapWriteCombineCache;
	if (s->memory == NULL || !sweet_surface_publish(s)) {
		s->release();
		return NULL;
	}
	return s;
}

mach_port_name_t
sweet_surface_port_in_task(SweetSurface *s, task_t task)
{
	mach_port_name_t name = 0;
	IOUserClient::copyPortNameForObjectInTask(task, s, &name);
	return name;
}

static uint32_t
sweet_dict_u32(OSDictionary *dict, const char *key, uint32_t def)
{
	OSNumber *n = OSDynamicCast(OSNumber, dict->getObject(key));
	return n != NULL ? n->unsigned32BitValue() : def;
}

static uint32_t
sweet_div_up(uint32_t a, uint32_t b)
{
	return b > 1 ? (a + b - 1) / b : a;
}

static uint32_t
sweet_row_bytes(uint32_t width, uint32_t ew, uint32_t bpe)
{
	uint64_t row = (uint64_t)sweet_div_up(width, ew) * bpe;
	return (uint32_t)((row + SWEET_SURFACE_ROW_ALIGN - 1) & ~(uint64_t)(SWEET_SURFACE_ROW_ALIGN - 1));
}

/*
 * redfin 1258: kern.sweet_surfkeep (bsd/dev/sweet_gpu.c) / boot-arg sweetsurfkeep, default 0. 0xffffffff = not read yet.
 */
extern "C" uint32_t sweet_surfkeep;
uint32_t sweet_surfkeep = 0xffffffffu;
static uint32_t sweet_surface_keep_logged;
extern "C" uint32_t sweet_surface_keep_row(void);
uint32_t
sweet_surface_keep_row(void)
{
	if (sweet_surfkeep == 0xffffffffu) {
		/*
		 * 1096: default 2 (was 1 since 2026-11-05): keep the explicit row only for CA's archive-decode surfaces
		 * (sweet_surface_archive_decode). sweetsurfkeep=1 = 1258 as it was (<= 9 keys), 0 = always round.
		 */
		uint32_t v = 2;
		PE_parse_boot_argn("sweetsurfkeep", &v, sizeof(v));
		sweet_surfkeep = v > 2 ? 2 : v;
	}
	return sweet_surfkeep;
}

/*
 * redfin 1096: kern.sweet_surfkeep 2. 1258 kept the row of every surface made from <= 9 keys with an explicit
 * IOSurfaceBytesPerRow. The surfaces it was written for (klogs 11-05..11-14, "SWEET SURF: 1258 ... kept") are CA's
 * archive decoder's: 6 keys, made in the client (SpringBoard, MobilePhone, InCallService, Preferences, Quick Look),
 * small (glyph/icon size), 'LA08' or 'BGRA', CPU-written from a recorded blob, never a render target or a display
 * surface. Others in the <= 9 set were not: MobileSafari's 7-key 1125x2436 'BGRA' (4512-byte rows), Quick Look's
 * 7-key thumbnails. backboardd's display surfaces have 11 keys (never kept). Mode 2 keeps the row only when all of:
 * <= 6 keys, explicit row, not backboardd, under 1 M pixels. Everything else gets 0159/0940's 64-byte rows.
 */
#define SWEET_SURFKEEP_MAX_KEYS         6
#define SWEET_SURFKEEP_MAX_PIXELS       (1u << 20)
static bool
sweet_surface_archive_decode(SweetSurface *s, OSDictionary *props, const char *who)
{
	return props->getCount() <= SWEET_SURFKEEP_MAX_KEYS && props->getObject("IOSurfaceBytesPerRow") != NULL &&
	       strcmp(who, "backboardd") != 0 && (uint64_t)s->width * s->height < SWEET_SURFKEEP_MAX_PIXELS;
}

/* The key names of a create (first 24 decisions of mode 2 logged, to check the archive-decode test on the phone). */
static void
sweet_surface_key_names(OSDictionary *props, char *buf, size_t len)
{
	size_t at = 0;
	buf[0] = 0;
	OSCollectionIterator *it = OSCollectionIterator::withCollection(props);
	if (it == NULL) {
		return;
	}
	OSSymbol *k;
	while ((k = OSDynamicCast(OSSymbol, it->getNextObject())) != NULL && at + 2 < len) {
		const char *n = k->getCStringNoCopy();
		if (strncmp(n, "IOSurface", 9) == 0) {
			n += 9;
		}
		int w = snprintf(buf + at, len - at, "%s%s", at ? "," : "", n);
		if (w < 0) {
			break;
		}
		at += (size_t)w;
	}
	it->release();
}

/*
 * redfin 1096: kern.sweet_surfpad 0|1 (boot-arg sweetsurfpad, default 1). The A6xx GMEM blits (tile load/store,
 * hakios-metal's GMEM restore) move 16x4-pixel blocks, so a pass over an imported surface whose height is not a
 * multiple of 4 reads (and may write) up to 3 rows past its last one. The allocation covers whole 4-row groups
 * for the surface and each plane (rows, sizes and offsets the client sees do not change; only allocSize can grow).
 * New surfaces only. kern.sweet_surfpad_grew counts surfaces whose allocation grew by it.
 */
extern "C" uint32_t sweet_surfpad;
uint32_t sweet_surfpad = 0xffffffffu;
extern "C" uint32_t sweet_surfpad_grew;
uint32_t sweet_surfpad_grew;
extern "C" uint32_t sweet_surface_pad(void);
uint32_t
sweet_surface_pad(void)
{
	if (sweet_surfpad == 0xffffffffu) {
		uint32_t v = 1;
		PE_parse_boot_argn("sweetsurfpad", &v, sizeof(v));
		sweet_surfpad = v ? 1 : 0;
	}
	return sweet_surfpad;
}

/*
 * redfin 1096: kern.sweet_surfalign_limits (boot-arg sweetsurfalignlim, default 1). What IOSurfaceRootUserClient
 * selector 13 (limits, 0x18 bytes) answers as the offset (+0) and bytes-per-row (+4) alignment masks, which
 * IOSurface.framework hands to IOSurfaceAlignProperty / IOSurfaceGetPropertyAlignment: 1 = the row alignment this
 * kernel rounds to (0159's sweetsurfalign, 64: mask 63, as before 1096), 0 = no alignment (masks 0, test only),
 * a power of two N >= 2 = mask N - 1 (e.g. 256, to see whether a client follows the mask). Read at each query
 * (a process asks once, when IOSurface.framework starts in it).
 */
extern "C" uint32_t sweet_surfalign_limits;
uint32_t sweet_surfalign_limits = 0xffffffffu;
static uint32_t sweet_surface_row_align(void);
extern "C" uint32_t sweet_surface_limits_mask(void);
uint32_t
sweet_surface_limits_mask(void)
{
	if (sweet_surfalign_limits == 0xffffffffu) {
		uint32_t v = 1;
		PE_parse_boot_argn("sweetsurfalignlim", &v, sizeof(v));
		sweet_surfalign_limits = (v <= 1 || (v & (v - 1)) == 0) ? v : 1;
	}
	uint32_t v = sweet_surfalign_limits;
	if (v == 0) {
		return 0;
	}
	if (v == 1) {
		uint32_t a = sweet_surface_row_align();
		return a > 1 ? a - 1 : 0;
	}
	return v - 1;
}

/* 0159's row alignment (boot-arg sweetsurfalign=N, default 64, 0 = as asked); 1096 made it a function for selector 13. */
static uint32_t
sweet_surface_row_align(void)
{
	static uint32_t row_align = 0xffffffffu;
	if (row_align == 0xffffffffu) {
		uint32_t v = 64;
		PE_parse_boot_argn("sweetsurfalign", &v, sizeof(v));
		row_align = (v & (v - 1)) == 0 ? v : 0;
	}
	return row_align;
}

static uint32_t sweet_surface_keep2_logged;    /* 1096: mode-2 decisions logged with their key names (first 24) */

/* Geometry from the creation properties (IOSurface.h keys). */
static IOReturn
sweet_surface_layout(SweetSurface *s, OSDictionary *props)
{
	uint64_t end;

	s->width = sweet_dict_u32(props, "IOSurfaceWidth", 0);
	s->height = sweet_dict_u32(props, "IOSurfaceHeight", 0);
	s->bytesPerElement = (uint16_t)sweet_dict_u32(props, "IOSurfaceBytesPerElement", 4);
	s->elementWidth = (uint8_t)sweet_dict_u32(props, "IOSurfaceElementWidth", 1);
	s->elementHeight = (uint8_t)sweet_dict_u32(props, "IOSurfaceElementHeight", 1);
	s->pixelFormat = sweet_dict_u32(props, "IOSurfacePixelFormat", 0);
	/*
	 * (from HackiOS) 10-bit formats a wide-gamut iPhone asks for ('w30r', 'l10r', 'w30R' and
	 * 'b3a8' with its separate alpha plane): neither these surfaces nor the software renderer
	 * draw them, and the panel is 8-bit sRGB. Made as one-plane BGRA, which the client reads back.
	 */
	bool one_plane = false;
	/*
	 * flame: only for WebKit's content process, which draws its tiles with CoreGraphics on the CPU and
	 * reads the format back (its 'w30r' tiles stayed white otherwise). Clients that render the 10-bit
	 * format they asked for (CA's software renderer in chronod, Metal in widget extensions such as
	 * NewsToday2) write it into the BGRA surface: white widgets, garbled colours. Boot-arg
	 * sweetsurf10=0 never remaps, =2 always does.
	 */
	static int remap10 = -1;
	if (remap10 < 0) {
		uint32_t v = 1;
		PE_parse_boot_argn("sweetsurf10", &v, sizeof(v));
		remap10 = (int)v;
	}
	char who[32] = "";
	proc_selfname(who, sizeof(who));
	bool remap = remap10 == 2 || (remap10 == 1 && (
	    strcmp(who, "com.apple.WebKit.WebContent") == 0 ||
	    strcmp(who, "com.apple.WebKit.GPU") == 0 ||
	    strcmp(who, "MobileSafari") == 0));
	if (!remap) {
	} else if (s->pixelFormat == 0x77333072u || s->pixelFormat == 0x6C313072u || s->pixelFormat == 0x77333052u) {
		s->pixelFormat = 0x42475241u;           /* BGRA */
	} else if (s->pixelFormat == 0x62336138u) {
		s->pixelFormat = 0x42475241u;
		one_plane = true;
	}
	s->cacheMode = sweet_dict_u32(props, "IOSurfaceCacheMode", 0);
	s->offset = sweet_dict_u32(props, "IOSurfaceOffset", 0);
	/* DSP-07 B.1 / DSP-09 B / DSP-12: capture initial YCbCrMatrix / ColorPrimaries / TransferFunction if provided at create(),
	 * and set shared-state +0x28 non-zero so IOSurfaceClientCopyAllValues materializes bulk attachments from +0x30. */
	uint8_t *init_st = (s->state != NULL) ? (uint8_t *)s->state->getBytesNoCopy() : NULL;
	bool init_attached = false;
	sweet_surface_note_name(s, OSDynamicCast(OSString, props->getObject("IOSurfaceName")));
	if (OSString *ym = OSDynamicCast(OSString, props->getObject("IOSurfaceYCbCrMatrix"))) {
		const char *ms = ym->getCStringNoCopy();
		if (ms != NULL) {
			uint8_t code = 0;
			if (strnstr(ms, "709", 64) != NULL) {
				code = 1;       /* CICP ITU-R BT.709 */
			} else if (strnstr(ms, "601", 64) != NULL) {
				code = 6;       /* CICP ITU-R BT.601 */
			} else if (strnstr(ms, "2020", 64) != NULL) {
				code = 9;       /* CICP ITU-R BT.2020 */
			} else if (strnstr(ms, "240", 64) != NULL) {
				code = 7;       /* CICP SMPTE 240M */
			}
			if (code != 0) {
				__atomic_store_n(&s->ycbcrMatrix, code, __ATOMIC_RELEASE);
				if (init_st != NULL) {
					__atomic_store_n((uint32_t *)(init_st + 0x24), (uint32_t)code, __ATOMIC_RELEASE);
					init_st[0x30 + 0x3a] = code;
					init_attached = true;
				}
			}
		}
	}
	if (OSString *cp = OSDynamicCast(OSString, props->getObject("IOSurfaceColorPrimaries"))) {
		const char *cs = cp->getCStringNoCopy();
		if (cs != NULL) {
			uint8_t code = 0;
			if (strnstr(cs, "2020", 64) != NULL) {
				code = 9;       /* CICP ITU-R BT.2020 */
			} else if (strnstr(cs, "P3", 64) != NULL) {
				code = 12;      /* CICP Display P3 (D65) */
			} else if (strnstr(cs, "709", 64) != NULL) {
				code = 1;       /* CICP ITU-R BT.709 */
			}
			if (code != 0) {
				__atomic_store_n(&s->colorPrimaries, code, __ATOMIC_RELEASE);
				if (init_st != NULL) {
					init_st[0x30 + 0x3b] = code;
					init_attached = true;
				}
			}
		}
	}
	if (OSString *tf = OSDynamicCast(OSString, props->getObject("IOSurfaceTransferFunction"))) {
		const char *ts = tf->getCStringNoCopy();
		if (ts != NULL) {
			uint8_t code = 0;
			if (strnstr(ts, "2084", 64) != NULL || strnstr(ts, "PQ", 64) != NULL) {
				code = 16;      /* CICP SMPTE ST 2084 (PQ) */
			} else if (strnstr(ts, "HLG", 64) != NULL || strnstr(ts, "2100", 64) != NULL) {
				code = 18;      /* CICP ITU-R BT.2100 HLG */
			} else if (strnstr(ts, "sRGB", 64) != NULL) {
				code = 13;      /* CICP sRGB */
			} else if (strnstr(ts, "709", 64) != NULL) {
				code = 1;       /* CICP ITU-R BT.709 */
			}
			if (code != 0) {
				__atomic_store_n(&s->transferFunction, code, __ATOMIC_RELEASE);
				if (init_st != NULL) {
					init_st[0x30 + 0x3c] = code;
					init_attached = true;
				}
			}
		}
	}
	if (init_attached && init_st != NULL) {
		uint32_t *att_sz = (uint32_t *)(init_st + 0x28);
		if (__atomic_load_n(att_sz, __ATOMIC_RELAXED) == 0) {
			__atomic_store_n(att_sz, 1u, __ATOMIC_RELEASE);
		}
	}
	if (s->width > SWEET_SURFACE_MAX_DIM || s->height > SWEET_SURFACE_MAX_DIM ||
	    s->bytesPerElement > 64 || s->elementWidth == 0 || s->elementHeight == 0) {
		return kIOReturnBadArgument;
	}
	s->bytesPerRow = sweet_dict_u32(props, "IOSurfaceBytesPerRow",
	    sweet_row_bytes(s->width, s->elementWidth, s->bytesPerElement));
	if (s->bytesPerRow < (uint64_t)sweet_div_up(s->width, s->elementWidth) * s->bytesPerElement) {
		return kIOReturnBadArgument;
	}
	/*
	 * 0159: single-plane rows 64-byte aligned (boot-arg sweetsurfalign=N, 0 = as asked). Core Animation
	 * asks 16/32-byte aligned rows (5088 for 1271 BGRA pixels, 96 for 96 A8 ones); Turnip makes linear
	 * images only at 64-byte pitches, so the Metal bridge copied each such layer into an image of its own
	 * every frame (6.6 ms of backboardd's ~12 ms frame). Creators read the rows back with
	 * IOSurfaceGetBytesPerRow.
	 */
	uint32_t row_align = sweet_surface_row_align();
	/*
	 * 0940: the planes' rows too (boot-arg sweetsurfplanar=0: not), and a surface with plane info of one
	 * plane like one without (Core Animation's A8/RG8/BGRA layers still reached Turnip at 96/160/224-byte
	 * pitches on r18g: ~100 "explicit layout refused" a session, each texture shadow-copied every frame).
	 * A plane whose rows grow is moved past the plane before it where the creator's offset would overlap
	 * it; the creators read rows and plane bases back (IOSurfaceGetBytesPerRowOfPlane, ...BaseAddressOfPlane:
	 * 0927's lock result). sweetsurfalign=0 turns all of it off.
	 */
	static uint32_t planar_align = 0xffffffffu;
	if (planar_align == 0xffffffffu) {
		uint32_t v = 1;
		PE_parse_boot_argn("sweetsurfplanar", &v, sizeof(v));
		planar_align = v ? row_align : 0;
	}
	OSArray *plane_info = OSDynamicCast(OSArray, props->getObject("IOSurfacePlaneInfo"));
	/*
	 * redfin 1258 (Yofuness 0251, kern.sweet_surfkeep / boot-arg sweetsurfkeep, default 0 = as before): a surface made
	 * from a recorded key set (at most 9 keys: QuartzCore's iosurface_keys_allow_list) with an explicit row keeps that
	 * row, its planes' rows too. CA's archive decoder copies a recorded blob written at the client's (32-byte) row and
	 * never reads the row back, so 0159's 64-byte rounding shears it: glyph stripes (Control Center). New surfaces
	 * only. Line SWEET SURF: 1258 ... for the first 32 such surfaces whose row 0159 would round (also with 0).
	 */
	bool recorded = props->getCount() <= 9 && props->getObject("IOSurfaceBytesPerRow") != NULL;
	uint32_t keep_mode = sweet_surface_keep_row();
	/* 1096: mode 2 keeps the row of CA's archive-decode surfaces only (sweet_surface_archive_decode) */
	bool keep_row = recorded && (keep_mode == 1 || (keep_mode == 2 && sweet_surface_archive_decode(s, props, who)));
	if (recorded && row_align > 1 && (s->bytesPerRow & (row_align - 1)) != 0) {
		if (sweet_surface_keep_logged < 32) {
			sweet_surface_keep_logged++;
			IOLog("SWEET SURF: 1258 %u keys %ux%u fmt 0x%x row %u %s (%s)\n", props->getCount(), s->width, s->height,
			    s->pixelFormat, s->bytesPerRow, keep_row ? "kept" : "rounded", who);
		}
		if (keep_mode == 2 && sweet_surface_keep2_logged < 24) {
			char keys[192];
			sweet_surface_keep2_logged++;
			sweet_surface_key_names(props, keys, sizeof(keys));
			IOLog("SWEET SURF: 1096 surfkeep 2: %s %ux%u fmt 0x%x row %u %s; keys %s\n", who, s->width, s->height,
			    s->pixelFormat, s->bytesPerRow, keep_row ? "kept (archive decode)" : "rounded to 64", keys);
		}
	}
	if (!keep_row && row_align > 1 && (one_plane || plane_info == NULL || (plane_info->getCount() == 1 && planar_align > 1))) {
		s->bytesPerRow = (s->bytesPerRow + row_align - 1) & ~(row_align - 1);
	}
	uint32_t plane_align = keep_row ? 0 : planar_align;      /* 1258 */
	end = (uint64_t)s->offset + (uint64_t)s->bytesPerRow * sweet_div_up(s->height, s->elementHeight);

	OSArray *planes = one_plane ? NULL : plane_info;
	s->planeCount = 0;
	if (planes != NULL) {
		uint64_t next = s->offset;
		uint64_t prev_end = s->offset;		/* 0940: the end of the plane before (rows rounded) */
		bool moved = false;
		if (planes->getCount() > SWEET_SURFACE_MAX_PLANES) {
			return kIOReturnBadArgument;
		}
		for (unsigned int i = 0; i < planes->getCount(); i++) {
			OSDictionary *pd = OSDynamicCast(OSDictionary, planes->getObject(i));
			struct sweet_surface_plane *p = &s->planes[i];
			if (pd == NULL) {
				return kIOReturnBadArgument;
			}
			p->width = sweet_dict_u32(pd, "IOSurfacePlaneWidth", s->width);
			p->height = sweet_dict_u32(pd, "IOSurfacePlaneHeight", s->height);
			p->bytesPerElement = (uint16_t)sweet_dict_u32(pd, "IOSurfacePlaneBytesPerElement", 1);
			p->elementWidth = (uint8_t)sweet_dict_u32(pd, "IOSurfacePlaneElementWidth", 1);
			p->elementHeight = (uint8_t)sweet_dict_u32(pd, "IOSurfacePlaneElementHeight", 1);
			if (p->width > SWEET_SURFACE_MAX_DIM || p->height > SWEET_SURFACE_MAX_DIM ||
			    p->bytesPerElement > 64 || p->elementWidth == 0 || p->elementHeight == 0) {
				return kIOReturnBadArgument;
			}
			p->bytesPerRow = sweet_dict_u32(pd, "IOSurfacePlaneBytesPerRow",
			    sweet_row_bytes(p->width, p->elementWidth, p->bytesPerElement));
			p->offset = sweet_dict_u32(pd, "IOSurfacePlaneOffset", (uint32_t)next);
			p->size = sweet_dict_u32(pd, "IOSurfacePlaneSize",
			    p->bytesPerRow * sweet_div_up(p->height, p->elementHeight));
			if (plane_align > 1 && (p->bytesPerRow & (plane_align - 1)) != 0) {
				uint32_t was_row = p->bytesPerRow;
				uint64_t row = ((uint64_t)p->bytesPerRow + plane_align - 1) & ~(uint64_t)(plane_align - 1);
				uint64_t size = row * sweet_div_up(p->height, p->elementHeight);
				if (row > 0xffffffffull || size > 0xffffffffull) {
					return kIOReturnBadArgument;
				}
				p->bytesPerRow = (uint32_t)row;
				if (size > p->size) {
					p->size = (uint32_t)size;
				}
				moved = true;
				if (sweet_surface_align_logged < 16) {
					sweet_surface_align_logged++;
					IOLog("SWEET SURF: 0940 fmt 0x%x %ux%u plane %u rows %u -> %u\n", s->pixelFormat, s->width,
					    s->height, i, was_row, p->bytesPerRow);
				}
			}
			if (moved && (uint64_t)p->offset < prev_end) {
				/* the plane before grew into this one: after it, page-aligned if the creator's was */
				uint64_t at = (p->offset & PAGE_MASK) == 0 ? round_page(prev_end) :
				    ((prev_end + plane_align - 1) & ~(uint64_t)(plane_align - 1));
				if (at + p->size > 0xffffffffull) {
					return kIOReturnBadArgument;
				}
				p->offset = (uint32_t)at;
			}
			if ((uint64_t)p->offset + p->size > prev_end) {
				prev_end = (uint64_t)p->offset + p->size;
			}
			next = round_page((uint64_t)p->offset + p->size);
			if ((uint64_t)p->offset + p->size > end) {
				end = (uint64_t)p->offset + p->size;
			}
		}
		s->planeCount = planes->getCount();
		/*
		 * Planar surfaces whose creator gave no top-level geometry: report the sum over
		 * the planes (b3a8 = BGRA + A8: 5 bytes per pixel), as Core Animation checks
		 * IOSurfaceGetBytesPerRow against the format's full pixel size ("unexpected
		 * bytes-per-row value of 4544, expected at least 5625": Safari pages stayed blank).
		 * The allocation comes from the planes alone.
		 */
		if (props->getObject("IOSurfaceBytesPerRow") == NULL && s->planeCount > 1) {
			uint32_t bpr = 0, bpe = 0;
			end = s->offset;
			for (uint32_t i = 0; i < s->planeCount; i++) {
				const struct sweet_surface_plane *p = &s->planes[i];
				bpr += (uint32_t)((uint64_t)p->bytesPerRow * s->width / (p->width ? p->width : 1));
				bpe += p->bytesPerElement;
				if ((uint64_t)p->offset + p->size > end) {
					end = (uint64_t)p->offset + p->size;
				}
			}
			s->bytesPerRow = bpr;
			if (props->getObject("IOSurfaceBytesPerElement") == NULL && bpe <= 64) {
				s->bytesPerElement = (uint16_t)bpe;
			}
		}
	}

	/* 1096 kern.sweet_surfpad: whole 4-row groups behind the surface and each plane (GMEM 16x4 blocks) */
	uint64_t pad_end = end;
	if (sweet_surface_pad() != 0) {
		uint32_t rows = sweet_div_up(s->height, s->elementHeight);
		uint64_t e = (uint64_t)s->offset + (uint64_t)s->bytesPerRow * ((rows + 3) & ~3u);
		if (s->planeCount == 0 && e > pad_end) {
			pad_end = e;
		}
		for (uint32_t i = 0; i < s->planeCount; i++) {
			const struct sweet_surface_plane *p = &s->planes[i];
			uint32_t prow = sweet_div_up(p->height, p->elementHeight);
			uint64_t pe = (uint64_t)p->offset + (uint64_t)p->bytesPerRow * ((prow + 3) & ~3u);
			if ((uint64_t)p->offset + p->size > pe) {
				pe = (uint64_t)p->offset + p->size;
			}
			if (pe > pad_end) {
				pad_end = pe;
			}
		}
	}
	uint64_t alloc = sweet_dict_u32(props, "IOSurfaceAllocSize", 0);
	if (alloc < end) {
		alloc = end;
	}
	if (round_page(alloc) < round_page(pad_end)) {
		OSIncrementAtomic((volatile SInt32 *)&sweet_surfpad_grew);
	}
	if (alloc < pad_end) {
		alloc = pad_end;
	}
	alloc = round_page(alloc);
	if (alloc == 0 || alloc > SWEET_SURFACE_MAX_ALLOC) {
		return kIOReturnNoMemory;
	}
	s->allocSize = (uint32_t)alloc;
	return kIOReturnSuccess;
}

/* Per-client mapping of one surface. */
class SweetSurfaceRef : public OSObject {
	OSDeclareDefaultStructors(SweetSurfaceRef);

public:
	SweetSurface     *surface;
	IOMemoryMap      *data;
	IOMemoryMap      *state;
	vm_map_t          dataMap;      /* retained when dataAddr is an overwrite-managed range */
	task_t            task;         /* retained with dataMap */
	mach_vm_address_t dataAddr;
	mach_vm_size_t    dataSize;
	uint32_t          count;
	uint32_t          detaching;    /* GPU-22 / GPU-23 1a: trap 4 calls awaiting trap 5 */
	bool              detached;     /* true once detaching >= count: skipped by lookups */
	int32_t           use[2];       /* 1258: what this client added to the use counts (kern.sweet_surf_inuse != 0) */
	int32_t           locks;        /* active trapLock count on this ref */

	bool init() APPLE_KEXT_OVERRIDE { return OSObject::init(); }
	void free() APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(SweetSurfaceRef, OSObject);

void
SweetSurfaceRef::free()
{
	OSSafeReleaseNULL(data);
	if (dataMap != NULL && dataAddr != 0 && dataSize != 0) {
		(void)mach_vm_deallocate(dataMap, dataAddr, dataSize);
		dataAddr = 0;
		dataSize = 0;
	}
	if (dataMap != NULL) {
		vm_map_deallocate(dataMap);
		dataMap = NULL;
	}
	if (task != NULL) {
		task_deallocate(task);
		task = NULL;
	}
	OSSafeReleaseNULL(state);
	if (surface != NULL && locks > 0) {
		OSAddAtomic(-locks, &surface->lockCount);
		locks = 0;
	}
	if (surface != NULL && (use[0] != 0 || use[1] != 0)) {
		/* 1258: a client that goes (exit, crash, last release) leaves no use count behind, as IOSurface's own */
		OSAddAtomic(-use[0], &surface->clientUse);
		OSAddAtomic(-use[1], &surface->clientUse1);
		use[0] = use[1] = 0;
		sweet_surface_publish_use(surface);
	}
	if (surface != NULL) {
		sweet_surface_put(surface);
		surface->release();
		surface = NULL;
	}
	OSObject::free();
}

/* ---- GPU-23 1d/1f: Shared Events (sels 36-42, 45) & Memory Pools (sels 46-49) ---- */

class IOSurfaceRootUserClient;

struct sweet_event_watch {
	IOSurfaceRootUserClient *client;
	uint64_t listenerKey;
	uint64_t eventObj;
	uint64_t block;
	uint64_t targetValue;
	bool     active;
};

class SweetSharedEvent : public OSObject {
	OSDeclareDefaultStructors(SweetSharedEvent);

public:
	IOBufferMemoryDescriptor *shm;
	uint64_t                  traceID;
	struct sweet_event_watch *watches;
	uint32_t                  watchCap;
	uint32_t                  waiters;

	bool init() APPLE_KEXT_OVERRIDE { return OSObject::init(); }
	void free() APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(SweetSharedEvent, OSObject);

void
SweetSharedEvent::free()
{
	if (watches != NULL) {
		IODelete(watches, struct sweet_event_watch, watchCap);
		watches = NULL;
		watchCap = 0;
	}
	OSSafeReleaseNULL(shm);
	OSObject::free();
}

class SweetEventMap : public OSObject {
	OSDeclareDefaultStructors(SweetEventMap);

public:
	SweetSharedEvent *event;
	IOMemoryMap      *map;

	bool init() APPLE_KEXT_OVERRIDE { return OSObject::init(); }
	void free() APPLE_KEXT_OVERRIDE
	{
		OSSafeReleaseNULL(map);
		OSSafeReleaseNULL(event);
		OSObject::free();
	}
};

OSDefineMetaClassAndStructors(SweetEventMap, OSObject);

class SweetSurfacePool : public OSObject {
	OSDeclareDefaultStructors(SweetSurfacePool);

public:
	uint64_t      poolId;
	OSDictionary *props;

	bool init() APPLE_KEXT_OVERRIDE { return OSObject::init(); }
	void free() APPLE_KEXT_OVERRIDE
	{
		OSSafeReleaseNULL(props);
		OSObject::free();
	}
};

OSDefineMetaClassAndStructors(SweetSurfacePool, OSObject);

#define SWEET_EVENT_MAX_LISTENERS       256
static struct sweet_event_listener {
	IOSurfaceRootUserClient *client;
	uint64_t                 key;
	OSAsyncReference64       asyncRef;
	mach_port_t              wakePort;
	bool                     active;
} sweet_listeners[SWEET_EVENT_MAX_LISTENERS];
static uint64_t sweet_next_event_trace_id = 1;
static uint64_t sweet_next_pool_id = 1;

static void
sweet_event_ensure_lock(void)
{
	if (__atomic_load_n(&sweet_event_lock, __ATOMIC_ACQUIRE) == NULL) {
		IOLock *l = IOLockAlloc();
		if (l != NULL && !OSCompareAndSwapPtr(NULL, l, &sweet_event_lock)) {
			IOLockFree(l);
		}
	}
}

static void
sweet_event_remove_client(IOSurfaceRootUserClient *client)
{
	if (__atomic_load_n(&sweet_event_lock, __ATOMIC_ACQUIRE) == NULL) {
		return;
	}
	mach_port_t ports[32];
	uint32_t np = 0;
	for (;;) {
		np = 0;
		IOLockLock(sweet_event_lock);
		for (uint32_t i = 0; i < SWEET_EVENT_MAX_LISTENERS; i++) {
			if (sweet_listeners[i].active && sweet_listeners[i].client == client) {
				sweet_listeners[i].active = false;
				sweet_listeners[i].client = NULL;
				mach_port_t wp = sweet_listeners[i].wakePort;
				sweet_listeners[i].wakePort = MACH_PORT_NULL;
				if (wp != MACH_PORT_NULL && np < 32) {
					ports[np++] = wp;
					if (np == 32) {
						break;
					}
				}
			}
		}
		IOLockUnlock(sweet_event_lock);
		for (uint32_t j = 0; j < np; j++) {
			IOUserClient::releaseNotificationPort(ports[j]);
		}
		if (np < 32) {
			break;
		}
	}
}

class IOCoreSurfaceRoot : public IOService {
	OSDeclareDefaultStructors(IOCoreSurfaceRoot);

public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(IOCoreSurfaceRoot, IOService);

static void sweet_inuse_start(void);      /* 1258 */

bool
IOCoreSurfaceRoot::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	sweet_surface_init_lock();
	if (sweet_surface_inuse_mode() != 0) {
		sweet_inuse_start();    /* 1258: boot-arg sweetsurfinuse */
	}
	setProperty(kIOUserClientClassKey, "IOSurfaceRootUserClient");
	registerService();
	IOLog("SWEET SURF: IOCoreSurfaceRoot registered\n");
	return true;
}

class IOSurfaceRootUserClient : public IOUserClient {
	OSDeclareDefaultStructors(IOSurfaceRootUserClient);

	task_t   fTask;
	IOLock  *fLock;
	OSArray *fRefs;
	OSArray *fEventMaps;

	SweetSurfaceRef *findRef(uint32_t id, unsigned int *index, bool detachedOnly = false, bool anyState = false);
	IOReturn addRef(SweetSurface *s, SweetSurfaceRef **refOut, bool *existing);
	IOReturn returnSurface(SweetSurface *s, IOExternalMethodArguments *args);
	IOReturn create(IOExternalMethodArguments *args);
	IOReturn mapSharedEvent(SweetSharedEvent *ev, mach_vm_address_t *addrOut);

	friend IOReturn sweet_surface_set_purgeable(SweetSurface *s, uint32_t newState, uint32_t *oldStateOut, bool fromPressure);

public:
	static IOReturn sendEventAsync(OSAsyncReference64 ref, io_user_reference_t args[], UInt32 numArgs)
	{
		return IOUserClient::sendAsyncResult64(ref, kIOReturnSuccess, args, numArgs);
	}

	bool initWithTask(task_t owningTask, void *securityID, UInt32 type) APPLE_KEXT_OVERRIDE;
	void free() APPLE_KEXT_OVERRIDE;
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target,
	    void *reference) APPLE_KEXT_OVERRIDE;
	IOExternalTrap *getTargetAndTrapForIndex(IOService **targetP, UInt32 index) APPLE_KEXT_OVERRIDE;

	IOReturn trapUseCount(void *id, void *category, void *, void *, void *, void *);
	IOReturn trapIncUse(void *id, void *category, void *, void *, void *, void *);    /* 0976 */
	IOReturn trapDecUse(void *id, void *category, void *, void *, void *, void *);
	void refUse(void *id, void *category, int delta);       /* 1258 */
	IOReturn trapLock(void *id, void *options, void *seedOut, void *, void *, void *);
	IOReturn trapUnlock(void *id, void *options, void *seedOut, void *, void *, void *);
	IOReturn trapDetach(void *id, void *, void *, void *, void *, void *);
	IOReturn trapRelease(void *id, void *, void *, void *, void *, void *);
};

OSDefineMetaClassAndStructors(IOSurfaceRootUserClient, IOUserClient);

static void
sweet_event_signal(SweetSharedEvent *ev, uint64_t val)
{
	if (ev == NULL || ev->shm == NULL) {
		return;
	}
	sweet_event_ensure_lock();
	volatile uint64_t *vp = (volatile uint64_t *)ev->shm->getBytesNoCopy();
	__atomic_fetch_add(&sweet_surf_st.eventSignals, 1, __ATOMIC_RELAXED);

	struct pending_fire {
		OSAsyncReference64 asyncRef;
		uint64_t           block;
		uint64_t           eventObj;
		uint64_t           curVal;
		bool               hasPort;
	} fires[16];

	for (;;) {
		uint32_t nf = 0;
		bool more = false;
		IOLockLock(sweet_event_lock);
		uint64_t cur = __atomic_load_n(vp, __ATOMIC_RELAXED);
		if (val > cur) {
			__atomic_store_n(vp, val, __ATOMIC_RELEASE);
			cur = val;
		}
		if (ev->waiters > 0) {
			IOLockWakeup(sweet_event_lock, ev, false);
		}
		for (uint32_t i = 0; i < ev->watchCap; i++) {
			struct sweet_event_watch *w = &ev->watches[i];
			if (!w->active || cur < w->targetValue) {
				continue;
			}
			if (nf == 16) {
				more = true;
				break;
			}
			w->active = false;
			bzero(&fires[nf], sizeof(fires[nf]));
			fires[nf].block = w->block;
			fires[nf].eventObj = w->eventObj;
			fires[nf].curVal = cur;
			for (uint32_t k = 0; k < SWEET_EVENT_MAX_LISTENERS; k++) {
				if (sweet_listeners[k].active &&
				    sweet_listeners[k].client == w->client &&
				    sweet_listeners[k].key == w->listenerKey) {
					memcpy(fires[nf].asyncRef, sweet_listeners[k].asyncRef, sizeof(OSAsyncReference64));
					fires[nf].hasPort = true;
					break;
				}
			}
			nf++;
		}
		IOLockUnlock(sweet_event_lock);
		for (uint32_t j = 0; j < nf; j++) {
			if (fires[j].hasPort) {
				io_user_reference_t margs[3] = {
					(io_user_reference_t)fires[j].block,
					(io_user_reference_t)fires[j].eventObj,
					(io_user_reference_t)fires[j].curVal,
				};
				(void)IOSurfaceRootUserClient::sendEventAsync(fires[j].asyncRef, margs, 3);
				__atomic_fetch_add(&sweet_surf_st.eventWakes, 1, __ATOMIC_RELAXED);
			}
		}
		if (!more) {
			break;
		}
	}
}

#define SWEET_SURF_CLIENTS_MAX          256
static IOLock                  *sweet_clients_lock;
static IOSurfaceRootUserClient *sweet_clients[SWEET_SURF_CLIENTS_MAX];
static SweetSurface            *sweet_owned_head;

static void
sweet_clients_ensure_lock(void)
{
	if (__atomic_load_n(&sweet_clients_lock, __ATOMIC_ACQUIRE) == NULL) {
		IOLock *l = IOLockAlloc();
		if (l != NULL && !OSCompareAndSwapPtr(NULL, l, &sweet_clients_lock)) {
			IOLockFree(l);
		}
	}
}

static void
sweet_client_register(IOSurfaceRootUserClient *c)
{
	sweet_clients_ensure_lock();
	IOLockLock(sweet_clients_lock);
	for (uint32_t i = 0; i < SWEET_SURF_CLIENTS_MAX; i++) {
		if (sweet_clients[i] == NULL) {
			sweet_clients[i] = c;
			break;
		}
	}
	IOLockUnlock(sweet_clients_lock);
}

static void
sweet_client_unregister(IOSurfaceRootUserClient *c)
{
	if (__atomic_load_n(&sweet_clients_lock, __ATOMIC_ACQUIRE) == NULL) {
		return;
	}
	IOLockLock(sweet_clients_lock);
	for (uint32_t i = 0; i < SWEET_SURF_CLIENTS_MAX; i++) {
		if (sweet_clients[i] == c) {
			sweet_clients[i] = NULL;
		}
	}
	IOLockUnlock(sweet_clients_lock);
}

static void
sweet_owner_ensure_lock(void)
{
	if (__atomic_load_n(&sweet_owner_lock, __ATOMIC_ACQUIRE) == NULL) {
		IOLock *l = IOLockAlloc();
		if (l != NULL && !OSCompareAndSwapPtr(NULL, l, &sweet_owner_lock)) {
			IOLockFree(l);
		}
	}
}

static void
sweet_owner_link_locked(SweetSurface *s)
{
	s->ownerPrev = NULL;
	s->ownerNext = sweet_owned_head;
	if (sweet_owned_head != NULL) {
		sweet_owned_head->ownerPrev = s;
	}
	sweet_owned_head = s;
}

static void
sweet_owner_unlink_locked(SweetSurface *s)
{
	if (s->ownerPrev != NULL) {
		s->ownerPrev->ownerNext = s->ownerNext;
	} else if (sweet_owned_head == s) {
		sweet_owned_head = s->ownerNext;
	}
	if (s->ownerNext != NULL) {
		s->ownerNext->ownerPrev = s->ownerPrev;
	}
	s->ownerPrev = NULL;
	s->ownerNext = NULL;
}

static void
sweet_surface_set_owner(SweetSurface *s, task_t newOwner, int newTag, uint32_t newOpts, bool keepOwner = false)
{
	if (s == NULL || !s->isBuffer) {
		return;
	}
	sweet_owner_ensure_lock();
	task_t dropOwner = TASK_NULL;
	IOLockLock(sweet_owner_lock);
	task_t targetOwner = keepOwner ? s->ownerTask : newOwner;
	int effTag = (newTag == VM_LEDGER_TAG_UNCHANGED)
	    ? (s->ownerLedgerTag != 0 ? s->ownerLedgerTag : VM_LEDGER_TAG_GRAPHICS)
	    : (newTag != 0 ? newTag : VM_LEDGER_TAG_GRAPHICS);
	uint8_t noFp = ((newOpts & (VM_LEDGER_FLAG_NO_FOOTPRINT | VM_LEDGER_FLAG_NO_FOOTPRINT_FOR_DEBUG)) != 0 ||
	    effTag == VM_LEDGER_TAG_NETWORK) ? 1 : 0;

	if (s->ownerTask != TASK_NULL) {
		if (s->ownerCharged) {
			sweet_surf_ledger_adjust(s->ownerTask, s->ownerLedgerTag, s->ownerNoFootprint, -(int64_t)s->allocSize);
			s->ownerCharged = 0;
		}
		if (s->ownerTask != targetOwner) {
			sweet_owner_unlink_locked(s);
			dropOwner = s->ownerTask;
			s->ownerTask = TASK_NULL;
		}
	}

	s->ownerLedgerTag = effTag;
	s->ownerNoFootprint = noFp;
	if (targetOwner != TASK_NULL && sweet_surf_task_alive(targetOwner)) {
		if (s->ownerTask != targetOwner) {
			task_reference(targetOwner);
			s->ownerTask = targetOwner;
			sweet_owner_link_locked(s);
		}
		if (s->purgeableState == kSweetPurgeableNonVolatile && s->memory != NULL) {
			sweet_surf_ledger_adjust(targetOwner, effTag, noFp, (int64_t)s->allocSize);
			s->ownerCharged = 1;
		}
	} else if (s->ownerTask != TASK_NULL) {
		sweet_owner_unlink_locked(s);
		dropOwner = s->ownerTask;
		s->ownerTask = TASK_NULL;
	}
	IOLockUnlock(sweet_owner_lock);

	if (dropOwner != TASK_NULL) {
		task_deallocate(dropOwner);
	}
}

static void
sweet_surface_owner_clear(SweetSurface *s)
{
	if (s != NULL && s->isBuffer) {
		sweet_surface_set_owner(s, TASK_NULL, VM_LEDGER_TAG_GRAPHICS, 0, false);
	}
}

extern "C" void
sweet_surface_task_disown(task_t task)
{
	if (task == TASK_NULL || __atomic_load_n(&sweet_owner_lock, __ATOMIC_ACQUIRE) == NULL) {
		return;
	}
	uint32_t drops = 0;
	IOLockLock(sweet_owner_lock);
	for (SweetSurface *s = sweet_owned_head; s != NULL;) {
		SweetSurface *next = s->ownerNext;
		if (s->ownerTask == task) {
			if (s->ownerCharged) {
				sweet_surf_ledger_adjust(task, s->ownerLedgerTag, s->ownerNoFootprint, -(int64_t)s->allocSize);
				s->ownerCharged = 0;
			}
			sweet_owner_unlink_locked(s);
			s->ownerTask = TASK_NULL;
			drops++;
			__atomic_fetch_add(&sweet_surf_st.ownerDisowns, 1, __ATOMIC_RELAXED);
		}
		s = next;
	}
	IOLockUnlock(sweet_owner_lock);
	for (uint32_t i = 0; i < drops; i++) {
		task_deallocate(task);
	}
}

IOReturn
sweet_surface_set_purgeable(SweetSurface *s, uint32_t newState, uint32_t *oldStateOut, bool fromPressure)
{
	if (s == NULL) {
		return kIOReturnBadArgument;
	}
	sweet_owner_ensure_lock();
	IOLockLock(sweet_owner_lock);
	uint32_t oldState = s->purgeableState;
	if (oldStateOut != NULL) {
		*oldStateOut = oldState;
	}
	if (!s->isBuffer || s->scanSlot != 0 || newState == kSweetPurgeableKeepCurrent) {
		IOLockUnlock(sweet_owner_lock);
		return kIOReturnSuccess;
	}

	if (newState == kSweetPurgeableVolatile) {
		__atomic_fetch_add(&sweet_surf_st.setVolatile, 1, __ATOMIC_RELAXED);
		if (oldState == kSweetPurgeableNonVolatile) {
			if (s->ownerCharged && s->ownerTask != TASK_NULL) {
				sweet_surf_ledger_adjust(s->ownerTask, s->ownerLedgerTag, s->ownerNoFootprint, -(int64_t)s->allocSize);
				s->ownerCharged = 0;
			}
			s->purgeableState = kSweetPurgeableVolatile;
		}
		IOLockUnlock(sweet_owner_lock);
		return kIOReturnSuccess;
	}

	if (newState == kSweetPurgeableEmpty) {
		if (!fromPressure) {
			__atomic_fetch_add(&sweet_surf_st.setEmpty, 1, __ATOMIC_RELAXED);
		}
		if (fromPressure && s->purgeableState != kSweetPurgeableVolatile) {
			IOLockUnlock(sweet_owner_lock);
			return kIOReturnNotReady;
		}
		bool busyDma = (s->displayUse > 0 || s->lockCount > 0 || s->pinCount > 0 ||
		    __atomic_load_n(&s->gpuHold, __ATOMIC_ACQUIRE) > 0 || s->gpuPending > 0);
		if (busyDma || (fromPressure && (s->clientUse > 0 || s->clientUse1 > 0))) {
			if (!fromPressure && s->purgeableState == kSweetPurgeableNonVolatile) {
				if (s->ownerCharged && s->ownerTask != TASK_NULL) {
					sweet_surf_ledger_adjust(s->ownerTask, s->ownerLedgerTag, s->ownerNoFootprint, -(int64_t)s->allocSize);
					s->ownerCharged = 0;
				}
				s->purgeableState = kSweetPurgeableVolatile;
			}
			IOLockUnlock(sweet_owner_lock);
			return fromPressure ? kIOReturnBusy : kIOReturnSuccess;
		}

		if (s->ownerCharged && s->ownerTask != TASK_NULL) {
			sweet_surf_ledger_adjust(s->ownerTask, s->ownerLedgerTag, s->ownerNoFootprint, -(int64_t)s->allocSize);
			s->ownerCharged = 0;
		}

		if (s->memory != NULL) {
			uint64_t curPa = s->pa0;
			if (curPa == 0) {
				IOByteCount seg = 0;
				curPa = s->memory->getPhysicalSegment(0, &seg, kIOMemoryMapperNone);
			}
			uint32_t ev = sweet_mtl_evict_surface(s->id, curPa);
			if (ev > 0) {
				__atomic_fetch_add(&sweet_surf_st.gpuEvicted, ev, __ATOMIC_RELAXED);
			}

			if (__atomic_load_n(&sweet_clients_lock, __ATOMIC_ACQUIRE) != NULL) {
				IOLockLock(sweet_clients_lock);
				for (uint32_t ci = 0; ci < SWEET_SURF_CLIENTS_MAX; ci++) {
					IOSurfaceRootUserClient *c = sweet_clients[ci];
					if (c == NULL || c->fLock == NULL) {
						continue;
					}
					IOLockLock(c->fLock);
					if (c->fRefs != NULL) {
						for (unsigned int ri = 0; ri < c->fRefs->getCount(); ri++) {
							SweetSurfaceRef *ref = (SweetSurfaceRef *)c->fRefs->getObject(ri);
							if (ref->surface != s) {
								continue;
							}
							if (ref->dataMap != NULL && ref->dataAddr != 0 && ref->dataSize != 0) {
								mach_vm_offset_t ov = ref->dataAddr;
								(void)mach_vm_allocate_kernel(ref->dataMap, &ov, ref->dataSize,
								    VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, (vm_tag_t)VM_MEMORY_IOSURFACE);
							}
							OSSafeReleaseNULL(ref->data);
						}
					}
					IOLockUnlock(c->fLock);
				}
				IOLockUnlock(sweet_clients_lock);
			}

			IOMemoryDescriptor *oldMem = NULL;
			IOMemoryMap *oldKMap = NULL;
			IOLockLock(sweet_surface_lock);
			oldMem = s->memory;
			oldKMap = s->kernelMap;
			s->memory = NULL;
			s->kernelMap = NULL;
			s->pa0 = 0;
			s->cohWriteFence = 0;
			s->cohClean = 0;
			IOLockUnlock(sweet_surface_lock);

			OSSafeReleaseNULL(oldKMap);
			OSSafeReleaseNULL(oldMem);
			OSAddAtomic64(-(SInt64)s->allocSize, (volatile SInt64 *)&sweet_surface_wired);
			__atomic_fetch_add(fromPressure ? &sweet_surf_st.purgedPressure : &sweet_surf_st.purgedExplicit, 1, __ATOMIC_RELAXED);
			__atomic_fetch_add(&sweet_surf_st.purgedBytes, s->allocSize, __ATOMIC_RELAXED);
		}
		s->purgeableState = kSweetPurgeableEmpty;
		IOLockUnlock(sweet_owner_lock);
		return kIOReturnSuccess;
	}

	if (newState == kSweetPurgeableNonVolatile) {
		__atomic_fetch_add(&sweet_surf_st.setNonVolatile, 1, __ATOMIC_RELAXED);
		if (s->memory == NULL) {
			IOBufferMemoryDescriptor *newMem = NULL;
			if ((uint64_t)OSAddAtomic64(s->allocSize, (volatile SInt64 *)&sweet_surface_wired) +
			    s->allocSize <= SWEET_SURFACE_WIRED_MAX) {
				newMem = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
				    kIODirectionInOut | kIOMemoryKernelUserShared, s->allocSize, page_size);
			}
			if (newMem == NULL) {
				OSAddAtomic64(-(SInt64)s->allocSize, (volatile SInt64 *)&sweet_surface_wired);
				IOLockUnlock(sweet_owner_lock);
				return kIOReturnNoMemory;
			}
			bzero(newMem->getBytesNoCopy(), s->allocSize);
			IOByteCount seg = 0;
			uint64_t newPa = newMem->getPhysicalSegment(0, &seg, kIOMemoryMapperNone);

			IOLockLock(sweet_surface_lock);
			s->memory = newMem;
			s->pa0 = newPa;
			s->cohWriteFence = 0;
			s->cohClean = 0;
			IOLockUnlock(sweet_surface_lock);

			if (__atomic_load_n(&sweet_clients_lock, __ATOMIC_ACQUIRE) != NULL) {
				IOLockLock(sweet_clients_lock);
				for (uint32_t ci = 0; ci < SWEET_SURF_CLIENTS_MAX; ci++) {
					IOSurfaceRootUserClient *c = sweet_clients[ci];
					if (c == NULL || c->fLock == NULL) {
						continue;
					}
					IOLockLock(c->fLock);
					if (c->fRefs != NULL) {
						for (unsigned int ri = 0; ri < c->fRefs->getCount(); ri++) {
							SweetSurfaceRef *ref = (SweetSurfaceRef *)c->fRefs->getObject(ri);
							if (ref->surface != s || ref->dataAddr == 0 || ref->task == NULL) {
								continue;
							}
							OSSafeReleaseNULL(ref->data);
							if (sweet_surf_task_alive(ref->task)) {
								ref->data = newMem->createMappingInTask(ref->task, ref->dataAddr,
								    kIOMapOverwrite | kIOMapNoFootprint | s->mapCache);
							}
						}
					}
					IOLockUnlock(c->fLock);
				}
				IOLockUnlock(sweet_clients_lock);
			}
			__atomic_fetch_add(&sweet_surf_st.rebacked, 1, __ATOMIC_RELAXED);
			__atomic_fetch_add(&sweet_surf_st.rebackedBytes, s->allocSize, __ATOMIC_RELAXED);
		}
		s->purgeableState = kSweetPurgeableNonVolatile;
		if (!s->ownerCharged && s->ownerTask != TASK_NULL && sweet_surf_task_alive(s->ownerTask)) {
			sweet_surf_ledger_adjust(s->ownerTask, s->ownerLedgerTag, s->ownerNoFootprint, (int64_t)s->allocSize);
			s->ownerCharged = 1;
		}
		IOLockUnlock(sweet_owner_lock);
		return kIOReturnSuccess;
	}

	IOLockUnlock(sweet_owner_lock);
	return kIOReturnBadArgument;
}

extern "C" uint64_t
sweet_surface_purge_pressure(int pressure_level)
{
	if (pressure_level <= 0 || sweet_surface_lock == NULL) {
		return 0;
	}
	uint64_t freedBytes = 0;
	uint32_t freedCount = 0;
	for (uint32_t id = 1; id < SWEET_SURFACE_MAX_ID; id++) {
		SweetSurface *s = NULL;
		IOLockLock(sweet_surface_lock);
		SweetSurface *cand = sweet_surface_table[id];
		if (cand != NULL && cand->isBuffer && cand->scanSlot == 0 &&
		    cand->purgeableState == kSweetPurgeableVolatile && cand->memory != NULL) {
			cand->retain();
			s = cand;
		}
		IOLockUnlock(sweet_surface_lock);
		if (s == NULL) {
			continue;
		}
		uint32_t sz = s->allocSize;
		if (sweet_surface_set_purgeable(s, kSweetPurgeableEmpty, NULL, true) == kIOReturnSuccess) {
			freedBytes += sz;
			freedCount++;
		}
		s->release();
	}
	if (freedCount > 0) {
		IOLog("SWEET SURF: pressure(%d) emptied %u volatile surface(s), freed %llu KB (wired now %llu KB)\n",
		    pressure_level, freedCount, (unsigned long long)(freedBytes >> 10),
		    (unsigned long long)(__atomic_load_n(&sweet_surface_wired, __ATOMIC_RELAXED) >> 10));
	}
	return freedBytes;
}

extern "C" uint64_t
sweet_surf_purged_count(void)
{
	return __atomic_load_n(&sweet_surf_st.purgedPressure, __ATOMIC_RELAXED) +
	       __atomic_load_n(&sweet_surf_st.purgedExplicit, __ATOMIC_RELAXED);
}

extern "C" int
sweet_surf_stats(char *buf, size_t len)
{
	uint32_t total = 0, vol = 0, emp = 0, owned = 0;
	uint64_t volBytes = 0;
	if (sweet_surface_lock != NULL) {
		IOLockLock(sweet_surface_lock);
		for (uint32_t id = 1; id < SWEET_SURFACE_MAX_ID; id++) {
			SweetSurface *s = sweet_surface_table[id];
			if (s == NULL) {
				continue;
			}
			total++;
			if (s->purgeableState == kSweetPurgeableVolatile) {
				vol++;
				if (s->memory != NULL) {
					volBytes += s->allocSize;
				}
			} else if (s->purgeableState == kSweetPurgeableEmpty) {
				emp++;
			}
			if (s->ownerTask != TASK_NULL) {
				owned++;
			}
		}
		IOLockUnlock(sweet_surface_lock);
	}
	int n = snprintf(buf, len,
	    "surfaces=%u wired_kb=%llu volatile=%u(%lluKB) empty=%u owned=%u | "
	    "purge_calls=%llu set_nv=%llu set_vol=%llu set_emp=%llu purged_pressure=%llu purged_explicit=%llu "
	    "purged_kb=%llu rebacked=%llu(%lluKB) gpu_evicted=%llu | "
	    "owner_calls=%llu owner_id_calls=%llu moves=%llu disowns=%llu | "
	    "detach=%llu release=%llu race_skips=%llu | "
	    "events=%llu signals=%llu listeners=%llu notifies=%llu wakes=%llu waits=%llu | pools=%llu ops=%llu",
	    total, (unsigned long long)(__atomic_load_n(&sweet_surface_wired, __ATOMIC_RELAXED) >> 10),
	    vol, (unsigned long long)(volBytes >> 10), emp, owned,
	    (unsigned long long)sweet_surf_st.purgeCalls,
	    (unsigned long long)sweet_surf_st.setNonVolatile,
	    (unsigned long long)sweet_surf_st.setVolatile,
	    (unsigned long long)sweet_surf_st.setEmpty,
	    (unsigned long long)sweet_surf_st.purgedPressure,
	    (unsigned long long)sweet_surf_st.purgedExplicit,
	    (unsigned long long)(sweet_surf_st.purgedBytes >> 10),
	    (unsigned long long)sweet_surf_st.rebacked,
	    (unsigned long long)(sweet_surf_st.rebackedBytes >> 10),
	    (unsigned long long)sweet_surf_st.gpuEvicted,
	    (unsigned long long)sweet_surf_st.ownerCalls,
	    (unsigned long long)sweet_surf_st.ownerIdCalls,
	    (unsigned long long)sweet_surf_st.ownerMoves,
	    (unsigned long long)sweet_surf_st.ownerDisowns,
	    (unsigned long long)sweet_surf_st.detachCalls,
	    (unsigned long long)sweet_surf_st.releaseCalls,
	    (unsigned long long)sweet_surf_st.detachRaceSkips,
	    (unsigned long long)sweet_surf_st.eventsCreated,
	    (unsigned long long)sweet_surf_st.eventSignals,
	    (unsigned long long)sweet_surf_st.eventListeners,
	    (unsigned long long)sweet_surf_st.eventNotifies,
	    (unsigned long long)sweet_surf_st.eventWakes,
	    (unsigned long long)sweet_surf_st.eventWaits,
	    (unsigned long long)sweet_surf_st.poolsCreated,
	    (unsigned long long)sweet_surf_st.poolOps);
	return n < 0 ? 0 : ((size_t)n >= len ? (int)(len - 1) : n);
}

static uint64_t sweet_surf_logged;      /* selectors / traps already logged (< 64) */

static void
sweet_surf_log_once(const char *what, uint32_t n)
{
	uint32_t bit = (what[0] == 't' ? 48 : 0) + n;
	if (bit >= 64 || (sweet_surf_logged & (1ULL << bit))) {
		return;
	}
	sweet_surf_logged |= 1ULL << bit;
	char name[32];
	proc_selfname(name, sizeof(name));
	IOLog("SWEET SURF: %s %s %u\n", name, what, n);
}

bool
IOSurfaceRootUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type)) {
		return false;
	}
	fTask = owningTask;
	fLock = IOLockAlloc();
	fRefs = OSArray::withCapacity(16);
	fEventMaps = OSArray::withCapacity(4);
	if (fLock == NULL || fRefs == NULL || fEventMaps == NULL) {
		return false;
	}
	sweet_client_register(this);
	return true;
}

void
IOSurfaceRootUserClient::free()
{
	sweet_client_unregister(this);
	sweet_event_remove_client(this);
	OSSafeReleaseNULL(fEventMaps);
	OSSafeReleaseNULL(fRefs);
	if (fLock != NULL) {
		IOLockFree(fLock);
		fLock = NULL;
	}
	IOUserClient::free();
}

IOReturn
IOSurfaceRootUserClient::clientClose(void)
{
	sweet_client_unregister(this);
	sweet_event_remove_client(this);
	OSArray *oldRefs = NULL;
	OSArray *oldEvents = NULL;
	IOLockLock(fLock);
	oldRefs = fRefs;
	fRefs = OSArray::withCapacity(4);
	oldEvents = fEventMaps;
	fEventMaps = OSArray::withCapacity(4);
	IOLockUnlock(fLock);
	OSSafeReleaseNULL(oldRefs);
	OSSafeReleaseNULL(oldEvents);
	terminate();
	return kIOReturnSuccess;
}

IOReturn
IOSurfaceRootUserClient::mapSharedEvent(SweetSharedEvent *ev, mach_vm_address_t *addrOut)
{
	if (ev == NULL || ev->shm == NULL || addrOut == NULL) {
		return kIOReturnBadArgument;
	}
	IOLockLock(fLock);
	if (fEventMaps != NULL) {
		for (unsigned int i = 0; i < fEventMaps->getCount(); i++) {
			SweetEventMap *em = (SweetEventMap *)fEventMaps->getObject(i);
			if (em->event == ev && em->map != NULL) {
				*addrOut = em->map->getAddress();
				IOLockUnlock(fLock);
				return kIOReturnSuccess;
			}
		}
	}
	IOLockUnlock(fLock);

	IOMemoryMap *m = ev->shm->createMappingInTask(fTask, 0, kIOMapAnywhere | kIOMapReadOnly | kIOMapNoFootprint);
	if (m == NULL) {
		return kIOReturnVMError;
	}
	SweetEventMap *em = OSTypeAlloc(SweetEventMap);
	if (em == NULL || !em->init()) {
		OSSafeReleaseNULL(em);
		m->release();
		return kIOReturnNoMemory;
	}
	ev->retain();
	em->event = ev;
	em->map = m;
	*addrOut = m->getAddress();

	IOLockLock(fLock);
	if (fEventMaps != NULL) {
		fEventMaps->setObject(em);
	}
	IOLockUnlock(fLock);
	em->release();
	return kIOReturnSuccess;
}

/* Lock held. By default matches only live (!detached) refs so lookups race-safely skip detaching ones. */
SweetSurfaceRef *
IOSurfaceRootUserClient::findRef(uint32_t id, unsigned int *index, bool detachedOnly, bool anyState)
{
	if (fRefs == NULL) {
		return NULL;
	}
	for (unsigned int i = 0; i < fRefs->getCount(); i++) {
		SweetSurfaceRef *ref = (SweetSurfaceRef *)fRefs->getObject(i);
		if (ref->surface->id != id) {
			continue;
		}
		if (!anyState) {
			if (detachedOnly && !ref->detached) {
				continue;
			}
			if (!detachedOnly && ref->detached) {
				__atomic_fetch_add(&sweet_surf_st.detachRaceSkips, 1, __ATOMIC_RELAXED);
				continue;
			}
		}
		if (index != NULL) {
			*index = i;
		}
		return ref;
	}
	return NULL;
}

/*
 * Count one more create/lookup of s by this client, mapping it into the
 * task the first time. Takes over the caller's user count on s.
 *
 * A lookup of a surface this client already has maps nothing and counts
 * nothing (*existing): IOSurface.framework then gets base address -1 in the
 * lock result and reuses its cached IOSurfaceClient. Counting it instead
 * made the framework build a second client for the same id; releasing that
 * one (traps 4 + 5) unmapped the memory under the first (backboardd
 * snapshot crash in CGDataProviderCreateWithData).
 */
IOReturn
IOSurfaceRootUserClient::addRef(SweetSurface *s, SweetSurfaceRef **refOut, bool *existing)
{
	*existing = false;
	IOLockLock(fLock);
	SweetSurfaceRef *ref = findRef(s->id, NULL, false, false);
	if (ref != NULL && ref->surface == s) {
		IOLockUnlock(fLock);
		sweet_surface_put(s);
		*refOut = ref;
		*existing = true;
		return kIOReturnSuccess;
	}
	IOLockUnlock(fLock);

	ref = OSTypeAlloc(SweetSurfaceRef);
	if (ref == NULL || !ref->init()) {
		OSSafeReleaseNULL(ref);
		sweet_surface_put(s);
		return kIOReturnNoMemory;
	}
	s->retain();
	ref->surface = s;
	ref->count = 1;
	ref->state = s->state->createMappingInTask(fTask, 0, kIOMapAnywhere | kIOMapReadOnly | kIOMapNoFootprint);
	if (ref->state == NULL) {
		ref->release();
		return kIOReturnVMError;
	}
	if (s->isBuffer && s->scanSlot == 0) {
		vm_map_t umap = get_task_map(fTask);
		if (umap == NULL) {
			ref->release();
			return kIOReturnVMError;
		}
		vm_map_reference(umap);
		task_reference(fTask);
		ref->dataMap = umap;
		ref->task = fTask;
		mach_vm_offset_t uaddr = 0;
		if (mach_vm_allocate_kernel(umap, &uaddr, s->allocSize, VM_FLAGS_ANYWHERE,
		    (vm_tag_t)VM_MEMORY_IOSURFACE) != KERN_SUCCESS || uaddr == 0) {
			ref->release();
			return kIOReturnVMError;
		}
		ref->dataAddr = uaddr;
		ref->dataSize = s->allocSize;

		sweet_owner_ensure_lock();
		IOLockLock(sweet_owner_lock);
		IOMemoryDescriptor *mem = s->memory;
		if (mem != NULL) {
			mem->retain();
		}
		IOLockUnlock(sweet_owner_lock);
		if (mem != NULL) {
			ref->data = mem->createMappingInTask(fTask, uaddr,
			    kIOMapOverwrite | kIOMapNoFootprint | s->mapCache);
			mem->release();
			if (ref->data == NULL) {
				ref->release();
				return kIOReturnVMError;
			}
		}
	} else {
		if (s->memory == NULL) {
			ref->release();
			return kIOReturnVMError;
		}
		ref->data = s->memory->createMappingInTask(fTask, 0,
		    kIOMapAnywhere | kIOMapNoFootprint | s->mapCache);
		if (ref->data == NULL) {
			ref->release();
			return kIOReturnVMError;
		}
		ref->dataAddr = ref->data->getAddress();
		ref->dataSize = s->allocSize;
	}

	IOLockLock(fLock);
	SweetSurfaceRef *raced = findRef(s->id, NULL, false, false);
	if (raced != NULL && raced->surface == s) {
		/* Another thread mapped it meanwhile: count there, drop ours outside fLock. */
		raced->count++;
		IOLockUnlock(fLock);
		ref->release();
		*refOut = raced;
		return kIOReturnSuccess;
	}
	fRefs->setObject(ref);
	IOLockUnlock(fLock);
	ref->release();         /* fRefs holds it */
	*refOut = ref;
	return kIOReturnSuccess;
}

static void
put32(uint8_t *p, uint32_t off, uint32_t v)
{
	memcpy(p + off, &v, 4);
}

static void
put64(uint8_t *p, uint32_t off, uint64_t v)
{
	memcpy(p + off, &v, 8);
}

/* IOSurface.framework's lock result (copied to IOSurfaceClient + 0x68). */
static void
sweet_surface_fill_result(SweetSurface *s, SweetSurfaceRef *ref, uint8_t *out)
{
	bzero(out, SWEET_SURFACE_RESULT_SIZE);
	put64(out, 0x00, ref->dataAddr != 0 ? ref->dataAddr : (ref->data != NULL ? ref->data->getAddress() : 0));
	put64(out, 0x08, ref->state->getAddress());
	put64(out, 0x10, ref->state->getAddress() + SWEET_SURFACE_TIMESTAMPS);
	put32(out, 0x18, s->id);
	put32(out, 0x1c, s->allocSize);
	put32(out, 0x20, s->width);
	put32(out, 0x24, s->height);
	put32(out, 0x28, s->bytesPerRow);
	put32(out, 0x2c, s->offset);
	put32(out, 0x30, s->pixelFormat);
	put32(out, 0x34, s->allocSize);
	put32(out, 0x38, s->planeCount);
	memcpy(out + 0x40, &s->bytesPerElement, 2);
	out[0x42] = s->elementWidth;
	out[0x43] = s->elementHeight;
	put32(out, 0x44, s->cacheMode);
	put32(out, 0x50, s->parentID);
	put32(out, 0x54, 1);
	for (uint32_t i = 0; i < s->planeCount; i++) {
		uint8_t *p = out + 0x68 + i * 0x80;
		const struct sweet_surface_plane *pl = &s->planes[i];
		put32(p, 0x00, pl->width);
		put32(p, 0x04, pl->height);
		put32(p, 0x08, pl->bytesPerRow);
		put32(p, 0x0c, pl->offset);
		/*
		 * 0927: IOSurface.framework (16.7) reads a plane's bytes per row at +0x10
		 * (IOSurfaceGetBytesPerRowOfPlane: client + 0xe0 + 0x80 * plane, the lock result
		 * being at + 0x68). Without it every plane had 0 bytes per row: the camera's
		 * pictures were drawn all into their first row (green photographs, a black
		 * preview) and VideoToolbox refused its transfers (-12902).
		 */
		put32(p, 0x10, pl->bytesPerRow);
		put32(p, 0x14, pl->size);
		memcpy(p + 0x18, &pl->bytesPerElement, 2);
		p[0x1a] = pl->elementWidth;
		p[0x1b] = pl->elementHeight;
	}
}

static IOReturn
sweet_struct_out(IOExternalMethodArguments *args, const void *buf, uint32_t len)
{
	if (args->structureOutputDescriptor != NULL) {
		if (len > args->structureOutputDescriptor->getLength()) {
			return kIOReturnNoSpace;
		}
		IOReturn pr = args->structureOutputDescriptor->prepare(kIODirectionIn);
		if (pr != kIOReturnSuccess) {
			return pr;
		}
		args->structureOutputDescriptor->writeBytes(0, buf, len);
		args->structureOutputDescriptor->complete(kIODirectionIn);
		args->structureOutputDescriptorSize = len;
		return kIOReturnSuccess;
	}
	if (args->structureOutput == NULL || len > args->structureOutputSize) {
		return kIOReturnNoSpace;
	}
	memcpy(args->structureOutput, buf, len);
	args->structureOutputSize = len;
	return kIOReturnSuccess;
}

/* Map s for this client and answer with its lock result. Takes s's user count. */
IOReturn
IOSurfaceRootUserClient::returnSurface(SweetSurface *s, IOExternalMethodArguments *args)
{
	SweetSurfaceRef *ref = NULL;
	bool existing = false;
	IOReturn ret = addRef(s, &ref, &existing);
	if (ret != kIOReturnSuccess) {
		return ret;
	}
	uint8_t *out = (uint8_t *)IOMallocZeroData(SWEET_SURFACE_RESULT_SIZE);
	if (out == NULL) {
		ret = kIOReturnNoMemory;
	} else {
		sweet_surface_fill_result(s, ref, out);
		if (existing) {
			put64(out, 0x00, ~0ULL);        /* "already yours": use the cached client */
		}
		ret = sweet_struct_out(args, out, SWEET_SURFACE_RESULT_SIZE);
		IOFreeData(out, SWEET_SURFACE_RESULT_SIZE);
	}
	if (ret != kIOReturnSuccess && !existing) {
		/* The caller never learns the id: undo this create/lookup. */
		trapRelease((void *)(uintptr_t)s->id, NULL, NULL, NULL, NULL, NULL);
	}
	return ret;
}

IOReturn
IOSurfaceRootUserClient::create(IOExternalMethodArguments *args)
{
	const char *buf = (const char *)args->structureInput;
	uint32_t len = args->structureInputSize;
	char *copy = NULL;
	IOReturn ret;

	if (args->structureInputDescriptor != NULL) {
		len = (uint32_t)args->structureInputDescriptor->getLength();
		if (len == 0 || len > SWEET_SURFACE_MAX_PROPS) {
			return kIOReturnBadArgument;
		}
		copy = (char *)IOMallocData(len);
		if (copy == NULL) {
			return kIOReturnNoMemory;
		}
		args->structureInputDescriptor->readBytes(0, copy, len);
		buf = copy;
	}
	OSObject *obj = (buf != NULL && len > 0) ? OSUnserializeXML(buf, len) : NULL;
	if (copy != NULL) {
		IOFreeData(copy, len);
	}
	OSDictionary *props = OSDynamicCast(OSDictionary, obj);
	if (props == NULL) {
		OSSafeReleaseNULL(obj);
		IOLog("SWEET SURF: create: bad property dictionary (%u bytes)\n", len);
		return kIOReturnBadArgument;
	}

	SweetSurface *s = sweet_surface_alloc();
	if (s == NULL) {
		props->release();
		return kIOReturnNoMemory;
	}
	s->parentID = args->scalarInputCount > 0 ? (uint32_t)args->scalarInput[0] : 0;
	ret = sweet_surface_layout(s, props);
	const char *notSlot = "-";
	uint32_t logW = 1125, logH = 2436;
	sweet_fb_logical_size(&logW, &logH);
	bool panelSized = ret == kIOReturnSuccess && s->width == logW && s->height == logH;
	if (panelSized) {
		notSlot = sweet_scan_claim(s);
	}
	if (panelSized && notSlot == NULL) {
		if (!sweet_surface_publish(s)) {        /* 0975: in a scanout slot */
			ret = kIOReturnNoResources;
		}
	} else if (ret == kIOReturnSuccess) {
		IOBufferMemoryDescriptor *mem = NULL;
		if ((uint64_t)OSAddAtomic64(s->allocSize, (volatile SInt64 *)&sweet_surface_wired) +
		    s->allocSize <= SWEET_SURFACE_WIRED_MAX) {
			mem = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
			    kIODirectionInOut | kIOMemoryKernelUserShared, s->allocSize, page_size);
		}
		if (mem == NULL) {
			OSAddAtomic64(-(SInt64)s->allocSize, (volatile SInt64 *)&sweet_surface_wired);
			ret = kIOReturnNoMemory;
		} else {
			bzero(mem->getBytesNoCopy(), s->allocSize);
			IOByteCount seg = 0;
			s->pa0 = mem->getPhysicalSegment(0, &seg, kIOMemoryMapperNone);
			s->memory = mem;
			s->isBuffer = 1;
			s->mapCache = kIOMapDefaultCache;
			if (!sweet_surface_publish(s)) {
				ret = kIOReturnNoResources;
			} else {
				sweet_surface_set_owner(s, fTask, VM_LEDGER_TAG_GRAPHICS, 0, false);
			}
		}
	}
	if (panelSized && sweet_surface_scan_mode() != 0) {
		/* 0979: one line per panel-sized surface: in which slot, or why not */
		char who[32];
		proc_selfname(who, sizeof(who));
		if (s->scanSlot != 0) {
			IOLog("SWEET SURF: %s surface %u (fmt %#x bpr %u): scanout slot %u\n", who, s->id, s->pixelFormat,
			    s->bytesPerRow, s->scanSlot - 1);
		} else {
			IOLog("SWEET SURF: %s surface %u (fmt %#x bpr %u): no slot: %s\n", who, s->id, s->pixelFormat, s->bytesPerRow,
			    notSlot);
		}
	}
	if (ret != kIOReturnSuccess || sweet_surface_creates_logged < 64) {
		char name[32];
		proc_selfname(name, sizeof(name));
		sweet_surface_creates_logged++;
		IOLog("SWEET SURF: %s create id %u %ux%u fmt 0x%x bpe %u bpr %u planes %u size %u keys %u -> 0x%x\n",
		    name, s->id, s->width, s->height, s->pixelFormat, s->bytesPerElement,
		    s->bytesPerRow, s->planeCount, s->allocSize, props->getCount(), ret);
	}
	props->release();
	if (ret != kIOReturnSuccess) {
		s->release();
		return ret;
	}
	ret = returnSurface(s, args);   /* takes the creator's user count */
	s->release();
	return ret;
}


static void
sweet_values_ensure_lock(void)
{
	if (__atomic_load_n(&sweet_values_lock, __ATOMIC_ACQUIRE) == NULL) {
		IOLock *l = IOLockAlloc();
		if (l != NULL && !OSCompareAndSwapPtr(NULL, l, &sweet_values_lock)) {
			IOLockFree(l);
		}
	}
}

static uint8_t *
sweet_struct_in_copy(IOExternalMethodArguments *args, uint32_t *lenOut, uint32_t maxLen)
{
	uint64_t len = 0;
	if (args->structureInput != NULL) {
		len = args->structureInputSize;
		if (len == 0 || len > maxLen) {
			return NULL;
		}
		uint8_t *buf = (uint8_t *)IOMallocData((size_t)len + 1);
		if (buf == NULL) {
			return NULL;
		}
		memcpy(buf, args->structureInput, (size_t)len);
		buf[len] = 0;
		*lenOut = (uint32_t)len;
		return buf;
	}
	if (args->structureInputDescriptor != NULL) {
		len = args->structureInputDescriptor->getLength();
		if (len == 0 || len > maxLen) {
			return NULL;
		}
		uint8_t *buf = (uint8_t *)IOMallocData((size_t)len + 1);
		if (buf == NULL) {
			return NULL;
		}
		if (args->structureInputDescriptor->prepare(kIODirectionOut) != kIOReturnSuccess) {
			IOFreeData(buf, (size_t)len + 1);
			return NULL;
		}
		args->structureInputDescriptor->readBytes(0, buf, (IOByteCount)len);
		args->structureInputDescriptor->complete(kIODirectionOut);
		buf[len] = 0;
		*lenOut = (uint32_t)len;
		return buf;
	}
	return NULL;
}

static void
sweet_values_sync_color_locked(SweetSurface *s)
{
	if (s == NULL || s->values == NULL) {
		return;
	}
	uint8_t *st = (s->state != NULL) ? (uint8_t *)s->state->getBytesNoCopy() : NULL;
	if (OSString *ym = OSDynamicCast(OSString, s->values->getObject("IOSurfaceYCbCrMatrix"))) {
		const char *ms = ym->getCStringNoCopy();
		uint8_t code = 0;
		if (ms != NULL) {
			if (strnstr(ms, "709", 64) != NULL) code = 1;
			else if (strnstr(ms, "601", 64) != NULL) code = 6;
			else if (strnstr(ms, "2020", 64) != NULL) code = 9;
			else if (strnstr(ms, "240", 64) != NULL) code = 7;
		}
		if (code != 0) {
			__atomic_store_n(&s->ycbcrMatrix, code, __ATOMIC_RELEASE);
			if (st != NULL) {
				__atomic_store_n((uint32_t *)(st + 0x24), (uint32_t)code, __ATOMIC_RELEASE);
				st[0x30 + 0x3a] = code;
			}
		}
	}
	if (OSString *cp = OSDynamicCast(OSString, s->values->getObject("IOSurfaceColorPrimaries"))) {
		const char *cs = cp->getCStringNoCopy();
		uint8_t code = 0;
		if (cs != NULL) {
			if (strnstr(cs, "2020", 64) != NULL) code = 9;
			else if (strnstr(cs, "P3", 64) != NULL) code = 12;
			else if (strnstr(cs, "709", 64) != NULL) code = 1;
		}
		if (code != 0) {
			__atomic_store_n(&s->colorPrimaries, code, __ATOMIC_RELEASE);
			if (st != NULL) st[0x30 + 0x3b] = code;
		}
	}
	if (OSString *tf = OSDynamicCast(OSString, s->values->getObject("IOSurfaceTransferFunction"))) {
		const char *ts = tf->getCStringNoCopy();
		uint8_t code = 0;
		if (ts != NULL) {
			if (strnstr(ts, "2084", 64) != NULL || strnstr(ts, "PQ", 64) != NULL) code = 16;
			else if (strnstr(ts, "HLG", 64) != NULL || strnstr(ts, "2100", 64) != NULL) code = 18;
			else if (strnstr(ts, "sRGB", 64) != NULL) code = 13;
			else if (strnstr(ts, "709", 64) != NULL) code = 1;
		}
		if (code != 0) {
			__atomic_store_n(&s->transferFunction, code, __ATOMIC_RELEASE);
			if (st != NULL) st[0x30 + 0x3c] = code;
		}
	}
}

static void
sweet_values_publish_locked(SweetSurface *s)
{
	sweet_values_sync_color_locked(s);
	OSSafeReleaseNULL(s->valuesBin);
	uint32_t binLen = 0;
	if (s->values != NULL && s->values->getCount() > 0) {
		OSSerialize *ser = OSSerialize::binaryWithCapacity(256);
		if (ser != NULL) {
			if (s->values->serialize(ser) && ser->getLength() > 0) {
				s->valuesBin = OSData::withBytes(ser->text(), ser->getLength());
				if (s->valuesBin != NULL) {
					binLen = s->valuesBin->getLength();
				}
			}
			ser->release();
		}
	}
	s->valuesGen = (s->valuesGen + 2u) | 1u;
	uint8_t *st = (s->state != NULL) ? (uint8_t *)s->state->getBytesNoCopy() : NULL;
	if (st != NULL) {
		uint32_t *att_sz = (uint32_t *)(st + 0x28);
		uint32_t prev = __atomic_load_n(att_sz, __ATOMIC_RELAXED);
		uint32_t newSz = (binLen > 0) ? binLen : (prev != 0 ? 1u : 0u);
		__atomic_store_n(att_sz, newSz, __ATOMIC_RELEASE);
		__atomic_store_n((uint32_t *)(st + 0x20), s->valuesGen, __ATOMIC_RELEASE);
	}
}

static void
sweet_values_merge_dict(OSDictionary *dst, OSDictionary *src)
{
	OSCollectionIterator *it = OSCollectionIterator::withCollection(src);
	if (it == NULL) {
		return;
	}
	while (OSObject *kobj = it->getNextObject()) {
		const OSSymbol *sym = OSDynamicCast(OSSymbol, kobj);
		const OSString *str = OSDynamicCast(OSString, kobj);
		OSObject *val = sym != NULL ? src->getObject(sym) : (str != NULL ? src->getObject(str) : NULL);
		if (val != NULL) {
			if (sym != NULL) {
				dst->setObject(sym, val);
			} else if (str != NULL) {
				dst->setObject(str, val);
			}
		}
	}
	it->release();
}

IOReturn
IOSurfaceRootUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    __unused IOExternalMethodDispatch *dispatch, __unused OSObject *target,
    __unused void *reference)
{
	uint64_t arg0 = args->scalarInputCount > 0 ? args->scalarInput[0] : 0;

	switch (selector) {
	case kSweetSurfaceLimits: {
		uint8_t limits[0x18] = { 0 };
		uint32_t mask = sweet_surface_limits_mask();   /* 1096 kern.sweet_surfalign_limits (1: 63, as before) */
		put32(limits, 0x0, mask);
		put32(limits, 0x4, mask);
		put32(limits, 0x8, SWEET_SURFACE_MAX_DIM * 16u);   /* max bytesPerRow */
		put32(limits, 0xc, SWEET_SURFACE_MAX_DIM);         /* max width */
		put32(limits, 0x10, SWEET_SURFACE_MAX_DIM);        /* max height */
		/* +0x14 stays 0: not a maximum but IOSurface's detach-mode switch (DSP-14: 16 there made backboardd write
		 * its read-only shared state page from update_image_sample and die of SIGBUS) */
		limits[0x16] = 1;
		sweet_surf_log_once("sel", selector);
		return sweet_struct_out(args, limits, sizeof(limits));
	}
	case kSweetSurfaceCreate:
		return create(args);
	case kSweetSurfaceLookup: {
		SweetSurface *s = sweet_surface_copy((uint32_t)arg0);
		IOReturn ret = kIOReturnNotFound;
		if (s != NULL) {
			ret = sweet_surface_get(s) ? returnSurface(s, args) : kIOReturnNotFound;
			s->release();
		}
		sweet_surf_log_once("sel", selector);
		return ret;
	}
	case kSweetSurfaceLookupFromPort: {
		OSObject *obj = NULL;
		IOReturn ret = IOUserClient::copyObjectForPortNameInTask(fTask, (mach_port_name_t)arg0, &obj);
		SweetSurface *s = OSDynamicCast(SweetSurface, obj);
		if (ret == kIOReturnSuccess) {
			ret = (s != NULL && sweet_surface_get(s)) ? returnSurface(s, args) : kIOReturnBadArgument;
		}
		OSSafeReleaseNULL(obj);
		sweet_surf_log_once("sel", selector);
		return ret;
	}
	case kSweetSurfaceCreatePort: {
		SweetSurface *s = sweet_surface_copy((uint32_t)arg0);
		if (s == NULL || args->scalarOutputCount < 1) {
			OSSafeReleaseNULL(s);
			return kIOReturnNotFound;
		}
		args->scalarOutput[0] = sweet_surface_port_in_task(s, fTask);
		args->scalarOutputCount = 1;
		s->release();
		sweet_surf_log_once("sel", selector);
		return kIOReturnSuccess;
	}
	case kSweetSurfaceSetValue: {
		uint32_t inLen = 0;
		uint8_t *in = sweet_struct_in_copy(args, &inLen, SWEET_SURFACE_MAX_PROPS);
		if (in == NULL || inLen <= 8) {
			if (in != NULL) IOFreeData(in, (size_t)inLen + 1);
			return kIOReturnBadArgument;
		}
		uint32_t sid = 0;
		memcpy(&sid, in, sizeof(sid));
		SweetSurface *s = sweet_surface_copy(sid);
		if (s == NULL) {
			IOFreeData(in, (size_t)inLen + 1);
			return kIOReturnNotFound;
		}
		OSString *errStr = NULL;
		OSObject *obj = OSUnserializeBinary((const char *)(in + 8), inLen - 8, &errStr);
		OSSafeReleaseNULL(errStr);
		IOFreeData(in, (size_t)inLen + 1);
		uint32_t gen = 0;
		if (obj != NULL) {
			sweet_values_ensure_lock();
			IOLockLock(sweet_values_lock);
			if (s->values == NULL) {
				s->values = OSDictionary::withCapacity(8);
			}
			if (s->values != NULL) {
				OSArray *arr = OSDynamicCast(OSArray, obj);
				OSDictionary *dict = OSDynamicCast(OSDictionary, obj);
				if (arr != NULL && arr->getCount() == 2) {
					/* IOSurfaceClientSetValue packs [value, key] */
					OSObject *val = arr->getObject(0);
					OSString *key = OSDynamicCast(OSString, arr->getObject(1));
					if (key != NULL && val != NULL) {
						s->values->setObject(key, val);
						if (key->isEqualTo("IOSurfaceName")) {
							sweet_surface_note_name(s, OSDynamicCast(OSString, val));
						}
					}
				} else if (arr != NULL && arr->getCount() == 1) {
					/* IOSurfaceClientSetValues packs [dict] */
					OSDictionary *d = OSDynamicCast(OSDictionary, arr->getObject(0));
					if (d != NULL) {
						sweet_values_merge_dict(s->values, d);
					}
				} else if (dict != NULL) {
					sweet_values_merge_dict(s->values, dict);
				}
				sweet_values_publish_locked(s);
			}
			gen = s->valuesGen;
			IOLockUnlock(sweet_values_lock);
			obj->release();
		}
		s->release();
		sweet_surf_log_once("sel", selector);
		if (args->structureOutput != NULL || args->structureOutputDescriptor != NULL) {
			return sweet_struct_out(args, &gen, sizeof(gen));
		}
		return kIOReturnSuccess;
	}
	case kSweetSurfaceCopyValue: {
		uint32_t inLen = 0;
		uint8_t *in = sweet_struct_in_copy(args, &inLen, 4096);
		if (in == NULL || inLen < 9) {
			if (in != NULL) IOFreeData(in, (size_t)inLen + 1);
			return kIOReturnBadArgument;
		}
		uint32_t sid = 0;
		memcpy(&sid, in, sizeof(sid));
		SweetSurface *s = sweet_surface_copy(sid);
		if (s == NULL) {
			IOFreeData(in, (size_t)inLen + 1);
			return kIOReturnNotFound;
		}
		sweet_values_ensure_lock();
		IOLockLock(sweet_values_lock);
		uint32_t gen = s->valuesGen;
		OSData *bin = NULL;
		if (in[8] == 0) {
			bin = s->valuesBin;
			if (bin != NULL) {
				bin->retain();
			}
		} else if (s->values != NULL) {
			OSObject *val = s->values->getObject((const char *)(in + 8));
			if (val != NULL) {
				OSSerialize *ser = OSSerialize::binaryWithCapacity(128);
				if (ser != NULL) {
					if (val->serialize(ser) && ser->getLength() > 0) {
						bin = OSData::withBytes(ser->text(), ser->getLength());
					}
					ser->release();
				}
			}
		}
		IOLockUnlock(sweet_values_lock);
		IOFreeData(in, (size_t)inLen + 1);
		s->release();

		uint32_t blen = (bin != NULL) ? bin->getLength() : 0;
		uint32_t outLen = 8u + blen;
		uint8_t *out = (uint8_t *)IOMallocData(outLen);
		IOReturn ret = kIOReturnNoMemory;
		if (out != NULL) {
			memset(out, 0, 8);
			memcpy(out, &gen, sizeof(gen));
			if (blen > 0) {
				memcpy(out + 8, bin->getBytesNoCopy(), blen);
			}
			ret = sweet_struct_out(args, out, outLen);
			IOFreeData(out, outLen);
		}
		OSSafeReleaseNULL(bin);
		sweet_surf_log_once("sel", selector);
		return ret;
	}
	case kSweetSurfaceRemoveValue: {
		uint32_t inLen = 0;
		uint8_t *in = sweet_struct_in_copy(args, &inLen, 4096);
		if (in == NULL || inLen < 9) {
			if (in != NULL) IOFreeData(in, (size_t)inLen + 1);
			return kIOReturnBadArgument;
		}
		uint32_t sid = 0;
		memcpy(&sid, in, sizeof(sid));
		SweetSurface *s = sweet_surface_copy(sid);
		if (s == NULL) {
			IOFreeData(in, (size_t)inLen + 1);
			return kIOReturnNotFound;
		}
		sweet_values_ensure_lock();
		IOLockLock(sweet_values_lock);
		if (s->values != NULL) {
			if (in[8] == 0) {
				s->values->flushCollection();
			} else {
				s->values->removeObject((const char *)(in + 8));
			}
			sweet_values_publish_locked(s);
		}
		uint32_t gen = s->valuesGen;
		IOLockUnlock(sweet_values_lock);
		IOFreeData(in, (size_t)inLen + 1);
		s->release();
		sweet_surf_log_once("sel", selector);
		if (args->structureOutput != NULL || args->structureOutputDescriptor != NULL) {
			return sweet_struct_out(args, &gen, sizeof(gen));
		}
		return kIOReturnSuccess;
	}
	case kSweetSurfaceSetBulkAttachments: {
		/* DSP-07 B.1 / DSP-09 B / DSP-12: IOSurfaceClientSetBulkAttachments (struct 0x88):
		 * +0x00..0x6f bulk struct (15 masked fields, bits 0..14), +0x70 validSize,
		 * +0x78 changedMask, +0x80 surfaceID. Must also set shared state +0x28 non-zero
		 * or IOSurfaceClientCopyAllValues returns NULL (SIGSEGV in QuartzCore
		 * CA::HDRProcessorInternal::tonemap_surface_internal -> CFDictionaryGetValue). */
		uint8_t tmp[0x88];
		const uint8_t *in = NULL;
		if (args->structureInput != NULL && args->structureInputSize >= 0x84) {
			in = (const uint8_t *)args->structureInput;
		} else if (args->structureInputDescriptor != NULL && args->structureInputDescriptor->getLength() >= 0x84) {
			args->structureInputDescriptor->readBytes(0, tmp, 0x84);
			in = tmp;
		}
		if (in != NULL) {
			uint64_t mask = 0;
			uint32_t sid = 0;
			memcpy(&mask, in + 0x78, sizeof(mask));
			memcpy(&sid, in + 0x80, sizeof(sid));
			if ((mask & 0x7fffULL) != 0) {
				SweetSurface *s = sweet_surface_copy(sid);
				if (s != NULL) {
					uint8_t *st = (s->state != NULL) ? (uint8_t *)s->state->getBytesNoCopy() : NULL;
					static const struct { uint8_t off; uint8_t len; } bulk_fields[15] = {
						{ 0x00, 32 }, /* bit 0  */
						{ 0x20, 16 }, /* bit 1  */
						{ 0x30,  8 }, /* bit 2  */
						{ 0x38,  1 }, /* bit 3  */
						{ 0x39,  1 }, /* bit 4  */
						{ 0x3a,  1 }, /* bit 5: YCbCrMatrix */
						{ 0x3b,  1 }, /* bit 6: ColorPrimaries */
						{ 0x3c,  1 }, /* bit 7: TransferFunction */
						{ 0x3d,  1 }, /* bit 8: ChromaLocationTopField */
						{ 0x3e,  1 }, /* bit 9: ChromaLocationBottomField */
						{ 0x3f,  1 }, /* bit 10: Subsampling */
						{ 0x40, 24 }, /* bit 11: MasteringDisplayColorVolume */
						{ 0x58,  4 }, /* bit 12: ContentLightLevelInfo */
						{ 0x5c,  8 }, /* bit 13: EDRFactor */
						{ 0x64,  1 }, /* bit 14 */
					};
					if (st != NULL) {
						for (uint32_t b = 0; b < 15; b++) {
							if (mask & (1ULL << b)) {
								memcpy(st + 0x30 + bulk_fields[b].off, in + bulk_fields[b].off,
								    bulk_fields[b].len);
							}
						}
						uint32_t *att_sz = (uint32_t *)(st + 0x28);
						if (__atomic_load_n(att_sz, __ATOMIC_RELAXED) == 0) {
							__atomic_store_n(att_sz, 1u, __ATOMIC_RELEASE);
						}
					}
					if (mask & (1ULL << 5)) {
						__atomic_store_n(&s->ycbcrMatrix, in[0x3a], __ATOMIC_RELEASE);
						if (st != NULL) {
							__atomic_store_n((uint32_t *)(st + 0x24), (uint32_t)in[0x3a], __ATOMIC_RELEASE);
						}
					}
					if (mask & (1ULL << 6)) {
						__atomic_store_n(&s->colorPrimaries, in[0x3b], __ATOMIC_RELEASE);
					}
					if (mask & (1ULL << 7)) {
						__atomic_store_n(&s->transferFunction, in[0x3c], __ATOMIC_RELEASE);
					}
					s->release();
				}
			}
		}
		sweet_surf_log_once("sel", selector);
		return kIOReturnSuccess;
	}
	case kSweetSurfaceSetYCbCrMatrix: {
		if (args->scalarInputCount < 2) {
			return kIOReturnBadArgument;
		}
		SweetSurface *s = sweet_surface_copy((uint32_t)arg0);
		if (s == NULL) {
			return kIOReturnNotFound;
		}
		uint32_t mat = (uint32_t)args->scalarInput[1];
		{
			/* GPU-23: each distinct value once, with its caller and surface, to pin the encoding down */
			static volatile uint32_t sel5_seen;
			uint32_t bit = mat < 31 ? (1u << mat) : (1u << 31);
			if ((__atomic_fetch_or(&sel5_seen, bit, __ATOMIC_RELAXED) & bit) == 0) {
				char pn[32];
				proc_selfname(pn, sizeof(pn));
				IOLog("SWEET SURF: sel 5 SetYCbCrMatrix %u from %s on surface %u fmt %#x %ux%u (bulk matrix byte %u)\n",
				    mat, pn, s->id, s->pixelFormat, s->width, s->height,
				    s->state != NULL ? ((uint8_t *)s->state->getBytesNoCopy())[0x30 + 0x3a] : 0xffu);
			}
		}
		__atomic_store_n(&s->ycbcrMatrix, (uint8_t)mat, __ATOMIC_RELEASE);
		uint8_t *st = (s->state != NULL) ? (uint8_t *)s->state->getBytesNoCopy() : NULL;
		if (st != NULL) {
			__atomic_store_n((uint32_t *)(st + 0x24), mat, __ATOMIC_RELEASE);
			st[0x30 + 0x3a] = (uint8_t)mat;
			uint32_t *att_sz = (uint32_t *)(st + 0x28);
			if (__atomic_load_n(att_sz, __ATOMIC_RELAXED) == 0) {
				__atomic_store_n(att_sz, 1u, __ATOMIC_RELEASE);
			}
		}
		s->release();
		sweet_surf_log_once("sel", selector);
		return kIOReturnSuccess;
	}
	case kSweetSurfaceSetPurgeable: {
		if (args->scalarInputCount < 2) {
			return kIOReturnBadArgument;
		}
		uint32_t newState = (uint32_t)args->scalarInput[1];
		if (newState > kSweetPurgeableKeepCurrent) {
			return kIOReturnBadArgument;
		}
		__atomic_fetch_add(&sweet_surf_st.purgeCalls, 1, __ATOMIC_RELAXED);
		SweetSurface *s = sweet_surface_copy((uint32_t)arg0);
		if (s == NULL) {
			return kIOReturnNotFound;
		}
		uint32_t oldState = kSweetPurgeableNonVolatile;
		IOReturn ret = sweet_surface_set_purgeable(s, newState, &oldState, false);
		s->release();
		if (args->scalarOutput != NULL && args->scalarOutputCount >= 1) {
			args->scalarOutput[0] = oldState;
			args->scalarOutputCount = 1;
		}
		sweet_surf_log_once("sel", selector);
		return ret;
	}
	case kSweetSurfaceSetOwnership:
	case kSweetSurfaceSetOwnershipIdentity: {
		if (args->scalarInputCount < 4) {
			return kIOReturnBadArgument;
		}
		mach_port_name_t portName = (mach_port_name_t)args->scalarInput[1];
		int ledgerTag = (int)(int32_t)args->scalarInput[2];
		uint32_t ledgerOpts = (uint32_t)args->scalarInput[3];
		if ((ledgerOpts & ~(uint32_t)VM_LEDGER_FLAGS) != 0) {
			return kIOReturnBadArgument;
		}
		if (ledgerTag != VM_LEDGER_TAG_UNCHANGED && (ledgerTag < 0 || ledgerTag > VM_LEDGER_TAG_MAX)) {
			return kIOReturnBadArgument;
		}
		SweetSurface *s = sweet_surface_copy((uint32_t)arg0);
		if (s == NULL) {
			return kIOReturnNotFound;
		}
		bool isIdToken = (selector == kSweetSurfaceSetOwnershipIdentity);
		__atomic_fetch_add(isIdToken ? &sweet_surf_st.ownerIdCalls : &sweet_surf_st.ownerCalls, 1, __ATOMIC_RELAXED);
		if (portName != 0 && portName != ~0u) {
			task_t newOwner = TASK_NULL;
			if (sweet_surf_resolve_owner(portName, isIdToken ? 1 : 0, &newOwner) != KERN_SUCCESS) {
				s->release();
				return kIOReturnBadArgument;
			}
			sweet_surface_set_owner(s, newOwner, ledgerTag, ledgerOpts, false);
			if (newOwner != TASK_NULL) {
				task_deallocate(newOwner);
			}
		} else {
			sweet_surface_set_owner(s, TASK_NULL, ledgerTag, ledgerOpts, true);
		}
		__atomic_fetch_add(&sweet_surf_st.ownerMoves, 1, __ATOMIC_RELAXED);
		s->release();
		sweet_surf_log_once("sel", selector);
		return kIOReturnSuccess;
	}
	case kSweetSurfaceGetGraphicsCommPage: {
		/* IOGPUDeviceCreateWithAPIProperty checks non-zero return or 0 VA and allocates a 4-byte zeroed local commpage. */
		if (args->scalarOutput != NULL && args->scalarOutputCount >= 1) {
			args->scalarOutput[0] = 0;
			args->scalarOutputCount = 1;
		}
		sweet_surf_log_once("sel", selector);
		return kIOReturnSuccess;
	}
	case kSweetSurfaceSetDetachMode: {
		if (args->scalarInputCount < 4) {
			return kIOReturnBadArgument;
		}
		SweetSurface *s = sweet_surface_copy((uint32_t)arg0);
		if (s == NULL) {
			return kIOReturnNotFound;
		}
		uint8_t *st = (s->state != NULL) ? (uint8_t *)s->state->getBytesNoCopy() : NULL;
		if (st != NULL) {
			uint64_t mask = args->scalarInput[1];
			uint64_t val = args->scalarInput[2];
			uint64_t ts = args->scalarInput[3];
			uint64_t *dm = (uint64_t *)(st + SWEET_SURFACE_TIMESTAMPS + 0x20);
			uint64_t cur = __atomic_load_n(dm, __ATOMIC_RELAXED);
			uint64_t next;
			do {
				next = (cur & ~mask) | (val & mask);
			} while (!__atomic_compare_exchange_n(dm, &cur, next, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED));
			if (ts != 0) {
				__atomic_store_n((uint64_t *)(st + SWEET_SURFACE_TIMESTAMPS + 0x10), ts, __ATOMIC_RELEASE);
			}
		}
		s->release();
		sweet_surf_log_once("sel", selector);
		return kIOReturnSuccess;
	}
	case kSweetSurfaceEventCreate: {
		if (args->scalarOutput == NULL || args->scalarOutputCount < 2) {
			return kIOReturnBadArgument;
		}
		SweetSharedEvent *ev = OSTypeAlloc(SweetSharedEvent);
		if (ev == NULL || !ev->init()) {
			OSSafeReleaseNULL(ev);
			return kIOReturnNoMemory;
		}
		ev->shm = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
		    kIODirectionInOut | kIOMemoryKernelUserShared, page_size, page_size);
		if (ev->shm == NULL) {
			ev->release();
			return kIOReturnNoMemory;
		}
		bzero(ev->shm->getBytesNoCopy(), page_size);
		ev->traceID = __atomic_fetch_add(&sweet_next_event_trace_id, 1, __ATOMIC_RELAXED);
		mach_vm_address_t uva = 0;
		IOReturn mret = mapSharedEvent(ev, &uva);
		if (mret != kIOReturnSuccess) {
			ev->release();
			return mret;
		}
		mach_port_name_t portName = 0;
		IOUserClient::copyPortNameForObjectInTask(fTask, ev, &portName);
		ev->release();
		if (portName == 0) {
			return kIOReturnNoResources;
		}
		__atomic_fetch_add(&sweet_surf_st.eventsCreated, 1, __ATOMIC_RELAXED);
		args->scalarOutput[0] = portName;
		args->scalarOutput[1] = uva;
		args->scalarOutputCount = 2;
		sweet_surf_log_once("sel", selector);
		return kIOReturnSuccess;
	}
	case kSweetSurfaceEventOpen: {
		if (args->scalarInputCount < 1 || args->scalarOutput == NULL || args->scalarOutputCount < 3) {
			return kIOReturnBadArgument;
		}
		OSObject *obj = NULL;
		IOReturn ret = IOUserClient::copyObjectForPortNameInTask(fTask, (mach_port_name_t)arg0, &obj);
		SweetSharedEvent *ev = OSDynamicCast(SweetSharedEvent, obj);
		if (ret != kIOReturnSuccess || ev == NULL) {
			OSSafeReleaseNULL(obj);
			return kIOReturnBadArgument;
		}
		mach_vm_address_t uva = 0;
		ret = mapSharedEvent(ev, &uva);
		if (ret == kIOReturnSuccess) {
			args->scalarOutput[0] = 0;
			args->scalarOutput[1] = uva;
			args->scalarOutput[2] = ev->traceID;
			args->scalarOutputCount = 3;
		}
		obj->release();
		sweet_surf_log_once("sel", selector);
		return ret;
	}
	case kSweetSurfaceEventSignalValue: {
		if (args->scalarInputCount < 2) {
			return kIOReturnBadArgument;
		}
		OSObject *obj = NULL;
		IOReturn ret = IOUserClient::copyObjectForPortNameInTask(fTask, (mach_port_name_t)arg0, &obj);
		SweetSharedEvent *ev = OSDynamicCast(SweetSharedEvent, obj);
		if (ret != kIOReturnSuccess || ev == NULL) {
			OSSafeReleaseNULL(obj);
			return kIOReturnBadArgument;
		}
		sweet_event_signal(ev, args->scalarInput[1]);
		obj->release();
		sweet_surf_log_once("sel", selector);
		return kIOReturnSuccess;
	}
	case kSweetSurfaceSignalEvent: {
		if (args->scalarInputCount < 4) {
			return kIOReturnBadArgument;
		}
		OSObject *obj = NULL;
		IOReturn ret = IOUserClient::copyObjectForPortNameInTask(fTask, (mach_port_name_t)args->scalarInput[2], &obj);
		SweetSharedEvent *ev = OSDynamicCast(SweetSharedEvent, obj);
		if (ret != kIOReturnSuccess || ev == NULL) {
			OSSafeReleaseNULL(obj);
			return kIOReturnBadArgument;
		}
		sweet_event_signal(ev, args->scalarInput[3]);
		obj->release();
		sweet_surf_log_once("sel", selector);
		return kIOReturnSuccess;
	}
	case kSweetSurfaceEventAddListener: {
		if (args->asyncWakePort == MACH_PORT_NULL || args->asyncReference == NULL || args->asyncReferenceCount < 3) {
			return kIOReturnBadArgument;
		}
		sweet_event_ensure_lock();
		uint64_t lkey = (uint64_t)args->asyncReference[2];
		mach_port_t dropPort = MACH_PORT_NULL;
		int slot = -1;
		IOLockLock(sweet_event_lock);
		for (uint32_t i = 0; i < SWEET_EVENT_MAX_LISTENERS; i++) {
			if (sweet_listeners[i].active && sweet_listeners[i].client == this && sweet_listeners[i].key == lkey) {
				dropPort = sweet_listeners[i].wakePort;
				slot = (int)i;
				break;
			}
			if (!sweet_listeners[i].active && slot < 0) {
				slot = (int)i;
			}
		}
		if (slot < 0) {
			IOLockUnlock(sweet_event_lock);
			return kIOReturnNoResources;
		}
		sweet_listeners[slot].client = this;
		sweet_listeners[slot].key = lkey;
		bzero(sweet_listeners[slot].asyncRef, sizeof(OSAsyncReference64));
		uint32_t rcnt = args->asyncReferenceCount < kOSAsyncRef64Count ? args->asyncReferenceCount : kOSAsyncRef64Count;
		memcpy(sweet_listeners[slot].asyncRef, args->asyncReference, rcnt * sizeof(io_user_reference_t));
		sweet_listeners[slot].wakePort = args->asyncWakePort;
		sweet_listeners[slot].active = true;
		IOLockUnlock(sweet_event_lock);
		if (dropPort != MACH_PORT_NULL) {
			IOUserClient::releaseNotificationPort(dropPort);
		}
		__atomic_fetch_add(&sweet_surf_st.eventListeners, 1, __ATOMIC_RELAXED);
		sweet_surf_log_once("sel", selector);
		return kIOReturnSuccess;
	}
	case kSweetSurfaceEventRemoveListener: {
		if (args->scalarInputCount < 1) {
			return kIOReturnBadArgument;
		}
		if (__atomic_load_n(&sweet_event_lock, __ATOMIC_ACQUIRE) != NULL) {
			mach_port_t dropPort = MACH_PORT_NULL;
			IOLockLock(sweet_event_lock);
			for (uint32_t i = 0; i < SWEET_EVENT_MAX_LISTENERS; i++) {
				if (sweet_listeners[i].active && sweet_listeners[i].client == this &&
				    sweet_listeners[i].key == arg0) {
					dropPort = sweet_listeners[i].wakePort;
					sweet_listeners[i].wakePort = MACH_PORT_NULL;
					sweet_listeners[i].client = NULL;
					sweet_listeners[i].active = false;
					break;
				}
			}
			IOLockUnlock(sweet_event_lock);
			if (dropPort != MACH_PORT_NULL) {
				IOUserClient::releaseNotificationPort(dropPort);
			}
		}
		sweet_surf_log_once("sel", selector);
		return kIOReturnSuccess;
	}
	case kSweetSurfaceEventNotify: {
		if (args->scalarInputCount < 5) {
			return kIOReturnBadArgument;
		}
		OSObject *obj = NULL;
		IOReturn ret = IOUserClient::copyObjectForPortNameInTask(fTask, (mach_port_name_t)arg0, &obj);
		SweetSharedEvent *ev = OSDynamicCast(SweetSharedEvent, obj);
		if (ret != kIOReturnSuccess || ev == NULL || ev->shm == NULL) {
			OSSafeReleaseNULL(obj);
			return kIOReturnBadArgument;
		}
		sweet_event_ensure_lock();
		uint64_t lkey = args->scalarInput[1];
		uint64_t eventObj = args->scalarInput[2];
		uint64_t block = args->scalarInput[3];
		uint64_t targetVal = args->scalarInput[4];
		__atomic_fetch_add(&sweet_surf_st.eventNotifies, 1, __ATOMIC_RELAXED);

		OSAsyncReference64 fireRef;
		bzero(fireRef, sizeof(fireRef));
		bool fireNow = false, foundListener = false;
		uint64_t curVal = 0;

		IOLockLock(sweet_event_lock);
		for (uint32_t k = 0; k < SWEET_EVENT_MAX_LISTENERS; k++) {
			if (sweet_listeners[k].active && sweet_listeners[k].client == this && sweet_listeners[k].key == lkey) {
				memcpy(fireRef, sweet_listeners[k].asyncRef, sizeof(OSAsyncReference64));
				foundListener = true;
				break;
			}
		}
		if (!foundListener) {
			IOLockUnlock(sweet_event_lock);
			obj->release();
			return kIOReturnNotFound;
		}
		curVal = __atomic_load_n((volatile uint64_t *)ev->shm->getBytesNoCopy(), __ATOMIC_ACQUIRE);
		if (curVal >= targetVal) {
			fireNow = true;
		} else {
			int wslot = -1;
			for (uint32_t i = 0; i < ev->watchCap; i++) {
				if (!ev->watches[i].active) {
					wslot = (int)i;
					break;
				}
			}
			if (wslot < 0) {
				uint32_t newCap = ev->watchCap == 0 ? 8u : (ev->watchCap * 2u);
				if (newCap <= 1024u) {
					struct sweet_event_watch *nw = IONewZero(struct sweet_event_watch, newCap);
					if (nw != NULL) {
						if (ev->watches != NULL) {
							memcpy(nw, ev->watches, ev->watchCap * sizeof(*nw));
							IODelete(ev->watches, struct sweet_event_watch, ev->watchCap);
						}
						wslot = (int)ev->watchCap;
						ev->watches = nw;
						ev->watchCap = newCap;
					}
				}
			}
			if (wslot < 0) {
				IOLockUnlock(sweet_event_lock);
				obj->release();
				return kIOReturnNoMemory;
			}
			ev->watches[wslot].client = this;
			ev->watches[wslot].listenerKey = lkey;
			ev->watches[wslot].eventObj = eventObj;
			ev->watches[wslot].block = block;
			ev->watches[wslot].targetValue = targetVal;
			ev->watches[wslot].active = true;
		}
		IOLockUnlock(sweet_event_lock);
		obj->release();

		if (fireNow) {
			io_user_reference_t margs[3] = {
				(io_user_reference_t)block,
				(io_user_reference_t)eventObj,
				(io_user_reference_t)curVal,
			};
			(void)IOUserClient::sendAsyncResult64(fireRef, kIOReturnSuccess, margs, 3);
			__atomic_fetch_add(&sweet_surf_st.eventWakes, 1, __ATOMIC_RELAXED);
		}
		sweet_surf_log_once("sel", selector);
		return kIOReturnSuccess;
	}
	case kSweetSurfaceEventWait: {
		if (args->scalarInputCount < 3) {
			return kIOReturnBadArgument;
		}
		OSObject *obj = NULL;
		IOReturn ret = IOUserClient::copyObjectForPortNameInTask(fTask, (mach_port_name_t)arg0, &obj);
		SweetSharedEvent *ev = OSDynamicCast(SweetSharedEvent, obj);
		if (ret != kIOReturnSuccess || ev == NULL || ev->shm == NULL) {
			OSSafeReleaseNULL(obj);
			return kIOReturnBadArgument;
		}
		sweet_event_ensure_lock();
		uint64_t targetVal = args->scalarInput[1];
		uint64_t timeoutMS = args->scalarInput[2];
		__atomic_fetch_add(&sweet_surf_st.eventWaits, 1, __ATOMIC_RELAXED);
		volatile uint64_t *vp = (volatile uint64_t *)ev->shm->getBytesNoCopy();
		IOReturn wret = kIOReturnSuccess;
		if (__atomic_load_n(vp, __ATOMIC_ACQUIRE) < targetVal) {
			if (timeoutMS == 0) {
				wret = kIOReturnTimeout;
			} else {
				uint64_t dl = 0;
				uint64_t clampMS = timeoutMS > 600000ULL ? 600000ULL : timeoutMS;
				clock_interval_to_deadline((uint32_t)clampMS, kMillisecondScale, &dl);
				IOLockLock(sweet_event_lock);
				ev->waiters++;
				while (__atomic_load_n(vp, __ATOMIC_ACQUIRE) < targetVal) {
					if (mach_absolute_time() >= dl) {
						wret = kIOReturnTimeout;
						break;
					}
					int sr = IOLockSleepDeadline(sweet_event_lock, ev, dl, THREAD_ABORTSAFE);
					if (sr == THREAD_INTERRUPTED) {
						wret = kIOReturnAborted;
						break;
					}
				}
				ev->waiters--;
				IOLockUnlock(sweet_event_lock);
			}
		}
		obj->release();
		sweet_surf_log_once("sel", selector);
		return wret;
	}
	case kSweetSurfacePoolCreate: {
		if (args->scalarOutput == NULL || args->scalarOutputCount < 2) {
			return kIOReturnBadArgument;
		}
		SweetSurfacePool *pool = OSTypeAlloc(SweetSurfacePool);
		if (pool == NULL || !pool->init()) {
			OSSafeReleaseNULL(pool);
			return kIOReturnNoMemory;
		}
		uint32_t inLen = 0;
		uint8_t *in = sweet_struct_in_copy(args, &inLen, SWEET_SURFACE_MAX_PROPS);
		if (in != NULL) {
			OSString *errStr = NULL;
			OSObject *pobj = OSUnserializeBinary((const char *)in, inLen, &errStr);
			OSSafeReleaseNULL(errStr);
			if (pobj == NULL) {
				pobj = OSUnserializeXML((const char *)in, inLen);
			}
			pool->props = OSDynamicCast(OSDictionary, pobj);
			if (pool->props == NULL) {
				OSSafeReleaseNULL(pobj);
			}
			IOFreeData(in, (size_t)inLen + 1);
		}
		pool->poolId = __atomic_fetch_add(&sweet_next_pool_id, 1, __ATOMIC_RELAXED);
		mach_port_name_t portName = 0;
		IOUserClient::copyPortNameForObjectInTask(fTask, pool, &portName);
		pool->release();
		if (portName == 0) {
			return kIOReturnNoResources;
		}
		__atomic_fetch_add(&sweet_surf_st.poolsCreated, 1, __ATOMIC_RELAXED);
		args->scalarOutput[0] = portName;
		args->scalarOutput[1] = pool->poolId;
		args->scalarOutputCount = 2;
		sweet_surf_log_once("sel", selector);
		return kIOReturnSuccess;
	}
	case kSweetSurfacePoolEnsure:
	case kSweetSurfacePoolFlush: {
		if (args->scalarInputCount < 1) {
			return kIOReturnBadArgument;
		}
		OSObject *obj = NULL;
		IOReturn ret = IOUserClient::copyObjectForPortNameInTask(fTask, (mach_port_name_t)arg0, &obj);
		SweetSurfacePool *pool = OSDynamicCast(SweetSurfacePool, obj);
		OSSafeReleaseNULL(obj);
		if (ret != kIOReturnSuccess || pool == NULL) {
			return kIOReturnBadArgument;
		}
		__atomic_fetch_add(&sweet_surf_st.poolOps, 1, __ATOMIC_RELAXED);
		sweet_surf_log_once("sel", selector);
		return kIOReturnSuccess;
	}
	case kSweetSurfacePoolCopyDebug: {
		sweet_surf_log_once("sel", selector);
		return kIOReturnUnsupported;
	}
	default:
		/* Values, notifications, ownership, timestamps...: accept and ignore. */
		for (uint32_t i = 0; i < args->scalarOutputCount; i++) {
			args->scalarOutput[i] = 0;
		}
		if (args->structureOutput != NULL) {
			bzero(args->structureOutput, args->structureOutputSize);
		}
		sweet_surf_log_once("sel", selector);
		return kIOReturnSuccess;
	}
}

IOReturn
IOSurfaceRootUserClient::trapUseCount(__unused void *id, __unused void *category,
    void *, void *, void *, void *)
{
	return kIOReturnSuccess;
}

/* 0976: with scanout slots (sweetscanout), userland's use counts are kept in clientUse (and the first logged). */
static void
sweet_surface_client_use(void *id, void *category, int delta)
{
	static uint32_t logs;
	if (sweet_surface_scan_mode() == 0 && sweet_surface_inuse_mode() == 0) {
		return;
	}
	char name[32];
	proc_selfname(name, sizeof(name));
	SweetSurface *s = sweet_surface_copy((uint32_t)(uintptr_t)id);
	if (s == NULL) {
		return;
	}
	SInt32 v = OSAddAtomic(delta, (uintptr_t)category == 1 ? &s->clientUse1 : &s->clientUse) + delta;
	sweet_surface_publish_use(s);   /* 0983 */
	if (logs < 16 && (s->scanSlot != 0 || strcmp(name, "backboardd") == 0)) {
		logs++;     /* 0979: the display's surfaces only (SpringBoard's layer surfaces filled the 16 lines) */
		IOLog("SWEET SURF: %s use count %s surface %u (%s %u) category %#llx -> %d\n", name, delta > 0 ? "+1" : "-1",
		    s->id, s->scanSlot != 0 ? "slot" : "no slot", s->scanSlot != 0 ? s->scanSlot - 1 : 0,
		    (uint64_t)(uintptr_t)category, (int)v);
	}
	s->release();
}

#define SWEET_SURFACE_STATE_USE         0x18    /* 0983: u64 use counts, category 1 << 32 | category 0 */

/*
 * 1258: kern.sweet_surf_inuse / boot-arg sweetsurfinuse (default 0).
 *
 * IOSurfaceIsInUse (iOS 16.7 IOSurface.framework, IOSurfaceClient: [client + 0x70] = the shared state page) is
 *   ldr x8, [x0, #0x70]; ldr x8, [x8, #0x18]; cmp x8, #0; cset w0, ne
 * i.e. "the u64 at state page +0x18 is not 0" (recon/mg/iosurf2.bin +0x4d0, the function after the 0xb5 flag check;
 * the same layout as hackios MiniIOSurface's minisurf_shared.useCount, whose surf_test checks IsInUse after
 * Increment/DecrementUseCount). 0983 wrote it for the scanout slots only, so every other surface (CVPixelBufferPool
 * camera buffers, Photos' decode surfaces, CA's caches) always read "not in use" and pools handed them to the next
 * writer while backboardd's GPU work still sampled them.
 *   0      0983 exactly: scanout slots publish clientUse + displayUse, the rest never
 *   !0     every surface publishes clientUse + displayUse + gpuHold (category 0) and clientUse1 (category 1); a
 *          client's own use counts go away with it (SweetSurfaceRef::free). gpuHold: a GPU job that uses the surface
 *          has not landed. A submission that names its BOs (NativeAdrenoAbiSubmitBoListFlag, hakios-metal) holds
 *          exactly the surfaces behind its named imports; one that does not (older userland) holds every surface
 *          its client has imported and mapped (an over-estimate). The hold is taken before the job is queued and
 *          dropped when its fence lands (GPU interrupt; 5 ms poll fallback; 2 s cap; a GPU reset completes the
 *          fences, so its holds go too; a client's free() waits for its last fence, then kicks).
 *   bit 1  (2) + "SWEET SURF INUSE: 5s ..." every 5 s
 *   bit 2  (4) no GPU holds (use counts only: tells the two effects apart)
 *   bit 3  (8) IOSurfaceLock waits (<= 200 ms) for the GPU: a read-only lock for the last job that writes the
 *          surface, a read-write lock for the last job that uses it (as IOSurfaceLock syncs with the GPU on iOS)
 * One GPU ring: jobs of all processes run in order, so GPU-to-GPU use across processes needs no wait.
 */
static int sweet_inuse_mode = -1;
static IOLock *sweet_inuse_lock;
static bool sweet_inuse_thread;
static uint32_t sweet_inuse_chan;
static uint32_t sweet_inuse_pend_chan;
#define SWEET_INUSE_MAX         1024
static SweetSurface *sweet_inuse_held[SWEET_INUSE_MAX];        /* retained; gpuHold set (sweet_inuse_lock) */
static uint32_t sweet_inuse_n;
static struct {
	volatile uint32_t publish, publishUsed, hold, holdEnd, holdTimeout, holdOverflow, importHit, importMiss, maxHeld;
	volatile uint32_t subListed, subAll, subNamed, subHeld, subOverflow, cancel, lockWait, lockWaitLate;
	volatile uint64_t lockWaitNs;
} sweet_inuse_st;
extern "C" bool sweet_gpu_fence_done(uint32_t fence);
extern "C" int sweet_gpu_wait_fence_ns(uint32_t fence, uint64_t timeout_ns);

extern "C" int
sweet_surface_inuse_mode(void)
{
	if (sweet_inuse_mode < 0) {
		int m = 1;
		bool given = PE_parse_boot_argn("sweetsurfinuse", &m, sizeof(m));
		if (m < 0 || m > 15) {
			m = 0;
		}
		if (OSCompareAndSwap((UInt32)-1, (UInt32)m, (volatile UInt32 *)&sweet_inuse_mode) && given) {
			IOLog("SWEET SURF INUSE: sweetsurfinuse=%d (1258: 0 slots only as 0983, 1 every surface + GPU holds, "
			    "+2 5 s line, +4 no GPU holds, +8 lock waits for the GPU)\n", m);
		}
	}
	return sweet_inuse_mode;
}

void
sweet_surface_publish_use(SweetSurface *s)
{
	if (s == NULL || s->state == NULL) {
		return;
	}
	int mode = sweet_surface_inuse_mode();
	uint64_t v;
	if (mode == 0) {
		if (s->scanSlot == 0) {
			return;         /* only the display's own surfaces: the others stay as before (never in use) */
		}
		int32_t c0 = s->clientUse + s->displayUse, c1 = s->clientUse1;
		v = (uint64_t)(uint32_t)(c1 < 0 ? 0 : c1) << 32 | (uint32_t)(c0 < 0 ? 0 : c0);
	} else {
		/* 1258: each term clamped by itself (a stray decrement must not cancel a GPU hold) */
		int32_t cu = s->clientUse, du = s->displayUse;
		int32_t gu = __atomic_load_n(&s->gpuHold, __ATOMIC_RELAXED);
		int32_t c1 = s->clientUse1;
		uint32_t c0 = (uint32_t)(cu < 0 ? 0 : cu) + (uint32_t)(du < 0 ? 0 : du) + (uint32_t)(gu < 0 ? 0 : gu);
		v = (uint64_t)(uint32_t)(c1 < 0 ? 0 : c1) << 32 | c0;
		__atomic_fetch_add(&sweet_inuse_st.publish, 1, __ATOMIC_RELAXED);
		if (v != 0) {
			__atomic_fetch_add(&sweet_inuse_st.publishUsed, 1, __ATOMIC_RELAXED);
		}
	}
	*(volatile uint64_t *)((uint8_t *)s->state->getBytesNoCopy() + SWEET_SURFACE_STATE_USE) = v;
}

/* 1258: every surface in the table publishes again (after a mode change); mode 0 clears the non-slot ones */
static void
sweet_inuse_republish(int mode)
{
	if (sweet_surface_lock == NULL) {
		return;
	}
	IOLockLock(sweet_surface_lock);
	for (uint32_t id = 1; id < SWEET_SURFACE_MAX_ID; id++) {
		SweetSurface *s = sweet_surface_table[id];
		if (s == NULL || s->state == NULL) {
			continue;
		}
		if (mode == 0 && s->scanSlot == 0) {
			*(volatile uint64_t *)((uint8_t *)s->state->getBytesNoCopy() + SWEET_SURFACE_STATE_USE) = 0;
		} else {
			sweet_surface_publish_use(s);
		}
	}
	IOLockUnlock(sweet_surface_lock);
}

uint32_t
sweet_surface_find_pa(uint64_t pa)
{
	uint32_t found = 0;
	if (pa == 0 || sweet_surface_lock == NULL) {
		return 0;
	}
	IOLockLock(sweet_surface_lock);
	for (uint32_t id = 1; id < SWEET_SURFACE_MAX_ID && found == 0; id++) {
		SweetSurface *s = sweet_surface_table[id];
		if (s == NULL || s->memory == NULL) {
			continue;
		}
		if (s->pa0 == 0) {
			IOByteCount seg = 0;    /* every surface is wired kernel memory (buffer, slot or physical) */
			s->pa0 = s->memory->getPhysicalSegment(0, &seg, kIOMemoryMapperNone);
		}
		if (s->pa0 == pa) {
			found = id;
		}
	}
	IOLockUnlock(sweet_surface_lock);
	return found;
}

void
sweet_surface_import_stat(bool matched)
{
	__atomic_fetch_add(matched ? &sweet_inuse_st.importHit : &sweet_inuse_st.importMiss, 1, __ATOMIC_RELAXED);
}

static void
sweet_inuse_ensure_lock(void)
{
	if (__atomic_load_n(&sweet_inuse_lock, __ATOMIC_ACQUIRE) == NULL) {
		IOLock *l = IOLockAlloc();
		if (!OSCompareAndSwapPtr(NULL, l, &sweet_inuse_lock)) {
			IOLockFree(l);
		}
	}
}

/* 1258: from the GPU interrupt (sweet_gpu.c gpu_irq): a fence landed, the hold thread looks now (no lock taken) */
extern "C" void sweet_surface_gpu_kick(void);
void
sweet_surface_gpu_kick(void)
{
	IOLock *l = __atomic_load_n(&sweet_inuse_lock, __ATOMIC_ACQUIRE);
	if (l != NULL && __atomic_load_n(&sweet_inuse_n, __ATOMIC_RELAXED) != 0) {
		IOLockWakeup(l, &sweet_inuse_chan, false);
	}
}

static void
sweet_inuse_stats_locked(void)
{
	uint32_t total = 0, used = 0, cu = 0, du = 0, gu = 0;
	IOLockLock(sweet_surface_lock);
	for (uint32_t id = 1; id < SWEET_SURFACE_MAX_ID; id++) {
		SweetSurface *s = sweet_surface_table[id];
		if (s == NULL || s->state == NULL) {
			continue;
		}
		total++;
		used += *(volatile uint64_t *)((uint8_t *)s->state->getBytesNoCopy() + SWEET_SURFACE_STATE_USE) != 0;
		cu += s->clientUse > 0 || s->clientUse1 > 0;
		du += s->displayUse > 0;
		gu += __atomic_load_n(&s->gpuHold, __ATOMIC_RELAXED) > 0;
	}
	IOLockUnlock(sweet_surface_lock);
	uint64_t oldest = 0, now = mach_absolute_time(), ns = 0;
	for (uint32_t i = 0; i < sweet_inuse_n; i++) {
		if (oldest == 0 || sweet_inuse_held[i]->gpuHoldAbs < oldest) {
			oldest = sweet_inuse_held[i]->gpuHoldAbs;
		}
	}
	if (oldest != 0) {
		absolutetime_to_nanoseconds(now - oldest, &ns);
	}
#define XST(f) __atomic_exchange_n(&sweet_inuse_st.f, 0, __ATOMIC_RELAXED)
	uint32_t st_publish = XST(publish), st_publishUsed = XST(publishUsed);
	uint32_t st_hold = XST(hold), st_holdEnd = XST(holdEnd);
	uint32_t st_holdTimeout = XST(holdTimeout), st_holdOverflow = XST(holdOverflow);
	uint32_t st_cancel = XST(cancel), st_maxHeld = XST(maxHeld);
	uint32_t st_subListed = XST(subListed), st_subNamed = XST(subNamed);
	uint32_t st_subAll = XST(subAll), st_subHeld = XST(subHeld), st_subOverflow = XST(subOverflow);
	uint32_t st_importHit = XST(importHit), st_importMiss = XST(importMiss);
	uint32_t st_lockWait = XST(lockWait), st_lockWaitLate = XST(lockWaitLate);
	uint64_t st_lockWaitNs = XST(lockWaitNs);
#undef XST
	IOLog("SWEET SURF INUSE: 5s: mode %d | publishes %u (in use %u) | gpu holds +%u -%u timeout %u overflow %u cancel %u, "
	    "held %u (max %u, oldest %llu ms) | in use now %u of %u surfaces (client %u display %u gpu %u)\n",
	    __atomic_load_n(&sweet_inuse_mode, __ATOMIC_RELAXED),
	    st_publish, st_publishUsed, st_hold, st_holdEnd,
	    st_holdTimeout, st_holdOverflow, st_cancel, sweet_inuse_n, st_maxHeld,
	    ns / 1000000, used, total, cu, du, gu);
	IOLog("SWEET SURF INUSE: 5s: submits listed %u (named %u) all-imports %u, surfaces held %u, overflow %u | imports "
	    "matched %u unmatched %u | lock waits %u (%llu us, late %u)\n", st_subListed, st_subNamed,
	    st_subAll, st_subHeld, st_subOverflow, st_importHit,
	    st_importMiss, st_lockWait, st_lockWaitNs / 1000, st_lockWaitLate);
}

/*
 * 1258: drops GPU holds whose fence has landed (woken by the GPU interrupt, else every 5 ms while any is held); a
 * hold older than 2 s is dropped anyway (a fence lost in a GPU reset must not keep a surface in use for ever).
 */
static void
sweet_inuse_loop(void *arg __unused)
{
	uint64_t two_s, five_s, poll, next_stats;
	nanoseconds_to_absolutetime(2000000000ULL, &two_s);
	nanoseconds_to_absolutetime(5000000000ULL, &five_s);
	nanoseconds_to_absolutetime(5000000ULL, &poll);      /* a fallback: the GPU interrupt kicks */
	next_stats = mach_absolute_time() + five_s;
	IOLockLock(sweet_inuse_lock);
	for (;;) {
		uint64_t now = mach_absolute_time();
		int mode = __atomic_load_n(&sweet_inuse_mode, __ATOMIC_RELAXED);
		for (uint32_t i = 0; i < sweet_inuse_n;) {
			SweetSurface *s = sweet_inuse_held[i];
			bool late = now - s->gpuHoldAbs > two_s;
			bool cancelled = s->gpuPending == 0 && s->gpuFence == SWEET_SURF_FENCE_PENDING;
			bool done = s->gpuPending == 0 && s->gpuFence != SWEET_SURF_FENCE_PENDING &&
			    sweet_gpu_fence_done(s->gpuFence);
			if (done || cancelled || late || mode == 0 || (mode & 4) != 0) {
				bool had_pend = s->gpuPending != 0 || s->gpuWritePending != 0;
				__atomic_store_n(&s->gpuHold, 0, __ATOMIC_RELAXED);
				s->gpuPending = 0;
				s->gpuWritePending = 0;
				s->gpuFence = 0;
				sweet_surface_publish_use(s);
				__atomic_fetch_add(&sweet_inuse_st.holdEnd, 1, __ATOMIC_RELAXED);
				if (late) {
					__atomic_fetch_add(&sweet_inuse_st.holdTimeout, 1, __ATOMIC_RELAXED);
				}
				uint32_t nn = sweet_inuse_n - 1;
				sweet_inuse_held[i] = sweet_inuse_held[nn];
				__atomic_store_n(&sweet_inuse_n, nn, __ATOMIC_RELAXED);
				if (had_pend) {
					IOLockWakeup(sweet_inuse_lock, &sweet_inuse_pend_chan, false);
				}
				IOLockUnlock(sweet_inuse_lock);
				s->release();   /* maybe the last: SweetSurface::free outside our lock */
				IOLockLock(sweet_inuse_lock);
				continue;
			}
			i++;
		}
		bool logs = (mode & 2) != 0;
		if (logs && now >= next_stats) {
			sweet_inuse_stats_locked();
			next_stats = now + five_s;
		} else if (!logs) {
			next_stats = now + five_s;
		}
		uint64_t dl = sweet_inuse_n != 0 ? now + poll : next_stats;
		IOLockSleepDeadline(sweet_inuse_lock, &sweet_inuse_chan, dl, THREAD_UNINT);
	}
}

static void
sweet_inuse_start(void)
{
	sweet_inuse_ensure_lock();
	IOLockLock(sweet_inuse_lock);
	bool start = !sweet_inuse_thread;
	if (start) {
		__atomic_store_n(&sweet_inuse_thread, true, __ATOMIC_RELEASE);
	}
	IOLockUnlock(sweet_inuse_lock);
	if (start && IOCreateThread(sweet_inuse_loop, NULL) == NULL) {
		IOLog("SWEET SURF INUSE: no hold thread\n");
		IOLockLock(sweet_inuse_lock);
		__atomic_store_n(&sweet_inuse_thread, false, __ATOMIC_RELEASE);
		IOLockUnlock(sweet_inuse_lock);
	}
}

/* sysctl kern.sweet_surf_inuse (bsd/dev/sweet_gpu.c) */
extern "C" int sweet_surface_inuse_set(int mode);
int
sweet_surface_inuse_set(int mode)
{
	if (mode < 0 || mode > 15) {
		return EINVAL;
	}
	int old = sweet_surface_inuse_mode();
	sweet_inuse_mode = mode;
	if (mode != 0) {
		sweet_inuse_start();
	}
	if ((old == 0) != (mode == 0)) {
		sweet_inuse_republish(mode);
	}
	if (sweet_inuse_lock != NULL) {
		IOLockWakeup(sweet_inuse_lock, &sweet_inuse_chan, false);      /* mode 0: the holds go now */
	}
	IOLog("SWEET SURF INUSE: mode %d (was %d; 1258: 0 slots only as 0983, 1 every surface + GPU holds, +2 5 s line, "
	    "+4 no GPU holds, +8 lock waits for the GPU)\n", mode, old);
	return 0;
}

/* 1258: SweetAccelerator.cpp: the surfaces a v2 submission uses, held before it is queued and until its fence lands */
void
sweet_surface_gpu_hold(const uint32_t *ids, const uint64_t *pas, const uint8_t *writes, uint32_t n, uint32_t fence,
    uint8_t *pend)
{
	int mode = sweet_surface_inuse_mode();
	if (n == 0) {
		return;
	}
	if (mode == 0 || (mode & 4) != 0) {
		if (fence == SWEET_SURF_FENCE_PENDING) {
			return;
		}
		sweet_inuse_ensure_lock();
		bool wake_pend = false, wake_loop = false;
		for (uint32_t i = 0; i < n; i++) {
			bool has_pend = pend != NULL && pend[i] != 0;
			bool wr = fence != SWEET_SURF_FENCE_CANCEL && (mode & 8) != 0 && writes != NULL && writes[i];
			if (!has_pend && !wr) {
				continue;
			}
			SweetSurface *s = sweet_surface_copy(ids[i]);
			if (s == NULL) {
				if (has_pend) {
					pend[i] = 0;
				}
				continue;
			}
			IOLockLock(sweet_inuse_lock);
			if (has_pend) {
				uint8_t pbit = pend[i];
				pend[i] = 0;
				if (s->pa0 == pas[i] && s->gpuHold != 0) {
					if (s->gpuPending > 0 && --s->gpuPending == 0) {
						wake_pend = true;
					}
					if (pbit == 2 && s->gpuWritePending > 0 && --s->gpuWritePending == 0) {
						wake_pend = true;
					}
					if (s->gpuPending == 0 && s->gpuFence == SWEET_SURF_FENCE_PENDING) {
						wake_loop = true;
					}
				}
			}
			if (wr && s->pa0 == pas[i] &&
			    (s->gpuWriteFence == 0 || (int32_t)(fence - s->gpuWriteFence) > 0)) {
				s->gpuWriteFence = fence;
			}
			IOLockUnlock(sweet_inuse_lock);
			s->release();
		}
		if (wake_pend) {
			IOLockWakeup(sweet_inuse_lock, &sweet_inuse_pend_chan, false);
		}
		if (wake_loop) {
			IOLockWakeup(sweet_inuse_lock, &sweet_inuse_chan, false);
		}
		return;
	}
	if (!__atomic_load_n(&sweet_inuse_thread, __ATOMIC_ACQUIRE)) {
		sweet_inuse_start();
		if (!__atomic_load_n(&sweet_inuse_thread, __ATOMIC_ACQUIRE)) {
			return;
		}
	}
	bool added = false, wake_pend = false;
	uint64_t now = mach_absolute_time();
	for (uint32_t base = 0; base < n; base += 64) {
		uint32_t batch = (n - base > 64) ? 64 : (n - base);
		SweetSurface *surfs[64];
		bool keptArr[64];
		IOLockLock(sweet_surface_lock);
		for (uint32_t k = 0; k < batch; k++) {
			uint32_t id = ids[base + k];
			SweetSurface *s = (id != 0 && id < SWEET_SURFACE_MAX_ID) ? sweet_surface_table[id] : NULL;
			if (s != NULL) { s->retain(); }
			surfs[k] = s;
			keptArr[k] = false;
		}
		IOLockUnlock(sweet_surface_lock);
		IOLockLock(sweet_inuse_lock);
		for (uint32_t k = 0; k < batch; k++) {
			uint32_t i = base + k;
			SweetSurface *s = surfs[k];
			if (s == NULL) {
				if (pend != NULL && fence != SWEET_SURF_FENCE_PENDING) {
					pend[i] = 0;
				}
				continue;
			}
			bool kept = false;
			if (s->pa0 != pas[i]) {
			/* the id was reused by another surface since the import */
			if (pend != NULL && fence != SWEET_SURF_FENCE_PENDING) {
				pend[i] = 0;
			}
		} else if (fence == SWEET_SURF_FENCE_PENDING) {
			uint8_t pbit = (writes != NULL && writes[i]) ? 2 : 1;
			if (s->gpuHold == 0) {
				if (sweet_inuse_n < SWEET_INUSE_MAX) {
					kept = true;
					s->gpuFence = SWEET_SURF_FENCE_PENDING;
					s->gpuPending = 1;
					s->gpuWritePending = (pbit == 2) ? 1 : 0;
					s->gpuHoldAbs = now;
					__atomic_store_n(&s->gpuHold, 1, __ATOMIC_RELAXED);
					uint32_t nn = sweet_inuse_n + 1;
					sweet_inuse_held[sweet_inuse_n] = s;
					__atomic_store_n(&sweet_inuse_n, nn, __ATOMIC_RELAXED);
					added = true;
					__atomic_fetch_add(&sweet_inuse_st.hold, 1, __ATOMIC_RELAXED);
					if (nn > sweet_inuse_st.maxHeld) {
						sweet_inuse_st.maxHeld = nn;
					}
					sweet_surface_publish_use(s);
					if (pend != NULL) {
						pend[i] = pbit;
					}
				} else {
					__atomic_fetch_add(&sweet_inuse_st.holdOverflow, 1, __ATOMIC_RELAXED);
				}
			} else {
				s->gpuPending++;
				if (pbit == 2) {
					s->gpuWritePending++;
				}
				s->gpuHoldAbs = now;    /* a new job is being queued: the 2 s cap starts again */
				if (pend != NULL) {
					pend[i] = pbit;
				}
			}
		} else if (fence == SWEET_SURF_FENCE_CANCEL) {
			if (pend == NULL || pend[i] != 0) {
				uint8_t pbit = pend != NULL ? pend[i] : 1;
				if (pend != NULL) {
					pend[i] = 0;
				}
				if (s->gpuHold != 0) {
					if (s->gpuPending > 0 && --s->gpuPending == 0) {
						wake_pend = true;
					}
					if (pbit == 2 && s->gpuWritePending > 0 && --s->gpuWritePending == 0) {
						wake_pend = true;
					}
					if (s->gpuPending == 0 && s->gpuFence == SWEET_SURF_FENCE_PENDING) {
						added = true;   /* the thread drops it at its next look */
					}
					__atomic_fetch_add(&sweet_inuse_st.cancel, 1, __ATOMIC_RELAXED);
				}
			}
		} else {
			if (pend != NULL && pend[i] != 0) {
				uint8_t pbit = pend[i];
				pend[i] = 0;
				if (s->gpuHold != 0) {
					if (s->gpuPending > 0 && --s->gpuPending == 0) {
						wake_pend = true;
					}
					if (pbit == 2 && s->gpuWritePending > 0 && --s->gpuWritePending == 0) {
						wake_pend = true;
					}
				}
			}
			if (s->gpuHold == 0) {
				if (sweet_inuse_n < SWEET_INUSE_MAX) {
					kept = true;
					s->gpuFence = fence;
					s->gpuHoldAbs = now;
					__atomic_store_n(&s->gpuHold, 1, __ATOMIC_RELAXED);
					uint32_t nn = sweet_inuse_n + 1;
					sweet_inuse_held[sweet_inuse_n] = s;
					__atomic_store_n(&sweet_inuse_n, nn, __ATOMIC_RELAXED);
					added = true;
					__atomic_fetch_add(&sweet_inuse_st.hold, 1, __ATOMIC_RELAXED);
					if (nn > sweet_inuse_st.maxHeld) {
						sweet_inuse_st.maxHeld = nn;
					}
					sweet_surface_publish_use(s);
				} else {
					__atomic_fetch_add(&sweet_inuse_st.holdOverflow, 1, __ATOMIC_RELAXED);
				}
			} else if (s->gpuFence == SWEET_SURF_FENCE_PENDING || (int32_t)(fence - s->gpuFence) > 0) {
				s->gpuFence = fence;    /* one ring: the newest fence covers the older jobs */
				s->gpuHoldAbs = now;
			}
			if (writes != NULL && writes[i] &&
			    (s->gpuWriteFence == 0 || (int32_t)(fence - s->gpuWriteFence) > 0)) {
				s->gpuWriteFence = fence;
			}
		}
			keptArr[k] = kept;
		}
		IOLockUnlock(sweet_inuse_lock);
		for (uint32_t k = 0; k < batch; k++) {
			if (surfs[k] != NULL && !keptArr[k]) {
				surfs[k]->release();
			}
		}
	}
	if (wake_pend) {
		IOLockWakeup(sweet_inuse_lock, &sweet_inuse_pend_chan, false);
	}
	if (added) {
		IOLockWakeup(sweet_inuse_lock, &sweet_inuse_chan, false);
	}
}

void
sweet_surface_submit_stat(bool listed, uint32_t named, uint32_t held, bool overflow)
{
	if (listed) {
		__atomic_fetch_add(&sweet_inuse_st.subListed, 1, __ATOMIC_RELAXED);
		__atomic_fetch_add(&sweet_inuse_st.subNamed, named, __ATOMIC_RELAXED);
	} else {
		__atomic_fetch_add(&sweet_inuse_st.subAll, 1, __ATOMIC_RELAXED);
	}
	__atomic_fetch_add(&sweet_inuse_st.subHeld, held, __ATOMIC_RELAXED);
	__atomic_fetch_add(&sweet_inuse_st.subOverflow, overflow ? 1 : 0, __ATOMIC_RELAXED);
}

/*
 * 1258 bit 3 (8): IOSurfaceLock waits for the GPU as on iOS: read-only for the newest job that writes the surface,
 * read-write for the newest job that uses it. At most 200 ms (then the lock goes ahead, counted late).
 */
static void
sweet_inuse_lock_wait(SweetSurface *s, bool readOnly)
{
	int mode = sweet_surface_inuse_mode();
	if (mode == 0 || (mode & 8) == 0) {
		return;
	}
	sweet_inuse_ensure_lock();
	uint64_t t0 = mach_absolute_time(), budget_ns = 200000000ULL, budget_abs;
	nanoseconds_to_absolutetime(budget_ns, &budget_abs);
	uint64_t dl = t0 + budget_abs;
	IOLockLock(sweet_inuse_lock);
	while ((readOnly ? s->gpuWritePending : s->gpuPending) > 0) {
		if (mach_absolute_time() >= dl) {
			break;
		}
		IOLockSleepDeadline(sweet_inuse_lock, &sweet_inuse_pend_chan, dl, THREAD_UNINT);
	}
	uint32_t f = s->gpuWriteFence;
	if (!readOnly && s->gpuHold != 0 && s->gpuFence != SWEET_SURF_FENCE_PENDING &&
	    (f == 0 || (int32_t)(s->gpuFence - f) > 0)) {
		f = s->gpuFence;
	}
	IOLockUnlock(sweet_inuse_lock);
	if (f == 0 || sweet_gpu_fence_done(f)) {
		return;
	}
	uint64_t now = mach_absolute_time(), elapsed_ns = 0;
	absolutetime_to_nanoseconds(now - t0, &elapsed_ns);
	uint64_t rem_ns = elapsed_ns < budget_ns ? budget_ns - elapsed_ns : 1;
	bool late = sweet_gpu_wait_fence_ns(f, rem_ns) != 0;
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	__atomic_fetch_add(&sweet_inuse_st.lockWait, 1, __ATOMIC_RELAXED);
	if (late) {
		__atomic_fetch_add(&sweet_inuse_st.lockWaitLate, 1, __ATOMIC_RELAXED);
	}
	__atomic_fetch_add(&sweet_inuse_st.lockWaitNs, ns, __ATOMIC_RELAXED);
}

/* 1258: with kern.sweet_surf_inuse != 0, this client's own use counts (dropped with its reference) */
void
IOSurfaceRootUserClient::refUse(void *id, void *category, int delta)
{
	if (sweet_surface_inuse_mode() == 0) {
		return;
	}
	uint32_t sid = (uint32_t)(uintptr_t)id;
	IOLockLock(fLock);
	SweetSurfaceRef *ref = findRef(sid, NULL, false, false);
	if (ref == NULL) {
		ref = findRef(sid, NULL, false, true);
	}
	if (ref != NULL) {
		int c = (uintptr_t)category == 1 ? 1 : 0;
		if (delta > 0) {
			ref->use[c]++;
		} else if (ref->use[c] > 0) {
			ref->use[c]--;
		}
	}
	IOLockUnlock(fLock);
}

IOReturn
IOSurfaceRootUserClient::trapIncUse(void *id, void *category, void *, void *, void *, void *)
{
	refUse(id, category, 1);
	sweet_surface_client_use(id, category, 1);
	return kIOReturnSuccess;
}

IOReturn
IOSurfaceRootUserClient::trapDecUse(void *id, void *category, void *, void *, void *, void *)
{
	refUse(id, category, -1);
	sweet_surface_client_use(id, category, -1);
	return kIOReturnSuccess;
}

static IOReturn
sweet_surface_seed_out(SweetSurface *s, void *seedOut, bool bump)
{
	uint32_t seed = bump ? OSIncrementAtomic((volatile SInt32 *)sweet_surface_seed(s)) + 1 :
	    *sweet_surface_seed(s);
	if (seedOut != NULL && copyout(&seed, (user_addr_t)seedOut, sizeof(seed)) != 0) {
		return kIOReturnBadArgument;
	}
	return kIOReturnSuccess;
}

IOReturn
IOSurfaceRootUserClient::trapLock(void *id, void *options, void *seedOut,
    void *, void *, void *)
{
	uint32_t sid = (uint32_t)(uintptr_t)id;
	SweetSurface *s = NULL;
	IOLockLock(fLock);
	SweetSurfaceRef *ref = findRef(sid, NULL, false, false);
	if (ref == NULL) {
		ref = findRef(sid, NULL, false, true);
	}
	if (ref != NULL) {
		ref->locks++;
		OSIncrementAtomic(&ref->surface->lockCount);
		s = ref->surface;
		s->retain();
	}
	IOLockUnlock(fLock);
	if (s == NULL) {
		return kIOReturnNotFound;
	}
	sweet_inuse_lock_wait(s, ((uintptr_t)options & kIOSurfaceLockReadOnly) != 0);     /* 1258 bit 3 */
	sweet_surface_coh_lock(s, (uint32_t)(uintptr_t)options);   /* 1314 */
	IOReturn ret = sweet_surface_seed_out(s, seedOut, false);
	if (ret != kIOReturnSuccess) {
		IOLockLock(fLock);
		SweetSurfaceRef *r2 = findRef(sid, NULL, false, false);
		if (r2 == NULL) {
			r2 = findRef(sid, NULL, false, true);
		}
		if (r2 != NULL && r2->locks > 0) {
			r2->locks--;
			OSDecrementAtomic(&s->lockCount);
		}
		IOLockUnlock(fLock);
	}
	s->release();
	return ret;
}

IOReturn
IOSurfaceRootUserClient::trapUnlock(void *id, void *options, void *seedOut,
    void *, void *, void *)
{
	uint32_t sid = (uint32_t)(uintptr_t)id;
	SweetSurface *s = NULL;
	IOLockLock(fLock);
	SweetSurfaceRef *ref = findRef(sid, NULL, false, false);
	if (ref == NULL || ref->locks == 0) {
		SweetSurfaceRef *any = findRef(sid, NULL, false, true);
		if (any != NULL && (ref == NULL || any->locks > 0)) {
			ref = any;
		}
	}
	if (ref != NULL) {
		if (ref->locks > 0) {
			ref->locks--;
			OSDecrementAtomic(&ref->surface->lockCount);
		}
		s = ref->surface;
		s->retain();
	}
	IOLockUnlock(fLock);
	if (s == NULL) {
		return kIOReturnNotFound;
	}
	sweet_surface_coh_unlock(s, ((uintptr_t)options & kIOSurfaceLockReadOnly) != 0); /* 1314 */
	IOReturn ret = sweet_surface_seed_out(s, seedOut,
	    !((uintptr_t)options & kIOSurfaceLockReadOnly));
	s->release();
	return ret;
}

IOReturn
IOSurfaceRootUserClient::trapDetach(void *id, void *, void *, void *, void *, void *)
{
	uint32_t sid = (uint32_t)(uintptr_t)id;
	IOLockLock(fLock);
	SweetSurfaceRef *ref = findRef(sid, NULL, false, false);
	if (ref != NULL) {
		ref->detaching++;
		ref->detached = true;
		__atomic_fetch_add(&sweet_surf_st.detachCalls, 1, __ATOMIC_RELAXED);
	}
	IOLockUnlock(fLock);
	return ref != NULL ? kIOReturnSuccess : kIOReturnNotFound;
}

IOReturn
IOSurfaceRootUserClient::trapRelease(void *id, void *, void *, void *, void *, void *)
{
	uint32_t sid = (uint32_t)(uintptr_t)id;
	unsigned int index = 0;
	SweetSurfaceRef *dropRef = NULL;
	IOLockLock(fLock);
	SweetSurfaceRef *ref = findRef(sid, &index, true, false);
	if (ref == NULL) {
		ref = findRef(sid, &index, false, false);
	}
	if (ref != NULL) {
		__atomic_fetch_add(&sweet_surf_st.releaseCalls, 1, __ATOMIC_RELAXED);
		if (ref->detaching > 0) {
			ref->detaching--;
		}
		if (--ref->count == 0) {
			ref->retain();
			dropRef = ref;
			fRefs->removeObject(index);
		}
	}
	IOLockUnlock(fLock);
	if (dropRef != NULL) {
		dropRef->release();     /* unmaps and drops user/owner counts outside fLock */
	}
	return ref != NULL ? kIOReturnSuccess : kIOReturnNotFound;
}

static IOExternalTrap sweet_surface_traps[] = {
	[kSweetSurfaceTrapIncrementUse] = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapIncUse },
	[kSweetSurfaceTrapDecrementUse] = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapDecUse },
	[kSweetSurfaceTrapLock]         = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapLock },
	[kSweetSurfaceTrapUnlock]       = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapUnlock },
	[kSweetSurfaceTrapDetach]       = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapDetach },
	[kSweetSurfaceTrapRelease]      = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapRelease },
};

IOExternalTrap *
IOSurfaceRootUserClient::getTargetAndTrapForIndex(IOService **targetP, UInt32 index)
{
	if (index >= sizeof(sweet_surface_traps) / sizeof(sweet_surface_traps[0])) {
		sweet_surf_log_once("trap", index);
		return NULL;
	}
	sweet_surf_log_once("trap", index);
	*targetP = this;
	return &sweet_surface_traps[index];
}
#endif /* SWEET */
