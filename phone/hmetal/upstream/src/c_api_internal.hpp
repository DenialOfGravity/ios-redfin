// Internal shared types and helpers for c_api.cpp and c_api_resources.cpp (GPU-38).
// SPDX-License-Identifier: MIT
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <pthread.h>
#include <sched.h>
#include <deque>
#include <mutex>
#include <thread>
// hakios_metal.h over the C++ core.
#include <string>

#ifdef __APPLE__
#include <TargetConditionals.h>
#include <pthread/qos.h>
#endif

#include <cstdio>
#include <cstring>
#include <functional>
#include <optional>
#include <vector>

#include "hakios-metal/command.hpp"
#include "hakios-metal/compiler.hpp"
#include "hakios-metal/fake_gpu.hpp"
#include "hakios-metal/hakios_metal.h"
#include "hakios-metal/a6xx.hpp"
#include "hakios-metal/metallib.hpp"
#include "../tests/fixtures/null_fs_bc.hpp"
#include "hakios-metal/texture.hpp"
#include "hakios-metal/prof.hpp"
#include "hakios-metal/trace.hpp"   // (redfin hm-trace)

using namespace hakios::metal;

class Deferrer;
struct DeferTally {
    std::atomic<int> pending{0};          // jobs posted and not yet done
    std::atomic<int64_t> workNs{0};       // the thread's time on them
    std::atomic<uint32_t> jobs{0};        // posted
    std::atomic<uint32_t> depthAtCommit{0};   // jobs queued (all buffers, the one running included) when the commit was posted
};

struct hakios_metal_device;
struct hakios_metal_buffer;
struct hakios_metal_texture;
struct hakios_metal_cb;

namespace hakios::metal::capi {
extern thread_local std::string lastError;
inline const char* failed(const std::string& why) {
    lastError = why;
    return nullptr;
}
constexpr unsigned kPurgeKeepCurrent = 1;
constexpr unsigned kPurgeNonVolatile = 2;
constexpr unsigned kPurgeVolatile = 3;
constexpr unsigned kPurgeEmpty = 4;
constexpr uint64_t kPurgeMinBytes = 16384;
bool purgeOn();
bool memlessLazyOn();
extern std::atomic<uint64_t> gLazyTexResId;
}  // namespace hakios::metal::capi

using hakios::metal::capi::lastError;
using hakios::metal::capi::failed;
using hakios::metal::capi::kPurgeKeepCurrent;
using hakios::metal::capi::kPurgeNonVolatile;
using hakios::metal::capi::kPurgeVolatile;
using hakios::metal::capi::kPurgeEmpty;
using hakios::metal::capi::kPurgeMinBytes;
using hakios::metal::capi::purgeOn;
using hakios::metal::capi::memlessLazyOn;
using hakios::metal::capi::gLazyTexResId;

struct PurgeBuf {
    std::mutex m;
    hakios_metal_device* dev = nullptr;
    uint64_t length = 0;
    bool bufCache = false;
    bool exposed = false;
    unsigned state = kPurgeNonVolatile;
    std::shared_ptr<Buffer> buf;
};

struct PurgeTex {
    std::mutex m;
    hakios_metal_device* dev = nullptr;
    TextureDesc desc{};
    uint64_t allocBytes = 0;
    uint64_t bytesPerRow = 0;
    uint64_t resId = 0;
    unsigned bpp = 0;
    unsigned origin = 0;
    bool exposed = false;
    bool memoryless = false;
    std::atomic<bool> materialized{false};
    unsigned state = kPurgeNonVolatile;
    std::shared_ptr<Texture> tex;
};

struct DeviceRegistry {
    std::mutex m;
    std::vector<hakios_metal_device*> devs;
};

DeviceRegistry& devRegistry();
uint64_t purgeVolatileOnly(hakios_metal_device* d, unsigned* purgedCount);
uint64_t poolPurgeForGpu(Gpu& gpu);

struct hakios_metal_device {
    std::unique_ptr<Gpu> gpu;
    std::mutex purgeLock;
    std::vector<std::weak_ptr<PurgeBuf>> volatileBufs;
    std::vector<std::weak_ptr<PurgeTex>> volatileTexs;
    ~hakios_metal_device() {
        {
            DeviceRegistry& r = devRegistry();
            std::lock_guard<std::mutex> rg(r.m);
            r.devs.erase(std::remove(r.devs.begin(), r.devs.end(), this), r.devs.end());
        }
        std::vector<std::shared_ptr<PurgeBuf>> bs;
        std::vector<std::shared_ptr<PurgeTex>> ts;
        {
            std::lock_guard<std::mutex> g(purgeLock);
            for (auto& w : volatileBufs) if (auto p = w.lock()) bs.push_back(std::move(p));
            for (auto& w : volatileTexs) if (auto p = w.lock()) ts.push_back(std::move(p));
            volatileBufs.clear();
            volatileTexs.clear();
        }
        for (auto& p : bs) { std::lock_guard<std::mutex> g(p->m); p->dev = nullptr; }
        for (auto& p : ts) { std::lock_guard<std::mutex> g(p->m); p->dev = nullptr; }
    }
};

struct hakios_metal_buffer {
    std::shared_ptr<Buffer> buffer;
    hakios_metal_device* dev = nullptr;
    uint64_t length = 0;
    bool bufCache = false;
    bool canPurge = false;
    bool exposed = false;
    std::shared_ptr<PurgeBuf> purge;   // null until first Volatile/Empty; keeps hot draw path lock-free
    hakios_metal_buffer() = default;
    explicit hakios_metal_buffer(std::shared_ptr<Buffer> b) : buffer(std::move(b)) {}
};
struct hakios_metal_library {
    std::vector<uint8_t> bytes;   // the library's own copy: MetalLibrary points into it
    MetalLibrary lib;
};
struct KernelYcVariant {
    bool nonUniform = false;
    YcbcrLowering yc;
    std::shared_ptr<CompiledKernel> kernel;
};
struct hakios_metal_kernel {
    std::shared_ptr<CompiledKernel> kernel;       // uniform kernel (shared with every command buffer that dispatched it)
    std::vector<uint8_t> bitcode;                 // (GPU-08/GPU-26) saved for lazy non-uniform & YCbCr variant compilation
    FunctionConstants constants;
    std::mutex nuLock;
    std::shared_ptr<CompiledKernel> nonUniform;   // compiled lazily on first non-multiple dispatchThreads
    std::vector<KernelYcVariant> ycVariants;      // (GPU-26) compiled lazily on first native YCbCr/P010 dispatch
};
struct hakios_metal_queue {
    std::shared_ptr<CommandQueue> queue;
    std::shared_ptr<Deferrer> deferrer;   // hakios_metal_queue_set_deferred's; destroyed first (its thread drains)
    ~hakios_metal_queue() { deferrer.reset(); }
};
struct hakios_metal_cb {
    std::shared_ptr<CommandBuffer> cb;
    // hakios_metal_cb_set_vertex_textures's tables, sticky as an encoder's state is: the texture objects held so that
    // what a later draw names is alive, the samplers copied (their four words are all a draw takes)
    std::vector<std::shared_ptr<Texture>> vsTextures;
    std::vector<std::optional<Sampler>> vsSamplers;
    uint32_t threadgroupLength = 0;   // hakios_metal_cb_set_threadgroup_length's, for the dispatches that follow
    std::shared_ptr<Buffer> indirect;  // hakios_metal_cb_set_indirect's, for the next draw alone
    std::vector<CommandBuffer::DrawTime> drawTimes;   // hakios_metal_cb_draw_time's, read at its first call (I 0)
    std::vector<CommandBuffer::TraceDraw> traceDraws; // (redfin hm-trace) hakios_metal_cb_trace_draw's, read at I 0
    uint64_t indirectOffset = 0;
    std::shared_ptr<Deferrer> deferrer;   // the queue's, when it records deferred
    std::shared_ptr<DeferTally> pending = std::make_shared<DeferTally>();   // its jobs (ws-hm-defer: shared with them)
    Bindings scratchVs, scratchFs;   // (ws-hm-plugcpu) HM_PLUG_FAST: the draws' tables, their arrays reused draw after draw
    bool anyPosted = false;          // (GPU-31) caller-thread: any job posted to deferrer for this CB
    bool cbActive = false;           // (GPU-31) caller-thread: counted in deferrer activeCbs
    bool postedVsTexNonEmpty = false; // (GPU-31) caller-thread: last posted vertex texture/sampler state was non-empty
};
struct hakios_metal_texture {
    std::shared_ptr<Texture> texture;   // its Buffer is kept by every command buffer that dispatched over it
    hakios_metal_device* dev = nullptr;
    TextureDesc desc{};
    uint64_t allocBytes = 0;
    uint64_t bytesPerRow = 0;
    uint64_t resId = 0;
    unsigned bpp = 0;
    unsigned origin = 0;
    bool canPurge = false;
    bool exposed = false;
    std::shared_ptr<PurgeTex> purge;    // null until first Volatile/Empty; keeps hot draw path lock-free
    hakios_metal_texture() = default;
    explicit hakios_metal_texture(std::shared_ptr<Texture> t) : texture(std::move(t)) {}
};


struct hakios_metal_sampler {
    Sampler sampler;                    // four words, copied into each dispatch's table: nothing of it stays on the GPU
};
struct ProgramRotCache {
    std::vector<uint8_t> vsBitcode, fsBitcode;
    FunctionConstants vsConstants, fsConstants;
    bool hasKnown = false;
    KnownBuffer known;
    uint32_t fsIboBase = 0;
    struct YcVariant {
        uint8_t rot = 0;
        YcbcrLowering yc;
        std::shared_ptr<CompiledProgram> prog;
    };
    std::mutex lock;
    std::shared_ptr<CompiledProgram> rotated[3];
    std::vector<YcVariant> ycVariants;
    void invalidate() {
        std::lock_guard<std::mutex> g(lock);
        for (auto& r : rotated) r.reset();
        ycVariants.clear();
    }
};
struct hakios_metal_program {
    std::shared_ptr<CompiledProgram> program;   // shared with every command buffer that drew with it and has not completed
    std::shared_ptr<ProgramRotCache> rot;       // (DSP-15) lazy rotated variants (1..3)
    unsigned color = 0;                         // the colour format it was linked for (hakios_metal_program_specialize links again)
};


inline std::shared_ptr<Buffer> liveBuf(hakios_metal_buffer* b) {
    if (b == nullptr) return nullptr;
    if (__builtin_expect(b->purge == nullptr, 1)) return b->buffer;
    std::lock_guard<std::mutex> g(b->purge->m);
    if (b->purge->buf == nullptr && b->purge->dev != nullptr && b->purge->dev->gpu != nullptr) {
        std::string why;
        b->purge->buf = newBuffer(*b->purge->dev->gpu, b->purge->length ? b->purge->length : 1, &why, kPoolApp, b->purge->bufCache);
        if (b->purge->buf != nullptr && b->purge->buf->contents() != nullptr) {
            memset(b->purge->buf->contents(), 0, size_t(b->purge->buf->length()));
        }
    }
    b->buffer = b->purge->buf;
    return b->purge->buf;
}
inline std::shared_ptr<Texture> liveTex(hakios_metal_texture* t) {
    if (t == nullptr) return nullptr;
    if (__builtin_expect(t->purge == nullptr, 1)) return t->texture;
    if (!t->canPurge && __builtin_expect(t->purge->materialized.load(std::memory_order_acquire), 1)) return t->texture;
    std::lock_guard<std::mutex> g(t->purge->m);
    if (t->purge->tex == nullptr && t->purge->dev != nullptr && t->purge->dev->gpu != nullptr) {
        std::string why;
        t->purge->tex = Texture::make(*t->purge->dev->gpu, t->purge->desc, &why);
        if (t->purge->tex != nullptr) {
            if (t->purge->memoryless) t->purge->tex->setMemoryless(true);
            if (t->purge->tex->buffer() != nullptr) {
                t->purge->allocBytes = t->purge->tex->buffer()->length();
                t->allocBytes = t->purge->allocBytes;
                if (!t->purge->memoryless && t->purge->tex->buffer()->contents() != nullptr) {
                    memset(t->purge->tex->buffer()->contents(), 0, size_t(t->purge->tex->buffer()->length()));
                }
            }
            t->purge->bytesPerRow = t->purge->tex->bytesPerRow();
            t->bytesPerRow = t->purge->bytesPerRow;
        }
    }
    t->texture = t->purge->tex;
    if (!t->canPurge && t->texture != nullptr) t->purge->materialized.store(true, std::memory_order_release);
    return t->purge->tex;
}
inline void markBufExposed(hakios_metal_buffer* b) {
    if (b == nullptr) return;
    b->exposed = true;
    if (b->purge != nullptr) {
        std::lock_guard<std::mutex> g(b->purge->m);
        b->purge->exposed = true;
    }
}
inline void markTexExposed(hakios_metal_texture* t) {
    if (t == nullptr) return;
    t->exposed = true;
    if (t->purge != nullptr) {
        std::lock_guard<std::mutex> g(t->purge->m);
        t->purge->exposed = true;
    }
}

inline hakios_metal_texture* wrapOwnTexture(hakios_metal_device* d, const TextureDesc& desc, std::shared_ptr<Texture> t) {
    auto* r = new hakios_metal_texture;
    r->dev = d;
    r->desc = desc;
    r->allocBytes = t->buffer() != nullptr ? t->buffer()->length() : 0;
    r->bytesPerRow = t->bytesPerRow();
    r->resId = t->resourceId();
    r->bpp = t->info().bytesPerPixel;
    r->origin = t->compressed() ? 3u : t->overBufferRows() ? 2u : t->surface() != 0 ? 1u : 0u;
    r->canPurge = (r->allocBytes >= kPurgeMinBytes && !t->memoryless());
    r->texture = std::move(t);
    return r;
}


inline FunctionConstants constantsOf(const hakios_metal_constant* c, unsigned count) {
    FunctionConstants out;
    for (unsigned i = 0; c != nullptr && i < count; i++) out.push_back(FunctionConstant{c[i].index, c[i].bits});
    return out;
}
