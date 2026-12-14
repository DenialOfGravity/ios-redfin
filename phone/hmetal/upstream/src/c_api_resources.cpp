// Resource/device/library/kernel/buffer/texture/sampler C API (split from c_api.cpp, GPU-38).
// SPDX-License-Identifier: MIT
#include "c_api_internal.hpp"

namespace hakios::metal::capi {
thread_local std::string lastError;
bool purgeOn() {
    static const bool on = [] {
        const char* e = getenv("HM_PURGE");
        return e == nullptr || e[0] == '\0' || atoi(e) != 0;
    }();
    return on;
}
bool memlessLazyOn() {
    static const bool on = [] {
        const char* e = getenv("HM_MEMLESS_LAZY");
        return e == nullptr || e[0] == '\0' || atoi(e) != 0;
    }();
    return on;
}
std::atomic<uint64_t> gLazyTexResId{0x40000000ull};
}  // namespace hakios::metal::capi

DeviceRegistry& devRegistry() {
    static DeviceRegistry* r = new DeviceRegistry;
    return *r;
}

namespace hakios::metal { extern std::atomic<uint32_t> gBuffersMade, gBuffersReused; extern std::atomic<uint64_t> gBytesMade; }
extern "C" {
void hakios_metal_buffer_counts(unsigned* made, unsigned* reused, unsigned long long* bytes) {
    *made = hakios::metal::gBuffersMade.exchange(0);
    *reused = hakios::metal::gBuffersReused.exchange(0);
    *bytes = hakios::metal::gBytesMade.exchange(0);
}


const char* hakios_metal_error(void) { return lastError.c_str(); }

// Tiles, GMEM offsets and the shader compiler are built for one chip (a6xx.hpp). A kernel that does not say (0) is taken at its
// word that it is that one: only a chip it names as another is refused, so that the window server stays on OpenGL ES there.
// (redfin) every chip a6xx.hpp has a row for (the A635, the A620)
bool hakios_metal_chip_known(uint32_t chip) { return chip == 0 || a6xx::chipFor(chip) != nullptr; }
[[maybe_unused]] static bool chipKnown(uint32_t chip) { return hakios_metal_chip_known(chip); }

static hakios_metal_device* deviceOn(std::unique_ptr<Transport> t) {
    auto* d = new hakios_metal_device;
    d->gpu = std::make_unique<Gpu>(std::move(t));
    {
        DeviceRegistry& r = devRegistry();
        std::lock_guard<std::mutex> rg(r.m);
        r.devs.push_back(d);
    }
    setPoolPurgeHook(poolPurgeForGpu);
    return d;
}

hakios_metal_device* hakios_metal_open(void) {
#ifdef __APPLE__
#if TARGET_OS_IPHONE || defined(HAKIOS_METAL_IOKIT)
    std::string why;
#ifdef HAKIOS_METAL_NATIVE_ADRENO
    // (redfin) our kernel's GPU (IOAcceleratorES, NativeAdreno ABI): phone/hmetal/redfin/native_adreno_transport.cpp
    std::unique_ptr<Transport> t = openNativeAdrenoGpu(&why);
#else
    std::unique_ptr<Transport> t = openKernelGpu(&why);
#endif
    if (t == nullptr) {
        failed(why);
        return nullptr;
    }
    hakios_metal_device* d = deviceOn(std::move(t));
    if (!chipKnown(d->gpu->chipId())) {
        char text[160];
        snprintf(text, sizeof(text), "the GPU's chip ID is %#x: this driver has tables for chip IDs %#x and %#x (a6xx.hpp), another's would hang it",
                 d->gpu->chipId(), a6xx::kChipA635.chipId, a6xx::kChipA620.chipId);
        failed(text);
        delete d;
        return nullptr;
    }
    return d;
#endif
#endif
    failed("no kernel GPU on this system (the driver talks to hakios's HakiosGPU, on the phone)");
    return nullptr;
}

hakios_metal_device* hakios_metal_open_fake(void) { return deviceOn(std::make_unique<FakeGpu>(true)); }

void hakios_metal_close(hakios_metal_device* d) {
    if (d != nullptr) clearPoolGpu(d->gpu.get());
    delete d;
}

uint64_t hakios_metal_gpu_id(hakios_metal_device* d) { return d->gpu->chipId(); }
int hakios_metal_ubwc(hakios_metal_device* d, unsigned* hbb, unsigned* swizzle, unsigned* macrotile) {
    const UbwcConfig& u = d->gpu->ubwc();
    if (hbb != nullptr) *hbb = u.highestBankBit;
    if (swizzle != nullptr) *swizzle = u.bankSwizzleLevels;
    if (macrotile != nullptr) *macrotile = u.macrotileMode;
    return u.fromDriver ? 1 : 0;
}

int hakios_metal_surface_cpu_access(hakios_metal_device* d, uint32_t surface) {   // (ws-hm-int6)
    return d->gpu->cpuAccess(0, surface);
}

void hakios_metal_ubwc_counts(unsigned long long out[3]) {   // (ws-hm-int6)
    uint64_t made[2];
    ubwcMadeCounts(made);
    out[0] = render::blendsMadeWrites();
    out[1] = made[0];
    out[2] = made[1];
}

void hakios_metal_fetch_counts(unsigned long long out[3]) {   // (ws-hm-sbar)
    uint64_t v[3];
    render::fetchCounts(v);
    for (int i = 0; i < 3; i++) out[i] = v[i];
}

int hakios_metal_ubwc_rt_ok(unsigned width, unsigned height, unsigned usage) {   // (ws-hm-ubwc2)
    return ubwcRenderTargetEligible(width, height, usage) ? 1 : 0;
}

int hakios_metal_has_compiler(void) { return hasCompiler() ? 1 : 0; }

void hakios_metal_compile_stats(double* waitMs, double* compileMs, unsigned* hits, unsigned* misses) {
    const CompileStats s = compileStats();
    if (waitMs != nullptr) *waitMs = double(s.waitNs) / 1e6;
    if (compileMs != nullptr) *compileMs = double(s.compileNs) / 1e6;
    if (hits != nullptr) *hits = s.hits;
    if (misses != nullptr) *misses = s.misses;
}

void hakios_metal_compile_background(int on) { setCompileBackground(on != 0); }

void hakios_metal_trace_set_sink(hakios_metal_trace_sink sink, void* ctx) {   // (redfin hm-trace)
    hakios::trace::state().ctx.store(ctx);
    hakios::trace::state().sink.store(sink, std::memory_order_release);
}
int64_t hakios_metal_trace_now_ns(void) { return hakios::trace::nowNs(); }
void hakios_metal_cache_totals(unsigned long long out[12]) {
    uint64_t t[12];
    cacheTotals(t);
    for (int i = 0; i < 12; i++) out[i] = t[i];
}

unsigned hakios_metal_compile_stats_more(double* out, unsigned count) {
    const CompileStats s = compileStats();
    const double v[7] = {double(s.cpuNs) / 1e6, double(s.translateNs) / 1e6, double(s.foldNs) / 1e6, double(s.memoHits), double(s.seedHits),
                         double(s.hits), double(s.misses)};
    unsigned n = 0;
    for (; out != nullptr && n < count && n < 7; n++) out[n] = v[n];
    return n;
}

const char* hakios_metal_cache_key(void) { return stageCacheKeyText(); }

void hakios_metal_cache_rewarm(int (*busy)(void*), void* ctx, unsigned out[5]) {
    const RewarmCounts n = stageCacheRewarm(busy, ctx);
    if (out != nullptr) {
        out[0] = n.manifests, out[1] = n.present, out[2] = n.made, out[3] = n.failed, out[4] = n.unreadable;
    }
}

void hakios_metal_pass_splits(unsigned long long out[4]) {
    uint64_t v[4];
    CommandBuffer::passSplits(v);
    for (int i = 0; i < 4; i++) out[i] = v[i];
}

void hakios_metal_xr_stats(unsigned long long out[10]) {
    uint64_t v[10];
    CommandBuffer::xrStats(v);
    for (int i = 0; i < 10; i++) out[i] = v[i];
}

void hakios_metal_ycbcr_stats(unsigned long long out[8]) {
    uint64_t v[8];
    CommandBuffer::ycbcrStats(v);
    for (int i = 0; i < 8; i++) out[i] = v[i];
}

int hakios_metal_ycbcr_mode(void) { return Texture::ycbcrMode(); }

void hakios_metal_ycbcr_convert(const void* luma, uint64_t lumaRow, const void* chroma, uint64_t chromaRow, unsigned width, unsigned height,
                                unsigned matrix, int full, int planes, void* out, uint64_t outRow) {
    Texture::ycbcrConvertRows(static_cast<const uint8_t*>(luma), lumaRow, static_cast<const uint8_t*>(chroma), chromaRow, width, height, int(matrix),
                              full != 0, planes != 0, static_cast<uint8_t*>(out), outRow);
}

void hakios_metal_texture_xr_touch(hakios_metal_texture* t, uint64_t seed) {   // (redfin xrreuse)
    if (t != nullptr && t->texture != nullptr) t->texture->xrTouch(seed);
}

int hakios_metal_xr_reuse_mode(void) { return Texture::xrReuseMode(); }

void hakios_metal_xr_reuse_stats(unsigned long long out[6]) {
    uint64_t v[6];
    Texture::xrReuseStats(v);
    for (int i = 0; i < 6; i++) out[i] = v[i];
}

void hakios_metal_xr_gpu_stats(unsigned long long out[6]) {
    uint64_t v[6];
    CommandBuffer::xrGpuStats(v);
    for (int i = 0; i < 6; i++) out[i] = v[i];
}

void hakios_metal_set_notice(void (*fn)(const char*)) { render::setNotice(fn); }

hakios_metal_library* hakios_metal_library_open(const void* data, size_t size) {
    auto* l = new hakios_metal_library;
    l->bytes.assign(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + size);
    if (!l->lib.parse(l->bytes.data(), l->bytes.size())) {
        failed(l->lib.why());
        delete l;
        return nullptr;
    }
    return l;
}

void hakios_metal_library_free(hakios_metal_library* l) { delete l; }
unsigned hakios_metal_library_count(hakios_metal_library* l) { return unsigned(l->lib.functions().size()); }

const char* hakios_metal_library_name(hakios_metal_library* l, unsigned i) {
    return i < l->lib.functions().size() ? l->lib.functions()[i].name.c_str() : nullptr;
}

int hakios_metal_library_type(hakios_metal_library* l, unsigned i) {
    return i < l->lib.functions().size() ? int(l->lib.functions()[i].type) : -1;
}

hakios_metal_kernel* hakios_metal_kernel_compile_bitcode(const void* bitcode, size_t size) {
    return hakios_metal_kernel_compile_bitcode_constants(bitcode, size, nullptr, 0);
}

hakios_metal_kernel* hakios_metal_kernel_compile_bitcode_constants(const void* bitcode, size_t size, const hakios_metal_constant* constants, unsigned count) {
    std::string why;
    std::unique_ptr<CompiledKernel> k = compileAir(bitcode, size, &why, constantsOf(constants, count));
    if (k == nullptr) {
        failed(why);
        return nullptr;
    }
    auto* r = new hakios_metal_kernel;
    r->kernel = std::move(k);
    if (bitcode != nullptr && size != 0) {
        const auto* bp = static_cast<const uint8_t*>(bitcode);
        r->bitcode.assign(bp, bp + size);
    }
    r->constants = constantsOf(constants, count);
    return r;
}

hakios_metal_kernel* hakios_metal_kernel_compile(hakios_metal_library* l, const char* function) {
    const MetalFunction* f = l->lib.find(function != nullptr ? function : "");
    const uint8_t* bytes = nullptr;
    uint64_t length = 0;
    if (f == nullptr || !l->lib.bitcode(*f, &bytes, &length)) {
        failed(std::string("no function ") + (function ? function : "(null)") + " in the library's " + std::to_string(l->lib.functions().size()));
        return nullptr;
    }
    if (f->type != MetalFunction::kKernel) {
        failed(std::string(function) + " is not a kernel (TYPE " + std::to_string(f->type) + "); only those run here yet");
        return nullptr;
    }
    return hakios_metal_kernel_compile_bitcode(bytes, size_t(length));
}

void hakios_metal_kernel_free(hakios_metal_kernel* k) { delete k; }
const char* hakios_metal_kernel_name(hakios_metal_kernel* k) { return k->kernel->name.c_str(); }
unsigned hakios_metal_kernel_resource_count(hakios_metal_kernel* k) { return unsigned(k->kernel->resources.size()); }

uint64_t hakios_metal_device_allocated_bytes(hakios_metal_device* d) { return d != nullptr && d->gpu ? d->gpu->allocatedBytes() : 0; }

uint64_t hakios_metal_device_trim(hakios_metal_device* d) {
    if (d == nullptr || d->gpu == nullptr) return 0;
    return trimQueuesForGpu(*d->gpu, true) + d->gpu->cacheDrop(0) + d->gpu->heapTrim(true);
}

unsigned hakios_metal_buffer_set_purgeable(hakios_metal_buffer* b, unsigned state) {
    if (b == nullptr || !purgeOn()) return kPurgeNonVolatile;
    if (state == kPurgeKeepCurrent) {
        if (b->purge == nullptr) return kPurgeNonVolatile;
        std::lock_guard<std::mutex> g(b->purge->m);
        return b->purge->state;
    }
    if (!b->canPurge || b->dev == nullptr) return kPurgeNonVolatile;
    if (b->purge == nullptr) {
        if (state == kPurgeNonVolatile) return kPurgeNonVolatile;
        auto pm = std::make_shared<PurgeBuf>();
        pm->dev = b->dev;
        pm->length = b->length;
        pm->bufCache = b->bufCache;
        pm->exposed = b->exposed;
        pm->state = kPurgeNonVolatile;
        pm->buf = b->buffer;
        b->purge = pm;
    }
    unsigned prev = kPurgeNonVolatile;
    bool registerVolatile = false;
    {
        std::lock_guard<std::mutex> g(b->purge->m);
        prev = b->purge->state;
        if (state == kPurgeEmpty) {
            // (GPU-11) Empty: immediately discard backing if no command buffer or view holds it (use_count == 1
            // besides b->buffer, which we clear together). Even if exposed earlier, Metal's contract invalidates
            // contents on explicit Empty; guard exposed on automatic Volatile pressure purge.
            b->buffer.reset();
            if (b->purge->buf != nullptr && b->purge->buf.use_count() == 1) {
                b->purge->buf.reset();
                b->purge->exposed = false;
                b->exposed = false;
                b->purge->state = kPurgeEmpty;
            } else if (b->purge->buf == nullptr) {
                b->purge->state = kPurgeEmpty;
            } else {
                b->purge->state = kPurgeVolatile;
                registerVolatile = true;
            }
        } else if (state == kPurgeVolatile) {
            b->buffer.reset();   // purge->buf holds the sole reference while Volatile so use_count()==1 detects idle
            if (b->purge->buf == nullptr) {
                b->purge->state = kPurgeEmpty;
            } else {
                b->purge->state = kPurgeVolatile;
                registerVolatile = true;
            }
        } else if (state == kPurgeNonVolatile) {
            if (b->purge->buf == nullptr && b->purge->dev != nullptr && b->purge->dev->gpu != nullptr) {
                std::string why;
                b->purge->buf = newBuffer(*b->purge->dev->gpu, b->purge->length ? b->purge->length : 1, &why, kPoolApp, b->purge->bufCache);
                if (b->purge->buf != nullptr && b->purge->buf->contents() != nullptr) {
                    memset(b->purge->buf->contents(), 0, size_t(b->purge->buf->length()));
                }
                b->buffer = b->purge->buf;
                b->purge->state = kPurgeNonVolatile;
                return kPurgeEmpty;
            }
            b->buffer = b->purge->buf;
            b->purge->state = kPurgeNonVolatile;
        }
    }
    if (registerVolatile && b->dev != nullptr) {
        std::lock_guard<std::mutex> dg(b->dev->purgeLock);
        b->dev->volatileBufs.push_back(b->purge);
    }
    return prev;
}

unsigned hakios_metal_texture_set_purgeable(hakios_metal_texture* t, unsigned state) {
    if (t == nullptr || !purgeOn()) return kPurgeNonVolatile;
    if (state == kPurgeKeepCurrent) {
        if (t->purge == nullptr) return kPurgeNonVolatile;
        std::lock_guard<std::mutex> g(t->purge->m);
        return t->purge->state;
    }
    if (!t->canPurge || t->dev == nullptr) return kPurgeNonVolatile;
    if (t->purge == nullptr) {
        if (state == kPurgeNonVolatile) return kPurgeNonVolatile;
        auto pm = std::make_shared<PurgeTex>();
        pm->dev = t->dev;
        pm->desc = t->desc;
        pm->allocBytes = t->allocBytes;
        pm->bytesPerRow = t->bytesPerRow;
        pm->resId = t->resId;
        pm->bpp = t->bpp;
        pm->origin = t->origin;
        pm->exposed = t->exposed;
        pm->state = kPurgeNonVolatile;
        pm->tex = t->texture;
        t->purge = pm;
    }
    unsigned prev = kPurgeNonVolatile;
    bool registerVolatile = false;
    {
        std::lock_guard<std::mutex> g(t->purge->m);
        prev = t->purge->state;
        if (state == kPurgeEmpty) {
            t->texture.reset();
            const bool sole = t->purge->tex != nullptr && t->purge->tex.use_count() == 1 &&
                              (t->purge->tex->buffer() == nullptr || t->purge->tex->buffer().use_count() == 1);
            if (sole && !t->purge->exposed) {
                t->purge->tex.reset();
                t->purge->state = kPurgeEmpty;
            } else if (t->purge->tex == nullptr) {
                t->purge->state = kPurgeEmpty;
            } else {
                t->purge->state = kPurgeVolatile;
                registerVolatile = true;
            }
        } else if (state == kPurgeVolatile) {
            t->texture.reset();   // purge->tex holds the sole reference while Volatile so use_count()==1 detects idle
            if (t->purge->tex == nullptr) {
                t->purge->state = kPurgeEmpty;
            } else {
                t->purge->state = kPurgeVolatile;
                registerVolatile = true;
            }
        } else if (state == kPurgeNonVolatile) {
            if (t->purge->tex == nullptr && t->purge->dev != nullptr && t->purge->dev->gpu != nullptr) {
                std::string why;
                t->purge->tex = Texture::make(*t->purge->dev->gpu, t->purge->desc, &why);
                if (t->purge->tex != nullptr && t->purge->tex->buffer() != nullptr && t->purge->tex->buffer()->contents() != nullptr) {
                    memset(t->purge->tex->buffer()->contents(), 0, size_t(t->purge->tex->buffer()->length()));
                }
                t->texture = t->purge->tex;
                t->purge->state = kPurgeNonVolatile;
                return kPurgeEmpty;
            }
            t->texture = t->purge->tex;
            t->purge->state = kPurgeNonVolatile;
        }
    }
    if (registerVolatile && t->dev != nullptr) {
        std::lock_guard<std::mutex> dg(t->dev->purgeLock);
        t->dev->volatileTexs.push_back(t->purge);
    }
    return prev;
}

}  // extern "C"
uint64_t purgeVolatileOnly(hakios_metal_device* d, unsigned* purgedCount) {
    uint64_t freed = 0;
    unsigned count = 0;
    if (d != nullptr && purgeOn()) {
        std::vector<std::shared_ptr<PurgeBuf>> bs;
        std::vector<std::shared_ptr<PurgeTex>> ts;
        {
            std::lock_guard<std::mutex> dg(d->purgeLock);
            std::vector<std::weak_ptr<PurgeBuf>> keepB;
            for (auto& w : d->volatileBufs) {
                if (auto p = w.lock()) { bs.push_back(p); keepB.push_back(w); }
            }
            d->volatileBufs.swap(keepB);
            std::vector<std::weak_ptr<PurgeTex>> keepT;
            for (auto& w : d->volatileTexs) {
                if (auto p = w.lock()) { ts.push_back(p); keepT.push_back(w); }
            }
            d->volatileTexs.swap(keepT);
        }
        for (auto& p : bs) {
            std::lock_guard<std::mutex> g(p->m);
            if (p->state == kPurgeVolatile && !p->exposed && p->buf != nullptr && p->buf.use_count() == 1) {
                freed += p->buf->length();
                p->buf.reset();
                p->state = kPurgeEmpty;
                count++;
            }
        }
        for (auto& p : ts) {
            std::lock_guard<std::mutex> g(p->m);
            const bool sole = p->tex != nullptr && p->tex.use_count() == 1 &&
                              (p->tex->buffer() == nullptr || p->tex->buffer().use_count() == 1);
            if (p->state == kPurgeVolatile && !p->exposed && sole) {
                freed += p->allocBytes;
                p->tex.reset();
                p->state = kPurgeEmpty;
                count++;
            }
        }
    }
    if (purgedCount != nullptr) *purgedCount = count;
    return freed;
}

uint64_t poolPurgeForGpu(Gpu& gpu) {
    hakios_metal_device* target = nullptr;
    {
        DeviceRegistry& r = devRegistry();
        std::lock_guard<std::mutex> rg(r.m);
        for (hakios_metal_device* d : r.devs) {
            if (d != nullptr && d->gpu.get() == &gpu) { target = d; break; }
        }
    }
    uint64_t freed = target != nullptr ? purgeVolatileOnly(target, nullptr) : 0;
    freed += Texture::purgeDecodedCopies(0);   // (GPU-16) drop all idle XR/YCbCr copies on OOM
    freed += gpu.cacheDrop(0) + gpu.heapTrim(true);
    return freed;
}
extern "C" {

uint64_t hakios_metal_device_purge(hakios_metal_device* d, unsigned* purgedCount, uint64_t* trimmedBytes) {
    unsigned count = 0;
    const uint64_t freed = purgeVolatileOnly(d, &count) + Texture::purgeDecodedCopies(0);
    const uint64_t trimmed = hakios_metal_device_trim(d);
    if (purgedCount != nullptr) *purgedCount = count;
    if (trimmedBytes != nullptr) *trimmedBytes = trimmed;
    return freed;
}


int hakios_metal_argument_buffer_layout(const void* bitcode, size_t size, unsigned set, unsigned* ids, unsigned* offsets, unsigned max) {
    std::vector<std::pair<uint32_t, uint32_t>> members;
    std::string why;
    if (!argumentBufferLayout(bitcode, size, set, &members, &why)) {
        failed(why);
        return -1;
    }
    for (unsigned i = 0; i < members.size() && i < max; i++) {
        if (ids) ids[i] = members[i].first;
        if (offsets) offsets[i] = members[i].second;
    }
    return int(members.size());
}

int hakios_metal_kernel_resource(hakios_metal_kernel* k, unsigned i, unsigned* kind, unsigned* index, unsigned* sizeBytes) {
    if (i >= k->kernel->resources.size()) return -1;
    const Resource& r = k->kernel->resources[i];
    if (kind) *kind = unsigned(r.kind);   // Resource::Kind is numbered as hakios_metal_resource_kind is
    if (index) *index = r.index;
    if (sizeBytes) *sizeBytes = r.sizeBytes;
    return 0;
}

void hakios_metal_kernel_threadgroup_size(hakios_metal_kernel* k, unsigned size[3]) {
    for (int i = 0; i < 3; i++) size[i] = k->kernel->kernel.localSizeVariable ? 0 : k->kernel->kernel.localSize[i];
}

unsigned hakios_metal_kernel_max_threads(hakios_metal_kernel*) { return compute::kMaxLocalThreads; }
unsigned hakios_metal_kernel_execution_width(hakios_metal_kernel* k) { return k->kernel->kernel.doubleThreadsize ? 128 : 64; }
unsigned hakios_metal_kernel_threadgroup_memory(hakios_metal_kernel* k) { return k->kernel->threadgroupBytes; }

hakios_metal_buffer* hakios_metal_buffer_new(hakios_metal_device* d, uint64_t length) {
    static const bool bufCache = [] { const char* e = getenv("HM_BUF_CACHE"); return e != nullptr && atoi(e) != 0; }();
    std::string why;
    auto b = newBuffer(*d->gpu, length ? length : 1, &why, kPoolApp, bufCache);
    if (b == nullptr) {
        failed(why);
        return nullptr;
    }
    auto* r = new hakios_metal_buffer;
    r->dev = d;
    r->length = b->length();
    r->bufCache = bufCache;
    r->canPurge = (r->length >= kPurgeMinBytes);
    r->buffer = std::move(b);
    return r;
}

hakios_metal_buffer* hakios_metal_buffer_new_user_memory(hakios_metal_device* d, void* bytes, uint64_t length,
                                                         unsigned flags, void (*on_free)(void*), void* ctx) {
    if (d == nullptr || bytes == nullptr || length == 0) return nullptr;
    int err = 0;
    auto bo = d->gpu->userMemoryBo(bytes, length, flags, &err);
    if (bo == nullptr) {
        return nullptr;
    }
    std::shared_ptr<Buffer> b(new Buffer(std::move(bo), length), [on_free, ctx](Buffer* x) {
        delete x;   // closeBo -> NativeAdrenoMethodBoFree (SMMU unmap + unwire) BEFORE caller deallocator runs
        if (on_free != nullptr) on_free(ctx);
    });
    auto* r = new hakios_metal_buffer;
    r->dev = d;
    r->length = length;
    r->bufCache = false;
    r->canPurge = false;
    r->buffer = std::move(b);
    return r;
}

void hakios_metal_buffer_free(hakios_metal_buffer* b) { delete b; }
void* hakios_metal_buffer_contents(hakios_metal_buffer* b) {
    markBufExposed(b);
    auto live = liveBuf(b);
    return live != nullptr ? live->contents() : nullptr;
}
uint64_t hakios_metal_buffer_length(hakios_metal_buffer* b) {
    if (b == nullptr) return 0;
    if (b->length != 0) return b->length;
    auto live = liveBuf(b);
    return live != nullptr ? live->length() : 0;
}
uint64_t hakios_metal_buffer_gpu_address(hakios_metal_buffer* b) {
    markBufExposed(b);
    auto live = liveBuf(b);
    return live != nullptr ? live->gpuAddress() : 0;
}
// (ws-hm-int12) HM_NOUC
int hakios_metal_nouc(void) { return render::noUc() ? 1 : 0; }
int hakios_metal_buffer_set_shadow(hakios_metal_buffer* b, const void* bytes, uint64_t length) {
    auto live = liveBuf(b);
    if (live == nullptr || bytes == nullptr || length == 0 || length > live->length()) return -1;
    live->setShadow(bytes, length);
    return 0;
}
int hakios_metal_buffer_set_shadow_at(hakios_metal_buffer* b, uint64_t offset, const void* bytes, uint64_t length) {
    auto live = liveBuf(b);
    if (live == nullptr || bytes == nullptr || length == 0 || offset > live->length() || length > live->length() - offset) return -1;
    live->setShadowAt(offset, bytes, length);
    return 0;
}
const void* hakios_metal_buffer_read(hakios_metal_buffer* b, uint64_t offset, uint64_t length, void* scratch) {
    auto live = liveBuf(b);
    return live != nullptr ? render::cpuRead(live.get(), offset, length, scratch) : nullptr;
}
void hakios_metal_uc_stats(uint64_t out[6]) { render::ucReadStats(out); }

// --- textures and samplers ---------------------------------------------------------------------------------------------

hakios_metal_texture* hakios_metal_texture_new(hakios_metal_device* d, unsigned type, unsigned pixelFormat, unsigned width, unsigned height,
                                               unsigned usage) {
    return hakios_metal_texture_new_levels(d, type, pixelFormat, width, height, 1, usage);
}

unsigned hakios_metal_texture_levels(hakios_metal_texture* t) { return t->purge != nullptr ? t->desc.mipLevels : t->texture->levels(); }

hakios_metal_texture* hakios_metal_texture_new_3d(hakios_metal_device* d, unsigned pixelFormat, unsigned width, unsigned height, unsigned depth,
                                                  unsigned usage) {
    TextureDesc desc;
    desc.type = TextureType::k3D;
    desc.format = PixelFormat(pixelFormat);
    desc.width = width;
    desc.height = height;
    desc.depth = depth;
    desc.usage = usage;
    std::string why;
    std::shared_ptr<Texture> t = Texture::make(*d->gpu, desc, &why);
    if (t == nullptr) {
        failed(why);
        return nullptr;
    }
    return wrapOwnTexture(d, desc, std::move(t));
}

hakios_metal_texture* hakios_metal_texture_new_array(hakios_metal_device* d, unsigned pixelFormat, unsigned width, unsigned height, unsigned layers,
                                                     unsigned usage) {
    TextureDesc desc;
    desc.type = TextureType::k2DArray;
    desc.format = PixelFormat(pixelFormat);
    desc.width = width;
    desc.height = height;
    desc.depth = layers;
    desc.usage = usage;
    std::string why;
    std::shared_ptr<Texture> t = Texture::make(*d->gpu, desc, &why);
    if (t == nullptr) {
        failed(why);
        return nullptr;
    }
    return wrapOwnTexture(d, desc, std::move(t));
}

hakios_metal_texture* hakios_metal_texture_new_layers(hakios_metal_device* d, unsigned type, unsigned pixelFormat, unsigned width, unsigned height,
                                                      unsigned layers, unsigned usage) {
    TextureDesc desc;
    desc.type = TextureType(type);
    desc.format = PixelFormat(pixelFormat);
    desc.width = width;
    desc.height = height;
    desc.depth = layers;
    desc.usage = usage;
    std::string why;
    std::shared_ptr<Texture> t = Texture::make(*d->gpu, desc, &why);
    if (t == nullptr) {
        failed(why);
        return nullptr;
    }
    return wrapOwnTexture(d, desc, std::move(t));
}

hakios_metal_texture* hakios_metal_texture_new_layered(hakios_metal_device* d, unsigned type, unsigned pixelFormat, unsigned width, unsigned height,
                                                       unsigned layers, unsigned levels, unsigned usage) {
    TextureDesc desc;
    desc.type = TextureType(type);
    desc.format = PixelFormat(pixelFormat);
    desc.width = width;
    desc.height = height;
    desc.depth = layers;
    desc.mipLevels = levels;
    desc.usage = usage;
    std::string why;
    std::shared_ptr<Texture> t = Texture::make(*d->gpu, desc, &why);
    if (t == nullptr) {
        failed(why);
        return nullptr;
    }
    return wrapOwnTexture(d, desc, std::move(t));
}

hakios_metal_texture* hakios_metal_texture_new_cube(hakios_metal_device* d, unsigned pixelFormat, unsigned size, unsigned usage) {
    TextureDesc desc;
    desc.type = TextureType::kCube;
    desc.format = PixelFormat(pixelFormat);
    desc.width = desc.height = size;
    desc.depth = 6;
    desc.usage = usage;
    std::string why;
    std::shared_ptr<Texture> t = Texture::make(*d->gpu, desc, &why);
    if (t == nullptr) {
        failed(why);
        return nullptr;
    }
    return wrapOwnTexture(d, desc, std::move(t));
}

hakios_metal_texture* hakios_metal_texture_new_multisample(hakios_metal_device* d, unsigned pixelFormat, unsigned width, unsigned height, unsigned samples,
                                                          unsigned usage) {
    TextureDesc desc;
    desc.type = TextureType::k2DMultisample;
    desc.format = PixelFormat(pixelFormat);
    desc.width = width;
    desc.height = height;
    desc.samples = samples;
    desc.usage = usage;
    std::string why;
    std::shared_ptr<Texture> t = Texture::make(*d->gpu, desc, &why);
    if (t == nullptr) {
        failed(why);
        return nullptr;
    }
    return wrapOwnTexture(d, desc, std::move(t));
}

unsigned hakios_metal_texture_samples(hakios_metal_texture* t) { return t->purge != nullptr ? t->desc.samples : t->texture->samples(); }
unsigned hakios_metal_texture_depth(hakios_metal_texture* t) { return t->purge != nullptr ? t->desc.depth : t->texture->depth(); }

int hakios_metal_texture_replace_3d(hakios_metal_texture* t, unsigned level, unsigned x, unsigned y, unsigned z, unsigned w, unsigned h, unsigned d, const void* bytes,
                                    uint64_t bytesPerRow, uint64_t bytesPerImage) {
    std::string why;
    if (!liveTex(t)->replaceSlices(level, x, y, z, w, h, d, bytes, bytesPerRow, bytesPerImage, &why)) {
        failed(why);
        return -1;
    }
    return 0;
}

int hakios_metal_texture_read_3d(hakios_metal_texture* t, unsigned level, unsigned x, unsigned y, unsigned z, unsigned w, unsigned h, unsigned d, void* bytes,
                                 uint64_t bytesPerRow, uint64_t bytesPerImage) {
    std::string why;
    if (!liveTex(t)->readSlices(level, x, y, z, w, h, d, bytes, bytesPerRow, bytesPerImage, &why)) {
        failed(why);
        return -1;
    }
    return 0;
}

hakios_metal_texture* hakios_metal_texture_new_levels(hakios_metal_device* d, unsigned type, unsigned pixelFormat, unsigned width, unsigned height,
                                                      unsigned levels, unsigned usage) {
    TextureDesc desc;
    desc.mipLevels = levels;
    desc.type = TextureType(type);           // Metal's own numbers, as the header says: an unknown one is refused by name
    desc.format = PixelFormat(pixelFormat);
    desc.width = width;
    desc.height = height;
    desc.usage = usage;
    std::string why;
    const int64_t trT0 = hakios::trace::nowNs();   // (redfin hm-trace)
    std::shared_ptr<Texture> t = Texture::make(*d->gpu, desc, &why);
    if (t == nullptr) {
        failed(why);
        return nullptr;
    }
    if (hakios::trace::on()) {
        const uint64_t bytes = t->buffer() != nullptr ? t->buffer()->length() : 0;
        if (bytes >= hakios::trace::bigBytes() || (usage & 4u) != 0)   // (4: MTLTextureUsageRenderTarget)
            hakios::trace::event((usage & 4u) != 0 ? (t->buffer() != nullptr && t->buffer()->reused() ? "rt-reuse" : "rt-new") : "texture-new",   // (ws-hm-pool)
                                 std::to_string(width) + "x" + std::to_string(height) + " fmt " + std::to_string(pixelFormat) + " levels " + std::to_string(levels),
                                 trT0, hakios::trace::nowNs() - trT0, bytes);
    }
    return wrapOwnTexture(d, desc, std::move(t));
}

unsigned hakios_metal_texture_origin(hakios_metal_texture* t) {
    if (t->purge != nullptr) return t->origin;
    const Texture& x = *t->texture;
    return x.compressed() ? 3 : x.overBufferRows() ? 2 : x.surface() != 0 ? 1 : 0;
}

hakios_metal_texture* hakios_metal_texture_new_compressed(hakios_metal_device* d, unsigned pixelFormat, unsigned width, unsigned height, unsigned usage) {
    TextureDesc desc;
    desc.format = PixelFormat(pixelFormat);
    desc.width = width;
    desc.height = height;
    desc.usage = usage;
    desc.compressed = true;
    std::string why;
    std::shared_ptr<Texture> t = Texture::make(*d->gpu, desc, &why);
    if (t == nullptr) {
        failed(why);
        return nullptr;
    }
    return wrapOwnTexture(d, desc, std::move(t));
}

namespace {
hakios_metal_texture* textureOverSurface(hakios_metal_device* d, unsigned surfaceId, unsigned plane, unsigned pixelFormat, unsigned width, unsigned height,
                                         unsigned usage, const Texture::SurfacePlane* chroma) {
    if (plane != 0) {
        failed("plane " + std::to_string(plane) + " of IOSurface " + std::to_string(surfaceId) + ": a single-plane surface (plane 0) is what is served");
        return nullptr;
    }
    TextureDesc desc;
    desc.format = PixelFormat(pixelFormat);
    desc.width = width;
    desc.height = height;
    desc.usage = usage;
    std::string why;
    std::shared_ptr<Texture> t = Texture::wrapSurface(*d->gpu, surfaceId, desc, &why, chroma);
    if (t == nullptr) {
        failed(why);
        return nullptr;
    }
    auto* r = new hakios_metal_texture;
    r->texture = std::move(t);
    return r;
}
}  // namespace

hakios_metal_texture* hakios_metal_texture_new_iosurface(hakios_metal_device* d, unsigned surfaceId, unsigned plane, unsigned pixelFormat, unsigned width,
                                                         unsigned height, unsigned usage) {
    return textureOverSurface(d, surfaceId, plane, pixelFormat, width, height, usage, nullptr);
}

hakios_metal_texture* hakios_metal_texture_new_iosurface2(hakios_metal_device* d, unsigned surfaceId, unsigned plane, unsigned pixelFormat, unsigned width,
                                                          unsigned height, unsigned usage, uint64_t chromaOffset, unsigned chromaRowBytes) {
    const Texture::SurfacePlane chroma{chromaOffset, chromaRowBytes};
    return textureOverSurface(d, surfaceId, plane, pixelFormat, width, height, usage, &chroma);
}

hakios_metal_texture* hakios_metal_texture_new_iosurface_plane(hakios_metal_device* d, unsigned surfaceId, unsigned plane, unsigned pixelFormat,
                                                               unsigned width, unsigned height, unsigned usage, uint64_t planeOffset,
                                                               unsigned planeRowBytes, unsigned planeWidth, unsigned planeHeight,
                                                               unsigned planeElementBytes) {
    TextureDesc desc;
    desc.format = PixelFormat(pixelFormat);
    desc.width = width;
    desc.height = height;
    desc.usage = usage;
    const Texture::PlaneRows rows{planeOffset, planeRowBytes, planeWidth, planeHeight, planeElementBytes};
    std::string why;
    std::shared_ptr<Texture> t = Texture::wrapSurfacePlane(*d->gpu, surfaceId, plane, desc, rows, &why);
    if (t == nullptr) {
        failed(why);
        return nullptr;
    }
    auto* r = new hakios_metal_texture;
    r->texture = std::move(t);
    return r;
}

hakios_metal_texture* hakios_metal_texture_new_ycbcr(hakios_metal_device* d, unsigned surfaceId, unsigned width, unsigned height, uint64_t lumaOffset,
                                                     unsigned lumaRow, uint64_t chromaOffset, unsigned chromaRow, unsigned matrix, int full, int planes) {
    Texture::Ycbcr yc;
    yc.matrix = uint8_t(matrix > 255 ? 0 : matrix);
    yc.full = (full & 1) != 0;
    yc.chromaLoc = uint8_t((full >> 2) & 3);
    yc.planes = uint8_t(planes > 255 ? 0 : planes);
    yc.lumaOffset = lumaOffset;
    yc.lumaRow = lumaRow;
    yc.chromaOffset = chromaOffset;
    yc.chromaRow = chromaRow;
    std::string why;
    // (GPU-23 / GPU-26) Native in-place YCbCr sampling (default on; HM_YCBCR=decode or HM_YCBCR_TP=0 disables):
    //   planes == 1 (540): FMT6_R8_G8B8_2PLANE_420_UNORM + swizzle (Cr, Y, Cb, 1)
    //   planes == 0 (500): FMT6_R8_G8B8_2PLANE_420_UNORM + NIR YUV->RGB lowering
    //   planes == 2/3 (P010 543/505): R16Unorm + RG16Unorm plane views + NIR lowering
    if (Texture::ycbcrTpMode() != 0 && (yc.planes == 1 || (hasCompiler() && (yc.planes == 0 || yc.planes == 2 || yc.planes == 3)))) {
        std::string whyTp;
        std::shared_ptr<Texture> v;
        int kind = 540;
        if (yc.planes == 1) {
            v = Texture::wrapSurface540(*d->gpu, surfaceId, width, height, yc, &whyTp);
            kind = 540;
        } else if (yc.planes == 0) {
            v = Texture::wrapSurface500(*d->gpu, surfaceId, width, height, yc, &whyTp);
            kind = 500;
        } else {
            v = Texture::wrapSurfaceP010(*d->gpu, surfaceId, width, height, yc, &whyTp);
            kind = yc.planes == 2 ? 543 : 505;
        }
        Texture::ycbcrTpCount(v != nullptr, &whyTp, kind);
        if (v != nullptr) {
            auto* r = new hakios_metal_texture;
            r->texture = std::move(v);
            return r;
        }
    }
    std::shared_ptr<Texture> t = Texture::wrapSurfaceYcbcr(*d->gpu, surfaceId, width, height, yc, &why);
    if (t == nullptr) {
        failed(why);
        return nullptr;
    }
    auto* r = new hakios_metal_texture;
    r->texture = std::move(t);
    return r;
}

void hakios_metal_texture_ycbcr_touch(hakios_metal_texture* t, uint64_t gen) {
    if (t != nullptr && t->texture != nullptr) t->texture->ycbcrTouch(gen);
}

hakios_metal_texture* hakios_metal_texture_new_buffer(hakios_metal_buffer* b, unsigned type, unsigned pixelFormat, unsigned width, unsigned height, unsigned usage,
                                                      uint64_t offset, uint64_t bytesPerRow) {
    TextureDesc desc;
    desc.type = TextureType(type);
    desc.format = PixelFormat(pixelFormat);
    desc.width = width;
    desc.height = height;
    desc.usage = usage;
    std::string why;
    markBufExposed(b);
    std::shared_ptr<Texture> t = Texture::overBuffer(liveBuf(b), offset, bytesPerRow, desc, &why);
    if (t == nullptr) {
        failed(why);
        return nullptr;
    }
    auto* r = new hakios_metal_texture;
    r->texture = std::move(t);
    return r;
}

hakios_metal_texture* hakios_metal_texture_new_view(hakios_metal_texture* t, unsigned pixelFormat, unsigned type, unsigned baseLevel, unsigned levels,
                                                    unsigned baseSlice, unsigned slices) {
    std::string why;
    markTexExposed(t);
    std::shared_ptr<Texture> v = Texture::view(liveTex(t), PixelFormat(pixelFormat), TextureType(type), baseLevel, levels, baseSlice, slices, &why);
    if (v == nullptr) {
        failed(why);
        return nullptr;
    }
    auto* r = new hakios_metal_texture;
    r->texture = std::move(v);
    return r;
}

hakios_metal_texture* hakios_metal_texture_new_swizzled(hakios_metal_texture* t, unsigned red, unsigned green, unsigned blue, unsigned alpha) {
    std::string why;
    const uint8_t s[4] = {uint8_t(red > 255 ? 255 : red), uint8_t(green > 255 ? 255 : green), uint8_t(blue > 255 ? 255 : blue),
                          uint8_t(alpha > 255 ? 255 : alpha)};
    markTexExposed(t);
    std::shared_ptr<Texture> v = Texture::swizzled(liveTex(t), s, &why);
    if (v == nullptr) {
        failed(why);
        return nullptr;
    }
    auto* r = new hakios_metal_texture;
    r->texture = std::move(v);
    return r;
}

int hakios_metal_texture_plan_bytes(unsigned type, unsigned pixelFormat, unsigned width, unsigned height, unsigned depth, unsigned levels, unsigned samples,
                                    unsigned usage, uint64_t* bytes) {
    TextureDesc d;
    d.type = TextureType(type);
    d.format = PixelFormat(pixelFormat);
    d.width = width;
    d.height = height;
    d.depth = depth;
    d.mipLevels = levels;
    d.samples = samples;
    d.usage = usage;
    const FormatInfo* info = nullptr;
    uint64_t pitch = 0;
    std::string why;
    if (!Texture::plan(d, &info, &pitch, bytes, &why)) {
        failed(why);
        return -1;
    }
    return 0;
}

hakios_metal_texture* hakios_metal_texture_new_memoryless(hakios_metal_device* d, unsigned type, unsigned pixelFormat,
                                                          unsigned width, unsigned height, unsigned mipLevels,
                                                          unsigned samples, unsigned usage, int compressed) {
    if (d == nullptr || d->gpu == nullptr) {
        failed("no device");
        return nullptr;
    }
    TextureDesc desc;
    desc.type = TextureType(type);
    desc.format = PixelFormat(pixelFormat);
    desc.width = width;
    desc.height = height;
    desc.mipLevels = mipLevels;
    desc.samples = samples;
    desc.usage = usage;
    desc.compressed = compressed != 0;
    if (!memlessLazyOn()) {
        std::string why;
        std::shared_ptr<Texture> t = Texture::make(*d->gpu, desc, &why);
        if (t == nullptr) { failed(why); return nullptr; }
        t->setMemoryless(true);
        hakios_metal_texture* r = wrapOwnTexture(d, desc, std::move(t));
        if (r != nullptr) r->canPurge = false;
        return r;
    }
    // (GPU-13) Validate with Texture::plan (exact parity with Texture::make: e.g. multisample Depth32Float_Stencil8
    // must fail here so HM_MSAA_FALLBACK downgrades it to 1-sample instead of failing later in liveTex and dropping draws).
    const FormatInfo* fi = nullptr;
    uint64_t pitch = 0, plannedBytes = 0;
    std::string why;
    if (!Texture::plan(desc, &fi, &pitch, &plannedBytes, &why)) {
        failed(why);
        return nullptr;
    }
    if (desc.compressed &&
        (desc.type != TextureType::k2D || desc.mipLevels != 1 || desc.samples != 1 || (desc.usage & kTextureUsageWrite) != 0 ||
         (desc.format != PixelFormat::kRGBA8Unorm && desc.format != PixelFormat::kBGRA8Unorm &&
          desc.format != PixelFormat::kRGBA8UnormSrgb && desc.format != PixelFormat::kBGRA8UnormSrgb))) {
        failed(std::string("a compressed ") + fi->name + " texture: one level of 2D, single-sampled RGBA8Unorm or BGRA8Unorm (or sRGB), not shader-written, is what is served");
        return nullptr;
    }
    const bool ms = desc.type == TextureType::k2DMultisample;
    if (desc.type != TextureType::k2D && !ms) {
        std::shared_ptr<Texture> t = Texture::make(*d->gpu, desc, &why);
        if (t == nullptr) { failed(why); return nullptr; }
        t->setMemoryless(true);
        hakios_metal_texture* r = wrapOwnTexture(d, desc, std::move(t));
        if (r != nullptr) r->canPurge = false;
        return r;
    }
    auto* r = new hakios_metal_texture();
    r->dev = d;
    r->desc = desc;
    r->bpp = fi->bytesPerPixel;
    r->bytesPerRow = pitch;
    r->allocBytes = 0;
    r->resId = gLazyTexResId.fetch_add(1, std::memory_order_relaxed);
    r->origin = desc.compressed ? 3u : 0u;
    r->canPurge = false;
    auto pm = std::make_shared<PurgeTex>();
    pm->dev = d;
    pm->desc = desc;
    pm->allocBytes = 0;
    pm->bytesPerRow = r->bytesPerRow;
    pm->resId = r->resId;
    pm->bpp = r->bpp;
    pm->origin = r->origin;
    pm->memoryless = true;
    pm->state = kPurgeNonVolatile;
    r->purge = std::move(pm);
    return r;
}

uint64_t hakios_metal_texture_allocated_bytes(hakios_metal_texture* t) {
    if (t->purge != nullptr) return t->purge->materialized.load(std::memory_order_acquire) ? t->allocBytes : (t->purge->memoryless ? 0ull : t->allocBytes);
    return t->texture->buffer()->length();
}

unsigned hakios_metal_texture_iosurface(hakios_metal_texture* t) { return t->purge != nullptr ? 0u : t->texture->surface(); }
void hakios_metal_texture_set_memoryless(hakios_metal_texture* t, int on) {   // (redfin memless)
    if (t == nullptr) return;
    if (on != 0) t->canPurge = false;
    if (t->purge != nullptr) {
        std::lock_guard<std::mutex> g(t->purge->m);
        t->purge->memoryless = on != 0;
        if (t->purge->tex != nullptr) t->purge->tex->setMemoryless(on != 0);
        return;
    }
    if (t->texture != nullptr) t->texture->setMemoryless(on != 0);
}
int hakios_metal_texture_memoryless(hakios_metal_texture* t) {
    if (t == nullptr) return 0;
    if (t->purge != nullptr) return t->purge->memoryless ? 1 : 0;
    return t->texture != nullptr && t->texture->memoryless() ? 1 : 0;
}
uint64_t hakios_metal_texture_resource_id(hakios_metal_texture* t) { return t->purge != nullptr ? t->resId : t->texture->resourceId(); }
uint64_t hakios_metal_sampler_resource_id(hakios_metal_sampler* s) { return s->sampler.id; }

void hakios_metal_texture_free(hakios_metal_texture* t) { delete t; }
void* hakios_metal_texture_contents(hakios_metal_texture* t) { markTexExposed(t); auto live = liveTex(t); return live != nullptr ? live->contents() : nullptr; }
uint64_t hakios_metal_texture_bytes_per_row(hakios_metal_texture* t) { return t->purge != nullptr ? t->bytesPerRow : t->texture->bytesPerRow(); }
uint64_t hakios_metal_texture_gpu_address(hakios_metal_texture* t) { markTexExposed(t); auto live = liveTex(t); return live != nullptr ? live->gpuAddress() : 0; }
unsigned hakios_metal_texture_width(hakios_metal_texture* t) { return t->purge != nullptr ? t->desc.width : t->texture->width(); }
unsigned hakios_metal_texture_height(hakios_metal_texture* t) { return t->purge != nullptr ? t->desc.height : t->texture->height(); }
unsigned hakios_metal_texture_format(hakios_metal_texture* t) { return t->purge != nullptr ? unsigned(t->desc.format) : unsigned(t->texture->format()); }
unsigned hakios_metal_texture_type(hakios_metal_texture* t) { return t->purge != nullptr ? unsigned(t->desc.type) : unsigned(t->texture->type()); }
unsigned hakios_metal_texture_usage(hakios_metal_texture* t) { return t->purge != nullptr ? t->desc.usage : t->texture->usage(); }
unsigned hakios_metal_texture_bytes_per_pixel(hakios_metal_texture* t) { return t->purge != nullptr ? t->bpp : t->texture->info().bytesPerPixel; }
int hakios_metal_format_block(unsigned pixelFormat, unsigned* blockW, unsigned* blockH, unsigned* bytes) {
    const FormatInfo* f = formatInfo(PixelFormat(pixelFormat));
    if (f == nullptr) {
        failed("pixel format " + std::to_string(pixelFormat) + ": not one of the formats served");
        return 0;
    }
    *blockW = f->blockW;
    *blockH = f->blockH;
    *bytes = f->bytesPerPixel;
    return 1;
}

int hakios_metal_depth16_on(void) { return depth16On() ? 1 : 0; }   // (redfin hm-int5)

int hakios_metal_texture_replace(hakios_metal_texture* t, unsigned x, unsigned y, unsigned w, unsigned h, const void* bytes, uint64_t bytesPerRow) {
    return hakios_metal_texture_replace_level(t, 0, x, y, w, h, bytes, bytesPerRow);
}

int hakios_metal_texture_replace_level(hakios_metal_texture* t, unsigned level, unsigned x, unsigned y, unsigned w, unsigned h, const void* bytes,
                                       uint64_t bytesPerRow) {
    std::string why;
    const int64_t trT0 = hakios::trace::nowNs();   // (redfin hm-trace)
    if (!liveTex(t)->replace(level, x, y, w, h, bytes, bytesPerRow, &why)) {
        failed(why);
        return -1;
    }
    if (hakios::trace::on() && uint64_t(h) * bytesPerRow >= hakios::trace::bigBytes())
        hakios::trace::event("upload", std::to_string(w) + "x" + std::to_string(h) + " level " + std::to_string(level), trT0, hakios::trace::nowNs() - trT0,
                             uint64_t(h) * bytesPerRow);
    return 0;
}

int hakios_metal_buffer_holds_region(hakios_metal_buffer* b, uint64_t offset, hakios_metal_texture* t, unsigned w, unsigned h, unsigned d,
                                     uint64_t bytesPerRow, uint64_t bytesPerImage) {
    auto bl = liveBuf(b); auto tl = liveTex(t);
    const uint64_t length = bl->length();
    uint64_t bytes = 0;
    if (!tl->sourceBytes(w, h, d, bytesPerRow, bytesPerImage, &bytes) || offset > length || bytes > length - offset) {
        failed("a copy of " + std::to_string(w) + " x " + std::to_string(h) + " x " + std::to_string(std::max(d, 1u)) + " " + tl->info().name +
               " from offset " + std::to_string(offset) + " of a " + std::to_string(length) + "-byte buffer, rows " + std::to_string(bytesPerRow) +
               " and images " + std::to_string(bytesPerImage) + " bytes apart: it reads past the buffer");
        return -1;
    }
    return 0;
}

int hakios_metal_texture_read(hakios_metal_texture* t, unsigned x, unsigned y, unsigned w, unsigned h, void* bytes, uint64_t bytesPerRow) {
    return hakios_metal_texture_read_level(t, 0, x, y, w, h, bytes, bytesPerRow);
}

int hakios_metal_texture_read_level(hakios_metal_texture* t, unsigned level, unsigned x, unsigned y, unsigned w, unsigned h, void* bytes,
                                    uint64_t bytesPerRow) {
    std::string why;
    if (!liveTex(t)->read(level, x, y, w, h, bytes, bytesPerRow, &why)) {
        failed(why);
        return -1;
    }
    return 0;
}

hakios_metal_sampler* hakios_metal_sampler_new(hakios_metal_device*, const struct hakios_metal_sampler_desc* c) {
    SamplerDesc d;
    d.minFilter = c->min_filter;
    d.magFilter = c->mag_filter;
    d.mipFilter = c->mip_filter;
    d.sAddress = c->s_address;
    d.tAddress = c->t_address;
    d.rAddress = c->r_address;
    d.normalizedCoordinates = c->normalized_coordinates != 0;
    d.lodMinClamp = c->lod_min_clamp;
    d.lodMaxClamp = c->lod_max_clamp;
    d.maxAnisotropy = c->max_anisotropy;
    d.compareFunction = c->compare_function;
    d.borderColor = c->border_color;
    auto* r = new hakios_metal_sampler;
    std::string why;
    if (!makeSampler(d, &r->sampler, &why)) {
        delete r;
        failed(why);
        return nullptr;
    }
    return r;
}

void hakios_metal_sampler_free(hakios_metal_sampler* s) { delete s; }
const uint32_t* hakios_metal_sampler_words(hakios_metal_sampler* s) { return s->sampler.words; }

int hakios_metal_kernel_resource_texture(hakios_metal_kernel* k, unsigned i, unsigned* textureType, unsigned* element, unsigned* access) {
    if (i >= k->kernel->resources.size()) return -1;
    const Resource& r = k->kernel->resources[i];
    if (r.kind != Resource::kTexture && r.kind != Resource::kImage && r.kind != Resource::kSampler) return -1;
    // MTLTextureType's numbers (MTLTexture.h) from the dimension the instructions address: 1D 0 / 1DArray 1, 2D 2 /
    // 2DArray 3, Cube 5 / CubeArray 6, 3D 7; ~0u for a sampler or a declared texture no instruction touches
    unsigned type = ~0u;
    switch (r.textureDim) {
    case kTexDim1D: type = r.textureArray ? 1 : 0; break;
    case kTexDim2D: type = r.textureArray ? 3 : 2; break;
    case kTexDimCube: type = r.textureArray ? 6 : 5; break;
    case kTexDim3D: type = 7; break;
    default: break;
    }
    // the access the instructions make, when they address the index (Kernel::textures); the declaration's otherwise
    unsigned bits = (r.read ? 1u : 0u) | (r.write ? 2u : 0u);
    if (r.kind != Resource::kSampler && r.index < kMaxTextureSlots) {
        const KernelTexture& t = k->kernel->kernel.textures[r.index];
        if (t.kind != kTexNone) bits = (t.read ? 1u : 0u) | (t.write ? 2u : 0u);
    }
    if (textureType) *textureType = type;
    if (element) *element = r.element;
    if (access) *access = bits;
    return 0;
}


}  // extern "C"
