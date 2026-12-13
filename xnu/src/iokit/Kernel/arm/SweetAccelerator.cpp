/*
 * The GPU as Metal sees it. Metal.framework (MTLRegisterDevices) iterates
 * IOServiceMatching("IOAcceleratorES"), loads
 * /System/Library/Extensions/<MetalPluginName>.bundle, takes the class named
 * MetalPluginClassName (a subclass of Metal's _MTLDevice) and calls
 * -initWithAcceleratorPort: with the service. SweetAccelerator publishes
 * itself under that class name with the properties that point Metal at
 * SweetMetal.bundle (phone/metal), whose device drives the Adreno 640
 * through bsd/dev/sweet_gpu.c.
 *
 * Boot-arg sweetmtl=1 publishes it; without it Metal finds no device and
 * Core Animation keeps its software renderer.
 *
 * User client (IOServiceOpen type 0), scalar in/out:
 *   0 info            -> [gpu_id, chip_id, ready]
 *   1 buffer alloc    [size] -> [handle, gpu_va, size]  zeroed, wired, cleaned; map it into the task
 *                     with IOConnectMapMemory64(type = handle): cacheable, so userland does the cache
 *                     maintenance (the GPU does not snoop)
 *   2 buffer free     [handle]                          (GPU VA and handle are reused)
 *   3 surface import  [IOSurface id] -> [handle, gpu_va, size]  the surface's pages, wired
 *   4 submit          [ib_gpu_va, dwords, timeout_ms] -> [fence]  runs the IB and waits for it
 *   6 submit async    [ib_gpu_va, dwords] -> [fence]      queued, not waited for (fence 0: GPU not usable)
 *   7 wait fence      [fence, timeout_ms]               0, or timeout (the GPU is recovered)
 *   5 cache flush     [handle, offset, length]  clean+invalidate through the kernel mapping: before
 *                     a submit for what the CPU wrote, after it for what the CPU will read
 *                     (sys_dcache_flush does nothing on iOS: Apple GPUs are coherent)
 * Buffers belong to the client and go with it.
 *
 * v2 (IOServiceOpen type 0x4147 or 2): the NativeAdreno ABI v1 (SweetGPUABI.h) that Turnip's darwin
 * backend speaks (work/turnip, tu_knl_darwin.cc): struct methods, either selector = method or tunnelled
 * as {'NTNL', method, payload} through any selector. The client picks GPU addresses inside its own
 * 4 GB window; buffers are write-combined for the CPU (pageable IOBufferMemoryDescriptors with the WC
 * cache mode: their own VM object, so every alias of the pages agrees), non-cacheable for the GPU;
 * imports pin the client's own pages (IOSurfaces), whose CPU caches the client maintains itself
 * (EL0 dc civac: SCTLR_EL1.UCI is set). Submits take up to 16 IBs (msm's a6xx_submit wrapping).
 */
#if defined(ARM64_BOARD_CONFIG_SWEET)
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMultiMemoryDescriptor.h>
#include <pexpert/pexpert.h>
#include "SweetSurface.h"
#include "SweetGPUABI.h"
#include "SweetTrace.h"     /* 0994 */
#define SWEET_V2_SUBMIT_FLAGS   (NativeAdrenoAbiSubmitWritesDisplay | NativeAdrenoAbiSubmitSurfaceMask | \
                                 NativeAdrenoAbiSubmitBoListFlag | NativeAdrenoAbiSubmitKernelCoherent)  /* 1104; 1105: + surface id; 1258: + BO list; 1314 */
#define SWEET_V2_HOLD_MAX       128     /* 1258: surfaces held per submission (more: counted, not held) */
#define SWEET_V2_IB_HW  128     /* 1038: = A6_SUBMIT_MAX_HW (bsd/dev/sweet_a6xx.h) */

extern "C" {
void proc_selfname(char *buf, int size);
int proc_selfpid(void);
bool sweet_gpu_ready(void);
void sweet_swaptrace(char ev, uint32_t arg);    /* 0987 */
int sweet_gpu_map_user(uint64_t *iova_out, const uint64_t *pages, uint32_t npages, uint32_t page_size);
void sweet_gpu_unmap_user(uint64_t iova, uint64_t len);
int sweet_gpu_submit_user(uint64_t ib_iova, uint32_t dwords, uint32_t timeout_ms, uint32_t *fence_out);
uint32_t sweet_gpu_submit_user_async(uint64_t ib_iova, uint32_t dwords);
int sweet_gpu_wait_fence(uint32_t fence, uint32_t timeout_ms);
void flush_dcache64(addr64_t addr, unsigned count, int phys);
int sweet_gpu_window_alloc(uint64_t *base, uint64_t *size);
void sweet_gpu_window_free(uint64_t base);
int sweet_gpu_map_at(uint64_t iova, const uint64_t *pages, uint32_t npages);
void sweet_gpu_unmap_at(uint64_t iova, uint64_t len);
uint32_t sweet_gpu_submit_v2(const uint64_t *iova, const uint32_t *dwords, unsigned n, uint32_t flags, bool *busy);  /* 1104: flags */
void sweet_scan_wait_surfaces(const uint32_t *ids, const uint8_t *writes, uint32_t n);
unsigned sweet_gpu_ibmax(void);         /* 1038: kern.sweet_gpu_ibmax */
int sweet_gpu_wait_fence_ns(uint32_t fence, uint64_t timeout_ns);
bool sweet_gpu_lost(uint64_t *epoch, uint32_t last_fence);
bool sweet_gpu_lost_spare(uint64_t *epoch, uint32_t last_fence, int self_pid, uint32_t *spared);
uint64_t sweet_gpu_recoveries(void);
uint64_t sweet_gpu_timestamp(void);
int sweet_gpu_pool_alloc(uint64_t bytes, uint64_t *pa);
int sweet_gpu_pool_alloc_owned(uint64_t bytes, uint64_t *pa, int owner, int *zeroed);
int sweet_gpu_pool_alloc_owned_quiet(uint64_t bytes, uint64_t *pa, int owner, int *zeroed, bool quiet);
int sweet_gpu_pool_alloc_sg(uint64_t bytes, uint64_t *pas, uint64_t *lens, uint32_t max_segs, uint32_t *nseg_out, int owner, int *zeroed);
void sweet_gpu_pool_free_sg(const uint64_t *pas, const uint64_t *lens, uint32_t nseg);   /* 1315 */
uint64_t sweet_gpu_pool_avail(void);
void sweet_gpu_pool_free(uint64_t pa, uint64_t bytes);
uint64_t sweet_gpu_pool_largest(void);                                  /* 1097 */
void sweet_gpu_pool_limits(uint32_t *cap_mb, uint32_t *reserve_mb);     /* 1097: kern.sweet_gpu_cap_mb / _reserve_mb */
void sweet_gpu_pool_dump(const char *why);                              /* 1097 */
void sweet_mtl_clients_log(void);                                       /* 1097: below */
uint64_t sweet_mtl_reuse_drain_all(void);                               /* 1097: below */
int sweet_mtl_publish(int which);                                       /* 1098: below */
void sweet_accel_gpustats(int on, uint32_t dev, uint32_t ren, uint32_t til, uint64_t inuse, uint64_t alloc,
    uint64_t rec);                                                      /* 1159: below */
extern uint32_t sweet_mtl_drainall;                                     /* 1097: kern.sweet_gpu_pool_drainall (sweet_gpu.c) */
}

#define SWEET_V2_OPEN_TYPE      0x4147  /* the darwin backend's default ('AG', as the AGX plugin's) */
#define SWEET_V2_OPEN_DIRECT    2
#define SWEET_V2_TUNNEL         0x4e544e4cu     /* 'NTNL' */
#define SWEET_V2_MAX_BOS        65536
#define SWEET_V2_PAGEBUF        1024            /* 4K pages per sweet_gpu_map_at call */

/* One v2 buffer object (slot + 1 = handle = CPU-map token) */
#define SWEET_V2_SG_MAX         64              /* GPU-16: max physical chunks per SG pool BO */

/* One v2 buffer object (slot + 1 = handle = CPU-map token) */
struct SweetV2BO {
	IOMemoryDescriptor *md;         /* NULL: free slot */
	uint64_t bytes;                 /* 4K multiple, as asked */
	uint64_t iova;                  /* GPU address while mapped, else 0 */
	uint64_t pool_pa;               /* allocated (contiguous): its memory in the GPU pool */
	IOAddressRange *sg_ranges;      /* GPU-16: non-NULL when allocated via SG (sg_count chunks) */
	uint32_t sg_count;              /* GPU-16: 0 = contiguous pool_pa, >0 = sg_ranges[sg_count] */
	bool imported;                  /* the client's own pages (no CPU-map token) */
	bool evicted;                   /* GPU-23: imported volatile IOSurface emptied while handle live */
	bool surfChecked;               /* 1258: looked up among the IOSurfaces (kern.sweet_surf_inuse != 0) */
	uint32_t surfId;                /* 1258: the IOSurface whose byte 0 the import starts at (0: none) ... */
	uint64_t surfPA;                /* ... and that byte's physical address (ids are reused: checked at each hold) */
};

class IOAcceleratorES : public IOService {
	OSDeclareDefaultStructors(IOAcceleratorES);
};

OSDefineMetaClassAndStructors(IOAcceleratorES, IOService);

class SweetAccelerator : public IOAcceleratorES {
	OSDeclareDefaultStructors(SweetAccelerator);

public:
	IOService *probe(IOService *provider, SInt32 *score) APPLE_KEXT_OVERRIDE;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(SweetAccelerator, IOAcceleratorES);

static SweetAccelerator *sweet_mtl_service;     /* 1098: the published service (kern.sweet_mtl), never released */
static uint32_t sweet_mtl_which = 1;
static const char *sweet_mtl_plugin_name(uint32_t which);
static const char *sweet_mtl_class_name(uint32_t which);

IOService *
SweetAccelerator::probe(IOService *provider, SInt32 *score)
{
	uint32_t on = 0;
	PE_parse_boot_argn("sweetmtl", &on, sizeof(on));
	return on ? IOService::probe(provider, score) : NULL;
}

bool
SweetAccelerator::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	/*
	 * sweetmtl=1: SweetMetal (host-made templates, phone/metal); sweetmtl=2: SweetMetal2 (metal2vulkan + Turnip, phone/metal2);
	 * 1098: sweetmtl=3: HakiosMetal (hakios-metal, phone/hmetal: /System/Library/Extensions/HakiosMetal.bundle, class
	 * HakiosMetalDevice). kern.sweet_mtl changes the published names at run time (processes that create their Metal
	 * device afterwards). Default unchanged (boot-arg).
	 */
	uint32_t which = 1;
	PE_parse_boot_argn("sweetmtl", &which, sizeof(which));
	setProperty("model", "Adreno 620");	/* redfin (0904) */
	setProperty(kIOUserClientClassKey, "SweetAcceleratorUserClient");
	sweet_mtl_service = this;
	sweet_mtl_publish((int)which);
	registerService();
	IOLog("SWEET MTL: IOAcceleratorES published (MetalPluginName %s)\n", sweet_mtl_plugin_name(sweet_mtl_which));
	return true;
}

/* 1098: the plug-in names for sweetmtl / kern.sweet_mtl 1..3 */
static const char *
sweet_mtl_plugin_name(uint32_t which)
{
	return which == 3 ? "HakiosMetal" : which == 2 ? "SweetMetal2" : "SweetMetal";
}

static const char *
sweet_mtl_class_name(uint32_t which)
{
	return which == 3 ? "HakiosMetalDevice" : which == 2 ? "SweetMTL2Device" : "SweetMTLDevice";
}

/* kern.sweet_mtl (bsd/dev/sweet_gpu.c): -1 = read only; 1..3 = publish those names. The current value, or -1 on a bad one. */
int
sweet_mtl_publish(int which)
{
	if (which < 0) {
		return (int)sweet_mtl_which;
	}
	if (which < 1 || which > 3 || sweet_mtl_service == NULL) {
		return -1;
	}
	sweet_mtl_which = (uint32_t)which;
	const char *plugin = sweet_mtl_plugin_name(sweet_mtl_which);
	sweet_mtl_service->setProperty("MetalPluginName", plugin);
	sweet_mtl_service->setProperty("MetalPluginClassName", sweet_mtl_class_name(sweet_mtl_which));
	sweet_mtl_service->setProperty("IOGLBundleName", plugin);
	return which;
}

/* ---- user client ---- */

#define SWEET_MTL_MAX_BUFFERS   4096

class SweetAcceleratorUserClient : public IOUserClient {
	OSDeclareDefaultStructors(SweetAcceleratorUserClient);

	task_t   fTask;
	IOLock  *fLock;
	OSArray *fMem;          /* index + 1 = handle; IOMemoryDescriptor, or kOSBooleanFalse once freed */
	OSArray *fMaps;         /* same index: the kernel IOMemoryMap, for cache maintenance */
	uint64_t *fVA;          /* same index: GPU VA and length (0 once freed) */
	uint64_t *fLen;
	uint32_t fLastFence;    /* of this client's last submit: waited for before its memory is unmapped */

	/* v2 */
	bool fV2;
	uint64_t fWinBase, fWinSize;    /* this connection's GPU addresses */
	SweetV2BO *fBO;
	uint32_t fBOCap;
	uint64_t *fPageBuf;
	uint64_t fEpoch, fFaults;       /* GPU resets seen; those that lost this client's work */
	uint64_t fPoolBytes, fPoolPeak; /* GPU pool memory this client holds */
	uint64_t fImportBytes;          /* GPU-36: wired bytes pinned via BoImport */
	uint32_t fAllocs, fFrees, fImports, fImportFrees;	/* 0154: census for the holds line */
	uint32_t fV2Errors;                     /* 0928: refused v2 calls (the first 40 logged) */
	uint32_t fSpared, fImportRetries;       /* 0941: resets not reported (another's job), imports pinned on a retry */
	int fPid;
	char fName[32];
	bool fSystem;                   /* backboardd / SpringBoard: no pool cap, and the reserve is theirs */
	bool fCapLogged;
	uint32_t fRefused;              /* 1097: v2 allocations refused (cap, reserve or no pool block) */
	bool v2PoolAllowed(uint64_t len);
	friend void sweet_mtl_clients_log(void);
	friend uint64_t sweet_mtl_reuse_drain_all(void);
	friend uint32_t sweet_mtl_evict_surface(uint32_t surf_id, uint64_t surf_pa);

	int addMemory(IOMemoryDescriptor *md, uint64_t *handle, uint64_t *va);
	IOReturn v2Method(uint32_t method, const void *in, uint32_t inSize, void *out, uint32_t *outSize);
	SweetV2BO *v2Find(uint64_t handle);
	IOReturn v2NewSlot(IOMemoryDescriptor *md, uint64_t bytes, bool imported, uint64_t *handle);
	void v2Release(SweetV2BO *bo);
	bool v2BoSurface(SweetV2BO *bo);         /* 1258 */
	uint32_t v2CollectSurfaces(const NativeAdrenoAbiSubmitBo *list, uint32_t count, bool listed, uint32_t *ids,
	    uint64_t *pas, uint8_t *writes);     /* 1258 */
	/* 0156: freed pool buffers >= 1 MB kept for this client's next allocation of the same size (no new pool
	 * range, no 10 MB bzero per CoreAnimation intermediate); never shared across clients */
	struct { IOMemoryDescriptor *md; uint64_t pa, len; uint32_t seq; } fReuse[16];
	uint64_t fReuseBytes;
	uint32_t fReuseHits;
	uint32_t fReuseSeq;
	uint32_t fSgAllocs;
	void v2ReuseDrain(void);

public:
	bool initWithTask(task_t owningTask, void *securityID, UInt32 type) APPLE_KEXT_OVERRIDE;
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
	IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(SweetAcceleratorUserClient, IOUserClient);
extern "C" void sweet_surface_gpu_kick(void);   /* 1258: SweetSurface.cpp */

/*
 * redfin 1097: the open v2 clients (at most one per GPU window), for the pool dump (kern.sweet_gpu_pool_dump: who holds
 * what) and for taking every client's reuse cache back (0156 keeps up to 64 MB of freed >= 1 MB buffers per client,
 * counted as used by the pool) when an allocation finds no block. Lock order: sweet_mtl_reg_lock, then a client's fLock.
 */
#define SWEET_MTL_REG_MAX       64
static SweetAcceleratorUserClient *sweet_mtl_reg[SWEET_MTL_REG_MAX];
static IOLock *sweet_mtl_reg_lock;

static bool
sweet_mtl_reg_ready(void)
{
	if (sweet_mtl_reg_lock == NULL) {
		IOLock *lock = IOLockAlloc();
		if (lock != NULL && !OSCompareAndSwapPtr(NULL, lock, (void * volatile *)&sweet_mtl_reg_lock)) {
			IOLockFree(lock);
		}
	}
	return sweet_mtl_reg_lock != NULL;
}

static void
sweet_mtl_registry_add(SweetAcceleratorUserClient *c)
{
	if (!sweet_mtl_reg_ready()) {
		return;
	}
	IOLockLock(sweet_mtl_reg_lock);
	for (unsigned i = 0; i < SWEET_MTL_REG_MAX; i++) {
		if (sweet_mtl_reg[i] == NULL) {
			sweet_mtl_reg[i] = c;
			break;
		}
	}
	IOLockUnlock(sweet_mtl_reg_lock);
}

static void
sweet_mtl_registry_remove(SweetAcceleratorUserClient *c)
{
	if (sweet_mtl_reg_lock == NULL) {
		return;
	}
	IOLockLock(sweet_mtl_reg_lock);
	for (unsigned i = 0; i < SWEET_MTL_REG_MAX; i++) {
		if (sweet_mtl_reg[i] == c) {
			sweet_mtl_reg[i] = NULL;
		}
	}
	IOLockUnlock(sweet_mtl_reg_lock);
}

/* One klog line per open v2 client (the end of sweet_gpu_pool_dump). Counters read without the client's lock. */
void
sweet_mtl_clients_log(void)
{
	uint32_t cap, reserve, n = 0;
	sweet_gpu_pool_limits(&cap, &reserve);
	if (sweet_mtl_reg_lock == NULL) {
		IOLog("SWEET MTL: pool clients: none yet (cap %u MB, reserve %u MB)\n", cap, reserve);
		return;
	}
	IOLockLock(sweet_mtl_reg_lock);
	for (unsigned i = 0; i < SWEET_MTL_REG_MAX; i++) {
		SweetAcceleratorUserClient *c = sweet_mtl_reg[i];
		if (c == NULL) {
			continue;
		}
		n++;
		IOLog("SWEET MTL: pool client %s[%d]%s: holds %llu MB (peak %llu), reuse cache %llu MB, allocs %u frees %u imports %u/%u, refused %u\n",
		    c->fName, c->fPid, c->fSystem ? " (system)" : "", c->fPoolBytes >> 20, c->fPoolPeak >> 20, c->fReuseBytes >> 20,
		    c->fAllocs, c->fFrees, c->fImports, c->fImportFrees, c->fRefused);
	}
	IOLockUnlock(sweet_mtl_reg_lock);
	IOLog("SWEET MTL: pool clients: %u open; cap %u MB per client%s, reserve %u MB\n", n, cap, cap == 0 ? " (none)" : "", reserve);
}

/* Every client's reuse cache back to the pool: the bytes given back. Callers hold no client lock. */
uint64_t
sweet_mtl_reuse_drain_all(void)
{
	uint64_t got = 0;
	if (sweet_mtl_reg_lock == NULL) {
		return 0;
	}
	IOLockLock(sweet_mtl_reg_lock);
	for (unsigned i = 0; i < SWEET_MTL_REG_MAX; i++) {
		SweetAcceleratorUserClient *c = sweet_mtl_reg[i];
		if (c == NULL || c->fLock == NULL) {
			continue;
		}
		IOLockLock(c->fLock);
		got += c->fReuseBytes;
		c->v2ReuseDrain();
		IOLockUnlock(c->fLock);
	}
	IOLockUnlock(sweet_mtl_reg_lock);
	return got;
}

/* GPU-23: unmap and unwire any GPU BO imports backed by an IOSurface whose volatile backing is being emptied. */
uint32_t
sweet_mtl_evict_surface(uint32_t surf_id, uint64_t surf_pa)
{
	if (surf_id == 0 || sweet_mtl_reg_lock == NULL) {
		return 0;
	}
	uint32_t evicted = 0;
	IOLockLock(sweet_mtl_reg_lock);
	for (unsigned i = 0; i < SWEET_MTL_REG_MAX; i++) {
		SweetAcceleratorUserClient *c = sweet_mtl_reg[i];
		if (c == NULL || c->fLock == NULL) {
			continue;
		}
		IOLockLock(c->fLock);
		for (uint32_t j = 0; j < c->fBOCap; j++) {
			SweetV2BO *bo = &c->fBO[j];
			if (bo->md == NULL || !bo->imported) {
				continue;
			}
			if (!bo->surfChecked && surf_pa != 0) {
				IOByteCount seg = 0;
				uint64_t pa = bo->md->getPhysicalSegment(0, &seg, kIOMemoryMapperNone);
				if (pa == surf_pa) {
					bo->surfPA = pa;
					bo->surfId = surf_id;
					bo->surfChecked = true;
				}
			}
			if ((bo->surfId == surf_id && (surf_pa == 0 || bo->surfPA == surf_pa)) ||
			    (surf_pa != 0 && bo->surfPA == surf_pa)) {
				c->v2Release(bo);
				bo->evicted = true;
				evicted++;
			}
		}
		IOLockUnlock(c->fLock);
	}
	IOLockUnlock(sweet_mtl_reg_lock);
	return evicted;
}

bool
SweetAcceleratorUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type)) {
		return false;
	}
	fTask = owningTask;
	fLock = IOLockAlloc();
	if (fLock == NULL) {
		return false;
	}
	if (type == SWEET_V2_OPEN_TYPE || type == SWEET_V2_OPEN_DIRECT) {
		/* GPU-36: skip 64 KB v1 fVA/fLen + OSArray allocations on v2 clients */
		fBOCap = 256;
		fBO = IONewZero(SweetV2BO, fBOCap);
		fPageBuf = IONew(uint64_t, SWEET_V2_PAGEBUF);
		if (fBO == NULL || fPageBuf == NULL || sweet_gpu_window_alloc(&fWinBase, &fWinSize)) {
			IOLog("SWEET MTL: v2 client: no GPU window\n");
			return false;
		}
		fEpoch = sweet_gpu_recoveries();
		proc_selfname(fName, sizeof(fName));
		fSystem = !strcmp(fName, "backboardd") || !strcmp(fName, "SpringBoard");
		fPid = proc_selfpid();
		fV2 = true;
		sweet_mtl_registry_add(this);   /* 1097 */
	} else {
		fMem = OSArray::withCapacity(64);
		fMaps = OSArray::withCapacity(64);
		fVA = IONew(uint64_t, SWEET_MTL_MAX_BUFFERS);
		fLen = IONew(uint64_t, SWEET_MTL_MAX_BUFFERS);
		if (fMem == NULL || fMaps == NULL || fVA == NULL || fLen == NULL) {
			return false;
		}
	}
	return true;
}

/*
 * The GPU pool is shared by every process (944 MB): one app must not take what the compositor needs. Others
 * hold at most sweetgpucap MB each (default 256) and never take the last sweetgpureserve MB (default 160),
 * which stay for backboardd and SpringBoard. A refused buffer is VK_ERROR_OUT_OF_DEVICE_MEMORY in Turnip.
 */
bool
SweetAcceleratorUserClient::v2PoolAllowed(uint64_t len)
{
	/* 1097: cap and reserve are kern.sweet_gpu_cap_mb / kern.sweet_gpu_reserve_mb (live; boot-args give the start values) */
	uint32_t cap_mb, reserve_mb;
	sweet_gpu_pool_limits(&cap_mb, &reserve_mb);
	if (fSystem) {
		return true;
	}
	const char *why = NULL;
	if (cap_mb != 0 && fPoolBytes + fReuseBytes + len > ((uint64_t)cap_mb << 20)) {
		/* GPU-36: charge fReuseBytes against cap_mb; drain own reuse cache first before refusing */
		if (fReuseBytes != 0 && fPoolBytes + len <= ((uint64_t)cap_mb << 20)) {
			v2ReuseDrain();
		}
	}
	if (cap_mb != 0 && fPoolBytes + fReuseBytes + len > ((uint64_t)cap_mb << 20)) {
		why = "its cap (kern.sweet_gpu_cap_mb)";
	} else if (sweet_gpu_pool_avail() < len + ((uint64_t)reserve_mb << 20)) {
		/* 1097: other clients' reuse caches count as used; give them back before refusing */
		if (sweet_mtl_drainall != 0 && sweet_mtl_reuse_drain_all() != 0 &&
		    sweet_gpu_pool_avail() >= len + ((uint64_t)reserve_mb << 20)) {
			return true;
		}
		why = "the compositor's reserve (kern.sweet_gpu_reserve_mb)";
	}
	if (why != NULL) {
		fRefused++;
		/* GPU-16: first 4, powers of 2 up to 4096, then every 65536th (prevents klog floods) */
		if (!fCapLogged || fRefused <= 4 || (fRefused <= 4096 && (fRefused & (fRefused - 1)) == 0) || (fRefused % 65536) == 0) {
			fCapLogged = true;
			IOLog("SWEET MTL: v2 %s: %llu MB buffer refused #%u (holds %llu MB, %llu MB of the pool free, largest block %llu KB): %s\n",
			    fName, len >> 20, fRefused, fPoolBytes >> 20, sweet_gpu_pool_avail() >> 20, sweet_gpu_pool_largest() >> 10, why);
		}
	}
	return why == NULL;
}

IOReturn
SweetAcceleratorUserClient::clientClose(void)
{
	terminate();
	return kIOReturnSuccess;
}

void
SweetAcceleratorUserClient::free(void)
{
	/*
	 * Submits are asynchronous: a client that exits (or crashes) may leave work queued. Unmapping its
	 * memory under the GPU would fault, or hand the VAs and pages to someone else while the GPU still
	 * writes them: wait for its last fence first.
	 */
	if (fLastFence != 0 && (fV2 ? sweet_gpu_wait_fence_ns(fLastFence, 2000000000ULL) : sweet_gpu_wait_fence(fLastFence, 2000))) {
		IOLog("SWEET MTL: client freed with fence %u still pending\n", fLastFence);
	}
	sweet_surface_gpu_kick();       /* 1258: its jobs have landed (or were reset): their surface holds go now */
	if (fV2) {
		sweet_mtl_registry_remove(this);        /* 1097: before anything it holds goes */
	}
	if (fBO != NULL) {
		IOLog("SWEET MTL: v2 %s closed (GPU pool: %llu MB held, peak %llu MB)\n", fName, fPoolBytes >> 20, fPoolPeak >> 20);
		for (uint32_t i = 0; i < fBOCap; i++) {
			v2Release(&fBO[i]);
		}
		v2ReuseDrain();
		IODelete(fBO, SweetV2BO, fBOCap);
		fBO = NULL;
	}
	if (fPageBuf != NULL) {
		IODelete(fPageBuf, uint64_t, SWEET_V2_PAGEBUF);
		fPageBuf = NULL;
	}
	if (fWinSize != 0) {
		sweet_gpu_window_free(fWinBase);
		fWinSize = 0;
	}
	/* SYS-02: drop kernel IOMemoryMap mappings before md->complete() unwires pages */
	OSSafeReleaseNULL(fMaps);
	if (fMem != NULL) {
		for (unsigned i = 0; i < fMem->getCount(); i++) {
			IOMemoryDescriptor *md = OSDynamicCast(IOMemoryDescriptor, fMem->getObject(i));
			if (md != NULL) {
				sweet_gpu_unmap_user(fVA[i], fLen[i]);
				md->complete();
			}
		}
	}
	if (fVA != NULL) {
		IODelete(fVA, uint64_t, SWEET_MTL_MAX_BUFFERS);
		fVA = NULL;
	}
	if (fLen != NULL) {
		IODelete(fLen, uint64_t, SWEET_MTL_MAX_BUFFERS);
		fLen = NULL;
	}
	OSSafeReleaseNULL(fMem);
	if (fLock != NULL) {
		IOLockFree(fLock);
		fLock = NULL;
	}
	IOUserClient::free();
}

/* Wire md, clean it, map its pages into the GPU, keep it. */
int
SweetAcceleratorUserClient::addMemory(IOMemoryDescriptor *md, uint64_t *handle, uint64_t *va)
{
	static uint64_t pages[8192];
	uint64_t len = md->getLength();
	if (len == 0 || len > sizeof(pages) / sizeof(pages[0]) * PAGE_SIZE || md->prepare() != kIOReturnSuccess) {
		return -1;
	}
	IOLockLock(fLock);
	uint32_t n = 0, slot = 0;
	while (slot < fMem->getCount() && fMem->getObject(slot) != kOSBooleanFalse) {
		slot++;         /* a freed handle, else a new one */
	}
	bool ok = slot < SWEET_MTL_MAX_BUFFERS;
	for (uint64_t off = 0; ok && off < len; off += PAGE_SIZE) {
		IOByteCount seg = 0;
		addr64_t pa = md->getPhysicalSegment(off, &seg, kIOMemoryMapperNone);
		ok = pa != 0 && (pa & PAGE_MASK) == 0;
		pages[n++] = pa;
	}
	/* Clean the CPU's view to memory through a kernel mapping (the GPU does not snoop). */
	IOMemoryMap *km = ok ? md->map() : NULL;
	if (km != NULL) {
		flush_dcache64((addr64_t)km->getVirtualAddress(), (unsigned)len, FALSE);
	}
	if (!ok || km == NULL || sweet_gpu_map_user(va, pages, n, PAGE_SIZE)) {
		IOLockUnlock(fLock);
		OSSafeReleaseNULL(km);
		md->complete();
		return -1;
	}
	if (slot < fMem->getCount()) {
		fMaps->replaceObject(slot, km);
		fMem->replaceObject(slot, md);
	} else {
		fMaps->setObject(km);
		fMem->setObject(md);
	}
	km->release();
	fVA[slot] = *va;
	fLen[slot] = len;
	*handle = slot + 1;
	IOLockUnlock(fLock);
	return 0;
}

IOReturn
SweetAcceleratorUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory)
{
	if (fV2) {
		/* token = slot + 1; write-combined, as the buffer was made (imports keep the client's own mapping) */
		IOLockLock(fLock);
		IOMemoryDescriptor *md = type >= 1 && type <= fBOCap && !fBO[type - 1].imported ? fBO[type - 1].md : NULL;
		if (md != NULL) {
			md->retain();
		}
		IOLockUnlock(fLock);
		if (md == NULL) {
			return kIOReturnBadArgument;
		}
		*options = (*options & ~kIOMapCacheMask) | kIOMapWriteCombineCache;
		*memory = md;
		return kIOReturnSuccess;
	}
	IOLockLock(fLock);
	IOMemoryDescriptor *md = type >= 1 && type <= fMem->getCount() ?
	    OSDynamicCast(IOMemoryDescriptor, fMem->getObject(type - 1)) : NULL;
	if (md != NULL) {
		md->retain();
	}
	IOLockUnlock(fLock);
	if (md == NULL) {
		return kIOReturnBadArgument;
	}
	/*
	 * Default (cacheable) mapping. A write-combined one panicked
	 * "phystokv_range: illegal PA 0xf87e8000" for page 0x1f87e8000: the cache
	 * mode change cleans pages by a 32-bit-truncated physical address. The
	 * GPU does not snoop, so userland cleans what it wrote (sys_dcache_flush)
	 * before a submit and invalidates what it reads after.
	 */
	*options = (*options & ~kIOMapCacheMask) | kIOMapDefaultCache;
	*memory = md;
	return kIOReturnSuccess;
}

IOReturn
SweetAcceleratorUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    __unused IOExternalMethodDispatch *dispatch, __unused OSObject *target, __unused void *reference)
{
	const uint64_t *in = args->scalarInput;
	uint64_t *out = args->scalarOutput;
	uint32_t nin = args->scalarInputCount;

	if (fV2) {
		/* struct methods: tunnelled {'NTNL', method, payload} through any selector, or selector = method */
		const uint32_t *w = (const uint32_t *)args->structureInput;
		uint32_t isz = args->structureInput != NULL ? args->structureInputSize : 0;
		void *o = args->structureOutputDescriptor == NULL ? args->structureOutput : NULL;
		uint32_t osz = o != NULL ? args->structureOutputSize : 0;
		IOReturn r;
		uint32_t m = isz >= 8 && w[0] == SWEET_V2_TUNNEL ? w[1] : selector;      /* 0994 */
		SWEET_TRACE_START(SWT_ACCEL_SEL, m, fPid, 0, 0);
		if (isz >= 8 && w[0] == SWEET_V2_TUNNEL) {
			r = w[1] == 0xffffffffu ? kIOReturnSuccess : v2Method(w[1], w + 2, isz - 8, o, &osz);
		} else {
			r = v2Method(selector, isz ? args->structureInput : NULL, isz, o, &osz);
		}
		SWEET_TRACE_END(SWT_ACCEL_SEL, m, r, fLastFence, 0);
		/* 0928: every refused v2 call, the first 40 of each client (Turnip loses its device over most of them) */
		if (r != kIOReturnSuccess && fV2Errors++ < 40) {
			IOLog("SWEET MTL: v2 %s: method %u refused: 0x%x (#%u)\n", fName,
			    isz >= 8 && w[0] == SWEET_V2_TUNNEL ? w[1] : selector, r, fV2Errors);
		}
		if (o != NULL) {
			args->structureOutputSize = r == kIOReturnSuccess ? osz : 0;
		}
		return r;
	}

	switch (selector) {
	case 0:
		if (args->scalarOutputCount < 3) {
			return kIOReturnBadArgument;
		}
		out[0] = 620;		/* redfin (0904): bsd/dev/sweet_a6xx.h A6_GPU_ID / A6_CHIP_ID */
		out[1] = 0x06020000;
		out[2] = sweet_gpu_ready();
		return kIOReturnSuccess;
	case 1: {
		if (nin < 1 || args->scalarOutputCount < 3 || in[0] == 0 || in[0] > (1ULL << 30)) {
			return kIOReturnBadArgument;
		}
		uint64_t size = round_page_64(in[0]);
		IOBufferMemoryDescriptor *bmd = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
		    kIODirectionInOut | kIOMemoryKernelUserShared, size, PAGE_SIZE);
		if (bmd == NULL) {
			return kIOReturnNoMemory;
		}
		bzero(bmd->getBytesNoCopy(), size);
		uint64_t handle = 0, va = 0;
		int rc = addMemory(bmd, &handle, &va);
		bmd->release();
		if (rc) {
			return kIOReturnNoResources;
		}
		out[0] = handle;
		out[1] = va;
		out[2] = size;
		return kIOReturnSuccess;
	}
	case 2: {
		if (nin < 1) {
			return kIOReturnBadArgument;
		}
		IOLockLock(fLock);
		IOMemoryDescriptor *md = in[0] >= 1 && in[0] <= fMem->getCount() ?
		    OSDynamicCast(IOMemoryDescriptor, fMem->getObject((unsigned)in[0] - 1)) : NULL;
		if (md != NULL) {
			sweet_gpu_unmap_user(fVA[in[0] - 1], fLen[in[0] - 1]);
			fMaps->replaceObject((unsigned)in[0] - 1, kOSBooleanFalse);
			md->complete();
			fMem->replaceObject((unsigned)in[0] - 1, kOSBooleanFalse);
		}
		IOLockUnlock(fLock);
		return md != NULL ? kIOReturnSuccess : kIOReturnBadArgument;
	}
	case 3: {
		if (nin < 1 || args->scalarOutputCount < 3) {
			return kIOReturnBadArgument;
		}
		SweetSurface *s = sweet_surface_copy((uint32_t)in[0]);
		if (s == NULL || s->memory == NULL) {
			OSSafeReleaseNULL(s);
			return kIOReturnNotFound;
		}
		uint64_t handle = 0, va = 0;
		int rc = addMemory(s->memory, &handle, &va);
		out[2] = s->memory->getLength();
		s->release();
		if (rc) {
			return kIOReturnNoResources;
		}
		out[0] = handle;
		out[1] = va;
		return kIOReturnSuccess;
	}
	case 4: {
		if (nin < 3 || args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		uint32_t fence = 0;
		int rc = sweet_gpu_submit_user(in[0], (uint32_t)in[1], (uint32_t)in[2], &fence);
		out[0] = fence;
		return rc ? kIOReturnTimeout : kIOReturnSuccess;
	}
	case 5: {
		if (nin < 3) {
			return kIOReturnBadArgument;
		}
		IOLockLock(fLock);
		IOMemoryMap *km = in[0] >= 1 && in[0] <= fMaps->getCount() ?
		    OSDynamicCast(IOMemoryMap, fMaps->getObject((unsigned)in[0] - 1)) : NULL;
		IOReturn ret = kIOReturnBadArgument;
		if (km != NULL && in[1] < km->getLength() && in[2] <= km->getLength() - in[1]) {
			flush_dcache64((addr64_t)(km->getVirtualAddress() + in[1]), (unsigned)in[2], FALSE);
			ret = kIOReturnSuccess;
		}
		IOLockUnlock(fLock);
		return ret;
	}
	case 6: {
		if (nin < 2 || args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = sweet_gpu_submit_user_async(in[0], (uint32_t)in[1]);
		if (out[0]) {
			fLastFence = (uint32_t)out[0];
		}
		return out[0] ? kIOReturnSuccess : kIOReturnNotReady;
	}
	case 7:
		if (nin < 2) {
			return kIOReturnBadArgument;
		}
		return sweet_gpu_wait_fence((uint32_t)in[0], (uint32_t)in[1]) ? kIOReturnTimeout : kIOReturnSuccess;
	default:
		return kIOReturnUnsupported;
	}
}

/* ---- v2: the NativeAdreno ABI (SweetGPUABI.h) ---- */

SweetV2BO *
SweetAcceleratorUserClient::v2Find(uint64_t handle)
{
	return handle >= 1 && handle <= fBOCap && fBO[handle - 1].md != NULL ? &fBO[handle - 1] : NULL;
}

/* With fLock held: the first free slot (the table doubles when full) */
IOReturn
SweetAcceleratorUserClient::v2NewSlot(IOMemoryDescriptor *md, uint64_t bytes, bool imported, uint64_t *handle)
{
	uint32_t i = 0;
	while (i < fBOCap && (fBO[i].md != NULL || fBO[i].evicted)) {
		i++;
	}
	if (i == fBOCap) {
		if (fBOCap >= SWEET_V2_MAX_BOS) {
			return kIOReturnNoResources;
		}
		SweetV2BO *n = IONewZero(SweetV2BO, fBOCap * 2);
		if (n == NULL) {
			return kIOReturnNoMemory;
		}
		memcpy(n, fBO, sizeof(*n) * fBOCap);
		IODelete(fBO, SweetV2BO, fBOCap);
		fBO = n;
		fBOCap *= 2;
	}
	fBO[i].md = md;
	fBO[i].bytes = bytes;
	fBO[i].iova = 0;
	fBO[i].imported = imported;
	*handle = i + 1;
	return kIOReturnSuccess;
}

/*
 * Pool memory still mapped into some task (a client that freed a buffer before unmapping it, or one
 * that died): its descriptor waits here until IOKit has dropped every mapping (retain count back to
 * ours), then the memory goes back to the pool. Swept on every v2 allocation.
 */
static IOLock *sweet_zombie_lock;
static OSArray *sweet_zombies;          /* OSData {IOMemoryDescriptor *, pa} */

struct sweet_zombie {
	IOMemoryDescriptor *md;
	uint64_t pa;
	IOAddressRange *sg_ranges;
	uint32_t sg_count;
};

static void
sweet_pool_free_backing(uint64_t pa, uint64_t len, IOAddressRange *sg_ranges, uint32_t sg_count)
{
	if (sg_count > 0 && sg_ranges != NULL) {
		uint64_t pas[SWEET_V2_SG_MAX], lens[SWEET_V2_SG_MAX];
		uint32_t n = sg_count > SWEET_V2_SG_MAX ? SWEET_V2_SG_MAX : sg_count;
		for (uint32_t i = 0; i < n; i++) {
			pas[i] = sg_ranges[i].address;
			lens[i] = sg_ranges[i].length;
		}
		sweet_gpu_pool_free_sg(pas, lens, n);
		IODelete(sg_ranges, IOAddressRange, sg_count);
	} else {
		sweet_gpu_pool_free(pa, len);
	}
}

static void
sweet_zombie_sweep(void)
{
	if (sweet_zombie_lock == NULL) {
		return;
	}
	IOLockLock(sweet_zombie_lock);
	for (unsigned i = 0; sweet_zombies != NULL && i < sweet_zombies->getCount();) {
		OSData *d = OSDynamicCast(OSData, sweet_zombies->getObject(i));
		const struct sweet_zombie *z = d != NULL ? (const struct sweet_zombie *)d->getBytesNoCopy() : NULL;
		if (z != NULL && z->md->getRetainCount() <= 1) {
			uint64_t len = z->md->getLength(), pa = z->pa;
			IOAddressRange *sg = z->sg_ranges;
			uint32_t sgc = z->sg_count;
			z->md->release();
			sweet_pool_free_backing(pa, len, sg, sgc);
			sweet_zombies->removeObject(i);
			continue;
		}
		i++;
	}
	IOLockUnlock(sweet_zombie_lock);
}

static void
sweet_pool_release(IOMemoryDescriptor *md, uint64_t pa, IOAddressRange *sg_ranges = NULL, uint32_t sg_count = 0)
{
	if (md->getRetainCount() <= 1) {
		uint64_t len = md->getLength();
		md->release();
		sweet_pool_free_backing(pa, len, sg_ranges, sg_count);
		return;
	}
	if (sweet_zombie_lock == NULL) {
		IOLock *l = IOLockAlloc();
		if (!OSCompareAndSwapPtr(NULL, l, &sweet_zombie_lock)) {
			IOLockFree(l);
		}
	}
	IOLockLock(sweet_zombie_lock);
	if (sweet_zombies == NULL) {
		sweet_zombies = OSArray::withCapacity(16);
	}
	struct sweet_zombie z = { md, pa, sg_ranges, sg_count };
	OSData *d = OSData::withBytes(&z, sizeof(z));
	if (sweet_zombies != NULL && d != NULL) {
		sweet_zombies->setObject(d);
	}
	OSSafeReleaseNULL(d);
	IOLockUnlock(sweet_zombie_lock);
}

/* Unmap from the GPU, unwire, drop (pool memory: once no task maps it any more) */
void
SweetAcceleratorUserClient::v2ReuseDrain(void)
{
	for (unsigned i = 0; i < 16; i++) {
		if (fReuse[i].md != NULL) {
			sweet_pool_release(fReuse[i].md, fReuse[i].pa);
			fReuse[i].md = NULL;
		}
	}
	fReuseBytes = 0;
}

void
SweetAcceleratorUserClient::v2Release(SweetV2BO *bo)
{
	if (bo->md == NULL) {
		return;
	}
	if (bo->iova != 0) {
		sweet_gpu_unmap_at(bo->iova, bo->bytes);
	}
	if (bo->imported) {
		fImportFrees++;
		if (fImportBytes >= bo->bytes) { fImportBytes -= bo->bytes; } else { fImportBytes = 0; }
		bo->md->complete();
		bo->md->release();
	} else {
		fFrees++;
		uint64_t len = bo->md->getLength();
		fPoolBytes -= len;
		unsigned slot = 16;
		/* GPU-16: only cache contiguous BOs <= 32 MB; FIFO-evict oldest entries when > 64 MB so 16 MB buffers still hit cache */
		if (bo->sg_count == 0 && len >= (1u << 20) && len <= (32ULL << 20) && bo->md->getRetainCount() <= 1) {
			while (fReuseBytes + len > (64ULL << 20)) {
				unsigned oldest = 16;
				for (unsigned i = 0; i < 16; i++) {
					if (fReuse[i].md != NULL && (oldest == 16 || (int32_t)(fReuse[i].seq - fReuse[oldest].seq) < 0)) {
						oldest = i;
					}
				}
				if (oldest == 16) {
					break;
				}
				fReuseBytes -= fReuse[oldest].len;
				sweet_pool_release(fReuse[oldest].md, fReuse[oldest].pa);
				fReuse[oldest].md = NULL;
			}
			if (fReuseBytes + len <= (64ULL << 20)) {
				for (unsigned i = 0; i < 16; i++) {
					if (fReuse[i].md == NULL) {
						slot = i;
						break;
					}
				}
				if (slot == 16) {
					unsigned oldest = 0;
					for (unsigned i = 1; i < 16; i++) {
						if ((int32_t)(fReuse[i].seq - fReuse[oldest].seq) < 0) {
							oldest = i;
						}
					}
					fReuseBytes -= fReuse[oldest].len;
					sweet_pool_release(fReuse[oldest].md, fReuse[oldest].pa);
					fReuse[oldest].md = NULL;
					slot = oldest;
				}
			}
		}
		if (slot < 16) {
			fReuse[slot].md = bo->md;
			fReuse[slot].pa = bo->pool_pa;
			fReuse[slot].len = len;
			fReuse[slot].seq = ++fReuseSeq;
			fReuseBytes += len;
		} else {
			sweet_pool_release(bo->md, bo->pool_pa, bo->sg_ranges, bo->sg_count);
		}
	}
	bzero(bo, sizeof(*bo));
}

/* 1258: the IOSurface an imported, GPU-mapped BO is (matched once per import by its first byte's address) */
bool
SweetAcceleratorUserClient::v2BoSurface(SweetV2BO *bo)
{
	if (bo == NULL || bo->md == NULL || !bo->imported || bo->iova == 0) {
		return false;
	}
	if (!bo->surfChecked) {
		bo->surfChecked = true;
		IOByteCount seg = 0;
		bo->surfPA = bo->md->getPhysicalSegment(0, &seg, kIOMemoryMapperNone);
		bo->surfId = sweet_surface_find_pa(bo->surfPA);
		sweet_surface_import_stat(bo->surfId != 0);
	}
	return bo->surfId != 0;
}

/*
 * 1258 (kern.sweet_surf_inuse != 0): the IOSurfaces a submission's job uses, to hold (IOSurfaceIsInUse true) until its
 * fence lands. listed (NativeAdrenoAbiSubmitBoListFlag): exactly the surfaces behind the BOs the submission names (a
 * write flag each); else (userland that does not name them) every surface this client has imported and mapped (an
 * over-estimate: an import of a surface it no longer draws is held too). At most SWEET_V2_HOLD_MAX; returns the count.
 */
uint32_t
SweetAcceleratorUserClient::v2CollectSurfaces(const NativeAdrenoAbiSubmitBo *list, uint32_t count, bool listed,
    uint32_t *ids, uint64_t *pas, uint8_t *writes)
{
	uint32_t n = 0;
	bool overflow = false;
	IOLockLock(fLock);
	uint32_t total = listed ? count : fBOCap;
	for (uint32_t i = 0; i < total; i++) {
		SweetV2BO *bo = listed ? v2Find(list[i].handle) : &fBO[i];
		if (!v2BoSurface(bo)) {
			continue;
		}
		uint8_t w = listed ? (list[i].flags & NativeAdrenoAbiSubmitBoWrite) != 0 : 0;
		uint32_t k = 0;
		while (k < n && ids[k] != bo->surfId) {
			k++;        /* the same surface named twice (two imports): once, written if either writes */
		}
		if (k < n) {
			writes[k] |= w;
			continue;
		}
		if (n == SWEET_V2_HOLD_MAX) {
			overflow = true;
			break;
		}
		ids[n] = bo->surfId;
		pas[n] = bo->surfPA;
		writes[n++] = w;
	}
	IOLockUnlock(fLock);
	sweet_surface_submit_stat(listed, listed ? count : 0, n, overflow);
	return n;
}

IOReturn
SweetAcceleratorUserClient::v2Method(uint32_t method, const void *in, uint32_t inSize, void *out, uint32_t *outSize)
{
	static uint32_t logged;
/* 0153: a v2 error back to a client (Turnip turns most into device lost): logged with the client, the first
 * 20 per client, then every 1000th */
#define v2_err_log(what, why) do { \
		static uint32_t v2_errs_##__LINE__; \
		uint32_t e_ = ++v2_errs_##__LINE__; \
		if (e_ <= 20 || e_ % 1000 == 0) \
			IOLog("SWEET MTL: v2 %s: %s %s (#%u)\n", fName, what, why, e_); \
	} while (0)
#define V2_IN(T)        if (in == NULL || inSize != sizeof(T)) return kIOReturnBadArgument; const T *rq = (const T *)in
#define V2_OUT(T)       if (out == NULL || *outSize < sizeof(T)) return kIOReturnBadArgument; T *rp = (T *)out; \
	                bzero(rp, sizeof(T)); *outSize = sizeof(T)
	if (!(logged & (1u << (method & 31)))) {
		logged |= 1u << (method & 31);
		IOLog("SWEET MTL: v2 method %u first used (in %u)\n", method, inSize);
	}
	switch (method) {
	case NativeAdrenoMethodQuery: {
		V2_OUT(NativeAdrenoAbiParams);
		rp->abi_version = NativeAdrenoAbiVersion;
		rp->input_bits = 39;
		rp->output_bits = 36;
		rp->flags = NativeAdrenoParamsHostImport;
		rp->max_bo_bytes = 1ULL << NativeAdrenoAbiMaxBoBytesShift;
		return kIOReturnSuccess;
	}
	case NativeAdrenoMethodGetDeviceInfo: {
		V2_OUT(NativeAdrenoAbiDeviceInfo);
		/* what bsd/dev/sweet_a6xx.c's hw_init programs: GMEM 1 MB at 0x100000, UBWC 3 (hbb 15, lvl 2+3 swizzle) */
		/* sunfish A618 (0145): chip id, 512 KB GMEM, highest bank bit 14, UBWC 2 (DT qcom,ubwc-mode) */
		/*
		 * redfin A620 (0904): chip id 0x06020000 (Mesa FD620), 512 KB GMEM at 0x100000, highest bank bit 14,
		 * UBWC 3 (DT qcom,ubwc-mode = 3: sweet_a6xx.c programs AMSBC), level 2+3 swizzle as on flame.
		 */
		rp->chip_id = 0x06020000;
		rp->gmem_bytes = 0x80000;
		rp->gmem_base = 0x100000;
		rp->uche_trap_base = 0x1fffffffff000ULL;
		rp->va_start = fWinBase;
		rp->va_size = fWinSize;
		rp->highest_bank_bit = 14;
		rp->ubwc_swizzle = 0x6;
		rp->macrotile_mode = 0;
		rp->ubwc_version = 3;
		rp->flags = NativeAdrenoDeviceClientIova;
		return kIOReturnSuccess;
	}
	case NativeAdrenoMethodBoAlloc: {
		V2_IN(NativeAdrenoAbiBoAlloc);
		V2_OUT(NativeAdrenoAbiBoAllocReply);
		if (rq->bytes == 0 || (rq->bytes & 4095) || rq->bytes > (1ULL << NativeAdrenoAbiMaxBoBytesShift) ||
		    rq->align_log2 < 12 || rq->align_log2 > 24 || rq->contiguous > 1) {
			return kIOReturnBadArgument;
		}
		/* memory XNU does not manage (sweet_gpu.c: no cacheable alias), zeroed through a WC kernel view */
		sweet_zombie_sweep();
		uint64_t len = round_page_64(rq->bytes), pa = 0;
		if (!v2PoolAllowed(len)) {
			return kIOReturnNoMemory;
		}
		IOMemoryDescriptor *md = NULL;
		IOLockLock(fLock);
		for (unsigned i = 0; len >= (1u << 20) && i < 16; i++) {
			if (fReuse[i].md != NULL && fReuse[i].len == len) {
				md = fReuse[i].md;
				pa = fReuse[i].pa;
				fReuse[i].md = NULL;
				fReuseBytes -= len;
				fReuseHits++;
				break;
			}
		}
		IOLockUnlock(fLock);
		IOAddressRange *sg_ranges = NULL;
		uint32_t sg_count = 0;
		if (md == NULL) {
			int zeroed = 0;         /* 1315: the buddy pool zeroed it (or it holds only this process's old bytes) */
			bool allow_sg = (rq->contiguous == 0);
			if (sweet_gpu_pool_alloc_owned_quiet(len, &pa, fPid, &zeroed, true)) {
				IOLockLock(fLock);
				v2ReuseDrain();		/* give the cache back and try once more */
				IOLockUnlock(fLock);
				if (sweet_gpu_pool_alloc_owned_quiet(len, &pa, fPid, &zeroed, true)) {
					/* 1097: then every other client's cache (kern.sweet_gpu_pool_drainall), once more */
					uint64_t back = sweet_mtl_drainall != 0 ? sweet_mtl_reuse_drain_all() : 0;
					if (back == 0 || sweet_gpu_pool_alloc_owned_quiet(len, &pa, fPid, &zeroed, allow_sg)) {
						/* GPU-16: fall back to non-contiguous scatter-gather chunks mapped via SMMU + IOAddressRange */
						uint64_t pas[SWEET_V2_SG_MAX], lens[SWEET_V2_SG_MAX];
						uint32_t nseg = 0;
						if (!allow_sg || sweet_gpu_pool_alloc_sg(len, pas, lens, SWEET_V2_SG_MAX, &nseg, fPid, &zeroed) != 0 || nseg == 0) {
							if (allow_sg && back == 0) {
								/* already logged by sweet_gpu_pool_alloc_sg */
							}
							fRefused++;
							if (fRefused <= 4 || (fRefused <= 4096 && (fRefused & (fRefused - 1)) == 0) || (fRefused % 65536) == 0) {
								IOLog("SWEET MTL: v2 %s: no pool block of %llu bytes #%u (holds %llu MB, %llu MB of the pool free, "
								    "largest block %llu KB, %llu MB of caches given back)\n", fName, len, fRefused, fPoolBytes >> 20,
								    sweet_gpu_pool_avail() >> 20, sweet_gpu_pool_largest() >> 10, back >> 20);
							}
							return kIOReturnNoMemory;
						}
						if (nseg == 1) {
							pa = pas[0];
						} else {
							sg_ranges = IONew(IOAddressRange, nseg);
							if (sg_ranges == NULL) {
								sweet_gpu_pool_free_sg(pas, lens, nseg);
								return kIOReturnNoMemory;
							}
							for (uint32_t i = 0; i < nseg; i++) {
								sg_ranges[i].address = pas[i];
								sg_ranges[i].length = lens[i];
							}
							sg_count = nseg;
							fSgAllocs++;
							if (fSgAllocs <= 8 || (fSgAllocs & 63) == 0) {
								IOLog("SWEET MTL: v2 %s: SG alloc %llu KB in %u chunks #%u (%llu MB free)\n",
								    fName, len >> 10, nseg, fSgAllocs, sweet_gpu_pool_avail() >> 20);
							}
						}
					}
				}
			}
			if (sg_count > 0) {
				/*
				 * GPU-16: wrap each contiguous physical chunk in its own withPhysicalAddress
				 * descriptor inside an IOMultiMemoryDescriptor so every chunk keeps
				 * pagerContig=true and maps with VM_WIMG_WCOMB (Normal-NC, safe for dc zva)
				 * instead of non-contiguous device-pager Device-nGnRE.
				 */
				IOMemoryDescriptor *subs[SWEET_V2_SG_MAX];
				uint32_t built = 0;
				for (uint32_t i = 0; i < sg_count; i++) {
					subs[i] = IOMemoryDescriptor::withPhysicalAddress(sg_ranges[i].address, sg_ranges[i].length, kIODirectionInOut);
					if (subs[i] == NULL) {
						break;
					}
					built++;
				}
				if (built == sg_count) {
					md = IOMultiMemoryDescriptor::withDescriptors(subs, sg_count, kIODirectionInOut, false);
				}
				for (uint32_t i = 0; i < built; i++) {
					subs[i]->release();
				}
			} else {
				md = IOMemoryDescriptor::withPhysicalAddress(pa, len, kIODirectionInOut);
			}
			IOMemoryMap *km = md != NULL && !zeroed ? md->map(kIOMapWriteCombineCache) : NULL;
			if (md == NULL || (km == NULL && !zeroed)) {
				OSSafeReleaseNULL(md);
				sweet_pool_free_backing(pa, len, sg_ranges, sg_count);
				return kIOReturnNoMemory;
			}
			if (km != NULL) {
				bzero((void *)km->getVirtualAddress(), len);
				__asm__ volatile ("dsb sy" ::: "memory");
				km->release();
			}
		}
		IOLockLock(fLock);
		uint64_t h = 0;
		IOReturn r = v2NewSlot(md, rq->bytes, false, &h);
		if (r == kIOReturnSuccess) {
			fBO[h - 1].pool_pa = pa;
			fBO[h - 1].sg_ranges = sg_ranges;
			fBO[h - 1].sg_count = sg_count;
			fPoolBytes += len;
			if (fPoolBytes > fPoolPeak) {
				fPoolPeak = fPoolBytes;
			}
			fAllocs++;
			if ((fPoolBytes >> 25) != ((fPoolBytes - len) >> 25) || fAllocs % 500 == 0) {
				/* 0154: live pool buffers by size: <256K, <1M, <8M, 8M, >8M (count/MB) */
				uint32_t n[5] = { 0 };
				uint64_t mb[5] = { 0 };
				for (uint32_t i = 0; i < fBOCap; i++) {
					if (fBO[i].md == NULL || fBO[i].imported) {
						continue;
					}
					uint64_t b = fBO[i].md->getLength();
					unsigned k = b < (256u << 10) ? 0 : b < (1u << 20) ? 1 : b < (8u << 20) ? 2 : b == (8u << 20) ? 3 : 4;
					n[k]++;
					mb[k] += b;
				}
				IOLog("SWEET MTL: v2 %s holds %llu MB of GPU pool (%llu MB buffer); allocs %u frees %u imports %u/%u; "
				    "live <256K %u/%lluM <1M %u/%lluM <8M %u/%lluM 8M %u/%lluM >8M %u/%lluM; reuse %u hits %lluM kept\n", fName, fPoolBytes >> 20,
				    len >> 20, fAllocs, fFrees, fImports, fImportFrees, n[0], mb[0] >> 20, n[1], mb[1] >> 20, n[2], mb[2] >> 20,
				    n[3], mb[3] >> 20, n[4], mb[4] >> 20, fReuseHits, fReuseBytes >> 20);
			}
		}
		IOLockUnlock(fLock);
		if (r != kIOReturnSuccess) {
			md->release();
			sweet_pool_free_backing(pa, len, sg_ranges, sg_count);
			return r;
		}
		rp->handle = h;
		return kIOReturnSuccess;
	}
	case NativeAdrenoMethodBoImport: {
		V2_IN(NativeAdrenoAbiBoImport);
		V2_OUT(NativeAdrenoAbiBoAllocReply);
		if (rq->address == 0 || ((rq->address | rq->bytes) & 4095) || rq->bytes == 0 ||
		    rq->bytes > (1ULL << NativeAdrenoAbiMaxBoBytesShift)) {
			return kIOReturnBadArgument;
		}
		if (!fSystem && fImportBytes + rq->bytes > (512ULL << 20)) {
			v2_err_log("import", "client wired-import cap (512 MB) reached");
			return kIOReturnNoMemory;
		}
		/*
		 * 0941: the render server's imports (CA's surfaces, the camera's pictures) are tried again, up to 4 times
		 * 2-8 ms apart, before they are refused: a pin that fails while the pages are busy (being faulted in,
		 * wired by another import) succeeds a moment later, and a refused import of backboardd's is a missing
		 * layer. The prepare() results are logged with the refusal.
		 */
		IOMemoryDescriptor *md = NULL;
		IOReturn pin_rw = kIOReturnSuccess, pin_ro = kIOReturnSuccess;
		for (uint32_t attempt = 0; md == NULL && attempt < (fSystem ? 4u : 1u); attempt++) {
			if (attempt) {
				IOSleep(2u << attempt);
			}
			md = IOMemoryDescriptor::withAddressRange(rq->address, rq->bytes, kIODirectionInOut, fTask);
			if (md != NULL && (pin_rw = md->prepare()) != kIOReturnSuccess) {
				md->release();  /* read-only pages: pinned for reading */
				md = IOMemoryDescriptor::withAddressRange(rq->address, rq->bytes, kIODirectionOut, fTask);
				if (md != NULL && (pin_ro = md->prepare()) != kIOReturnSuccess) {
					md->release();
					md = NULL;
				}
			}
			if (md != NULL && attempt) {
				fImportRetries++;
				IOLog("SWEET MTL: v2 %s: import of %llu KB pinned on try %u (%u so far)\n", fName, rq->bytes >> 10,
				    attempt + 1, fImportRetries);
			}
		}
		if (md == NULL) {
			v2_err_log("import", "the pages could not be pinned");
			IOLog("SWEET MTL: v2 %s: import of %llu KB at 0x%llx refused (live imports %u, pin 0x%x/0x%x)\n", fName,
			    rq->bytes >> 10, rq->address, fImports - fImportFrees, pin_rw, pin_ro);
			return kIOReturnBadArgument;
		}
		IOLockLock(fLock);
		uint64_t h = 0;
		IOReturn r = v2NewSlot(md, rq->bytes, true, &h);
		if (r == kIOReturnSuccess) {
			fImports++;
			fImportBytes += rq->bytes;
		}
		IOLockUnlock(fLock);
		if (r != kIOReturnSuccess) {
			md->complete();
			md->release();
			return r;
		}
		rp->handle = h;
		return kIOReturnSuccess;
	}
	case NativeAdrenoMethodBoMap: {
		V2_IN(NativeAdrenoAbiBoMap);
		const uint32_t outCap = (out != NULL && outSize != NULL) ? *outSize : 0;     /* 1314: room for the reply2 */
		V2_OUT(NativeAdrenoAbiBoMapReply);
		if (!(rq->permissions & 1) || (rq->permissions & ~3u) || (rq->iova & 4095) || rq->reserved) {
			return kIOReturnBadArgument;
		}
		IOLockLock(fLock);
		SweetV2BO *bo = v2Find(rq->handle);
		IOReturn r = kIOReturnSuccess;
		if (bo == NULL) {
			r = kIOReturnBadArgument;
		} else if (bo->iova != 0) {
			r = kIOReturnBusy;
		} else if (rq->iova < fWinBase || rq->iova + bo->bytes > fWinBase + fWinSize || rq->iova + bo->bytes < rq->iova) {
			r = kIOReturnBadArgument;
		}
		/* the pages in 4K steps (16K VM pages, any 4K-aligned import), mapped in pieces */
		for (uint64_t off = 0; r == kIOReturnSuccess && off < bo->bytes;) {
			uint32_t n = 0;
			uint64_t start = off;
			for (; n < SWEET_V2_PAGEBUF && off < bo->bytes; n++, off += 4096) {
				IOByteCount seg = 0;
				addr64_t pa = bo->md->getPhysicalSegment(off, &seg, kIOMemoryMapperNone);
				if (pa == 0 || (pa & 4095)) {
					r = kIOReturnVMError;
					break;
				}
				fPageBuf[n] = pa;
			}
			if (r == kIOReturnSuccess && sweet_gpu_map_at(rq->iova + start, fPageBuf, n)) {
				r = kIOReturnNoResources;
			}
		}
		if (r == kIOReturnSuccess) {
			bo->iova = rq->iova;
			rp->iova = rq->iova;
			if (outCap >= sizeof(NativeAdrenoAbiBoMapReply2)) {
				/* 1314: an import that is an IOSurface: the kernel owns its cache maintenance in flagged submissions */
				NativeAdrenoAbiBoMapReply2 *r2 = (NativeAdrenoAbiBoMapReply2 *)out;
				r2->surface_id = 0;
				r2->flags = 0;
				if (bo->imported && sweet_surf_coh_get() != 0 && v2BoSurface(bo)) {
					r2->surface_id = bo->surfId;
					r2->flags = NativeAdrenoAbiMapKernelCoherent;
				}
				*outSize = sizeof(NativeAdrenoAbiBoMapReply2);
			}
		} else if (bo != NULL && bo->iova == 0 && r != kIOReturnBadArgument && r != kIOReturnBusy) {
			sweet_gpu_unmap_at(rq->iova, bo->bytes);
		}
		IOLockUnlock(fLock);
		if (r != kIOReturnSuccess) {
			/* 0928: Turnip takes any error here for a lost device (backboardd's screen stopped with the camera) */
			IOLog("SWEET MTL: v2 %s: map of handle %llu at 0x%llx refused: 0x%x\n", fName, rq->handle, rq->iova, r);
		}
		return r;
	}
	case NativeAdrenoMethodBoFree: {
		V2_IN(NativeAdrenoAbiBoFree);
		IOLockLock(fLock);
		SweetV2BO *bo = v2Find(rq->handle);
		bool wasEvicted = false;
		if (bo != NULL) {
			v2Release(bo);
		} else if (rq->handle >= 1 && rq->handle <= fBOCap && fBO[rq->handle - 1].evicted) {
			fBO[rq->handle - 1].evicted = false;
			wasEvicted = true;
		}
		IOLockUnlock(fLock);
		return (bo != NULL || wasEvicted) ? kIOReturnSuccess : kIOReturnBadArgument;
	}
	case NativeAdrenoMethodBoCpuMap: {
		V2_IN(NativeAdrenoAbiBoCpuMap);
		V2_OUT(NativeAdrenoAbiBoCpuMapReply);
		IOLockLock(fLock);
		SweetV2BO *bo = v2Find(rq->handle);
		IOReturn r = bo == NULL || bo->imported ? kIOReturnBadArgument : kIOReturnSuccess;
		if (r == kIOReturnSuccess) {
			rp->token = (uint32_t)rq->handle;       /* clientMemoryForType type */
			rp->bytes = bo->md->getLength();
		}
		IOLockUnlock(fLock);
		return r;
	}
	case NativeAdrenoMethodBoCpuUnmap:
		return kIOReturnSuccess;        /* the mapping is the client's (IOConnectUnmapMemory64) */
	case NativeAdrenoMethodSubmit: {
		/*
		 * 1038: up to kern.sweet_gpu_ibmax buffers (default 16 = NativeAdrenoAbiMaxBuffers): past 16 the extra
		 * NativeAdrenoAbiSubmitBuffer entries follow the fixed array, the record grows by 24 bytes per entry.
		 */
		if (in == NULL || inSize < sizeof(NativeAdrenoAbiSubmit)) {
			return kIOReturnBadArgument;
		}
		const NativeAdrenoAbiSubmit *rq = (const NativeAdrenoAbiSubmit *)in;
		uint32_t nmax = sweet_gpu_ibmax();
		if (nmax > SWEET_V2_IB_HW) {
			nmax = SWEET_V2_IB_HW;
		}
		uint32_t nbuf = rq->buffer_count;
		uint32_t extra = nbuf > NativeAdrenoAbiMaxBuffers ? nbuf - NativeAdrenoAbiMaxBuffers : 0;
		/* 1104: flags bit 0 (NativeAdrenoAbiSubmitWritesDisplay) accepted, any other bit refused as before */
		uint32_t base = (uint32_t)(sizeof(NativeAdrenoAbiSubmit) + extra * sizeof(NativeAdrenoAbiSubmitBuffer));
		const NativeAdrenoAbiSubmitBoList *bl = NULL;
		const NativeAdrenoAbiSubmitBo *bos = NULL;
		if ((rq->flags & NativeAdrenoAbiSubmitBoListFlag) != 0 && extra <= SWEET_V2_IB_HW &&
		    inSize >= base + sizeof(NativeAdrenoAbiSubmitBoList)) {
			/* 1258: the BOs the job uses follow the buffers */
			bl = (const NativeAdrenoAbiSubmitBoList *)((const uint8_t *)in + base);
			bos = (const NativeAdrenoAbiSubmitBo *)(bl + 1);
			if (bl->reserved != 0 || bl->count > (inSize - base) / sizeof(NativeAdrenoAbiSubmitBo)) {
				return kIOReturnBadArgument;
			}
			base += (uint32_t)(sizeof(NativeAdrenoAbiSubmitBoList) + bl->count * sizeof(NativeAdrenoAbiSubmitBo));
		} else if ((rq->flags & NativeAdrenoAbiSubmitBoListFlag) != 0) {
			return kIOReturnBadArgument;
		}
		if (nbuf == 0 || nbuf > nmax || nbuf > SWEET_V2_IB_HW || (rq->flags & ~SWEET_V2_SUBMIT_FLAGS) ||
		    inSize != base || ((rq->flags & NativeAdrenoAbiSubmitKernelCoherent) != 0 && bl == NULL)) {
			return kIOReturnBadArgument;
		}
		const bool coh = (rq->flags & NativeAdrenoAbiSubmitKernelCoherent) != 0;      /* 1314 */
		V2_OUT(NativeAdrenoAbiSubmitReply);
		uint64_t iova[SWEET_V2_IB_HW];
		uint32_t dw[SWEET_V2_IB_HW];
		for (uint32_t i = 0; i < nbuf; i++) {
			const NativeAdrenoAbiSubmitBuffer *b = &rq->buffers[0] + i;    /* 1038: past [15] = the appended ones */
			if ((b->bytes & 3) || b->bytes == 0 || b->bytes / 4 > 0xfffff || b->iova < fWinBase ||
			    b->iova + b->bytes > fWinBase + fWinSize) {
				return kIOReturnBadArgument;
			}
			iova[i] = b->iova;
			dw[i] = (uint32_t)(b->bytes / 4);
		}
		if (rq->wait_fence != 0 && sweet_gpu_wait_fence_ns((uint32_t)rq->wait_fence, rq->wait_timeout_ns)) {
			v2_err_log("submit", "wait_fence timeout");
			return kIOReturnTimeout;
		}
		/*
		 * 1258: the surfaces the job uses read in use from before it is queued (no pool sees them free between the
		 * submission and the hold) until its fence lands.
		 */
		uint32_t hids[SWEET_V2_HOLD_MAX];
		uint64_t hpas[SWEET_V2_HOLD_MAX];
		uint8_t hwr[SWEET_V2_HOLD_MAX];
		uint8_t hpend[SWEET_V2_HOLD_MAX];
		uint32_t nhold = 0;
		const bool inuse = sweet_surface_inuse_mode() != 0;
		bzero(hpend, sizeof(hpend));
		if (inuse || coh) {
			nhold = v2CollectSurfaces(bos, bl != NULL ? bl->count : 0, bl != NULL, hids, hpas, hwr);
		}
		if (inuse) {
			sweet_surface_gpu_hold(hids, hpas, hwr, nhold, SWEET_SURF_FENCE_PENDING, hpend);
		}
		if (coh) {
			sweet_surface_coh_before(hids, hpas, nhold);    /* 1314: CPU-written surfaces cleaned before the job */
		}
		if (nhold > 0) {
			sweet_scan_wait_surfaces(hids, hwr, nhold);     /* gate writes to live detached scanout layers (e.g. Photos DMA0) */
		}
		bool busy = false;
		uint32_t fence = sweet_gpu_submit_v2(iova, dw, nbuf,
		    rq->flags & ~(NativeAdrenoAbiSubmitBoListFlag | NativeAdrenoAbiSubmitKernelCoherent), &busy);
		if (fence == 0) {
			sweet_surface_gpu_hold(hids, hpas, hwr, nhold, SWEET_SURF_FENCE_CANCEL, hpend);
			v2_err_log("submit", busy ? "busy (ring full)" : "not ready (GPU down)");
			return busy ? kIOReturnBusy : kIOReturnNotReady;
		}
		fLastFence = fence;
		rp->fence = fence;
		if (coh) {
			sweet_surface_coh_after(hids, hpas, hwr, nhold, fence);   /* 1314: the next IOSurfaceLock invalidates */
		}
		sweet_surface_gpu_hold(hids, hpas, hwr, nhold, fence, hpend);
		if (fSystem && fName[0] == 'b') {
			sweet_swaptrace('S', fence);    /* 0987: SweetFramebuffer.cpp (p swapdone trace) */
		}
		return kIOReturnSuccess;
	}
	case NativeAdrenoMethodWaitFence: {
		V2_IN(NativeAdrenoAbiWaitFence);
		if (sweet_gpu_wait_fence_ns((uint32_t)rq->fence, rq->timeout_ns)) {
			if (rq->timeout_ns >= 1000000000ULL) {	/* Turnip waits in 100 ms slices: only long waits are news */
				v2_err_log("wait fence", "timeout");
			}
			return kIOReturnTimeout;
		}
		return kIOReturnSuccess;
	}
	case NativeAdrenoMethodGetTimestamp: {
		V2_OUT(NativeAdrenoAbiTimestamp);
		rp->ticks = sweet_gpu_timestamp();
		return kIOReturnSuccess;
	}
	case NativeAdrenoMethodGetStatus: {
		V2_OUT(NativeAdrenoAbiStatus);
		if (fSystem ? sweet_gpu_lost_spare(&fEpoch, fLastFence, fPid, &fSpared) : sweet_gpu_lost(&fEpoch, fLastFence)) {
			fFaults++;
			v2_err_log("status", "work lost in a GPU reset: device lost for this client");
		}
		rp->faults = fFaults;
		return kIOReturnSuccess;
	}
	case NativeAdrenoMethodSetMetadata:
		return kIOReturnSuccess;        /* only for dma-buf exports, which Darwin has not */
	case NativeAdrenoMethodGetMetadata: {
		V2_OUT(NativeAdrenoAbiMetadata);
		/*
		 * 1111: an imported BO that is a UBWC-ready display surface (SweetSurface 1111: a scanout slot made while
		 * kern.sweet_ubwc_disp was 1) answers its UBWC layout while kern.sweet_ubwc_disp is 1: 'UBWC', then version,
		 * meta offset, meta pitch, meta size, colour offset, colour pitch, highest bank bit (offsets from the surface's
		 * base, as hakios-metal's HakiosSurfaceUbwc reads them). Asking commits the surface: from then on it is
		 * scanned out compressed (ubwcLive). Every other BO, and every BO with the sysctl 0: bytes 0 (linear), as before.
		 */
		const NativeAdrenoAbiMetadata *rq = in != NULL && inSize == sizeof(NativeAdrenoAbiMetadata) ?
		    (const NativeAdrenoAbiMetadata *)in : NULL;
		if (rq == NULL || !sweet_ubwc_disp || sweet_surface_ubwc_boot() == 0) {
			return kIOReturnSuccess;        /* bytes 0 */
		}
		uint64_t pa = 0;
		IOByteCount len = 0;
		IOLockLock(fLock);
		SweetV2BO *bo = v2Find(rq->handle);
		if (bo != NULL && bo->imported) {
			pa = bo->md->getPhysicalSegment(0, &len, kIOMemoryMapperNone);
			len = bo->md->getLength();
		}
		IOLockUnlock(fLock);
		SweetSurface *s = pa != 0 ? sweet_surface_scan_find_pa(pa) : NULL;
		if (s == NULL || !s->ubwcReady || len < (uint64_t)s->ubwcData + (uint64_t)s->ubwcDataPitch * ((s->height + 15) & ~15u)) {
			OSSafeReleaseNULL(s);
			return kIOReturnSuccess;
		}
		uint32_t w[8] = { 0x43574255u /* 'UBWC' */, SWEET_UBWC_VERSION, s->ubwcMeta, s->ubwcMetaPitch, s->ubwcMetaSize,
			          s->ubwcData, s->ubwcDataPitch, SWEET_UBWC_HBB };
		if (rq->bytes >= sizeof(w)) {
			memcpy(rp->text, w, sizeof(w));
			rp->bytes = sizeof(w);
			rp->handle = rq->handle;
			if (!s->ubwcLive) {
				s->ubwcLive = 1;
				IOLog("SWEET MTL: v2 %s: ubwc: surface %u (slot %u, PA %#llx) compressed from now on (meta %#x/%u, colour %#x/%u)\n",
				    fName, s->id, s->scanSlot - 1, s->scanPA, s->ubwcMeta, s->ubwcMetaPitch, s->ubwcData, s->ubwcDataPitch);
			}
		}
		s->release();
		return kIOReturnSuccess;
	}
	case NativeAdrenoMethodCreateQueue: {
		V2_OUT(NativeAdrenoAbiQueueReply);
		rp->queue = 1;                  /* one ring: every queue is queue 0 */
		return kIOReturnSuccess;
	}
	case NativeAdrenoMethodCloseQueue:
		return kIOReturnSuccess;
	default:
		return kIOReturnUnsupported;
	}
#undef V2_IN
#undef V2_OUT
}

/*
 * 1159: kern.sweet_gpustats (bsd/dev/sweet_gpu.c, its thread, once a second): Apple's IOAccelerator
 * "PerformanceStatistics" on the published service; on = 0 removes it.
 */
static void
sweet_gpustats_num(OSDictionary *d, const char *key, uint64_t v, unsigned bits)
{
	OSNumber *n = OSNumber::withNumber(v, bits);
	if (n) {
		d->setObject(key, n);
		n->release();
	}
}

void
sweet_accel_gpustats(int on, uint32_t dev, uint32_t ren, uint32_t til, uint64_t inuse, uint64_t alloc, uint64_t rec)
{
	if (sweet_mtl_service == NULL) {
		return;
	}
	if (!on) {
		sweet_mtl_service->removeProperty("PerformanceStatistics");
		return;
	}
	OSDictionary *d = OSDictionary::withCapacity(8);
	if (d == NULL) {
		return;
	}
	sweet_gpustats_num(d, "Device Utilization %", dev, 32);
	sweet_gpustats_num(d, "Renderer Utilization %", ren, 32);
	sweet_gpustats_num(d, "Tiler Utilization %", til, 32);
	sweet_gpustats_num(d, "In use system memory", inuse, 64);
	sweet_gpustats_num(d, "Alloc system memory", alloc, 64);
	sweet_gpustats_num(d, "recoveryCount", rec, 64);
	sweet_mtl_service->setProperty("PerformanceStatistics", d);
	d->release();
}
#endif /* ARM64_BOARD_CONFIG_SWEET */
