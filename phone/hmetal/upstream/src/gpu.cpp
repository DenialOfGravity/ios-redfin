#include "hakios-metal/gpu.hpp"
#include "hakios-metal/pm4.hpp"

#include "hakios-metal/a6xx.hpp"
#include "hakios-metal/trace.hpp"   // (redfin hm-trace)

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <algorithm>

namespace hakios::metal {

namespace {
constexpr uint64_t kPage = 0x4000;  // Darwin's page; the driver rounds to its own (4 KB) inside it

MsmTimespec deadline(Transport& t, int64_t ns) {
    // the driver takes a deadline, not a length: a time of the clock that goes on while the machine sleeps
    // (mach_continuous_time, which is Darwin's CLOCK_MONOTONIC), as Linux's msm takes one of CLOCK_MONOTONIC
    if (ns < 0) {
        ns = 0;
    }
    int64_t at = t.nowNs() + ns;
    return MsmTimespec{at / 1000000000, at % 1000000000};
}
}  // namespace

// (redfin) the chip this process drives, one GPU per process: the A635 until a Gpu names another
namespace a6xx {
namespace {
std::atomic<const ChipInfo*> gChip{&kChipA635};
}
const ChipInfo& chip() { return *gChip.load(std::memory_order_relaxed); }
void selectChip(const ChipInfo& c) { gChip.store(&c, std::memory_order_relaxed); }
}  // namespace a6xx

Gpu::Gpu(std::unique_ptr<Transport> transport) : t_(std::move(transport)) {
    const a6xx::ChipInfo* c = a6xx::chipFor(chipId());
    if (c != nullptr) a6xx::selectChip(*c);
    // (redfin) UBWC as the kernel programmed it: the driver's words when it says all three, else the chip table's
    uint64_t hbb = 0, swz = 0, mt = 0;
    const a6xx::ChipInfo& t = c != nullptr ? *c : a6xx::chip();
    if (param(kParamHighestBankBit, &hbb) == 0 && param(kParamUbwcSwizzle, &swz) == 0 && param(kParamMacrotileMode, &mt) == 0 &&
        hbb >= 13 && hbb <= 16) {
        ubwc_ = UbwcConfig{uint32_t(hbb), uint32_t(swz), uint32_t(mt), true};
    } else {
        ubwc_ = UbwcConfig{t.highestBankBit, t.ubwcSwizzle, t.macrotileMode, false};
    }
    // (ws-hm-pool) HM_RT_CACHE / HM_RT_CACHE_SLACK / HM_RT_CACHE_ZERO_KB, and HM_RT_PREWARM
    BoCacheConfig cc;
    if (const char* e = getenv("HM_RT_CACHE"); e != nullptr && e[0] != 0) cc.limitBytes = uint64_t(strtoull(e, nullptr, 10)) << 20;
    if (const char* e = getenv("HM_RT_CACHE_SLACK"); e != nullptr && e[0] != 0) cc.slackPct = uint32_t(atoi(e));
    if (const char* e = getenv("HM_RT_CACHE_ZERO_KB"); e != nullptr && e[0] != 0) cc.zeroBytes = uint64_t(strtoull(e, nullptr, 10)) << 10;
    cacheCfg_ = cc;
    // (redfin ui90) HM_HEAP / HM_HEAP_MAX_KB / HM_HEAP_SLAB_KB / HM_HEAP_KEEP
    if (const char* e = getenv("HM_HEAP"); e != nullptr && e[0] != 0) heapCfg_.on = atoi(e) != 0;
    if (const char* e = getenv("HM_HEAP_MAX_KB"); e != nullptr && e[0] != 0) heapCfg_.maxBlock = uint64_t(strtoull(e, nullptr, 10)) << 10;
    if (const char* e = getenv("HM_HEAP_SLAB_KB"); e != nullptr && e[0] != 0) heapCfg_.slabBytes = std::max<uint64_t>(uint64_t(strtoull(e, nullptr, 10)) << 10, 64 << 10);
    if (const char* e = getenv("HM_HEAP_KEEP"); e != nullptr && e[0] != 0) heapCfg_.keepEmpty = uint32_t(atoi(e));
    if (const char* e = getenv("HM_RT_PREWARM"); e != nullptr && e[0] != 0 && cc.limitBytes != 0) {
        // "KB[xN],KB[xN],...": made now, into the cache, so that the first render targets of those sizes cost nothing
        const char* p = e;
        while (*p != 0) {
            char* end = nullptr;
            const uint64_t kb = strtoull(p, &end, 10);
            if (end == p) break;
            p = end;
            unsigned count = 1;
            if (*p == 'x' || *p == 'X') {
                count = unsigned(strtoul(p + 1, &end, 10));
                p = end;
            }
            for (unsigned i = 0; i < count && kb != 0; i++) {
                int err = 0;
                std::unique_ptr<Bo> bo = newBo(kb << 10, kBoWriteCombined, &err);
                if (bo == nullptr) break;
                bo = cacheGive(std::move(bo));
                if (bo != nullptr) break;   // (did not fit: closed here)
            }
            while (*p != 0 && *p != ',') p++;
            if (*p == ',') p++;
        }
    }
}

// (ws-hm-pool) the reuse cache --------------------------------------------------------------------------------------
namespace {
int64_t cacheNowNs() {
    return int64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
}  // namespace

Gpu::QueueHold::QueueHold(Gpu& gpu) : gpu_(gpu) {
    std::lock_guard<std::mutex> g(gpu_.queuesLock_);
    gpu_.queues_++;
}
Gpu::QueueHold::~QueueHold() {
    std::lock_guard<std::mutex> g(gpu_.queuesLock_);
    if (--gpu_.queues_ == 0) gpu_.queuesGone_.notify_all();
}

Gpu::~Gpu() {
    {
        std::unique_lock<std::mutex> g(queuesLock_);
        queuesGone_.wait(g, [this] { return queues_ == 0; });
    }
    forgetSurfaceBuffers(this);   // (upstream 3eafdc21d) let go kept surface buffers before the transport goes
    forgetYcCopyPool(this);       // (DSP-14) release pooled YCbCr decoded copies before transport goes
    clearPoolGpu(this);           // clear stats pointer so no caller reads a destroyed Gpu
    cacheDrop(0);   // (the cached Bos close through this Gpu's transport: before it goes)
    std::lock_guard<std::mutex> g(heapLock_);
    heapFree_.clear();
    slabs_.clear();   // (redfin ui90) HM_HEAP's slabs, the same
}

// (redfin ui90) HM_HEAP
void Gpu::setHeap(const HeapConfig& c) {
    std::vector<std::unique_ptr<Bo>> close;
    {
        std::lock_guard<std::mutex> g(heapLock_);
        heapCfg_ = c;
        heapTrimLocked(true, &close);
    }
}
Gpu::HeapConfig Gpu::heap() const {
    std::lock_guard<std::mutex> g(heapLock_);
    return heapCfg_;
}
uint64_t Gpu::heapClass(uint64_t size) {
    if (size == 0) size = 1;
    size = (size + kPage - 1) & ~(kPage - 1);
    if (size <= 4 * kPage) return size;   // (64 KB and under: in pages)
    uint32_t b = 63;
    while (((size - 1) >> b) == 0) b--;
    const uint64_t step = (1ull << b) / 4;   // (SIZE in (2^b, 2^(b+1)]: four classes)
    return (size + step - 1) / step * step;
}
void Gpu::heapInsertFree(uint32_t id, uint64_t offset, uint64_t size) {
    slabs_[id - 1]->free[offset] = size;
    heapFree_.emplace(size, uint64_t(id) << 32 | offset / kPage);
}
void Gpu::heapEraseFree(uint32_t id, uint64_t offset, uint64_t size) {
    slabs_[id - 1]->free.erase(offset);
    const uint64_t key = uint64_t(id) << 32 | offset / kPage;
    auto [a, b] = heapFree_.equal_range(size);
    for (auto it = a; it != b; ++it) {
        if (it->second == key) {
            heapFree_.erase(it);
            return;
        }
    }
}
std::unique_ptr<Bo> Gpu::heapTake(uint64_t size, HeapBlock* block, bool* fresh) {
    const uint64_t cls = heapClass(size);
    HeapConfig cfg = heap();
    if (!cfg.on || cls > cfg.maxBlock) return nullptr;
    auto carve = [&](uint32_t id, uint64_t offset, uint64_t have) -> std::unique_ptr<Bo> {
        Slab& s = *slabs_[id - 1];
        heapEraseFree(id, offset, have);
        if (have > cls) heapInsertFree(id, offset + cls, have - cls);
        s.used += cls;
        *fresh = offset >= s.dirtyEnd;
        s.dirtyEnd = std::max(s.dirtyEnd, offset + cls);
        std::unique_ptr<Bo> bo(new Bo(*this, s.bo->handle_, cls, s.bo->iova_ + offset, s.bo->cpu_ != nullptr ? static_cast<uint8_t*>(s.bo->cpu_) + offset : nullptr));
        bo->owned_ = false;
        bo->offset_ = offset;
        *block = HeapBlock{id, offset, cls};
        t_->noteBlock(s.bo->handle_, offset, cls, true);
        heapStats_.takes++;
        heapStats_.usedBytes += cls;
        heapStats_.blocks++;
        if (*fresh) heapStats_.fresh++;
        return bo;
    };
    {
        std::lock_guard<std::mutex> g(heapLock_);
        auto it = heapFree_.lower_bound(cls);
        if (it != heapFree_.end()) {
            const uint64_t have = it->first, key = it->second;
            return carve(uint32_t(key >> 32), (key & 0xffffffffull) * kPage, have);
        }
    }
    // a new slab, made outside the lock (newBo's retry trims this heap)
    const uint64_t slabBytes = std::max<uint64_t>(cls > (512ull << 10) ? (4ull << 20) : cfg.slabBytes, cls);
    int error = 0;
    std::unique_ptr<Bo> slab = newBo(slabBytes, kBoWriteCombined, &error);
    std::lock_guard<std::mutex> g(heapLock_);
    if (slab == nullptr) {
        heapStats_.refused++;
        return nullptr;
    }
    uint32_t id = 0;
    for (uint32_t i = 0; i < slabs_.size(); i++) {
        if (slabs_[i] == nullptr) {
            id = i + 1;
            break;
        }
    }
    if (id == 0) {
        slabs_.emplace_back();
        id = uint32_t(slabs_.size());
    }
    slabs_[id - 1] = std::make_unique<Slab>();
    const uint64_t bytes = slab->size();
    slabs_[id - 1]->bo = std::move(slab);
    heapStats_.slabs++;
    heapStats_.slabBytes += bytes;
    heapStats_.slabsMade++;
    heapInsertFree(id, 0, bytes);
    return carve(id, 0, bytes);
}
void Gpu::heapGive(const HeapBlock& block) {
    if (block.slab == 0) return;
    std::vector<std::unique_ptr<Bo>> close;   // (closed outside the lock)
    {
        std::lock_guard<std::mutex> g(heapLock_);
        if (block.slab > slabs_.size() || slabs_[block.slab - 1] == nullptr) return;
        Slab& s = *slabs_[block.slab - 1];
        uint64_t offset = block.offset, size = block.size;
        t_->noteBlock(s.bo->handle_, offset, size, false);
        s.used -= size;
        heapStats_.gives++;
        heapStats_.usedBytes -= size;
        heapStats_.blocks--;
        auto next = s.free.lower_bound(offset);
        if (next != s.free.end() && next->first == offset + size) {
            const uint64_t no = next->first, ns = next->second;
            heapEraseFree(block.slab, no, ns);
            size += ns;
        }
        auto prev = s.free.lower_bound(offset);
        if (prev != s.free.begin()) {
            --prev;
            if (prev->first + prev->second == offset) {
                const uint64_t po = prev->first, ps = prev->second;
                heapEraseFree(block.slab, po, ps);
                offset = po, size += ps;
            }
        }
        heapInsertFree(block.slab, offset, size);
        if (s.used == 0) {
            // an empty slab: kept for the next blocks, but not more than two of them past a trim
            uint32_t empty = 0;
            for (const auto& x : slabs_) empty += x != nullptr && x->used == 0 ? 1 : 0;
            if (empty > 2) {
                heapEraseFree(block.slab, 0, s.bo->size());
                heapStats_.slabs--;
                heapStats_.slabBytes -= s.bo->size();
                heapStats_.slabsClosed++;
                close.push_back(std::move(s.bo));
                slabs_[block.slab - 1].reset();
            }
        }
    }
}
uint64_t Gpu::heapTrimLocked(bool force, std::vector<std::unique_ptr<Bo>>* close) {
    uint64_t freed = 0;
    uint32_t kept = 0;
    for (auto& x : slabs_) {
        if (x == nullptr || x->used != 0) continue;
        if (!force && kept < heapCfg_.keepEmpty) {
            kept++;
            continue;
        }
        const uint64_t bytes = x->bo->size();
        const uint32_t id = uint32_t(&x - &slabs_[0]) + 1;
        heapEraseFree(id, 0, bytes);
        heapStats_.slabs--;
        heapStats_.slabBytes -= bytes;
        heapStats_.slabsClosed++;
        freed += bytes;
        close->push_back(std::move(x->bo));
        x.reset();
    }
    return freed;
}
uint64_t Gpu::heapTrim(bool force) {
    std::vector<std::unique_ptr<Bo>> close;
    std::lock_guard<std::mutex> g(heapLock_);
    const uint64_t freed = heapTrimLocked(force, &close);
    return freed;   // (CLOSE goes after the lock: declared before the guard)
}
Gpu::HeapStats Gpu::heapStats() {
    std::lock_guard<std::mutex> g(heapLock_);
    return heapStats_;
}

void Gpu::setBoCache(const BoCacheConfig& c) {
    {
        std::lock_guard<std::mutex> g(cacheLock_);
        cacheCfg_ = c;
    }
    if (c.limitBytes == 0) cacheDrop(0);
}

Gpu::BoCacheConfig Gpu::boCache() const {
    std::lock_guard<std::mutex> g(cacheLock_);
    return cacheCfg_;
}

std::unique_ptr<Bo> Gpu::cacheTake(uint64_t size, bool count) {
    const uint64_t want = (size + kPage - 1) & ~(kPage - 1);
    std::lock_guard<std::mutex> g(cacheLock_);
    if (cacheCfg_.limitBytes == 0) return nullptr;
    auto it = cacheBySize_.lower_bound(want);
    if (it == cacheBySize_.end() || it->first > want + want * cacheCfg_.slackPct / 100) {
        if (count) cacheStats_.misses++;
        return nullptr;
    }
    std::unique_ptr<Bo> bo = std::move(it->second->bo);
    cacheLru_.erase(it->second);
    cacheBySize_.erase(it);
    cacheStats_.held -= bo->size();
    cacheStats_.hits++;
    cacheStats_.hitBytes += bo->size();
    return bo;
}

std::unique_ptr<Bo> Gpu::cacheGive(std::unique_ptr<Bo> bo) {
    if (bo == nullptr || !bo->owned_ || bo->cpu_ == nullptr || &bo->gpu_ != this) return bo;
    std::vector<std::unique_ptr<Bo>> drop;   // (closed outside the lock)
    {
        std::lock_guard<std::mutex> g(cacheLock_);
        if (cacheCfg_.limitBytes == 0) return bo;
        if (bo->size() > cacheCfg_.limitBytes) {
            cacheStats_.refused++;
            return bo;
        }
        const uint64_t size = bo->size();
        cacheLru_.push_front(Cached{std::move(bo), cacheNowNs()});
        cacheBySize_.emplace(size, cacheLru_.begin());
        cacheStats_.held += size;
        // past the limit: the least recently released let go (never the one just kept: it fits alone)
        while (cacheStats_.held > cacheCfg_.limitBytes && cacheLru_.size() > 1) {
            auto last = std::prev(cacheLru_.end());
            const uint64_t s = last->bo->size();
            for (auto [a, b] = cacheBySize_.equal_range(s); a != b; ++a) {
                if (a->second == last) {
                    cacheBySize_.erase(a);
                    break;
                }
            }
            cacheStats_.held -= s;
            cacheStats_.evicted++;
            drop.push_back(std::move(last->bo));
            cacheLru_.erase(last);
        }
    }
    return nullptr;
}

uint64_t Gpu::cacheDrop(int64_t olderThanNs) {
    std::vector<std::unique_ptr<Bo>> drop;
    uint64_t bytes = 0;
    {
        std::lock_guard<std::mutex> g(cacheLock_);
        const int64_t now = cacheNowNs();
        while (!cacheLru_.empty()) {
            auto last = std::prev(cacheLru_.end());
            if (olderThanNs != 0 && now - last->atNs < olderThanNs) break;   // (the rest are newer)
            const uint64_t s = last->bo->size();
            for (auto [a, b] = cacheBySize_.equal_range(s); a != b; ++a) {
                if (a->second == last) {
                    cacheBySize_.erase(a);
                    break;
                }
            }
            cacheStats_.held -= s;
            cacheStats_.dropped++;
            bytes += s;
            drop.push_back(std::move(last->bo));
            cacheLru_.erase(last);
        }
    }
    return bytes;
}

Gpu::BoCacheStats Gpu::cacheStats() {
    std::lock_guard<std::mutex> g(cacheLock_);
    BoCacheStats s = cacheStats_;
    s.entries = cacheLru_.size();
    s.limit = cacheCfg_.limitBytes;
    s.gemNew = gemNew_.load(std::memory_order_relaxed);
    s.gemNewNs = gemNewNs_.load(std::memory_order_relaxed);
    s.retries = gemRetries_.load(std::memory_order_relaxed);
    return s;
}

int Gpu::param(uint32_t which, uint64_t* value) {
    MsmParam p{};
    p.pipe = kPipe3D;
    p.param = which;
    int e = t_->call(kGetParam, &p, sizeof(p));
    if (e == 0) {
        *value = p.value;
    }
    return e;
}

uint32_t Gpu::chipId() {
    uint64_t v = 0;
    return param(kParamChipId, &v) == 0 ? uint32_t(v) : 0;
}

uint64_t Gpu::faults() {
    uint64_t v = 0;
    return param(kParamFaults, &v) == 0 ? v : 0;
}

std::unique_ptr<Bo> Gpu::newBo(uint64_t size, uint32_t flags, int* error) {
    *error = 0;
    if (size == 0) {
        *error = EINVAL;
        return nullptr;
    }
    const int64_t trT0 = hakios::trace::nowNs();   // (redfin hm-trace) a large GEM object made: an event
    struct TraceNew {
        int64_t t0;
        uint64_t size;
        const bool* ok;
        ~TraceNew() {
            if (*ok && size >= hakios::trace::bigBytes() && hakios::trace::on()) hakios::trace::event("gem-new", "", t0, hakios::trace::nowNs() - t0, size);
        }
    };
    bool trOk = false;
    TraceNew trace{trT0, (size + kPage - 1) & ~(kPage - 1), &trOk};
    MsmGemNew n{};
    n.size = (size + kPage - 1) & ~(kPage - 1);
    n.flags = flags;
    gemNew_.fetch_add(1, std::memory_order_relaxed);   // (ws-hm-pool) counted, and timed below
    struct TimeNew {
        std::atomic<uint64_t>& ns;
        int64_t t0;
        ~TimeNew() { ns.fetch_add(uint64_t(cacheNowNs() - t0), std::memory_order_relaxed); }
    } timeNew{gemNewNs_, cacheNowNs()};
    if ((*error = t_->call(kGemNew, &n, sizeof(n))) != 0) {
        // (ws-hm-pool) the kernel's pool short: what the reuse cache holds given back, and asked once more
        if (cacheDrop(0) + heapTrim(true) == 0) return nullptr;   // ((redfin ui90) and HM_HEAP's empty slabs)
        gemRetries_.fetch_add(1, std::memory_order_relaxed);
        n = MsmGemNew{};
        n.size = (size + kPage - 1) & ~(kPage - 1);
        n.flags = flags;
        if ((*error = t_->call(kGemNew, &n, sizeof(n))) != 0) return nullptr;
    }
    MsmGemInfo info{};
    info.handle = n.handle;
    info.info = kInfoGetIova;
    if ((*error = t_->call(kGemInfo, &info, sizeof(info))) != 0) {
        DrmGemClose c{n.handle, 0};
        t_->call(kGemClose, &c, sizeof(c));
        return nullptr;
    }
    void* cpu = t_->map(n.handle, n.size);
    if (cpu == nullptr) {
        DrmGemClose c{n.handle, 0};
        t_->call(kGemClose, &c, sizeof(c));
        *error = ENOMEM;
        return nullptr;
    }
    std::unique_ptr<Bo> bo(new Bo(*this, n.handle, n.size, info.value, cpu));
    bo->counted_ = true;
    allocated_ += n.size;
    trOk = true;
    return bo;
}

std::unique_ptr<Bo> Gpu::surfaceBo(uint32_t surfaceId, SurfaceInfo* out, int* error) {
    HakiosSurface s{};
    s.surface = surfaceId;
    if ((*error = t_->call(kHakiosSurface, &s, sizeof(s))) != 0) {
        return nullptr;
    }
    MsmGemInfo info{};
    info.handle = s.handle;
    info.info = kInfoGetIova;
    if ((*error = t_->call(kGemInfo, &info, sizeof(info))) != 0) {
        DrmGemClose c{s.handle, 0};
        t_->call(kGemClose, &c, sizeof(c));
        return nullptr;
    }
    *out = SurfaceInfo{s.size, s.offset, s.rowBytes, s.width, s.height, s.pixelFormat, s.planes};
    const int64_t trT0 = hakios::trace::nowNs();   // (redfin hm-trace) the surface's mapping (the kernel calls before it are short)
    std::unique_ptr<Bo> bo(new Bo(*this, s.handle, s.size, info.value, t_->map(s.handle, s.size)));
    if (hakios::trace::on())
        hakios::trace::event("surface-map", "surface " + std::to_string(surfaceId) + " " + std::to_string(s.width) + "x" + std::to_string(s.height), trT0,
                             hakios::trace::nowNs() - trT0, s.size);
    return bo;
}

std::unique_ptr<Bo> Gpu::userMemoryBo(void* address, uint64_t size, uint32_t flags, int* error) {
    HakiosUserMemory u{uint64_t(uintptr_t(address)), size, 0, flags};
    if ((*error = t_->call(kHakiosUserMemory, &u, sizeof(u))) != 0) {
        return nullptr;
    }
    MsmGemInfo info{};
    info.handle = u.handle;
    info.info = kInfoGetIova;
    if ((*error = t_->call(kGemInfo, &info, sizeof(info))) != 0) {
        DrmGemClose c{u.handle, 0};
        t_->call(kGemClose, &c, sizeof(c));
        return nullptr;
    }
    return std::unique_ptr<Bo>(new Bo(*this, u.handle, size, info.value, t_->map(u.handle, size)));
}

int Gpu::surfaceUbwc(uint32_t surfaceId, HakiosSurfaceUbwc* out) {
    HakiosSurfaceUbwc u{};
    u.surface = surfaceId;
    const int e = t_->call(kHakiosSurfaceUbwc, &u, sizeof(u));
    if (e != 0) return e;
    if (u.version == 0) return ENOENT;
    *out = u;
    return 0;
}

void Gpu::disown(std::unique_ptr<Bo> bo) {
    if (bo == nullptr) return;
    if (bo->cpu_ != nullptr) {
        t_->unmap(bo->handle_, bo->cpu_);
        bo->cpu_ = nullptr;
    }
    bo->owned_ = false;
    if (bo->counted_) {
        allocated_ -= bo->size_;
        bo->counted_ = false;
    }
}

Bo::~Bo() { gpu_.release(*this); }

void Gpu::release(Bo& bo) {
    if (!bo.owned_) {
        return;
    }
    if (bo.counted_) {
        allocated_ -= bo.size_;
        bo.counted_ = false;
    }
    if (bo.cpu_ != nullptr) {
        t_->unmap(bo.handle_, bo.cpu_);
    }
    DrmGemClose c{bo.handle_, 0};
    t_->call(kGemClose, &c, sizeof(c));
}

int Gpu::newQueue(uint32_t priority, uint32_t* id) {
    MsmSubmitQueue q{0, priority, 0};
    int e = t_->call(kSubmitQueueNew, &q, sizeof(q));
    if (e == 0) {
        *id = q.id;
    }
    return e;
}

void Gpu::closeQueue(uint32_t id) {
    if (id != 0) {
        uint32_t q = id;
        t_->call(kSubmitQueueClose, &q, sizeof(q));
    }
}

int Gpu::submit(uint32_t queue, const Bo& commands, uint32_t offsetBytes, uint32_t words, const std::vector<BoUse>& uses,
                uint32_t* fence) {
    return submit(queue, commands, std::vector<std::pair<uint32_t, uint32_t>>{{offsetBytes, words}}, uses, fence);
}

int Gpu::submit(uint32_t queue, const Bo& commands, const std::vector<std::pair<uint32_t, uint32_t>>& runs, const std::vector<BoUse>& uses,
                uint32_t* fence) {
    if (runs.empty() || runs.size() > kMaxSubmitCmds) {
        return EINVAL;
    }
    for (const auto& [offsetBytes, words] : runs) {
        if (words == 0 || words > pm4::kMaxIbWords || offsetBytes % 4 != 0 || offsetBytes + 4ull * words > commands.size()) {
            return EINVAL;
        }
    }
    std::vector<MsmSubmitBo> bos;
    bos.reserve(64);
    bos.push_back(MsmSubmitBo{kSubmitBoRead, commands.handle(), commands.baseAddress()});
    // (GPU-31 Part 3) O(1) open-addressed handle table (512 slots; falls back to linear scan with break only if >384 unique BOs)
    constexpr uint32_t kHtBits = 9, kHtSize = 1u << kHtBits, kHtMask = kHtSize - 1;
    uint32_t htHandle[kHtSize];
    uint16_t htIdx[kHtSize];
    uint16_t htUsed = 0;
    std::memset(htIdx, 0, sizeof htIdx);   // 0 = empty, stored as index+1
    auto htInsert = [&](uint32_t h, uint16_t idx) {
        if (htUsed >= 384) return;
        for (uint32_t s = (h * 2654435761u) >> (32 - kHtBits);; s = (s + 1) & kHtMask) {
            if (htIdx[s] == 0) {
                htHandle[s] = h;
                htIdx[s] = uint16_t(idx + 1);
                htUsed++;
                return;
            }
        }
    };
    htInsert(commands.handle(), 0);
    for (const BoUse& u : uses) {
        if (u.bo == &commands) continue;
        const uint32_t h = u.bo->handle();
        const uint32_t fl = u.write ? kSubmitBoWrite : kSubmitBoRead;
        bool found = false;
        if (htUsed < 384) {
            for (uint32_t s = (h * 2654435761u) >> (32 - kHtBits);; s = (s + 1) & kHtMask) {
                const uint16_t slot = htIdx[s];
                if (slot == 0) break;
                if (htHandle[s] == h) {
                    bos[slot - 1].flags |= fl;
                    found = true;
                    break;
                }
            }
        } else {
            for (MsmSubmitBo& b : bos) {
                if (b.handle == h) {
                    b.flags |= fl;
                    found = true;
                    break;
                }
            }
        }
        if (!found) {
            const uint16_t idx = uint16_t(bos.size());
            bos.push_back(MsmSubmitBo{fl, h, u.bo->baseAddress()});   // ((redfin ui90) a heap block's: its slab's
            htInsert(h, idx);
        }
    }
    std::vector<MsmSubmitCmd> cmds(runs.size());
    for (size_t i = 0; i < runs.size(); i++) {
        cmds[i].type = kSubmitCmdBuf;
        cmds[i].submit_idx = 0;
        cmds[i].submit_offset = runs[i].first;
        cmds[i].size = runs[i].second * 4;
    }
    MsmGemSubmit s{};
    s.flags = kPipe3D;
    s.nr_bos = uint32_t(bos.size());
    s.nr_cmds = uint32_t(cmds.size());
    s.bos = uint64_t(uintptr_t(bos.data()));
    s.cmds = uint64_t(uintptr_t(cmds.data()));
    s.fence_fd = -1;
    s.queueid = queue;
    int e = t_->call(kGemSubmit, &s, sizeof(s));
    if (e == 0) {
        *fence = s.fence;
    }
    return e;
}

int Gpu::wait(uint32_t queue, uint32_t fence, int64_t timeoutNs) {
    MsmWaitFence w{};
    w.fence = fence;
    w.timeout = deadline(*t_, timeoutNs);
    w.queueid = queue;
    return t_->call(kWaitFence, &w, sizeof(w));
}

int Gpu::cpuPrep(const Bo& bo, uint32_t op, int64_t timeoutNs) {
    MsmGemCpuPrep p{bo.handle(), op, deadline(*t_, timeoutNs)};
    return t_->call(kGemCpuPrep, &p, sizeof(p));
}

void Gpu::cpuFini(const Bo& bo) {
    MsmGemCpuFini f{bo.handle()};
    t_->call(kGemCpuFini, &f, sizeof(f));
}

int Gpu::cpuAccess(uint32_t handle, uint32_t surface) {
    HakiosCpuAccess a{handle, surface};
    return t_->call(kHakiosCpuAccess, &a, sizeof(a));
}

void Bo::cpuAccess() const { gpu_.cpuAccess(handle_, 0); }

Gpu::StateBlockSlice Gpu::allocStateBlock(const uint32_t* words, uint32_t count) {
    if (words == nullptr || count == 0) return {};
    const uint64_t bytes = (uint64_t(count) * 4ull + 15ull) & ~15ull;
    constexpr uint64_t kSlabSize = 64ull * 1024ull;
    if (bytes > kSlabSize) return {};
    std::lock_guard<std::mutex> g(stateSlabLock_);
    if (stateSlabs_.empty() || stateSlabUsed_ + bytes > stateSlabs_.back()->size()) {
        std::string why;
        auto bo = newBo(kSlabSize, kBoWriteCombined | kBoGpuReadOnly, &why);
        if (bo == nullptr || bo->cpu() == nullptr) return {};
        stateSlabs_.push_back(std::move(bo));
        stateSlabUsed_ = 0;
    }
    Bo* slab = stateSlabs_.back().get();
    const uint64_t off = stateSlabUsed_;
    std::memcpy(static_cast<uint8_t*>(slab->cpu()) + off, words, size_t(count) * 4);
    stateSlabUsed_ += bytes;
    return StateBlockSlice{slab->gpuAddress() + off, slab};
}

}  // namespace hakios::metal
