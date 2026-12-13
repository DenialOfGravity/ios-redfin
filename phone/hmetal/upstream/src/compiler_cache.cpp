// Stage disk cache, async writer, in-memory memo, and manifest (split from compiler.cpp, GPU-38).
// SPDX-License-Identifier: MIT
#ifdef HAKIOS_METAL_MESA

#include "compiler_internal.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <mutex>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

#include "hakios-metal/a6xx.hpp"

namespace hakios::metal {

namespace comp {
constexpr uint32_t kCacheMagic = 0x53434d48;   // "HMCS"
// What the compiler is, for the cache's key.
// (redfin hm-cache) HM_CACHE_KEY=format (default): the stage format's version below, BUMPED BY HAND whenever what a
// compile produces or what Stage/Kernel hold changes (codegen, a lowering, the AIR front end's output, the layout this
// file writes), plus the Mesa this is linked against (its version and a hash of our Mesa patches and AIR front end:
// HAKIOS_METAL_MESA_ID, build.sh). A rebuild of the plug-in or a change elsewhere in the core then keeps the cache, so a
// bundle swap no longer empties it. A forgotten bump is what HM_CACHE_VERIFY=N is for. HM_CACHE_KEY=build: the old
// key, the hash of this file, the headers and the Mesa archives (HAKIOS_METAL_CACHE_BUILD), empty after any core change.
#ifndef HAKIOS_METAL_CACHE_FORMAT
#define HAKIOS_METAL_CACHE_FORMAT 7   // 2: hm-int3; 3: hm-int4; 4: GPU-18 (dense UBO compaction); 5: DSP-14 (KernelTexture::lutBuffer + GammaLUTs TP R16Uint lowering); 6: GPU-21 (FS varyingNames for by-name [[user(...)]]/generated(...) linkage); 7: GPU-26 (native in-place YCbCr format 500 + P010 NIR lowering)
#endif
#ifndef HAKIOS_METAL_MESA_ID
#define HAKIOS_METAL_MESA_ID "unknown-mesa"
#endif
#define HM_STR2(x) #x
#define HM_STR(x) HM_STR2(x)
const char* const kCacheFormat = "hm-stage-format " HM_STR(HAKIOS_METAL_CACHE_FORMAT) " mesa " HAKIOS_METAL_MESA_ID;
#ifdef HAKIOS_METAL_CACHE_BUILD
const char* const kCacheBuild = HAKIOS_METAL_CACHE_BUILD;
#else
const char* const kCacheBuild = __DATE__ " " __TIME__;
#endif
const char* cacheKeyText() {
    static const char* key = [] {
        const char* e = getenv("HM_CACHE_KEY");
        return e != nullptr && strcmp(e, "build") == 0 ? kCacheBuild : kCacheFormat;
    }();
    return key;
}

// The 128-bit hash the cache names files by

std::string stageCacheName(const void* bitcode, size_t size, const FunctionConstants& constants, uint32_t iboBase, const KnownBuffer* known, uint8_t rotation, const YcbcrLowering* ycbcr) {
    const char* dir = getenv("HAKIOS_METAL_CACHE");
    const char* seed = getenv("HAKIOS_METAL_CACHE_SEED");
    if ((dir == nullptr || dir[0] == 0) && (seed == nullptr || seed[0] == 0)) return {};
    Hash128 h;
    // (redfin hm-cache) and the chip: the host's hm-seed compiles for the phone's (--chip), the tests for two
    const uint32_t layout[5] = {uint32_t(sizeof(Stage)), uint32_t(sizeof(Kernel)), iboBase, a6xx::chip().chipId, codegenFlags()};
    const char* key = cacheKeyText();
    h.mix(key, strlen(key));
    h.mix(layout, sizeof(layout));
    h.mix(bitcode, size);
    for (const FunctionConstant& c : constants) {
        h.mix(&c.index, sizeof(c.index));
        h.mix(&c.bits, sizeof(c.bits));
    }
    if (known != nullptr) {
        h.mix(&known->binding, sizeof(known->binding));
        if (known->fold.empty()) {
            h.mix(known->bytes.data(), known->bytes.size());
        } else {
            static const char kFoldTag[] = "fold";
            h.mix(kFoldTag, sizeof(kFoldTag));
            h.mix(known->fold.data(), known->fold.size());
            for (size_t i = 0; i < known->bytes.size(); i++) {
                const uint8_t b = i < known->fold.size() && known->fold[i] != 0 ? known->bytes[i] : 0;
                h.mix(&b, 1);
            }
        }
    }
    if (rotation != 0) {
        static const char kRotTag[] = "rot2";
        h.mix(kRotTag, sizeof(kRotTag));
        h.mix(&rotation, 1);
    }
    if (ycbcr != nullptr && ycbcr->any()) {
        static const char kYcTag[] = "yc1";
        h.mix(kYcTag, sizeof(kYcTag));
        h.mix(ycbcr->slots, sizeof(ycbcr->slots));
        h.mix(&ycbcr->unnormSamplers, sizeof(ycbcr->unnormSamplers));
    }
    return "/" + h.hex() + ".stage";
}

// the writable cache's path for NAME, "" when there is none
std::string stageCacheWritable(const std::string& name) {
    const char* dir = getenv("HAKIOS_METAL_CACHE");
    if (dir == nullptr || dir[0] == 0 || name.empty()) return {};
    return std::string(dir) + name;
}

// (redfin hm-int5) HM_CACHE_WRITE_ASYNC=1 (default): a specialisation's new stage (and its manifest, which hashes the
// whole bitcode) is written to the disk cache by one writer thread after the compile has returned, so the thread that
// waited for the stage does not also wait for the disk. A read of the cache in this process first lets the pending
// writes finish (cacheWritesDrain: nothing to wait for unless one is queued). 0: written before returning (hm-int4).
namespace {
// (never destroyed: the writer thread waits on these for the life of the process, and a condition variable destroyed at
// exit with a thread waiting on it hangs the exit)
struct CacheWrites {
    std::mutex lock;
    std::condition_variable more, done;
    std::deque<std::function<void()>> q;
    int busy = 0;
    std::atomic<int> pending{0};
};
CacheWrites& cacheWrites() {
    static CacheWrites* w = new CacheWrites;
    return *w;
}
void cacheWriterRun() {
    CacheWrites& w = cacheWrites();
    std::unique_lock<std::mutex> g(w.lock);
    for (;;) {
        w.more.wait(g, [&w] { return !w.q.empty(); });
        std::function<void()> f = std::move(w.q.front());
        w.q.pop_front();
        w.busy++;
        g.unlock();
        f();
        g.lock();
        w.busy--;
        w.pending--;
        w.done.notify_all();
    }
}
}  // namespace
bool cacheWriteAsyncOn() { return envOn("HM_CACHE_WRITE_ASYNC", true); }
void cacheWriteLater(std::function<void()> f) {
    CacheWrites& w = cacheWrites();
    static std::once_flag once;
    std::call_once(once, [] { std::thread(cacheWriterRun).detach(); });
    {
        std::lock_guard<std::mutex> g(w.lock);
        w.pending++;
        w.q.push_back(std::move(f));
    }
    w.more.notify_one();
}
void cacheWritesDrain() {
    CacheWrites& w = cacheWrites();
    if (w.pending.load() == 0) return;
    std::unique_lock<std::mutex> g(w.lock);
    w.done.wait(g, [&w] { return w.q.empty() && w.busy == 0; });
}

bool writeFileAtomically(const std::string& path, const std::string& data) {
    static std::atomic<uint64_t> seq{0};
    const std::string tmp = path + ".tmp." + std::to_string(getpid()) + "." + std::to_string(seq.fetch_add(1, std::memory_order_relaxed));
    FILE* f = fopen(tmp.c_str(), "wb");
    if (f == nullptr) return false;
    (void)fchmod(fileno(f), 0644);   // (GPU-36) clear S_IWGRP/S_IWOTH regardless of process umask (e.g. systemd 0002)
    const bool written = fwrite(data.data(), 1, data.size(), f) == data.size();
    fclose(f);
    if (!written || rename(tmp.c_str(), path.c_str()) != 0) {
        remove(tmp.c_str());
        return false;
    }
    return true;
}

bool readFile(const std::string& path, std::string* data) {
    FILE* f = fopen(path.c_str(), "rb");
    if (f == nullptr) return false;
    data->clear();
    char chunk[65536];
    for (size_t n; (n = fread(chunk, 1, sizeof(chunk), f)) > 0;) data->append(chunk, n);
    fclose(f);
    return true;
}

// the stage as the cache file holds it
std::string stageCacheBlob(const CompiledStage& s) {
    CacheWriter w;
    w.u32(kCacheMagic);
    w.raw(&s.stage, sizeof(s.stage));
    w.u32(uint32_t(s.words.size()));
    w.raw(s.words.data(), s.words.size() * 4);
    w.u32(uint32_t(s.immediates.size()));
    w.raw(s.immediates.data(), s.immediates.size() * 4);
    w.u32(uint32_t(s.resources.size()));
    for (const Resource& r : s.resources) {
        w.u32(uint32_t(r.kind));
        w.u32(r.index);
        w.u32(r.sizeBytes);
        const uint8_t flags[8] = {r.read, r.write, r.irWrite, r.textureDim, r.textureArray, r.element, r.nullTexture, r.inlineSampler};
        w.raw(flags, sizeof(flags));
        w.str(r.typeName);
        w.u32(r.argbufSet);
        w.u32(r.argbufOffset);
        w.u32(r.readEnd);
    }
    w.u32(uint32_t(s.varyingNames.size()));
    for (const std::string& v : s.varyingNames) w.str(v);
    w.u32(uint32_t(s.inlineSamplers.size()));
    for (const auto& is : s.inlineSamplers) {
        w.u32(is.first);
        w.raw(&is.second, sizeof(is.second));
    }
    w.u32(s.iboBase);
    w.u32(s.writesMemory ? 1 : 0);
    w.str(s.name);
    w.str(s.listing);
    return w.out;
}

// What HM_CACHE_VERIFY compares: the code and the tables a draw reads, not the Stage's bytes as they lie in memory
// (its pointers differ between any two compiles) nor the listing
std::string stageCacheDigest(const CompiledStage& s) {
    CacheWriter w;
    w.u32(uint32_t(s.words.size()));
    w.raw(s.words.data(), s.words.size() * 4);
    w.u32(uint32_t(s.immediates.size()));
    w.raw(s.immediates.data(), s.immediates.size() * 4);
    for (const Resource& r : s.resources) {
        w.u32(uint32_t(r.kind));
        w.u32(r.index);
        w.u32(r.sizeBytes);
        w.u32(r.readEnd);
    }
    w.u32(uint32_t(s.varyingNames.size()));
    for (const std::string& v : s.varyingNames) w.str(v);
    const Kernel& k = s.stage.k;
    const uint32_t shape[6] = {k.numWords, k.numImmediates, k.pvtmemSize, k.numSsbos, k.numTextureSlots, uint32_t(s.stage.kind)};
    w.raw(shape, sizeof(shape));
    return w.out;
}

// (upstream d7170b7fa) validate a cached stage against the compiler's own limits before trusting its table counts
bool stageWithinLimits(const CompiledStage& c) {
    const Stage& s = c.stage;
    const Kernel& k = s.k;
    const uint64_t bytes = 4ull * c.words.size();
    return s.kind <= kStageFragment && s.numInputs <= kMaxStageInputs && s.numOutputs <= kMaxStageOutputs &&
           s.numColorOutputs <= kMaxColorOutputs && s.numSamplerPrefetch <= kMaxSamplerPrefetch && k.numUboRanges <= kMaxUboRanges &&
           k.numTextureSlots <= kMaxTextureSlots && k.numBufs <= kMaxBufs && 128ull * k.instrlen <= bytes &&
           k.constantDataOffset % 4 == 0 && uint64_t(k.constantDataOffset) + k.constantDataSize <= bytes;
}

std::unique_ptr<CompiledStage> stageCacheParse(const std::string& data) {
    CacheReader r{reinterpret_cast<const uint8_t*>(data.data()), reinterpret_cast<const uint8_t*>(data.data()) + data.size()};
    auto s = std::make_unique<CompiledStage>();
    if (r.u32() != kCacheMagic || !r.raw(&s->stage, sizeof(s->stage))) return nullptr;
    s->words.resize(r.count(4));
    r.raw(s->words.data(), s->words.size() * 4);
    s->immediates.resize(r.count(4));
    r.raw(s->immediates.data(), s->immediates.size() * 4);
    s->resources.resize(r.count(4 * 3 + 8 + 4 + 4 * 3));
    for (Resource& res : s->resources) {
        res.kind = Resource::Kind(r.u32());
        res.index = r.u32();
        res.sizeBytes = r.u32();
        uint8_t flags[8] = {};
        r.raw(flags, sizeof(flags));
        res.read = flags[0], res.write = flags[1], res.irWrite = flags[2], res.textureDim = flags[3];
        res.textureArray = flags[4], res.element = flags[5], res.nullTexture = flags[6], res.inlineSampler = flags[7];
        res.typeName = r.str();
        res.argbufSet = r.u32();
        res.argbufOffset = r.u32();
        res.readEnd = r.u32();
    }
    s->varyingNames.resize(r.count(4));
    for (std::string& v : s->varyingNames) v = r.str();
    s->inlineSamplers.resize(r.count(4 + sizeof(Sampler)));
    for (auto& is : s->inlineSamplers) {
        is.first = r.u32();
        r.raw(&is.second, sizeof(is.second));
    }
    s->iboBase = r.u32();
    s->writesMemory = r.u32() != 0;
    s->name = r.str();
    s->listing = r.str();
    if (!r.ok || r.p != r.end) return nullptr;
    s->stage.k.words = s->words.data();
    s->stage.k.numWords = uint32_t(s->words.size());
    s->stage.k.immediates = s->immediates.empty() ? nullptr : s->immediates.data();
    s->stage.k.numImmediates = uint32_t(s->immediates.size());
    s->stage.k.name = s->name.c_str();
    s->stage.k.source = "";
    if (!stageWithinLimits(*s)) return nullptr;
    return s;
}

std::unique_ptr<CompiledStage> stageCacheLoad(const std::string& path, std::string* blob, bool trusted) {
    cacheWritesDrain();   // (redfin hm-int5) HM_CACHE_WRITE_ASYNC: this process's own writes first
    FILE* f = fopen(path.c_str(), "rb");
    if (f == nullptr) return nullptr;
    struct stat st;
    if (!trusted && (fstat(fileno(f), &st) != 0 || !S_ISREG(st.st_mode) || (st.st_uid != geteuid() && st.st_uid != 0) ||
                     (st.st_mode & (S_IWGRP | S_IWOTH)) != 0)) {
        fclose(f);
        return nullptr;
    }
    std::string data;
    char chunk[65536];
    for (size_t n; (n = fread(chunk, 1, sizeof(chunk), f)) > 0;) data.append(chunk, n);
    fclose(f);
    std::unique_ptr<CompiledStage> s = stageCacheParse(data);
    if (s != nullptr && blob != nullptr) *blob = std::move(data);
    return s;
}

// (redfin hm-cache) HM_STAGE_MEMO=1 (default): the stages this process has compiled or read, kept as their cache
// bytes (at most HM_STAGE_MEMO_MB, default 48 MB, the oldest let go first), so that a stage asked for again -- a
// specialisation of a pipeline CoreAnimation made anew after the display slept, the same configuration on another
// pipeline object -- is neither compiled nor read from the disk again. Kept without a cache directory too.
std::mutex gMemoLock;
std::map<std::string, std::shared_ptr<const std::string>> gMemo;
std::deque<std::string> gMemoOrder;
size_t gMemoBytes = 0;
bool memoOn() { return envOn("HM_STAGE_MEMO", true); }   // (read each time: the host tests turn it off and on)
size_t memoLimit() {
    static const size_t mb = [] { const char* e = getenv("HM_STAGE_MEMO_MB"); return e != nullptr && e[0] ? size_t(atoi(e)) : size_t(48); }();
    return mb << 20;
}
std::shared_ptr<const std::string> memoBlobFind(const std::string& key) {
    if (!memoOn() || key.empty()) return nullptr;
    std::lock_guard<std::mutex> g(gMemoLock);
    auto it = gMemo.find(key);
    return it != gMemo.end() ? it->second : nullptr;
}
std::unique_ptr<CompiledStage> memoFind(const std::string& key) {
    if (!memoOn() || key.empty()) return nullptr;
    std::shared_ptr<const std::string> blob;
    {
        std::lock_guard<std::mutex> g(gMemoLock);
        auto it = gMemo.find(key);
        if (it == gMemo.end()) return nullptr;
        blob = it->second;
    }
    return stageCacheParse(*blob);
}
void memoKeep(const std::string& key, std::string blob) {
    if (!memoOn() || key.empty() || blob.size() > memoLimit()) return;
    std::lock_guard<std::mutex> g(gMemoLock);
    if (gMemo.count(key) != 0) return;
    gMemoBytes += blob.size();
    gMemo.emplace(key, std::make_shared<const std::string>(std::move(blob)));
    gMemoOrder.push_back(key);
    while (gMemoBytes > memoLimit() && !gMemoOrder.empty()) {
        auto it = gMemo.find(gMemoOrder.front());
        if (it != gMemo.end()) {
            gMemoBytes -= it->second->size();
            gMemo.erase(it);
        }
        gMemoOrder.pop_front();
    }
}

// (redfin hm-trace) the process's cache counts (cacheTotals) and the trace's events for each
std::atomic<uint64_t> gTotals[12];
void totalsAdd(int i, uint64_t n) { gTotals[i].fetch_add(n, std::memory_order_relaxed); }
std::string traceStageName(const std::string& name) { return name.size() > 1 ? name.substr(1, 12) : std::string("(no cache)"); }

// (redfin hm-cache) HM_CACHE_MANIFEST=1 (default): beside each stage compiled into the writable cache, what made it --
// DIR/src/NAME.src (the constants, IBO_BASE, the known buffer, the bitcode's name) and the bitcode once,
// DIR/bc/HASH.bc -- so that a host (bench/hm-seed) can compile the same stages again into a cache-seed directory after
// HAKIOS_METAL_CACHE_FORMAT changes, without the phone drawing every screen again. The bitcode is the phone's own
// (Apple's QuartzCore functions among it): it stays on the phone and in the PC's project folder, never in git.
bool manifestOn() { return envOn("HM_CACHE_MANIFEST", true); }
void stageManifestSave(const std::string& name, const void* bitcode, size_t size, const FunctionConstants& constants, uint32_t iboBase,
                       const KnownBuffer* known) {
    const char* dir = getenv("HAKIOS_METAL_CACHE");
    if (!manifestOn() || dir == nullptr || dir[0] == 0 || name.size() < 2) return;
    Hash128 bh;
    bh.mix(bitcode, size);
    const std::string bcName = bh.hex() + ".bc";
    const std::string d(dir);
    mkdir((d + "/src").c_str(), 0755);
    mkdir((d + "/bc").c_str(), 0755);
    const std::string bcPath = d + "/bc/" + bcName;
    if (access(bcPath.c_str(), F_OK) != 0) writeFileAtomically(bcPath, std::string(static_cast<const char*>(bitcode), size));
    CacheWriter w;
    w.u32(kManifestMagic);
    w.str(cacheKeyText());
    w.str(name.substr(1));   // (the stage's file name, for a host's check that it hashes the same)
    w.str(bcName);
    w.u32(uint32_t(size));
    w.u32(iboBase);
    w.u32(uint32_t(constants.size()));
    for (const FunctionConstant& c : constants) {
        w.u32(c.index);
        w.raw(&c.bits, sizeof(c.bits));
    }
    w.u32(known != nullptr ? 1 : 0);
    if (known != nullptr) {
        w.u32(known->binding);
        w.str(std::string(known->bytes.begin(), known->bytes.end()));
    }
    writeFileAtomically(d + "/src" + name.substr(0, name.size() - 6) + ".src", w.out);
}

}  // namespace comp

using namespace comp;

// (redfin hm-cache) for bench/hm-seed: the name a stage is filed under, "" without a cache configured
std::string stageCacheFileName(const void* bitcode, size_t size, const FunctionConstants& constants, uint32_t iboBase, const KnownBuffer* known, uint8_t rotation, const YcbcrLowering* ycbcr) {
    cacheWritesDrain();   // (redfin hm-int5) HM_CACHE_WRITE_ASYNC
    return stageCacheName(bitcode, size, constants, iboBase, known, rotation, ycbcr);
}
const char* stageCacheKeyText() { return cacheKeyText(); }


}  // namespace hakios::metal
#endif  // HAKIOS_METAL_MESA
