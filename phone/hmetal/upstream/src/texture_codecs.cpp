#include "hakios-metal/texture.hpp"
#include "texture_internal.hpp"
#include "hakios-metal/render.hpp"

#ifndef HM_YCBCR_SYNC_DEFAULT
#define HM_YCBCR_SYNC_DEFAULT 3   // (GPU-16) HM_YCBCR_SYNC default 3 (ring reuse + post-submit publish; 0 = legacy)
#endif

#include <algorithm>
#include <cmath>
#include <vector>
#include <mutex>
#include <atomic>
#include <unordered_map>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <set>

#ifdef HAKIOS_METAL_MESA
// (Mesa's headers carry their own C++ guards)
#include "fdl/freedreno_layout.h"
#include "common/freedreno_dev_info.h"
#endif

// Mesa's FDL_MIN_UBWC_WIDTH (freedreno_layout.h), here also in a build without Mesa
#define FDL_MIN_UBWC_WIDTH_HM 16u

namespace hakios::metal {

namespace {
// a float as a half's bits, rounded to nearest even (no NaN or infinity comes here: the codes decode to [-0.753, 1.255])
uint16_t halfOf(float f) {
    uint32_t x;
    memcpy(&x, &f, 4);
    const uint32_t sign = (x >> 16) & 0x8000u;
    const int32_t e = int32_t((x >> 23) & 0xff) - 127 + 15;
    uint32_t m = x & 0x7fffffu;
    if (e >= 31) return uint16_t(sign | 0x7c00u);
    if (e <= 0) {
        if (e < -10) return uint16_t(sign);
        m |= 0x800000u;
        const uint32_t shift = uint32_t(14 - e);
        uint32_t h = m >> shift;
        const uint32_t rem = m & ((1u << shift) - 1), halfway = 1u << (shift - 1);
        if (rem > halfway || (rem == halfway && (h & 1))) h++;
        return uint16_t(sign | h);
    }
    uint32_t h = (uint32_t(e) << 10) | (m >> 13);
    const uint32_t rem = m & 0x1fffu;
    if (rem > 0x1000u || (rem == 0x1000u && (h & 1))) h++;
    return uint16_t(sign | h);
}

// an extended-range code (10 bits) as Metal reads it: (c - 384) / 510; the _sRGB twins' colours then through the sRGB
// curve, odd about 0 (Apple's extended sRGB). As a half's bits.
uint16_t xrHalf(uint32_t code, bool srgb) {
    float v = (float(code) - 384.0f) / 510.0f;
    if (srgb) {
        const float a = std::fabs(v);
        const float l = a <= 0.04045f ? a / 12.92f : std::pow((a + 0.055f) / 1.055f, 2.4f);
        v = v < 0 ? -l : l;
    }
    return halfOf(v);
}
}  // namespace

namespace {
// (redfin hmv4) the 1024 codes as halves, once: the decode was a division (and for the _sRGB twins a pow) per channel,
// 8 million of them for a full-screen BGR10_XR snapshot -- seconds on a little core, inside a draw call
const uint16_t* xrTable(bool srgb) {
    static const std::vector<uint16_t> t = [] {
        std::vector<uint16_t> v(2048);
        for (uint32_t c = 0; c < 1024; c++) {
            v[c] = xrHalf(c, false);
            v[1024 + c] = xrHalf(c, true);
        }
        return v;
    }();
    return t.data() + (srgb ? 1024 : 0);
}

float floatOfHalf(uint16_t h) {
    const uint32_t sign = uint32_t(h & 0x8000u) << 16, e = (h >> 10) & 31, m = h & 1023;
    uint32_t x;
    if (e == 0) {
        const float v = float(m) / 16777216.0f;   // subnormal: m * 2^-24
        return (h & 0x8000u) ? -v : v;
    }
    if (e == 31) x = sign | 0x7f800000u | (m << 13);
    else x = sign | ((e + 112) << 23) | (m << 13);
    float f;
    memcpy(&f, &x, 4);
    return f;
}

// a value as Metal stores it into an extended-range format: the _sRGB twins' through the sRGB curve (odd about 0), then
// the code round((v * 510) + 384) in 0..1023
uint32_t xrCode(float v, bool srgb) {
    if (srgb) {
        const float a = std::fabs(v);
        const float e = a <= 0.0031308f ? a * 12.92f : 1.055f * std::pow(a, 1.0f / 2.4f) - 0.055f;
        v = v < 0 ? -e : e;
    }
    if (!(v == v)) v = 0;   // (NaN)
    const float c = v * 510.0f + 384.0f + 0.5f;
    return c <= 0 ? 0u : c >= 1023.0f ? 1023u : uint32_t(c);
}

// the companions of the IOSurfaces drawn into, by surface ID: every Texture over a surface draws into and samples the same
std::mutex gXrLock;
std::unordered_map<uint32_t, std::weak_ptr<Texture::XrTarget>> gXrBySurface;
}  // namespace

int Texture::xrRenderMode() {
    static const int mode = [] { const char* e = getenv("HM_XR_RT"); return e == nullptr || e[0] == 0 ? 1 : atoi(e); }();
    return mode;
}

// (redfin hm-int5) HM_XR_WB=gpu (default, 2): the write-back is xr_encode, dispatched at the end of the buffer that drew
// the companion (CommandBuffer::xrEncodeAppend), so the surface's rows are whole when that buffer's fence passes and any
// later GPU work on the ring (backboardd's decode) reads them; cpu (or 1): on the processor at the buffer's completion
// (hm-int4); 0: never (the companion stays live)
namespace {
std::atomic<int> gXrWbForce{-1};
}  // namespace
void Texture::setXrWriteBackModeForTesting(int mode) { gXrWbForce = mode; }
int Texture::xrWriteBackMode() {
    if (gXrWbForce.load() >= 0) return gXrWbForce.load();
    static const int mode = [] {
        const char* e = getenv("HM_XR_WB");
        if (e == nullptr || e[0] == 0 || !strcmp(e, "gpu")) return 2;
        if (!strcmp(e, "cpu")) return 1;
        return atoi(e);
    }();
    return mode;
}

namespace {
// the processor write-back's tables: the code of each of the 65536 halves, linear [0] and sRGB [1], and A8 unorm [2]
const std::vector<uint16_t>* xrCodeTables() {
    static std::vector<uint16_t> codes[3];
    static std::once_flag once;
    std::call_once(once, [] {
        for (int s = 0; s < 2; s++) {
            codes[s].resize(65536);
            for (uint32_t h = 0; h < 65536; h++) codes[s][h] = uint16_t(xrCode(floatOfHalf(uint16_t(h)), s != 0));
        }
        codes[2].resize(65536);
        for (uint32_t h = 0; h < 65536; h++) {
            float v = floatOfHalf(uint16_t(h));
            if (!(v == v)) v = 0;
            const float c = v * 255.0f + 0.5f;
            codes[2][h] = uint16_t(c <= 0 ? 0u : c >= 255.0f ? 255u : uint32_t(c));
        }
    });
    return codes;
}
}  // namespace

const std::vector<uint32_t>& Texture::xrEncodeTable() {
    static const std::vector<uint32_t> t = [] {
        const std::vector<uint16_t>* c = xrCodeTables();
        std::vector<uint32_t> v(196608);
        for (uint32_t i = 0; i < 65536; i++) v[i] = c[0][i], v[65536 + i] = c[1][i], v[131072 + i] = c[2][i];
        return v;
    }();
    return t;
}

const Texture* Texture::xrRenderView(const XrTarget& t) const {
    if (t.tex->width() == desc_.width && t.tex->height() == desc_.height) return t.tex.get();
    xrSampleView(t);
    return xrRtView_ != nullptr ? xrRtView_.get() : t.tex.get();
}

std::shared_ptr<Texture> Texture::xrSampleView(const XrTarget& t) const {
    if (t.tex->width() == desc_.width && t.tex->height() == desc_.height) return t.sample;
    std::lock_guard<std::mutex> g(t.views);
    if (xrViewsOf_ != &t) {
        TextureDesc d;
        d.format = PixelFormat::kRGBA16Float;
        d.width = desc_.width;
        d.height = desc_.height;
        d.usage = kTextureUsageRead | kTextureUsageWrite | kTextureUsageRenderTarget;
        std::string why;
        xrRtView_ = overBuffer(t.tex->buffer(), t.tex->gpuAddress() - t.tex->buffer()->gpuAddress(), t.tex->bytesPerRow(), d, &why);
        xrSampleView_ = xrRtView_;
        if (xrRtView_ != nullptr && info_->xr <= 2) {   // BGR10_XR: no alpha, read as 1
            const uint8_t one[4] = {2, 3, 4, 1};
            std::shared_ptr<Texture> v = swizzled(xrRtView_, one, &why);
            if (v != nullptr) xrSampleView_ = v;
        }
        xrViewsOf_ = &t;
    }
    return xrSampleView_ != nullptr ? xrSampleView_ : t.sample;
}

void Texture::xrDecodeInto(uint8_t* out, uint64_t outPitch) const { xrDecodeRect(out, outPitch, desc_.width, desc_.height); }

void Texture::xrDecodeRect(uint8_t* out, uint64_t outPitch, uint32_t W, uint32_t H) const {
    const uint8_t xr = info_->xr;
    const uint8_t* rows = static_cast<const uint8_t*>(buffer_->contents()) + offset_;
    const uint8_t* alphaRows = (xr >= 5 && chroma_.rowBytes != 0) ? static_cast<const uint8_t*>(buffer_->contents()) + chroma_.offset : nullptr;
    const uint32_t alphaPitch = chroma_.rowBytes;
    const bool srgb = xr == 2 || xr == 4 || xr == 6;
    const uint16_t* lut = xrTable(srgb);
    const uint16_t* alut = xrTable(false);
    [[maybe_unused]] const uint64_t rowBytes = uint64_t(W) * info_->bytesPerPixel;
#if defined(__aarch64__)
    // another process's GPU wrote the surface: this processor's lines of it may be stale, so they are dropped first
    for (uint32_t y = 0; y < H; y++) {
        uintptr_t a = reinterpret_cast<uintptr_t>(rows + uint64_t(y) * pitch_) & ~uintptr_t(63);
        const uintptr_t end = reinterpret_cast<uintptr_t>(rows + uint64_t(y) * pitch_ + rowBytes);
        for (; a < end; a += 64) __asm__ volatile("dc civac, %0" ::"r"(a) : "memory");
        if (alphaRows != nullptr) {
            uintptr_t aa = reinterpret_cast<uintptr_t>(alphaRows + uint64_t(y) * alphaPitch) & ~uintptr_t(63);
            const uintptr_t aend = reinterpret_cast<uintptr_t>(alphaRows + uint64_t(y) * alphaPitch + W);
            for (; aa < aend; aa += 64) __asm__ volatile("dc civac, %0" ::"r"(aa) : "memory");
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
#endif
    // (alpha is linear: (code - 384) / 510 clamped to [0, 1] as Metal reads it; BGR10_XR has none, 1; RGB10A8_2P_XR10 has A8 plane 1)
    static const std::vector<uint16_t> alpha = [] {
        std::vector<uint16_t> v(1024);
        for (uint32_t c = 0; c < 1024; c++) v[c] = halfOf(std::min(1.0f, std::max(0.0f, (float(c) - 384.0f) / 510.0f)));
        return v;
    }();
    static const std::vector<uint16_t> alpha8 = [] {
        std::vector<uint16_t> v(256);
        for (uint32_t c = 0; c < 256; c++) v[c] = halfOf(float(c) / 255.0f);
        return v;
    }();
    (void)alut;
    std::vector<uint16_t> line(size_t(W) * 4);
    for (uint32_t y = 0; y < H; y++) {
        const uint8_t* in = rows + uint64_t(y) * pitch_;
        const uint8_t* ain = alphaRows != nullptr ? alphaRows + uint64_t(y) * alphaPitch : nullptr;
        uint16_t* o = line.data();
        if (xr <= 2 || xr >= 5) {
            for (uint32_t x = 0; x < W; x++, o += 4) {
                uint32_t w;
                memcpy(&w, in + 4ull * x, 4);
                o[0] = lut[(w >> 20) & 1023], o[1] = lut[(w >> 10) & 1023], o[2] = lut[w & 1023];
                o[3] = ain != nullptr ? alpha8[ain[x]] : 0x3c00;
            }
        } else {
            for (uint32_t x = 0; x < W; x++, o += 4) {
                uint16_t w[4];
                memcpy(w, in + 8ull * x, 8);
                o[0] = lut[w[2] >> 6], o[1] = lut[w[1] >> 6], o[2] = lut[w[0] >> 6], o[3] = alpha[w[3] >> 6];
            }
        }
        memcpy(out + uint64_t(y) * outPitch, line.data(), line.size() * 2);
    }
}

std::shared_ptr<Texture> Texture::xrDecode(Gpu& gpu, std::string* why, bool now) const {
    const uint8_t xr = info_->xr;
    if (xr == 0 || xrMode() != 1) return nullptr;
    if (desc_.type != TextureType::k2D || desc_.mipLevels != 1) {
        refuse(why, std::string("a ") + info_->name + " texture that is not one level of 2D: the decoded copy is made of those alone");
        return nullptr;
    }
    const uint8_t* rows = buffer_->contents() != nullptr ? static_cast<const uint8_t*>(buffer_->contents()) + offset_ : nullptr;
    if (rows == nullptr) {
        refuse(why, std::string("a ") + info_->name + " texture over IOSurface " + n(surface_) + ": mapped nowhere for this processor to decode it");
        return nullptr;
    }
    std::shared_ptr<Texture> copy = xrCopyFor(gpu, why);
    if (copy == nullptr || !now) return copy;
    uint8_t* out = static_cast<uint8_t*>(copy->contents());
    if (out == nullptr) {
        refuse(why, "the decoded copy of a " + std::string(info_->name) + " texture is mapped nowhere");
        return nullptr;
    }
    xrDecodeInto(out, copy->bytesPerRow());
    return copy;
}


std::shared_ptr<Texture> Texture::xrCopyFor(Gpu& gpu, std::string* why) const {
    xrUseSeq_.store(gDecodeUseSeq.fetch_add(1, std::memory_order_relaxed), std::memory_order_relaxed);
    if (xrReuseMode() != 0) xrForget();   // (redfin xrreuse) a slot rewritten here is no longer the kept one
    const uint32_t slot = xrNext_.fetch_add(1) & 1;
    std::shared_ptr<Texture>& copy = xrCopy_[slot];
    // (redfin hmv4) a copy a buffer still in flight holds (its keepAlive: more than this slot's reference) is not
    // rewritten under the GPU: two slots were not enough with three buffers in flight -- a new copy then
    if (copy != nullptr && copy.use_count() > 1) copy = nullptr;
    if (copy == nullptr) {
        if (const uint64_t budget = decodedCopyCacheBudgetBytes(); budget != 0) {
            const uint64_t want = uint64_t(desc_.width) * desc_.height * 8ull;
            purgeDecodedCopies(budget > want ? budget - want : 1ull, this);
        }
        TextureDesc d;
        d.format = PixelFormat::kRGBA16Float;
        d.width = desc_.width;
        d.height = desc_.height;
        d.usage = kTextureUsageRead | kTextureUsageRenderTarget;
        copy = takeYcCopyFromPool(gpu, d.format, d.width, d.height);
        if (copy != nullptr) {
            for (int k = 0; k < 4; k++) copy->swizzle_[k] = swizzle_[k];
        } else {
            copy = make(gpu, d, why);
        }
        if (copy == nullptr) return nullptr;
    }
    return copy;
}

// (redfin xrreuse) HM_XR_REUSE
namespace {
std::mutex gXrSeedLock;
std::unordered_map<uint32_t, uint64_t> gXrSeeds;   // IOSurface id -> its seed at the plug-in's last bind
std::atomic<uint64_t> gXrLocalWrites{0};
std::atomic<uint64_t> gXrReuse[6];
}

int Texture::xrReuseMode() {
    static const int m = [] {
        const char* e = getenv("HM_XR_REUSE");
#ifdef __APPLE__
        return e != nullptr && e[0] != 0 ? atoi(e) : 1;
#else
        return e != nullptr && e[0] != 0 ? atoi(e) : 0;
#endif
    }();
    return m;
}

void Texture::xrTouch(uint64_t seed) const {
    if (xrReuseMode() == 0 || info_->xr == 0 || surface_ == 0) return;
    std::lock_guard<std::mutex> g(gXrSeedLock);
    gXrSeeds[surface_] = seed;
}

void Texture::xrLocalWrite() { gXrLocalWrites.fetch_add(1, std::memory_order_relaxed); }

void Texture::xrReuseStats(uint64_t out[6]) {
    for (int i = 0; i < 6; i++) out[i] = gXrReuse[i].load();
}

void Texture::xrReuseCount(int i) { gXrReuse[i]++; }

std::shared_ptr<Texture> Texture::xrDecodeReuse(Gpu& gpu, bool* decode, XrReuseKey* key, std::string* why) const {
    *decode = true;
    *key = XrReuseKey{};
    const uint8_t xr = info_->xr;
    if (xr == 0 || xrMode() != 1) return nullptr;
    if (desc_.type != TextureType::k2D || desc_.mipLevels != 1) {
        refuse(why, std::string("a ") + info_->name + " texture that is not one level of 2D: the decoded copy is made of those alone");
        return nullptr;
    }
    if (buffer_->contents() == nullptr) {
        refuse(why, std::string("a ") + info_->name + " texture over IOSurface " + n(surface_) + ": mapped nowhere for this processor to decode it");
        return nullptr;
    }
    // the epoch first: a local write after it is caught by the next draw
    key->epoch = gXrLocalWrites.load(std::memory_order_relaxed);
    if (surface_ != 0) {
        std::lock_guard<std::mutex> g(gXrSeedLock);
        auto it = gXrSeeds.find(surface_);
        if (it != gXrSeeds.end()) {
            key->seed = it->second;
            key->keyed = true;
        }
    }
    xrUseSeq_.store(gDecodeUseSeq.fetch_add(1, std::memory_order_relaxed), std::memory_order_relaxed);
    std::lock_guard<std::mutex> g(xrReuseLock_);
    const bool same = key->keyed && xrDoneSlot_ >= 0 && xrDone_.keyed && xrDone_.seed == key->seed && xrDone_.epoch == key->epoch &&
                      xrCopy_[xrDoneSlot_] != nullptr;
    if (xrReuseMode() >= 2 && key->keyed) key->sum = xrRowsSum(xrReuseMode() >= 3 ? 1 : 16);
    if (same && (xrReuseMode() < 2 || xrDone_.sum == key->sum)) {
        *decode = false;
        gXrReuse[1]++;
        return xrCopy_[xrDoneSlot_];
    }
    gXrReuse[0]++;
    gXrReuse[!key->keyed ? 2 : same ? 3 : 5]++;
    // a slot neither decoded last (a buffer may be about to draw it) nor held by a buffer in flight, else a new copy
    const int slot = xrDoneSlot_ == 0 ? 1 : 0;
    std::shared_ptr<Texture>& copy = xrCopy_[slot];
    if (copy != nullptr && copy.use_count() > 1) copy = nullptr;
    if (copy == nullptr) {
        if (const uint64_t budget = decodedCopyCacheBudgetBytes(); budget != 0) {
            const uint64_t want = uint64_t(desc_.width) * desc_.height * 8ull;
            purgeDecodedCopies(budget > want ? budget - want : 1ull, this);
        }
        TextureDesc d;
        d.format = PixelFormat::kRGBA16Float;
        d.width = desc_.width;
        d.height = desc_.height;
        d.usage = kTextureUsageRead | kTextureUsageRenderTarget;
        copy = takeYcCopyFromPool(gpu, d.format, d.width, d.height);
        if (copy != nullptr) {
            for (int k = 0; k < 4; k++) copy->swizzle_[k] = swizzle_[k];
        } else {
            copy = make(gpu, d, why);
        }
        if (copy == nullptr) return nullptr;
    }
    return copy;
}

void Texture::xrDone(const std::shared_ptr<Texture>& copy, const XrReuseKey& key) const {
    if (!key.keyed) return;
    std::lock_guard<std::mutex> g(xrReuseLock_);
    for (int i = 0; i < 2; i++) {
        if (xrCopy_[i] == copy) {
            xrDoneSlot_ = i;
            xrDone_ = key;
            return;
        }
    }
}

void Texture::xrForget() const {
    std::lock_guard<std::mutex> g(xrReuseLock_);
    if (xrDoneSlot_ >= 0) gXrReuse[4]++;
    xrDoneSlot_ = -1;
    xrDone_ = XrReuseKey{};
}

bool Texture::xrDecodeLate(Texture& copy, uint64_t* sum) const {
    uint8_t* out = static_cast<uint8_t*>(copy.contents());
    if (out == nullptr || buffer_->contents() == nullptr || info_->xr == 0) return false;
    xrDecodeInto(out, copy.bytesPerRow());   // (drops this processor's lines of the rows first)
    if (sum != nullptr) *sum = xrRowsSum();
    return true;
}

uint64_t Texture::xrRowsSum(uint32_t step) const {
    if (buffer_->contents() == nullptr || info_->xr == 0) return 0;
    const uint8_t* rows = static_cast<const uint8_t*>(buffer_->contents()) + offset_;
    const uint64_t rowBytes = uint64_t(desc_.width) * info_->bytesPerPixel & ~uint64_t(7);
    const uint8_t* alphaRows = (info_->xr >= 5 && chroma_.rowBytes != 0) ? static_cast<const uint8_t*>(buffer_->contents()) + chroma_.offset : nullptr;
    uint64_t h = 1469598103934665603ull;
    for (uint32_t y = 0; y < desc_.height; y += std::max(step, 1u)) {
        const uint8_t* r = rows + uint64_t(y) * pitch_;
#if defined(__aarch64__)
        for (uintptr_t a = reinterpret_cast<uintptr_t>(r) & ~uintptr_t(63); a < reinterpret_cast<uintptr_t>(r + rowBytes); a += 64)
            __asm__ volatile("dc civac, %0" ::"r"(a) : "memory");
        if (alphaRows != nullptr) {
            const uint8_t* ar = alphaRows + uint64_t(y) * chroma_.rowBytes;
            for (uintptr_t a = reinterpret_cast<uintptr_t>(ar) & ~uintptr_t(63); a < reinterpret_cast<uintptr_t>(ar + desc_.width); a += 64)
                __asm__ volatile("dc civac, %0" ::"r"(a) : "memory");
        }
        __asm__ volatile("dsb sy" ::: "memory");
#endif
        for (uint64_t x = 0; x < rowBytes; x += 8) {
            uint64_t v;
            memcpy(&v, r + x, 8);
            h = (h ^ v) * 1099511628211ull;
        }
        if (alphaRows != nullptr) {
            const uint8_t* ar = alphaRows + uint64_t(y) * chroma_.rowBytes;
            const uint64_t a8 = uint64_t(desc_.width) & ~uint64_t(7);
            for (uint64_t x = 0; x < a8; x += 8) {
                uint64_t v;
                memcpy(&v, ar + x, 8);
                h = (h ^ v) * 1099511628211ull;
            }
            for (uint64_t x = a8; x < desc_.width; x++) h = (h ^ ar[x]) * 1099511628211ull;
        }
    }
    return h;
}

// (redfin hmv11) HM_XR_GPU: xrDecodeInto's tables for the xr_decode kernel
const std::vector<uint32_t>& Texture::xrGpuTable() {
    static const std::vector<uint32_t> t = [] {
        std::vector<uint32_t> v(3328);
        const uint16_t* lin = xrTable(false);
        const uint16_t* srgb = xrTable(true);
        for (uint32_t c = 0; c < 1024; c++) {
            v[c] = lin[c];
            v[1024 + c] = srgb[c];
            v[2048 + c] = halfOf(std::min(1.0f, std::max(0.0f, (float(c) - 384.0f) / 510.0f)));
        }
        for (uint32_t c = 0; c < 256; c++) v[3072 + c] = halfOf(float(c) / 255.0f);
        return v;
    }();
    return t;
}

uint64_t Texture::xrVerify(const Texture& copy, uint64_t* checked) const {
    *checked = 0;
    const uint8_t* got = static_cast<const uint8_t*>(copy.contents());
    if (got == nullptr || buffer_->contents() == nullptr || info_->xr == 0 || copy.width() < desc_.width || copy.height() < desc_.height) return 0;
    std::vector<uint8_t> want(size_t(copy.bytesPerRow()) * desc_.height);
    xrDecodeInto(want.data(), copy.bytesPerRow());
    uint64_t bad = 0;
    for (uint32_t y = 0; y < desc_.height; y += 8) {
        const uint8_t* g = got + uint64_t(y) * copy.bytesPerRow();
        const uint8_t* w = want.data() + uint64_t(y) * copy.bytesPerRow();
        for (uint32_t x = 0; x < desc_.width; x++) {
            (*checked)++;
            if (memcmp(g + 8ull * x, w + 8ull * x, 8) != 0) bad++;
        }
    }
    return bad;
}

namespace render {
void notify(const std::string& text);   // render.cpp: the plug-in's log
}
namespace {
void xrNote(const char* line) { render::notify(line); }
}  // namespace

// (redfin hm-int5) HM_XR_SURFACE_SIZE=1 (default): a texture over an IOSurface draws into a companion of the
// surface's size (its region at the same origin, xrRenderView), shared by every texture over that surface, decoded whole
// from the rows; the write-back writes the texture's own region. 0: the companion is the texture's size (hm-int4: a
// second texture of another size over the same surface got a companion of its own, which replaced the first one in the
// surface's entry, and what one drew the other's load never saw)
void Texture::xrCompanionSize(uint32_t* w, uint32_t* h) const {
    static const bool on = [] { const char* e = getenv("HM_XR_SURFACE_SIZE"); return e == nullptr || e[0] == 0 || atoi(e) != 0; }();
    *w = desc_.width;
    *h = desc_.height;
    if (on && surface_ != 0 && surfaceW_ >= desc_.width && surfaceH_ >= desc_.height) {
        *w = surfaceW_;
        *h = surfaceH_;
    }
}

// (redfin hm-int5) HM_XR_TRACE=N (default 12): the first N companions a process uses said, with the surface's and the
// texture's sizes and the load: what the write-back's region is ("xr: companion ...")
void Texture::xrTrace(const XrTarget& t, bool load) const {
    static const uint32_t n = [] { const char* e = getenv("HM_XR_TRACE"); return e != nullptr && e[0] ? uint32_t(atoi(e)) : 0u; }();
    static std::atomic<uint32_t> said{0};
    if (xrSaid_.exchange(true) || said.load() >= n || said.fetch_add(1) >= n) return;
    char line[256];
    snprintf(line, sizeof line, "xr: companion %ux%u for surface %u (%ux%u, %s) through a %ux%u texture at offset %llu, pitch %llu, load %d",
             t.tex->width(), t.tex->height(), surface_, surfaceW_, surfaceH_, info_->name, desc_.width, desc_.height,
             (unsigned long long)offset_, (unsigned long long)pitch_, load ? 1 : 0);
    xrNote(line);
}

std::shared_ptr<Texture::XrTarget> Texture::xrTarget(Gpu& gpu, bool load, std::string* why) const {
    if (info_->xr == 0 || xrMode() != 1 || xrRenderMode() == 0) {
        refuse(why, std::string("a ") + info_->name + " texture as a colour attachment: the extended-range formats are sampled alone (no A6xx format writes them; HM_XR_RT=0)");
        return nullptr;
    }
    if (desc_.type != TextureType::k2D || desc_.mipLevels != 1 || buffer_->contents() == nullptr) {
        refuse(why, std::string("a ") + info_->name + " colour attachment that is not one level of 2D in memory this processor maps: its companion is made of those alone");
        return nullptr;
    }
    std::shared_ptr<XrTarget> t;
    uint32_t cw = 0, ch = 0;
    xrCompanionSize(&cw, &ch);
    std::shared_ptr<XrTarget> stale;  // (GPU-40) drop outside gXrLock so ~Texture never runs under gXrLock
    {
        std::lock_guard<std::mutex> g(gXrLock);
        t = xrTarget_;
        if (t == nullptr && surface_ != 0) {
            auto it = gXrBySurface.find(surface_);
            if (it != gXrBySurface.end()) {
                t = it->second.lock();
                if (t != nullptr && (t->tex->width() != cw || t->tex->height() != ch)) stale = std::move(t);
            }
        }
        if (t == nullptr) {
            TextureDesc d;
            d.format = PixelFormat::kRGBA16Float;
            d.width = cw;
            d.height = ch;
            d.usage = kTextureUsageRead | kTextureUsageWrite | kTextureUsageRenderTarget;
            t = std::make_shared<XrTarget>();
            t->tex = make(gpu, d, why);
            if (t->tex == nullptr || t->tex->contents() == nullptr) {
                if (t->tex != nullptr) refuse(why, "the companion of a " + std::string(info_->name) + " target is mapped nowhere");
                return nullptr;
            }
            t->sample = t->tex;
            if (info_->xr <= 2) {   // BGR10_XR: no alpha, read as 1
                const uint8_t one[4] = {2, 3, 4, 1};
                std::string w;
                std::shared_ptr<Texture> v = swizzled(t->tex, one, &w);
                if (v != nullptr) t->sample = v;
            }
            if (surface_ != 0) gXrBySurface[surface_] = t;
        }
        xrTarget_ = t;
    }
    if (load && !t->live()) {
        std::lock_guard<std::mutex> g(t->wb);
        // (redfin hm-int5) the whole companion: every texture of the surface shares it
        if (!t->live()) xrDecodeRect(static_cast<uint8_t*>(t->tex->contents()), t->tex->bytesPerRow(), cw, ch);
    }
    xrTrace(*t, load);
    return t;   // (the caller marks the draw: XrTarget::drew)
}

std::shared_ptr<Texture::XrTarget> Texture::xrLive() const {
    if (info_->xr == 0) return nullptr;
    std::shared_ptr<XrTarget> t;
    std::shared_ptr<XrTarget> stale;
    {
        std::lock_guard<std::mutex> g(gXrLock);
        t = xrTarget_;
        if (t == nullptr && surface_ != 0) {
            auto it = gXrBySurface.find(surface_);
            if (it != gXrBySurface.end()) t = it->second.lock();
            uint32_t cw = 0, ch = 0;
            xrCompanionSize(&cw, &ch);
            if (t != nullptr && (t->tex->width() != cw || t->tex->height() != ch)) stale = std::move(t);
        }
    }
    return t != nullptr && t->live() ? t : nullptr;
}

void Texture::xrWriteBack(const XrTarget& t, uint32_t w, uint32_t h) const {
    xrLocalWrite();   // (redfin xrreuse)
    const uint32_t W = w != 0 ? std::min(w, t.tex->width()) : desc_.width, H = h != 0 ? std::min(h, t.tex->height()) : desc_.height;
    uint8_t* rows = buffer_->contents() != nullptr ? static_cast<uint8_t*>(buffer_->contents()) + offset_ : nullptr;
    if (rows != nullptr && surface_ != 0) buffer_->bo().cpuAccess();   // (ws-hm-int6) HM_FLUSH_AFTER=lazy
    const uint8_t* from = static_cast<const uint8_t*>(t.tex->contents());
    if (rows == nullptr || from == nullptr) return;
    const uint8_t xr = info_->xr;
    const bool srgb = xr == 2 || xr == 4 || xr == 6;
    // the halves as codes, by a table of every half (xrCodeTables, xr_encode's too)
    const std::vector<uint16_t>* codes = xrCodeTables();
    const uint16_t* lut = codes[srgb ? 1 : 0].data();
    const uint16_t* alut = codes[0].data();
    const uint16_t* a8lut = codes[2].data();
    uint8_t* alphaRows = (xr >= 5 && chroma_.rowBytes != 0) ? static_cast<uint8_t*>(buffer_->contents()) + chroma_.offset : nullptr;
    std::vector<uint16_t> line(size_t(W) * 4);
    for (uint32_t y = 0; y < H; y++) {
        memcpy(line.data(), from + uint64_t(y) * t.tex->bytesPerRow(), line.size() * 2);   // (one read of write-combined memory)
        uint8_t* o = rows + uint64_t(y) * pitch_;
        uint8_t* ao = alphaRows != nullptr ? alphaRows + uint64_t(y) * chroma_.rowBytes : nullptr;
        const uint16_t* in = line.data();
        if (xr <= 2 || xr >= 5) {
            for (uint32_t x = 0; x < W; x++, in += 4) {
                const uint32_t px = uint32_t(lut[in[2]]) | uint32_t(lut[in[1]]) << 10 | uint32_t(lut[in[0]]) << 20;
                memcpy(o + 4ull * x, &px, 4);
                if (ao != nullptr) ao[x] = uint8_t(a8lut[in[3]]);
            }
        } else {
            for (uint32_t x = 0; x < W; x++, in += 4) {
                const uint16_t px[4] = {uint16_t(lut[in[2]] << 6), uint16_t(lut[in[1]] << 6), uint16_t(lut[in[0]] << 6), uint16_t(alut[in[3]] << 6)};
                memcpy(o + 8ull * x, px, 8);
            }
        }
#if defined(__aarch64__)
        // to memory now: these rows are written without an IOSurface lock, so no seed tells the transport to clean them
        uintptr_t a = reinterpret_cast<uintptr_t>(o) & ~uintptr_t(63);
        const uintptr_t end = reinterpret_cast<uintptr_t>(o) + uint64_t(W) * info_->bytesPerPixel;
        for (; a < end; a += 64) __asm__ volatile("dc cvac, %0" ::"r"(a) : "memory");
        if (ao != nullptr) {
            uintptr_t aa = reinterpret_cast<uintptr_t>(ao) & ~uintptr_t(63);
            const uintptr_t aend = reinterpret_cast<uintptr_t>(ao) + W;
            for (; aa < aend; aa += 64) __asm__ volatile("dc cvac, %0" ::"r"(aa) : "memory");
        }
#endif
    }
#if defined(__aarch64__)
    __asm__ volatile("dsb sy" ::: "memory");
#endif
}

void Texture::ycbcrTouch(uint64_t gen) const {
    std::lock_guard<std::mutex> g(ycLock_);
    ycGen_ = gen;
}

// (redfin hm-ycsync) [0] copies made, [1] of them into a slot that had none, [2] decodes into a copy reused in place
namespace {
std::atomic<uint64_t> gYcCopy[3];
std::atomic<int> gYcSyncForce{-1};
}  // namespace

void Texture::setYcbcrSyncForTesting(int v) { gYcSyncForce = v; }

int Texture::ycbcrSync() {
    if (const int f = gYcSyncForce.load(); f >= 0) return f;
    static const int v = [] {
        const char* e = getenv("HM_YCBCR_SYNC");
        if (e == nullptr || e[0] == 0) return HM_YCBCR_SYNC_DEFAULT;
        if (e[0] == 's') return 1;
        if (e[0] == 'p') return 2;
        return int(strtol(e, nullptr, 0)) == 0 ? 0 : 3;
    }();
    return v;
}

void Texture::ycbcrCopyStats(uint64_t out[4]) {
    for (int i = 0; i < 3; i++) out[i] = gYcCopy[i].load();
    out[3] = 0;
}

// (DSP-14) Per-Gpu reusable pool for YCbCr decoded copy textures (RGBA16Unorm / RGBA8Unorm).
// HDRProcessing wraps each incoming P010 IOSurface in a fresh MTLTexture per frame; without a pool, every frame
// allocates and frees a 16.6 MB RGBA16Unorm BO (~3.3 ms kernel gem-new/frame, ~150 MB pool churn).
namespace {
struct YcPoolEntry {
    const Gpu* gpu = nullptr;
    PixelFormat format = PixelFormat::kRGBA8Unorm;
    uint32_t width = 0, height = 0;
    uint64_t bytes = 0;
    std::shared_ptr<Texture> tex;
};
std::mutex gYcPoolLock;
std::vector<YcPoolEntry> gYcPool;
uint64_t gYcPoolBytes = 0;
constexpr size_t kYcPoolMaxEntries = 8;
constexpr uint64_t kYcPoolMaxBytes = 144ull << 20;

}  // namespace
std::shared_ptr<Texture> takeYcCopyFromPool(const Gpu& gpu, PixelFormat fmt, uint32_t w, uint32_t h) {
    std::lock_guard<std::mutex> g(gYcPoolLock);
    for (auto it = gYcPool.begin(); it != gYcPool.end(); ++it) {
        if (it->gpu == &gpu && it->format == fmt && it->width == w && it->height == h && it->tex.use_count() == 1) {
            std::shared_ptr<Texture> out = std::move(it->tex);
            gYcPoolBytes -= it->bytes;
            gYcPool.erase(it);
            return out;
        }
    }
    return nullptr;
}

uint64_t purgeYcCopyPool(uint64_t maxBytes) {
    std::vector<std::shared_ptr<Texture>> drop;
    uint64_t freed = 0;
    {
        std::lock_guard<std::mutex> g(gYcPoolLock);
        while (!gYcPool.empty() && gYcPoolBytes > maxBytes) {
            freed += gYcPool.front().bytes;
            gYcPoolBytes -= gYcPool.front().bytes;
            drop.push_back(std::move(gYcPool.front().tex));
            gYcPool.erase(gYcPool.begin());
        }
    }
    return freed;
}

void forgetYcCopyPool(const Gpu* gpu) {
    std::vector<std::shared_ptr<Texture>> drop;
    {
        std::lock_guard<std::mutex> g(gYcPoolLock);
        for (auto it = gYcPool.begin(); it != gYcPool.end();) {
            if (it->gpu == gpu) {
                gYcPoolBytes -= it->bytes;
                drop.push_back(std::move(it->tex));
                it = gYcPool.erase(it);
            } else {
                ++it;
            }
        }
    }
}

void Texture::recycleYcCopy(std::shared_ptr<Texture> copy) {
    if (copy == nullptr || copy.use_count() != 1 || copy->buffer() == nullptr || copy->surface() != 0 ||
        copy->levels() != 1 || copy->type() != TextureType::k2D) {
        return;
    }
    const PixelFormat fmt = copy->format();
    // (GPU-26) With native in-place 500 + P010 default on, drop the decoded-copy pool for YCbCr formats unless
    // explicitly running HM_YCBCR=decode (keep RGBA16Float recycling for Safari XR tiles).
    if (fmt != PixelFormat::kRGBA16Float && (ycbcrTpMode() != 0 || (fmt != PixelFormat::kRGBA16Unorm && fmt != PixelFormat::kRGBA8Unorm))) return;
    const uint64_t bytes = copy->buffer()->length();
    if (bytes == 0 || bytes > kYcPoolMaxBytes) return;
    const Gpu* gpu = &copy->buffer()->bo().gpu();
    std::vector<std::shared_ptr<Texture>> evict;
    {
        std::lock_guard<std::mutex> g(gYcPoolLock);
        if (copy.use_count() != 1) return;
        while (!gYcPool.empty() && (gYcPool.size() >= kYcPoolMaxEntries || gYcPoolBytes + bytes > kYcPoolMaxBytes)) {
            gYcPoolBytes -= gYcPool.front().bytes;
            evict.push_back(std::move(gYcPool.front().tex));
            gYcPool.erase(gYcPool.begin());
        }
        gYcPoolBytes += bytes;
        gYcPool.push_back(YcPoolEntry{gpu, fmt, copy->width(), copy->height(), bytes, std::move(copy)});
    }
}

std::shared_ptr<Texture> Texture::ycbcrCopyFor(Gpu& gpu, bool* decode, uint64_t* gen, std::string* why) const {
    ycUseSeq_.store(gDecodeUseSeq.fetch_add(1, std::memory_order_relaxed), std::memory_order_relaxed);
    std::lock_guard<std::mutex> g(ycLock_);
    *gen = ycGen_;
    if (ycDoneSlot_ >= 0 && ycDoneGen_ == ycGen_ && ycCopy_[ycDoneSlot_] != nullptr) {
        *decode = false;
        return ycCopy_[ycDoneSlot_];
    }
    *decode = true;
    // a slot neither decoded last (a buffer may be about to draw it) nor held by a buffer in flight (more than the slot's
    // own reference); else a new copy in the other slot (the old one lives on in the buffers that hold it)
    if ((ycbcrSync() & 1) != 0) {
        // (redfin hm-ycsync) kYcSlots copies by turns: the next after the one decoded last that no buffer holds any more
        // (the slot's own reference alone), decoded again in place; else an empty slot gets a new one; only with every
        // slot in flight does a new copy replace one (the old lives on in the buffers that hold it) -- what hmyc did each
        // time the other of its two slots was in flight, a fresh copy from the kernel
        int pick = -1, empty = -1;
        for (int k = 1; k <= kYcSlots; k++) {
            const int i = (ycDoneSlot_ + k + kYcSlots) % kYcSlots;
            if (i == ycDoneSlot_) continue;
            if (ycCopy_[i] == nullptr) {
                if (empty < 0) empty = i;
            } else if (ycCopy_[i].use_count() == 1) {
                pick = i;
                break;
            }
        }
        if (pick >= 0) {
            gYcCopy[2]++;
            return ycCopy_[pick];
        }
        const int i = empty >= 0 ? empty : (ycDoneSlot_ + 1 + kYcSlots) % kYcSlots;
        const bool p010 = (yc_.planes == 2);
        if (const uint64_t budget = decodedCopyCacheBudgetBytes(); budget != 0) {
            const uint64_t want = uint64_t(desc_.width) * desc_.height * (p010 ? 8ull : 4ull);
            purgeDecodedCopies(budget > want ? budget - want : 1ull, this);
        }
        TextureDesc d;
        d.format = p010 ? PixelFormat::kRGBA16Unorm : PixelFormat::kRGBA8Unorm;
        d.width = desc_.width;
        d.height = desc_.height;
        d.usage = p010 ? (kTextureUsageRead | kTextureUsageRenderTarget) : kTextureUsageRead;
        std::shared_ptr<Texture> c = takeYcCopyFromPool(gpu, d.format, d.width, d.height);
        const bool fromPool = (c != nullptr);
        if (!fromPool) {
            c = make(gpu, d, why);
            if (c == nullptr) return nullptr;
            gYcCopy[0]++;
            if (empty >= 0) gYcCopy[1]++;
        } else {
            gYcCopy[2]++;
        }
        for (int k = 0; k < 4; k++) c->swizzle_[k] = swizzle_[k];   // (ws-hm-planes) a swizzled YCbCr texture's copy reads through it
        ycCopy_[i] = c;
        return c;
    }
    int slot = ycDoneSlot_ == 0 ? 1 : 0;
    std::shared_ptr<Texture>& copy = ycCopy_[slot];
    if (copy != nullptr && copy.use_count() > 1) copy = nullptr;
    if (copy == nullptr) {
        const bool p010 = (yc_.planes == 2);
        if (const uint64_t budget = decodedCopyCacheBudgetBytes(); budget != 0) {
            const uint64_t want = uint64_t(desc_.width) * desc_.height * (p010 ? 8ull : 4ull);
            purgeDecodedCopies(budget > want ? budget - want : 1ull, this);
        }
        TextureDesc d;
        d.format = p010 ? PixelFormat::kRGBA16Unorm : PixelFormat::kRGBA8Unorm;
        d.width = desc_.width;
        d.height = desc_.height;
        d.usage = p010 ? (kTextureUsageRead | kTextureUsageRenderTarget) : kTextureUsageRead;
        copy = takeYcCopyFromPool(gpu, d.format, d.width, d.height);
        if (copy == nullptr) {
            copy = make(gpu, d, why);
            if (copy == nullptr) return nullptr;
            gYcCopy[0]++;
        } else {
            gYcCopy[2]++;
        }
        for (int k = 0; k < 4; k++) copy->swizzle_[k] = swizzle_[k];   // (ws-hm-planes)
    }
    return copy;
}

void Texture::ycbcrDone(const std::shared_ptr<Texture>& copy, uint64_t gen) const {
    std::lock_guard<std::mutex> g(ycLock_);
    for (int i = 0; i < kYcSlots; i++) {
        if (ycCopy_[i] == copy) {
            ycDoneSlot_ = i;
            ycDoneGen_ = gen;
            return;
        }
    }
}

uint64_t Texture::dropIdleDecodedCopies(bool forceAll) const {
    uint64_t freed = 0;
    {
        std::unique_lock<std::mutex> g(ycLock_, std::try_to_lock);
        if (g.owns_lock()) {
            for (int i = 0; i < kYcSlots; i++) {
                if (ycCopy_[i] != nullptr && ycCopy_[i].use_count() == 1 && (forceAll || i != ycDoneSlot_)) {
                    freed += ycCopy_[i]->buffer() != nullptr ? ycCopy_[i]->buffer()->length() : 0;
                    ycCopy_[i].reset();
                    if (i == ycDoneSlot_) {
                        ycDoneSlot_ = -1;
                        ycDoneGen_ = 0;
                    }
                }
            }
        }
    }
    {
        std::unique_lock<std::mutex> g(xrReuseLock_, std::try_to_lock);
        if (g.owns_lock()) {
            for (int i = 0; i < 2; i++) {
                if (xrCopy_[i] != nullptr && xrCopy_[i].use_count() == 1 && (forceAll || i != xrDoneSlot_)) {
                    freed += xrCopy_[i]->buffer() != nullptr ? xrCopy_[i]->buffer()->length() : 0;
                    xrCopy_[i].reset();
                    if (i == xrDoneSlot_) {
                        xrDoneSlot_ = -1;
                        xrDone_ = XrReuseKey{};
                    }
                }
            }
        }
    }
    return freed;
}

uint64_t Texture::purgeDecodedCopies(uint64_t budgetBytes, const Texture* keep) {
    std::vector<std::shared_ptr<Texture>> live;
    std::vector<std::shared_ptr<Texture>> dropped;  // (GPU-40) release after gIdLock unlocks: ~Texture deleter locks gIdLock
    {
        std::lock_guard<std::mutex> g(gIdLock);
        live.reserve(gTextures.size());
        for (const auto& kv : gTextures) {
            if (auto t = kv.second.lock()) {
                if (t.get() != keep && (t->yc_.matrix != 0 || t->info_->xr != 0)) {
                    live.push_back(std::move(t));
                } else {
                    dropped.push_back(std::move(t));
                }
            }
        }
    }
    dropped.clear();
    if (budgetBytes == 0) {
        uint64_t freed = purgeYcCopyPool(0);
        for (const auto& t : live) freed += t->dropIdleDecodedCopies(true);
        return freed;
    }
    if (live.empty()) return purgeYcCopyPool(budgetBytes);
    struct Entry {
        std::shared_ptr<Texture> tex;
        uint64_t seq = 0;
        uint64_t bytes = 0;
    };
    std::vector<Entry> entries;
    uint64_t total = 0;
    for (auto& t : live) {
        uint64_t b = 0;
        if (t->yc_.matrix != 0) {
            std::unique_lock<std::mutex> g(t->ycLock_, std::try_to_lock);
            if (g.owns_lock()) {
                for (int i = 0; i < kYcSlots; i++) {
                    if (t->ycCopy_[i] != nullptr && t->ycCopy_[i]->buffer() != nullptr) b += t->ycCopy_[i]->buffer()->length();
                }
            }
        }
        if (t->info_->xr != 0) {
            std::unique_lock<std::mutex> g(t->xrReuseLock_, std::try_to_lock);
            if (g.owns_lock()) {
                for (int i = 0; i < 2; i++) {
                    if (t->xrCopy_[i] != nullptr && t->xrCopy_[i]->buffer() != nullptr) b += t->xrCopy_[i]->buffer()->length();
                }
            }
        }
        if (b != 0) {
            total += b;
            const uint64_t seq = std::max(t->ycUseSeq_.load(std::memory_order_relaxed), t->xrUseSeq_.load(std::memory_order_relaxed));
            entries.push_back(Entry{std::move(t), seq, b});
        }
    }
    if (total <= budgetBytes) return 0;
    std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return a.seq < b.seq; });
    uint64_t freed = 0;
    for (const auto& e : entries) {
        if (total - freed <= budgetBytes) break;
        freed += e.tex->dropIdleDecodedCopies(true);
    }
    return freed;
}

void Texture::ycbcrCoefficients(int matrix, bool full, int32_t k[6]) {
    const double kr = matrix == 3 ? 0.2627 : matrix == 2 ? 0.2126 : 0.299,
                 kb = matrix == 3 ? 0.0593 : matrix == 2 ? 0.0722 : 0.114, kg = 1.0 - kr - kb;
    const double ys = full ? 1.0 : 255.0 / 219.0, cs = full ? 1.0 : 255.0 / 224.0;
    k[0] = int32_t(std::lround(65536.0 * ys));
    k[1] = int32_t(std::lround(65536.0 * 2.0 * (1.0 - kr) * cs));
    k[2] = int32_t(std::lround(65536.0 * 2.0 * (1.0 - kb) * kb / kg * cs));
    k[3] = int32_t(std::lround(65536.0 * 2.0 * (1.0 - kr) * kr / kg * cs));
    k[4] = int32_t(std::lround(65536.0 * 2.0 * (1.0 - kb) * cs));
    k[5] = full ? 0 : 16;
}

void Texture::ycbcrConvertRows(const uint8_t* luma, uint64_t lumaRow, const uint8_t* chroma, uint64_t chromaRow, uint32_t width, uint32_t height,
                               int matrix, bool full, bool planes, uint8_t* out, uint64_t outRow) {
    int32_t k[6];
    ycbcrCoefficients(matrix, full, k);
    auto c8 = [](int32_t v) { return uint32_t(v < 0 ? 0 : v > 255 ? 255 : v); };
    for (uint32_t y = 0; y < height; y++) {
        const uint8_t* l = luma + uint64_t(y) * lumaRow;
        const uint8_t* c = chroma + uint64_t(y / 2) * chromaRow;
        uint32_t* o = reinterpret_cast<uint32_t*>(out + uint64_t(y) * outRow);
        for (uint32_t x = 0; x < width; x++) {
            const int32_t yv = l[x], cb = c[x & ~1u], cr = c[(x & ~1u) + 1];
            uint32_t v;
            if (planes) {
                // (ws-hm-planes) HM_540_ORDER=ABC (test switch, processor decode only): the planes' values in red, green and
                // blue as A, B, C of y, b (Cb), r (Cr); default "ryb" (red Cr, green Y, blue Cb)
                static const char* order = [] { const char* e = getenv("HM_540_ORDER"); return e != nullptr && strlen(e) == 3 ? e : "ryb"; }();
                auto pick = [&](char ch) { return uint32_t(ch == 'y' ? yv : ch == 'b' ? cb : cr); };
                v = pick(order[0]) | pick(order[1]) << 8 | pick(order[2]) << 16;
            } else {
                // (the kernel's integers: an arithmetic shift, floor((v + 0.5) * 65536 / 65536))
                const int32_t yy = k[0] * (yv - k[5]) + 32768;
                const int32_t r = (yy + k[1] * (cr - 128)) >> 16, g = (yy - k[2] * (cb - 128) - k[3] * (cr - 128)) >> 16,
                              b = (yy + k[4] * (cb - 128)) >> 16;
                v = c8(r) | c8(g) << 8 | c8(b) << 16;
            }
            o[x] = v | 0xff000000u;
        }
    }
}

bool Texture::ycbcrDecodeInto(Texture& copy) const {
    uint8_t* out = static_cast<uint8_t*>(copy.contents());
    const uint8_t* base = buffer_->contents() != nullptr ? static_cast<const uint8_t*>(buffer_->contents()) : nullptr;
    if (out == nullptr || base == nullptr || yc_.matrix == 0 || copy.width() < desc_.width || copy.height() < desc_.height) return false;
    if (yc_.planes == 2) {
        const uint64_t outRow = copy.bytesPerRow();
        for (uint32_t y = 0; y < desc_.height; y++) {
            const uint16_t* lr = reinterpret_cast<const uint16_t*>(base + yc_.lumaOffset + uint64_t(y) * yc_.lumaRow);
            const uint16_t* cr = reinterpret_cast<const uint16_t*>(base + yc_.chromaOffset + uint64_t(y >> 1) * yc_.chromaRow);
            uint64_t* dst = reinterpret_cast<uint64_t*>(out + uint64_t(y) * outRow);
            for (uint32_t x = 0; x < desc_.width; x++) {
                const uint64_t yv = lr[x] & 0xFFC0u;
                const uint64_t cb = cr[(x >> 1) * 2] & 0xFFC0u;
                const uint64_t cv = cr[(x >> 1) * 2 + 1] & 0xFFC0u;
                dst[x] = cv | (yv << 16) | (cb << 32) | (0xFFFFull << 48);
            }
        }
        return true;
    }
    ycbcrConvertRows(base + yc_.lumaOffset, yc_.lumaRow, base + yc_.chromaOffset, yc_.chromaRow, desc_.width, desc_.height, yc_.matrix, yc_.full,
                     yc_.planes != 0, out, copy.bytesPerRow());
    return true;
}

// (GPU-23 part 2) RGB8_420_2P (540): the caller wants the planes as they are (R Cr, G Y, B Cb) and applies the matrix
// itself, so the TP reads them in place -- one R8_G8B8_2PLANE_420_UNORM texture over both planes (Y in x, Cb in y, Cr in
// z), viewed through the swizzle (blue, red, green, one) -- with no decode pass and no decoded copy. Planes the TP
// cannot take (pitches or starts off 64 bytes, a luma plane not at the surface's own rows) are refused here.
std::shared_ptr<Texture> Texture::wrapSurface540(Gpu& gpu, uint32_t surfaceId, uint32_t width, uint32_t height, const Ycbcr& yc, std::string* why) {
    TextureDesc desc;
    desc.format = PixelFormat::kYCbCr8_420_2P;
    desc.width = width;
    desc.height = height;
    desc.usage = kTextureUsageRead;
    const SurfacePlane chroma{yc.chromaOffset, yc.chromaRow};
    std::shared_ptr<Texture> base = wrapSurface(gpu, surfaceId, desc, why, &chroma);
    if (base == nullptr) return nullptr;
    if (base->bytesPerRow() != yc.lumaRow || base->gpuAddress() - base->buffer()->gpuAddress() != yc.lumaOffset) {
        refuse(why, "IOSurface " + n(surfaceId) + "'s luma plane (rows of " + n(yc.lumaRow) + " from " + n(yc.lumaOffset) +
                        ") is not its own rows: the TP reads the luma at the surface's offset and pitch");
        return nullptr;
    }
    base->yc_.chromaLoc = yc.chromaLoc;
    static const uint8_t kCrYCb1[4] = {4, 2, 3, 1};   // MTLTextureSwizzle: blue (Cr), red (Y), green (Cb), one
    return swizzled(base, kCrYCb1, why);
}

// (GPU-26) Format 500 (YCbCr8_420_2P / NV12): wrap directly as FMT6_R8_G8B8_2PLANE_420_UNORM (TP returns Y, Cb, Cr, 1)
// with YUV->RGB matrix lowered into the compiled NIR shader per texture slot (no decode pass, no RGBA copy).
std::shared_ptr<Texture> Texture::wrapSurface500(Gpu& gpu, uint32_t surfaceId, uint32_t width, uint32_t height, const Ycbcr& yc, std::string* why) {
    if (yc.matrix < 1 || yc.matrix > 3) {
        refuse(why, "IOSurface " + n(surfaceId) + " format 500 matrix " + n(yc.matrix) + ": BT.601 (1), BT.709 (2), or BT.2020 (3)");
        return nullptr;
    }
    TextureDesc desc;
    desc.format = PixelFormat::kYCbCr8_420_2P;
    desc.width = width;
    desc.height = height;
    desc.usage = kTextureUsageRead;
    const SurfacePlane chroma{yc.chromaOffset, yc.chromaRow};
    std::shared_ptr<Texture> t = wrapSurface(gpu, surfaceId, desc, why, &chroma);
    if (t == nullptr) return nullptr;
    if (t->bytesPerRow() != yc.lumaRow || t->gpuAddress() - t->buffer()->gpuAddress() != yc.lumaOffset) {
        refuse(why, "IOSurface " + n(surfaceId) + "'s luma plane (rows of " + n(yc.lumaRow) + " from " + n(yc.lumaOffset) +
                        ") is not its own rows: the TP reads the luma at the surface's offset and pitch");
        return nullptr;
    }
    t->yc_ = yc;
    t->ycbcrLowerMode_ = 1;   // kYcbcr500
    return t;
}

// (GPU-26) P010 ('x420'/'xf20', format 543 raw or 505 RGB): two in-place plane views (R16Unorm luma + RG16Unorm chroma)
// sampled directly by the lowered shader without any unpack pass or RGBA16Unorm copy.
std::shared_ptr<Texture> Texture::wrapSurfaceP010(Gpu& gpu, uint32_t surfaceId, uint32_t width, uint32_t height, const Ycbcr& yc, std::string* why) {
    const uint32_t cw = (width + 1) / 2, ch = (height + 1) / 2;
    TextureDesc yd;
    yd.format = PixelFormat::kR16Unorm;
    yd.width = width;
    yd.height = height;
    yd.usage = kTextureUsageRead;
    PlaneRows yRows{yc.lumaOffset, yc.lumaRow, width, height, 2};
    std::shared_ptr<Texture> yTex = wrapSurfacePlane(gpu, surfaceId, 0, yd, yRows, why);
    if (yTex == nullptr) return nullptr;
    TextureDesc cd;
    cd.format = PixelFormat::kRG16Unorm;
    cd.width = cw;
    cd.height = ch;
    cd.usage = kTextureUsageRead;
    PlaneRows cRows{yc.chromaOffset, yc.chromaRow, cw, ch, 4};
    std::shared_ptr<Texture> cTex = wrapSurfacePlane(gpu, surfaceId, 1, cd, cRows, why);
    if (cTex == nullptr) return nullptr;
    yTex->yc_ = yc;
    yTex->p010Chroma_ = std::move(cTex);
    yTex->ycbcrLowerMode_ = (yc.planes == 2) ? 2 : 3;   // kYcbcrP010Raw (543) or kYcbcrP010Rgb (505)
    return yTex;
}

namespace {
std::atomic<int> gYcbcrTpForce{-1};
}  // namespace
void Texture::setYcbcrTpModeForTesting(int mode) { gYcbcrTpForce = mode; }

int Texture::ycbcrMode() {
    static const int mode = [] {
        const char* e = getenv("HM_YCBCR");
        if (e != nullptr && strcmp(e, "cpu") == 0) return 0;
        if (e != nullptr && strcmp(e, "decode") == 0) return 2;
        return 1;
    }();
    return mode;
}

int Texture::ycbcrTpMode() {
    if (const int f = gYcbcrTpForce.load(); f >= 0) return f;
    if (ycbcrMode() == 2) return 0;   // HM_YCBCR=decode fallback
    static const int mode = [] { const char* e = getenv("HM_YCBCR_TP"); return e == nullptr || e[0] == 0 ? 1 : atoi(e); }();
    return mode;
}

void Texture::ycbcrTpCount(bool inPlace, const std::string* why, int kind) {
    static std::atomic<uint64_t> n[2];
    const uint64_t k = n[inPlace ? 0 : 1].fetch_add(1) + 1;
    if (!inPlace && k <= 4)
        render::notify("HM_YCBCR_TP: a " + std::to_string(kind) + " texture keeps the decoded copy: " + (why != nullptr ? *why : std::string("?")));
    const uint64_t total = n[0].load() + n[1].load();
    if (total == 1 || total == 16 || total % 256 == 0)
        render::notify("HM_YCBCR_TP: YCbCr textures read in place " + std::to_string(n[0].load()) + ", decoded " + std::to_string(n[1].load()));
}


}  // namespace hakios::metal
