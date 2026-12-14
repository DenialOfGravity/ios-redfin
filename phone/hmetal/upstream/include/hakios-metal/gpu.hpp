// The GPU as the kernel's driver (HakiosGPU, drivers/gpu/hakios.gpu.cpp in hakios) offers it: Linux's msm DRM requests
// (include/uapi/drm/msm_drm.h), each one a call of the driver's IOKit user client whose selector is the request's
// number and whose structure goes in and comes back as it is. freedreno reaches the same driver the same way, through
// hakios's stand-in for libdrm (tools/mesa/hakios-drm); this is the Metal driver's own way there, without Mesa.
//
// What it does: buffers (GEM objects) with their GPU address and a CPU mapping, submissions of command streams, and
// waits on the fences the driver hands back. The Transport under it is the only part that knows IOKit, so that the
// rest is tested on any machine against a fake GPU (fake_gpu.hpp).
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <list>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace hakios::metal {

// --- the requests, as the kernel's driver numbers and lays them out ---------------------------------------------------

enum Request : uint32_t {
    kGemClose = 0x09,
    kGetParam = 0x40,
    kGemNew = 0x42,
    kGemInfo = 0x43,
    kGemCpuPrep = 0x44,
    kGemCpuFini = 0x45,
    kGemSubmit = 0x46,
    kWaitFence = 0x47,
    kSubmitQueueNew = 0x4a,
    kSubmitQueueClose = 0x4b,
    kHakiosSurface = 0x7e,   // hakios's own (hakios.gpu.cpp surfaceBuffer): an IOSurface's memory as a buffer, by the surface's ID
    // (redfin ws-hm-ubwc) an IOSurface's UBWC layout, when the kernel made the surface compressed (HakiosSurfaceUbwc;
    // ENOENT for a linear surface, EINVAL from a transport that has no such request): asked after kHakiosSurface
    kHakiosUserMemory = 0x7d,    // (GPU-25) NativeAdreno transport's zero-copy userptr BO import
    kHakiosSurfaceUbwc = 0x7c,   // (0x7f hakios's "show")
    // (ws-hm-int6) the CPU is about to read or write an imported buffer (HANDLE) or every buffer over an IOSurface
    // (SURFACE, HANDLE 0): an invalidate the transport left pending (HM_FLUSH_AFTER=lazy) is done first (HakiosCpuAccess;
    // ENOENT when no such buffer is open here, EINVAL from a transport without the request: nothing pending there)
    kHakiosCpuAccess = 0x7b,
};
struct HakiosCpuAccess { uint32_t handle, surface; };
struct HakiosUserMemory { uint64_t address, size; uint32_t handle, flags; };   // GPU-25: matches nativeadreno::UserMemory

struct MsmTimespec { int64_t seconds, nanoseconds; };
struct MsmParam { uint32_t pipe, param; uint64_t value; uint32_t len, pad; };
struct MsmGemNew { uint64_t size; uint32_t flags, handle; };
struct MsmGemInfo { uint32_t handle, info; uint64_t value; uint32_t len, pad; };
struct MsmGemCpuPrep { uint32_t handle, op; MsmTimespec timeout; };
struct MsmGemCpuFini { uint32_t handle; };
struct MsmSubmitCmd { uint32_t type, submit_idx, submit_offset, size, pad, nr_relocs; uint64_t relocs; };
struct MsmSubmitBo { uint32_t flags, handle; uint64_t presumed; };
struct MsmGemSubmit {
    uint32_t flags, fence, nr_bos, nr_cmds;
    uint64_t bos, cmds;
    int32_t fence_fd;
    uint32_t queueid;
    uint64_t in_syncobjs, out_syncobjs;
    uint32_t nr_in_syncobjs, nr_out_syncobjs, syncobj_stride, pad;
};
struct MsmWaitFence { uint32_t fence, flags; MsmTimespec timeout; uint32_t queueid; };
struct MsmSubmitQueue { uint32_t flags, prio, id; };
struct DrmGemClose { uint32_t handle, pad; };
// struct hakios_surface (hakios.gpu.cpp): SURFACE the IOSurface's ID in; HANDLE kHakiosDescribe for a description alone,
// else back the buffer (the same handle again while this client holds the surface's buffer); SIZE the buffer's bytes
// (whole pages), OFFSET where the pixels start in it, ROW_BYTES, and the surface's WIDTH, HEIGHT, PIXEL_FORMAT (a
// FourCC, 'BGRA' and so on) and PLANES
struct HakiosSurface { uint32_t surface, handle; uint64_t size; uint32_t offset, rowBytes, width, height, pixelFormat, planes; };
constexpr uint32_t kHakiosDescribe = 0xffffffffu;

static_assert(sizeof(MsmParam) == 24 && sizeof(MsmGemNew) == 16 && sizeof(MsmGemInfo) == 24, "msm_drm.h layout");
static_assert(sizeof(MsmSubmitCmd) == 32 && sizeof(MsmSubmitBo) == 16 && sizeof(MsmGemSubmit) == 72, "msm_drm.h layout");
static_assert(sizeof(MsmWaitFence) == 32, "msm_drm.h layout");
static_assert(sizeof(HakiosSurface) == 40, "hakios.gpu.cpp layout");
// (redfin ws-hm-ubwc) a compressed (UBWC) surface's layout as the kernel allocated it, offsets from the surface's base
// address (IOSurfaceGetBaseAddress): the flag (meta) plane first, then the colour plane, as both Mesa's fdl6_layout and
// the display engine's UBWC RGBA8888 layout put them (msm_media_info.h COLOR_FMT_RGBA8888_UBWC: meta pitch
// align(ceil(w / 16), 64), meta rows align(ceil(h / 4), 16), colour pitch align(w * 4, 256), colour rows align(h, 16),
// each plane 4 KiB aligned). VERSION is the UBWC version (3 on SM7250), 0 for none. The redfin kernel says it as the
// imported surface buffer's NativeAdreno metadata (kSurfaceUbwcMagic then these eight words, see docs).
struct HakiosSurfaceUbwc { uint32_t surface, version, metaOffset, metaPitch, metaSize, dataOffset, dataPitch, highestBankBit; };
static_assert(sizeof(HakiosSurfaceUbwc) == 32, "kHakiosSurfaceUbwc layout");
constexpr uint32_t kSurfaceUbwcMagic = 0x43574255u;   // 'UBWC' little-endian: the metadata's first word

// what the kernel says of an IOSurface whose memory became a buffer
struct SurfaceInfo {
    uint64_t size = 0;
    uint32_t offset = 0, rowBytes = 0, width = 0, height = 0, pixelFormat = 0, planes = 0;
};

// GET_PARAM's numbers (msm_drm.h's MSM_PARAM_*), the ones the kernel answers. GPU_ID is 0 there: the chip id says
// what the GPU is, 0x06030500 (dt qcom,chipid, an A635-family part, "Adreno 7c+ Gen 3" to Mesa) with the phone's
// speed bin in the word above it. FAULTS counts the GPU's resets after hangs (boot-arg gpu_recover=1): a submission
// that completes after the count rose was given up by a reset, not run (command.cpp uses it that way).
enum : uint32_t {
    kPipe3D = 1,
    kParamGpuId = 1,
    kParamGmemSize = 2,
    kParamChipId = 3,
    kParamMaxFreq = 4,
    kParamTimestamp = 5,
    kParamGmemBase = 6,
    kParamPriorities = 7,
    kParamPpPgtable = 8,
    kParamFaults = 9,
    kParamSuspends = 10,
    kParamHighestBankBit = 0x10,
    kParamRaytracing = 0x11,
    kParamUbwcSwizzle = 0x12,
    kParamMacrotileMode = 0x13,
    kInfoGetOffset = 0,
    kInfoGetIova = 1,
    kBoGpuReadOnly = 0x2,
    kBoWriteCombined = 0x00020000,
    kSubmitBoRead = 0x1,
    kSubmitBoWrite = 0x2,
    kSubmitCmdBuf = 1,
};

// --- under it: the one part that talks to the kernel --------------------------------------------------------------------

class Transport {
public:
    virtual ~Transport() = default;
    // the request with its structure in and out; 0, or an errno (ENOMEM, EINVAL, ETIMEDOUT, ...)
    virtual int call(uint32_t request, void* data, size_t size) = 0;
    // the buffer's memory in this process (the driver's client memory of the type that is the handle); nullptr if not
    virtual void* map(uint32_t handle, uint64_t size) = 0;
    virtual void unmap(uint32_t handle, void* address) = 0;
    // now, in nanoseconds of the clock the driver's deadlines are in (mach_continuous_time on the phone)
    virtual int64_t nowNs() = 0;
    // (redfin ui90) HM_HEAP: bytes [OFFSET, OFFSET + SIZE) of GEM object HANDLE handed out as a buffer of their own
    // (LIVE) or given back. Nothing to the kernel; the fake GPU holds a slab's accesses to its live blocks
    virtual void noteBlock(uint32_t handle, uint64_t offset, uint64_t size, bool live) { (void)handle, (void)offset, (void)size, (void)live; }
};

// HakiosGPU's user client (Darwin only: src/iokit_transport.cpp). nullptr when there is no such service: no gpu=1,
// no firmware, QEMU, or not the phone.
std::unique_ptr<Transport> openKernelGpu(std::string* why);
// (redfin) our kernel's GPU user client (IOAcceleratorES, NativeAdreno ABI v1): phone/hmetal/redfin. The redfin build
// (phone/hmetal/build.sh, -DHAKIOS_METAL_NATIVE_ADRENO) opens it where upstream opens HakiosGPU.
std::unique_ptr<Transport> openNativeAdrenoGpu(std::string* why);

// --- the GPU --------------------------------------------------------------------------------------------------------

class Gpu;

// One GEM object. It is the GPU's for as long as it lives; the destructor gives it back.
class Bo {
public:
    ~Bo();
    Bo(const Bo&) = delete;
    Bo& operator=(const Bo&) = delete;

    uint32_t handle() const { return handle_; }
    uint64_t size() const { return size_; }
    uint64_t gpuAddress() const { return iova_; }
    void* cpu() const { return cpu_; }      // write-combined: write it in order, read it rarely
    void cpuAccess() const;                 // (ws-hm-int6) Gpu::cpuAccess for this buffer: before a CPU access of an import
    Gpu& gpu() const { return gpu_; }       // (ws-hm-pool) the Gpu it came from (its reuse cache)
    // (redfin ui90 HM_HEAP) a block of a heap slab: the slab's handle, this block's address and mapping, offset() bytes
    // into the slab (0 for a GEM object of its own); baseAddress() the GEM object's own address (what a submit names)
    uint64_t offset() const { return offset_; }
    uint64_t baseAddress() const { return iova_ - offset_; }

private:
    friend class Gpu;
    Bo(Gpu& gpu, uint32_t handle, uint64_t size, uint64_t iova, void* cpu)
        : gpu_(gpu), handle_(handle), size_(size), iova_(iova), cpu_(cpu) {}
    Gpu& gpu_;
    uint32_t handle_;
    uint64_t size_;
    uint64_t iova_;
    void* cpu_;
    bool owned_ = true;   // false: another Bo owns the handle (Gpu::disown)
    bool counted_ = false;   // in Gpu::allocatedBytes: memory this driver asked for (not an IOSurface's)
    uint64_t offset_ = 0;    // (redfin ui90 HM_HEAP) into the slab whose handle this is (owned_ false then)
};

struct BoUse {
    const Bo* bo;
    bool write;
};

// (redfin) UBWC as the driver says the kernel programmed it; fromDriver false: the chip table's (a6xx::ChipInfo)
struct UbwcConfig {
    uint32_t highestBankBit = 0;
    uint32_t bankSwizzleLevels = 0;
    uint32_t macrotileMode = 0;
    bool fromDriver = false;
};

// the surface buffers command.cpp's surfaceBuffer keeps past their last user for GPU, let go (before GPU itself goes)
void forgetSurfaceBuffers(const class Gpu* gpu);
void forgetYcCopyPool(const class Gpu* gpu);
void clearPoolGpu(const class Gpu* g);

class Gpu {
public:
    // (redfin) asks the transport for the chip id and selects that chip's row (a6xx::selectChip) when there is one
    explicit Gpu(std::unique_ptr<Transport> transport);

    // what the driver says about the GPU (kParam...): 0 and *value, or an errno
    int param(uint32_t which, uint64_t* value);
    // the chip id without the speed bin above it: 0x06030500 on the phone, 0 if the driver does not say
    uint32_t chipId();
    // (redfin) the UBWC configuration, read once when the Gpu is made
    const UbwcConfig& ubwc() const { return ubwc_; }
    // how many times the kernel has reset a hung GPU in this run (0 when it cannot say)
    uint64_t faults();

    // a buffer of SIZE bytes (rounded up to a page), its GPU address and its mapping; nullptr with *error set
    std::unique_ptr<Bo> newBo(uint64_t size, uint32_t flags, int* error);
    // the bytes of every Bo newBo made and that is still the GPU's: MTLDevice's currentAllocatedSize, which a game
    // sizes what it keeps resident by (Resident Evil 4 asks)
    uint64_t allocatedBytes() const { return allocated_.load(std::memory_order_relaxed); }
    // the memory of IOSurface SURFACE_ID as a buffer (the kernel holds the surface while the buffer lives), *INFO what
    // the kernel says of it; the mapping is the driver's view of the same pages, nullptr when it gives none. The kernel
    // answers a surface this client holds already with the same handle: the caller must keep one Bo per handle
    // (command.cpp: surfaceBuffer). nullptr with *error: ENOENT no such surface, ENOTSUP a surface around a program's
    // own memory, ENOMEM.
    std::unique_ptr<Bo> surfaceBo(uint32_t surfaceId, SurfaceInfo* info, int* error);
    // (GPU-25) pin [address, address + size) of the caller's pages as a zero-copy GPU BO (kHakiosUserMemory)
    std::unique_ptr<Bo> userMemoryBo(void* address, uint64_t size, uint32_t flags, int* error);
    // (redfin ws-hm-ubwc) the surface's UBWC layout (kHakiosSurfaceUbwc): 0 and *out when the kernel says it is compressed
    int surfaceUbwc(uint32_t surfaceId, HakiosSurfaceUbwc* out);
    // a Bo whose handle another Bo already owns (surfaceBo's second answer for a surface): its mapping undone, the
    // handle left open for the owner to close
    void disown(std::unique_ptr<Bo> bo);

    // a submission queue of its own (the driver keeps an order per queue); 0 is the default one
    int newQueue(uint32_t priority, uint32_t* id);
    void closeQueue(uint32_t id);

    // the words [offset, offset + words) of COMMANDS run by the GPU, with the buffers it reads and writes;
    // 0 and the fence, or an errno
    int submit(uint32_t queue, const Bo& commands, uint32_t offsetBytes, uint32_t words, const std::vector<BoUse>& uses,
               uint32_t* fence);
    // (upstream 984e334ee) submit multiple IB1 runs (offsetBytes, words) in one submission
    int submit(uint32_t queue, const Bo& commands, const std::vector<std::pair<uint32_t, uint32_t>>& runs, const std::vector<BoUse>& uses,
               uint32_t* fence);
    static constexpr size_t kMaxSubmitCmds = 16;   // NativeAdrenoAbiMaxBuffers

    // until the fence has passed, or TIMEOUT_NS: 0, ETIMEDOUT, or another errno
    int wait(uint32_t queue, uint32_t fence, int64_t timeoutNs);

    // until the GPU is done with the buffer (as Metal's -waitUntilCompleted needs for a buffer the CPU reads next)
    int cpuPrep(const Bo& bo, uint32_t op, int64_t timeoutNs);
    void cpuFini(const Bo& bo);
    // (ws-hm-int6) kHakiosCpuAccess: before the CPU reads or writes BO's pages (or SURFACE's, by id)
    int cpuAccess(uint32_t handle, uint32_t surface);

    Transport& transport() { return *t_; }
    uint64_t id() const { return id_; }

    // (ws-hm-pool) HM_RT_CACHE=N (MB, default 0: off): the GEM objects of released render targets kept, up to N MB, for
    // the next render target of the same size or up to HM_RT_CACHE_SLACK % (default 25) bigger, instead of closed and
    // asked of the kernel again (a pool range, its zeroing, a GPU and a CPU mapping: 1-27 ms on the phone). The least
    // recently released go first past N MB; all of it goes when the kernel refuses an allocation (newBo retries once
    // then) and on a forced trim. Only a Bo no command buffer holds any more reaches it (Buffer's deleter), so nothing
    // in flight is handed out. HM_RT_CACHE_ZERO_KB=K: a reused one of K KB or less zeroed (default 0: contents
    // undefined, as Metal's new textures are). HM_RT_PREWARM=KB[xN],...: objects of those sizes made into the cache
    // when the Gpu is made.
    struct BoCacheConfig {
        uint64_t limitBytes = 0;
        uint32_t slackPct = 25;
        uint64_t zeroBytes = 0;
    };
    struct BoCacheStats {
        uint64_t hits = 0, misses = 0, hitBytes = 0, held = 0, entries = 0, evicted = 0, dropped = 0, refused = 0;
        uint64_t gemNew = 0, gemNewNs = 0, retries = 0, limit = 0;
    };
    void setBoCache(const BoCacheConfig& c);   // (tests; otherwise read from the environment when the Gpu is made)
    BoCacheConfig boCache() const;
    // a cached Bo of at least SIZE bytes (and at most SLACK % more), or nullptr: a miss (counted only when COUNT)
    std::unique_ptr<Bo> cacheTake(uint64_t size, bool count = true);
    // BO kept (nullptr back), or BO back when it is not (the cache off, or bigger than it): the caller closes it
    std::unique_ptr<Bo> cacheGive(std::unique_ptr<Bo> bo);
    // what has waited longer than OLDER_THAN_NS let go (0: all of it): the bytes
    uint64_t cacheDrop(int64_t olderThanNs = 0);
    BoCacheStats cacheStats();

    // (redfin ui90) HM_HEAP=1 (default; 0: every buffer a GEM object of its own, as before): small buffers -- render
    // targets, textures, the application's buffers, the draw tables -- sub-allocated from 2-4 MB slabs (plain GEM
    // objects of this driver), MTLHeap-style, so that making one is not a GEM_NEW and a map. A request is rounded to a
    // size class (4 KB granules to 16 KB, then four steps a doubling: at most 25 % over) and placed best-fit in any slab;
    // a freed block is merged with its free neighbours and taken again at once (a Buffer goes only when no command
    // buffer holds it: its fence has passed). HM_HEAP_MAX_KB (default 1024): bigger ones are GEM objects of their own
    // (and HM_RT_CACHE's); HM_HEAP_SLAB_KB (default 2048; 4096 for a block over 512 KB). Empty slabs: HM_HEAP_KEEP
    // (default 1) kept on an idle trim, any beyond 2 closed as they empty, all of them on a forced trim (the kernel's
    // pool short, HM_POOL_SOFT_MB) and before newBo's retry.
    struct HeapConfig {
        bool on = true;
        uint64_t maxBlock = 1ull << 20;
        uint64_t slabBytes = 2ull << 20;
        uint32_t keepEmpty = 1;
    };
    struct HeapStats {
        uint64_t slabs = 0, slabBytes = 0, usedBytes = 0, blocks = 0, takes = 0, gives = 0, slabsMade = 0, slabsClosed = 0, fresh = 0,
                 refused = 0;
    };
    struct HeapBlock {
        uint32_t slab = 0;   // 0: none (slab ids start at 1)
        uint64_t offset = 0, size = 0;
    };
    void setHeap(const HeapConfig& c);   // (tests; otherwise read from the environment when the Gpu is made)
    HeapConfig heap() const;
    // a block of at least SIZE bytes as a Bo (its handle the slab's, not owned), *BLOCK what heapGive needs back, *FRESH
    // whether its bytes were never handed out before (a new slab's, zero as the kernel gave them); nullptr when the
    // heap is off, SIZE over its largest block, or no slab could be made
    std::unique_ptr<Bo> heapTake(uint64_t size, HeapBlock* block, bool* fresh);
    void heapGive(const HeapBlock& block);
    // empty slabs closed: all of them (FORCE), or all but HeapConfig::keepEmpty; the bytes
    uint64_t heapTrim(bool force);
    HeapStats heapStats();
    static uint64_t heapClass(uint64_t size);   // the size class SIZE is rounded up to
    // (GPU-39) Persistent GPU-memory slab suballocator for immutable CP_SET_DRAW_STATE state blocks.
    struct StateBlockSlice {
        uint64_t gpuAddr = 0;
        const Bo* bo = nullptr;
    };
    StateBlockSlice allocStateBlock(const uint32_t* words, uint32_t count);
    ~Gpu();

    // (upstream d7170b7fa) keeps Gpu alive until every CommandQueue over it has finished closing
    class QueueHold {
    public:
        explicit QueueHold(Gpu& gpu);
        ~QueueHold();
        QueueHold(const QueueHold&) = delete;
        QueueHold& operator=(const QueueHold&) = delete;
    private:
        Gpu& gpu_;
    };

private:
    friend class Bo;
    std::mutex queuesLock_;
    std::condition_variable queuesGone_;
    uint32_t queues_ = 0;
    std::atomic<uint64_t> allocated_{0};
    void release(Bo& bo);
    std::unique_ptr<Transport> t_;
    uint64_t id_ = [] { static std::atomic<uint64_t> next{1}; return next.fetch_add(1, std::memory_order_relaxed); }();
    UbwcConfig ubwc_;
    // (ws-hm-pool) the reuse cache: newest first; by size for the lookup
    struct Cached {
        std::unique_ptr<Bo> bo;
        int64_t atNs;
    };
    mutable std::mutex cacheLock_;
    BoCacheConfig cacheCfg_;
    std::list<Cached> cacheLru_;
    std::multimap<uint64_t, std::list<Cached>::iterator> cacheBySize_;
    BoCacheStats cacheStats_;
    std::atomic<uint64_t> gemNew_{0}, gemNewNs_{0}, gemRetries_{0};
    // (redfin ui90) HM_HEAP: the slabs by id (a closed one's slot empty), each one's free ranges by offset; every free
    // range of every slab by (size, slab << 32 | offset / 4096) for the best fit
    struct Slab {
        std::unique_ptr<Bo> bo;
        std::map<uint64_t, uint64_t> free;   // offset -> size
        uint64_t used = 0;
        uint64_t dirtyEnd = 0;               // bytes below this were handed out at some time
    };
    mutable std::mutex heapLock_;
    HeapConfig heapCfg_;
    std::vector<std::unique_ptr<Slab>> slabs_;   // [id - 1]
    std::multimap<uint64_t, uint64_t> heapFree_;
    HeapStats heapStats_;
    void heapInsertFree(uint32_t id, uint64_t offset, uint64_t size);
    void heapEraseFree(uint32_t id, uint64_t offset, uint64_t size);
    uint64_t heapTrimLocked(bool force, std::vector<std::unique_ptr<Bo>>* close);
    // (GPU-39) Immutable CP_SET_DRAW_STATE slabs (64 KB WC BOs, 16-byte aligned suballocations)
    mutable std::mutex stateSlabLock_;
    std::vector<std::unique_ptr<Bo>> stateSlabs_;
    uint64_t stateSlabUsed_ = 0;
};

}  // namespace hakios::metal
