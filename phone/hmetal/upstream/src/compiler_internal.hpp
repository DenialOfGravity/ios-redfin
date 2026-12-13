// Internal cache/hashing helpers shared between compiler.cpp and compiler_cache.cpp (GPU-38).
// SPDX-License-Identifier: MIT
#pragma once

#include <atomic>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <string>

#include "hakios-metal/compiler.hpp"

namespace hakios::metal::comp {

inline bool envOn(const char* name, bool fallback) {
    const char* e = getenv(name);
    return e == nullptr || e[0] == 0 ? fallback : atoi(e) != 0;
}

struct CacheWriter {
    std::string out;
    void raw(const void* p, size_t n) { out.append(static_cast<const char*>(p), n); }
    void u32(uint32_t v) { raw(&v, 4); }
    void str(const std::string& v) { u32(uint32_t(v.size())); raw(v.data(), v.size()); }
};
struct CacheReader {
    const uint8_t* p;
    const uint8_t* end;
    bool ok = true;
    bool raw(void* dst, size_t n) {
        if (!ok || size_t(end - p) < n) return ok = false;
        memcpy(dst, p, n);
        p += n;
        return true;
    }
    uint32_t u32() { uint32_t v = 0; raw(&v, 4); return v; }
    // (upstream d7170b7fa) a count bounded by the bytes left in the file, so a corrupt cache never OOMs
    uint32_t count(size_t each) {
        const uint32_t n = u32();
        if (!ok || each == 0 || size_t(end - p) / each < n) {
            ok = false;
            return 0;
        }
        return n;
    }
    std::string str() {
        uint32_t n = u32();
        if (!ok || size_t(end - p) < n) { ok = false; return {}; }
        std::string v(reinterpret_cast<const char*>(p), n);
        p += n;
        return v;
    }
};

struct Hash128 {
    uint64_t h[2] = {0xcbf29ce484222325ull, 0x84222325cbf29ce4ull};
    void mix(const void* p, size_t n) {
        for (size_t i = 0; i < n; i++) {
            const uint8_t b = static_cast<const uint8_t*>(p)[i];
            h[0] = (h[0] ^ b) * 0x100000001b3ull;
            h[1] = (h[1] ^ b) * 0x1000193ull + (h[1] >> 29);
        }
    }
    std::string hex() const {
        char t[40];
        snprintf(t, sizeof(t), "%016llx%016llx", (unsigned long long)h[0], (unsigned long long)h[1]);
        return t;
    }
};

// The file name of a stage in the cache (no directory), "" when no cache is configured: the writable directory
// HAKIOS_METAL_CACHE, and the read-only ones HAKIOS_METAL_CACHE_SEED (':' between them) -- stages compiled on an

uint32_t codegenFlags();
const char* cacheKeyText();
std::string stageCacheName(const void* bitcode, size_t size, const FunctionConstants& constants, uint32_t iboBase,
                           const KnownBuffer* known, uint8_t rotation = 0, const YcbcrLowering* ycbcr = nullptr);
std::string stageCacheWritable(const std::string& name);
bool cacheWriteAsyncOn();
void cacheWriteLater(std::function<void()> f);
void cacheWritesDrain();
bool writeFileAtomically(const std::string& path, const std::string& data);
bool readFile(const std::string& path, std::string* data);
std::string stageCacheBlob(const CompiledStage& s);
std::string stageCacheDigest(const CompiledStage& s);
bool stageWithinLimits(const CompiledStage& c);
std::unique_ptr<CompiledStage> stageCacheParse(const std::string& data);
std::unique_ptr<CompiledStage> stageCacheLoad(const std::string& path, std::string* blob = nullptr, bool writable = false);
bool memoOn();
std::unique_ptr<CompiledStage> memoFind(const std::string& key);
std::shared_ptr<const std::string> memoBlobFind(const std::string& key);
void memoKeep(const std::string& key, std::string blob);
extern std::atomic<uint64_t> gTotals[12];
void totalsAdd(int i, uint64_t n);
std::string traceStageName(const std::string& name);
constexpr uint32_t kManifestMagic = 0x52534d48;
bool manifestOn();
void stageManifestSave(const std::string& name, const void* bitcode, size_t size, const FunctionConstants& constants,
                       uint32_t iboBase, const KnownBuffer* known);
}  // namespace hakios::metal::comp
