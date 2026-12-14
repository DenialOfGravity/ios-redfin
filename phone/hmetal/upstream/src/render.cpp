// The render path (render.hpp): ONE draw of a Program into ONE colour target in SYSMEM mode, as compute.cpp encodes a
// dispatch -- the refusals first, by name, then the table, then the stream group by group under render::Options'
// switches. The register sequence is turnip's sysmem pass and r3d path with fd6 as the second witness (render.hpp's
// file comment names the functions); every value here cites the line it was read at. Nothing of this has run on the
// phone: the fake GPU (fake_gpu.cpp) holds the stream together, hakios-metal-probe stage 9 is what measures it.
//
// SPDX-License-Identifier: MIT
#include "hakios-metal/render.hpp"
#include "render_internal.hpp"

#include <algorithm>
#include <atomic>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <cstdlib>
#include <initializer_list>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <optional>
#include <tuple>
#include <unistd.h>

#include "hakios-metal/a6xx.hpp"
#include "hakios-metal/command.hpp"
#include "hakios-metal/prof.hpp"
#include "hakios-metal/compiler.hpp"
#include "hakios-metal/texture.hpp"
#include "../tests/fixtures/xr_decode_bc.hpp"
#include "../tests/fixtures/xr_rb_fs_bc.hpp"      // (DSP-14) RB TP+CCU fragment shader for XR -> RGBA16Float   // (redfin hmv11) HM_XR_GPU's kernel
#include "../tests/fixtures/xr_encode_bc.hpp"   // (redfin hm-int5) HM_XR_WB=gpu's kernel
#include "../tests/fixtures/ycbcr_decode_bc.hpp"   // (redfin hmyc) HM_YCBCR=native's kernel
#include "../tests/fixtures/p010_decode_bc.hpp"    // (DSP-13) HM_YCBCR=native 10-bit P010 -> RGBA16Unorm kernel
#include "../tests/fixtures/p010_rb_vs_bc.hpp"     // (DSP-14) RB fullscreen triangle VS for P010 -> RGBA16Unorm
#include "../tests/fixtures/p010_rb_fs_bc.hpp"     // (DSP-14) RB TP+CCU fragment shader for P010 -> RGBA16Unorm

namespace hakios::metal {


// a pass's words onto the command buffer's stream, packet by packet, behind a NOP that marks where an encoder began
// (for whoever reads the stream back)
void appendStream(pm4::Stream& to, const pm4::Stream& from) {
    const std::vector<uint32_t>& w = from.words();
    to.packet(pm4::kNop, nullptr, 0);
    for (size_t i = 0; i < w.size();) {
        pm4::Header h = pm4::decode(w[i]);
        if (h.kind == pm4::Header::kRegisters) {
            to.registers(h.reg, &w[i + 1], h.count);
        } else {
            to.packet(h.opcode, h.count ? &w[i + 1] : nullptr, h.count);
        }
        i += 1 + h.count;
    }
}

// appendStream for the draws of one pass, leaving out every register write that puts the value the register already
// holds from earlier in the pass (REGS, as written so far). A draw re-emits all of its state -- 519 of a lone draw's 588
// words are register writes -- and CoreAnimation's draws in one pass differ in a handful, while the command processor's
// time for a draw (12.4 us measured, probe "pass cost") goes on reading them. Written whatever it holds: a register
// that is a command (HLSQ_INVALIDATE_CMD). Forgotten: everything, at a packet that may change registers behind the
// stream's back -- anything but the waits, loads, draws, events and markers a draw is made of.
static bool scratchOn() {
    static const bool v = [] {
        const char* e = getenv("HM_SCRATCH");
        return e == nullptr || strcmp(e, "0") != 0;
    }();
    return v;
}

// whether the registers' values are still known past a packet of OPCODE (appendDeduped; HM_DRAW_DIRECT's filter)
static bool dedupKeeps(uint32_t opcode) {
    using namespace a6xx;
    switch (opcode) {
    case pm4::kNop: case CP_WAIT_MEM_GTE: case CP_SKIP_IB2_ENABLE_GLOBAL: case CP_WAIT_FOR_IDLE: case CP_LOAD_STATE6_GEOM:
    case CP_LOAD_STATE6_FRAG: case CP_LOAD_STATE6: case CP_DRAW_INDX_OFFSET: case CP_DRAW_INDIRECT_MULTI: case CP_WAIT_REG_MEM:
    case CP_EVENT_WRITE: case CP_SET_MODE: case CP_SET_VISIBILITY_OVERRIDE: case CP_SET_MARKER: case CP_REG_TO_MEM:
    case pm4::kMemcpy: case pm4::kWaitMemWrites: case pm4::kWaitForMe:
        return true;
    case CP_SET_DRAW_STATE:
        return render::drawStateOn();
    default:
        return false;
    }
}

// (redfin hm-perf) HM_DRAW_DIRECT (default 1): a draw that goes on in the open sysmem pass is encoded straight onto the
// command buffer's stream through a filter that deduplicates as it writes (pm4::RegFilter): the same words as encoding
// it into a scratch stream and appendDeduped, without the scratch's writes, the read-back and the copy. 0: as before.
static std::atomic<int> gDrawDirectForce{-1};
static bool drawDirectOn() {
    static const bool env = [] {
        const char* e = getenv("HM_DRAW_DIRECT");
        return e == nullptr || e[0] == 0 || atoi(e) != 0;
    }();
    const int f = gDrawDirectForce.load(std::memory_order_relaxed);
    return f < 0 ? env : f != 0;
}
namespace {
struct DirectDedup {
    CommandBuffer::RegShadow* regs;
    bool forgot;
    // (GPU-34) live capture of cullFindDraws packet offsets while writing directly to stream_
    uint32_t scReg = 0;
    uint32_t at[2]{0, 0};
    uint8_t nAt = 0;
    bool tooManyDraws = false;
    uint32_t inv = 0, scTl = 0, scBr = 0;
    bool hasInv = false, hasSc = false;
    static bool hold(void* c, uint32_t reg, uint32_t value) {
        DirectDedup* d = static_cast<DirectDedup*>(c);
        return d->regs->hold(reg, value) && reg != a6xx::REG_A6XX_HLSQ_INVALIDATE_CMD;
    }
    static void packet(void* c, uint32_t opcode) {
        DirectDedup* d = static_cast<DirectDedup*>(c);
        if (!dedupKeeps(opcode)) {
            d->regs->clear();
            d->forgot = true;
        }
    }
    static void onRegWrite(void* c, uint32_t reg, uint32_t count, size_t firstValWord) {
        DirectDedup* d = static_cast<DirectDedup*>(c);
        if (reg <= a6xx::REG_A6XX_HLSQ_INVALIDATE_CMD && a6xx::REG_A6XX_HLSQ_INVALIDATE_CMD < reg + count) {
            d->inv = uint32_t(firstValWord + (a6xx::REG_A6XX_HLSQ_INVALIDATE_CMD - reg));
            d->hasInv = true;
        }
        if (reg <= d->scReg && d->scReg + 1 < reg + count) {
            d->scTl = uint32_t(firstValWord + (d->scReg - reg));
            d->scBr = d->scTl + 1;
            d->hasSc = true;
        }
    }
    static void onPacketAt(void* c, uint32_t opcode, size_t hdrWord) {
        DirectDedup* d = static_cast<DirectDedup*>(c);
        if (opcode == a6xx::CP_DRAW_INDX_OFFSET || opcode == a6xx::CP_DRAW_INDIRECT_MULTI) {
            if (d->nAt >= 2) d->tooManyDraws = true;
            else d->at[d->nAt++] = uint32_t(hdrWord);
        }
    }
};
}  // namespace

bool appendDeduped(pm4::Stream& to, const pm4::Stream& from, CommandBuffer::RegShadow& regs) {
    bool forgot = false;
    using namespace a6xx;
    const std::vector<uint32_t>& w = from.words();
    to.packet(pm4::kNop, nullptr, 0);
    for (size_t i = 0; i < w.size();) {
        pm4::Header h = pm4::decode(w[i]);
        if (h.kind == pm4::Header::kRegisters) {
            uint32_t runStart = 0, runLen = 0;
            for (uint32_t k = 0; k < h.count; k++) {
                const uint32_t reg = h.reg + k, value = w[i + 1 + k];
                const bool same = regs.hold(reg, value) && reg != REG_A6XX_HLSQ_INVALIDATE_CMD;
                if (!same) {
                    if (runLen == 0) runStart = k;
                    runLen++;
                } else if (runLen != 0) {
                    to.registers(h.reg + runStart, &w[i + 1 + runStart], runLen);
                    runLen = 0;
                }
            }
            if (runLen != 0) to.registers(h.reg + runStart, &w[i + 1 + runStart], runLen);
        } else {
            if (!dedupKeeps(h.opcode)) {
                regs.clear();   // (CP_SET_DRAW_STATE and the like: what the registers hold is no longer known here)
                forgot = true;
            }
            to.packet(h.opcode, h.count ? &w[i + 1] : nullptr, h.count);
        }
        i += 1 + h.count;
    }
    return forgot;
}

namespace render {
namespace {
uint32_t parseDrawSkip() {
    const char* e = getenv("HM_DRAW_SKIP");
    uint32_t m = 0;
#ifdef __APPLE__
    if (e == nullptr || e[0] == 0) {
        m = kSkipAll;
    } else
#endif
    if (e == nullptr || e[0] == 0 || strcmp(e, "0") == 0) {
        return 0;
    } else if (strcmp(e, "all") == 0 || strcmp(e, "1") == 0) {
        m = kSkipAll;
    } else {
        if (strstr(e, "prog") != nullptr) m |= kSkipProgram;
        if (strstr(e, "tex") != nullptr) m |= kSkipTextures;
        if (strstr(e, "table") != nullptr) m |= kSkipTable;
    }
    // (ws-hm-int13b, GPU-37) HM_SKIP_PROG: always honored (was skipped when HM_DRAW_SKIP=all);
    // default "noinv" (kSkipProgImm | kSkipProgInv) on __APPLE__ to elide per-draw 5-stage HLSQ_INVALIDATE_CMD
    // and compile-time immediate reloads on consecutive same-program draws.
    const char* q = getenv("HM_SKIP_PROG");
    if (q != nullptr && q[0] != 0) {
        if (strcmp(q, "old") == 0) m |= kSkipProgImm;
        else if (strcmp(q, "noinv") == 0) m |= kSkipProgImm | kSkipProgInv;
    }
#ifdef __APPLE__
    else {
        m |= kSkipProgImm | kSkipProgInv;
    }
#endif
    return m;
}
std::atomic<uint32_t> gDrawSkip{parseDrawSkip()};
}  // namespace

// (redfin hm-perf) HM_GROUP_SKIP (default 1)
namespace {
bool parseGroupSkip() {
    const char* e = getenv("HM_GROUP_SKIP");
    return e == nullptr || e[0] == 0 || atoi(e) != 0;
}
std::atomic<bool> gGroupSkip{parseGroupSkip()};
}  // namespace
bool groupSkipOn() { return gGroupSkip.load(std::memory_order_relaxed); }
void setGroupSkipForTesting(int on) { gGroupSkip.store(on < 0 ? parseGroupSkip() : on != 0); }

// (redfin hm-perf) HM_LINK_MEMO (default 1)
namespace {
bool parseLinkMemo() {
    const char* e = getenv("HM_LINK_MEMO");
    return e == nullptr || e[0] == 0 || atoi(e) != 0;
}
std::atomic<bool> gLinkMemo{parseLinkMemo()};
}  // namespace
bool linkMemoOn() { return gLinkMemo.load(std::memory_order_relaxed); }
void setLinkMemoForTesting(int on) { gLinkMemo.store(on < 0 ? parseLinkMemo() : on != 0); }

uint32_t drawSkip() { return gDrawSkip.load(std::memory_order_relaxed); }
void reloadDrawSkipForTesting() {
    gDrawSkip.store(parseDrawSkip());
    reloadDrawEnvForTesting();   // (redfin hm-perf)
}

// (ws-hm-int12) HM_NOUC
namespace {
bool parseNoUc() {
    const char* e = getenv("HM_NOUC");
#ifdef __APPLE__
    return e == nullptr || e[0] == 0 || atoi(e) != 0;
#else
    return e != nullptr && e[0] != 0 && atoi(e) != 0;
#endif
}
std::atomic<bool> gNoUc{parseNoUc()};
std::atomic<uint64_t> gUc[6];
}  // namespace
bool noUc() { return gNoUc.load(std::memory_order_relaxed); }
void noUcSetForTesting(int on) { gNoUc.store(on < 0 ? parseNoUc() : on != 0); }
void ucCount(int kind, uint64_t bytes) {
    gUc[2 * kind].fetch_add(1, std::memory_order_relaxed);
    gUc[2 * kind + 1].fetch_add(bytes, std::memory_order_relaxed);
}
void ucReadStats(uint64_t out[6]) {
    for (int i = 0; i < 6; i++) out[i] = gUc[i].load(std::memory_order_relaxed);
}
void ucResetForTesting() {
    for (auto& c : gUc) c.store(0);
}
const uint8_t* cpuView(const Buffer* b, uint64_t off, uint64_t n, bool* cached) {
    *cached = false;
    if (b == nullptr || off > b->length() || n > b->length() - off) return nullptr;
    if (noUc() && b->shadow() != nullptr && off <= b->shadowLength() && n <= b->shadowLength() - off) {
        *cached = true;
        return b->shadow() + off;
    }
    return b->contents() != nullptr ? static_cast<const uint8_t*>(b->contents()) + off : nullptr;
}
const uint8_t* cpuRead(const Buffer* b, uint64_t off, uint64_t n, void* scratch) {
    bool cached = false;
    const uint8_t* p = cpuView(b, off, n, &cached);
    if (p == nullptr) return nullptr;
    if (cached) {
        ucCount(kUcShadow, n);
        return p;
    }
    if (noUc() && scratch != nullptr) {
        memcpy(scratch, p, size_t(n));
        ucCount(kUcBulk, n);
        return static_cast<const uint8_t*>(scratch);
    }
    ucCount(kUcScattered, n);
    return p;
}
}  // namespace render

// (redfin hmv4) The extended-range colour attachments of a pass (HM_XR_RT=1): each replaced by its RGBA16Float companion
// (Texture::xrTarget), whose texels the pass loads decoded from the surface when it loads and the companion is not live.
// The buffer then writes each companion back into its surface's rows when it completes (HM_XR_WB=1), off the queue's
// completion thread: one worker, a companion queued once however many buffers drew it before it ran.
namespace {
std::atomic<uint64_t> gPassSplits[4];   // (redfin hmv4) CommandBuffer::passSplits
// (ws-hm-perf2) HM_PASS_FLUSH / HM_PASS_STATIC / HM_PASS_MERGE, each -1 (the environment's) or what a test set
std::atomic<int> gPassLazyForce{-1}, gPassStaticForce{-1}, gPassMergeForce{-1};
std::atomic<int> gClearDceForce{-1};   // (GPU-33) HM_CLEAR_DCE test override
bool envSwitch(const char* name, const char* offValue) {
    const char* e = getenv(name);
    return e == nullptr || strcmp(e, offValue) != 0;
}
// the GPU address range of a texture's memory (its buffer's, so two textures over one surface or one buffer meet)
bool memoryOf(const Texture* t, uint64_t* lo, uint64_t* hi) {
    if (t == nullptr || t->buffer() == nullptr) return false;
    *lo = t->buffer()->gpuAddress();
    *hi = *lo + std::max<uint64_t>(t->buffer()->length(), 1);
    // (ws-hm-int6) a compressed texture's flag buffer is memory the RB writes and the TP / 2D engine read with its
    // blocks: inside its buffer in both layouts made here (fdl6's, flags first; the kernel's surface metadata, checked
    // against its size by wrapUbwcSurface), and taken in explicitly so the range is data + flags whatever the layout
    if (t->compressed()) {
        *lo = std::min<uint64_t>(*lo, t->flagAddress());
        *hi = std::max<uint64_t>(*hi, t->flagAddress() + std::max<uint64_t>(t->flagLayerSize(), 1));
    }
    return true;
}
bool memoryOf(const Buffer* b, uint64_t* lo, uint64_t* hi) {
    if (b == nullptr) return false;
    *lo = b->gpuAddress();
    *hi = *lo + std::max<uint64_t>(b->length(), 1);
    return true;
}
std::atomic<uint64_t> gXrStats[10];      // (redfin hmv8, hmv10) CommandBuffer::xrStats
// (redfin hmv8) HM_XR_SYNC: 0 off, else on (default 1) with HM_XR_SYNC_MS the longest wait -- (redfin hmv10) default 250
// (was 50: var8's Safari run timed out 18 of 182 barriers while the ring was 100-200 ms deep behind WebKit's tiles, and a
// tile decoded then was decoded before WebKit's GPU wrote it: blank, kept on screen until CoreAnimation drew it again)
unsigned xrSyncMs() {
    static const unsigned ms = [] {
        const char* e = getenv("HM_XR_SYNC");
        if (e != nullptr && e[0] == '0') return 0u;
        const char* m = getenv("HM_XR_SYNC_MS");
        const int v = m != nullptr && m[0] != 0 ? atoi(m) : 250;
        return unsigned(v > 0 ? v : 250);
    }();
    return ms;
}
// (redfin hmv10) HM_XR_LATE=1 (default): a surface's decode at the commit, just before the IB goes to the kernel (after
// the ring barrier), not at the draw's encode: CoreAnimation's encode of a frame took 30-110 ms in var8's Safari run, and
// the WebKit GPU work CoreAnimation's commit waits for may reach the ring during it. 0: at the draw (as hmv8).
bool xrLateOn() {
    static const bool on = [] { const char* e = getenv("HM_XR_LATE"); return e == nullptr || e[0] != '0'; }();
    return on;
}
// (redfin hmv10) HM_XR_CHECK=1 (default): at a buffer's completion, a sum of every 16th row of each surface it decoded,
// against the sum at the decode: a difference = another process's GPU wrote the rows after they were read (the drawn copy
// was stale). Counted ('changed after decode' in the plug-in's surfaces line) and the first 40 said. 0: no check.
bool xrCheckOn() {
#ifdef __APPLE__
    static const bool on = [] { const char* e = getenv("HM_XR_CHECK"); return e != nullptr && e[0] != '\0' && e[0] != '0'; }();
    return on;
#else
    const char* e = getenv("HM_XR_CHECK");
    return e != nullptr && e[0] != '\0' && e[0] != '0';
#endif
}
// (redfin hmv10) HM_XR_WB_SYNC=1 (default): an XR target's write-back into its surface's rows done on the completion
// thread, before the buffer's completed handlers (CoreAnimation's) run: the rows are whole when Metal says the work is
// done, as on an iPhone. 0: on the write-back worker, after (hmv4): a reader of the surface outside this process (or a
// display path) could see the rows rewritten top to bottom. Write-backs of more than 8 ms are said (first 40).
bool xrWbSyncOn() {
    static const bool on = [] { const char* e = getenv("HM_XR_WB_SYNC"); return e == nullptr || e[0] != '0'; }();
    return on;
}
struct XrDrawn {
    std::shared_ptr<const Texture> source;
    std::shared_ptr<Texture::XrTarget> target;
    uint64_t at = 0;   // the target's state after this buffer's last draw into it
    uint32_t w = 0, h = 0;   // (redfin hm-int5) the region to write back: the largest of the textures drawn through it
    bool gpu = false;        // (redfin hm-int5) HM_XR_WB=gpu: written back by this buffer's xr_encode (xrEncodeAppend)
};
std::atomic<uint64_t> gXrEnc[5];   // (redfin hm-int5) CommandBuffer::xrEncodeStats
// (redfin hm-int5) HM_XR_VERIFY=N (default 4): the first N GPU write-backs compared, at their buffer's completion, with
// the processor's codes for the same texels (every 8th row): "xr: encode verify ..." (a later buffer that drew the
// companion again before this completion makes a difference that is not the kernel's: said as such)
void xrEncodeVerify(const XrDrawn& d) {
    static const uint32_t n = [] { const char* e = getenv("HM_XR_VERIFY"); return e != nullptr && e[0] ? uint32_t(atoi(e)) : 0u; }();
    static std::atomic<uint32_t> done{0};
    if (n == 0 || done.load() >= n || done.fetch_add(1) >= n) return;
    const Texture& c = *d.target->tex;
    const Texture& t = *d.source;
    const uint8_t* comp = static_cast<const uint8_t*>(c.contents());
    const uint8_t* rows = static_cast<const uint8_t*>(t.contents());
    if (comp == nullptr || rows == nullptr) return;
    const std::vector<uint32_t>& tab = Texture::xrEncodeTable();
    const uint8_t xr = t.info().xr;
    const uint32_t lut = (xr == 2 || xr == 4) ? 65536u : 0u;
    uint64_t checked = 0, differ = 0;
    uint32_t fx = 0, fy = 0, fg = 0, fc = 0;
    const uint64_t at = d.target->state.load();
    for (uint32_t y = 0; y < d.h; y += 8) {
        for (uint32_t x = 0; x < d.w; x++) {
            uint16_t hv[4];
            memcpy(hv, comp + uint64_t(y) * c.bytesPerRow() + 8ull * x, 8);
            const uint32_t r = tab[lut + hv[0]], g = tab[lut + hv[1]], b = tab[lut + hv[2]];
            uint32_t want[2], got[2] = {0, 0};
            const bool wide = t.info().bytesPerPixel == 8;
            if (!wide) {
                want[0] = b | g << 10 | r << 20;
                memcpy(got, rows + uint64_t(y) * t.bytesPerRow() + 4ull * x, 4);
            } else {
                want[0] = b << 6 | g << 22;
                want[1] = r << 6 | tab[hv[3]] << 22;
                memcpy(got, rows + uint64_t(y) * t.bytesPerRow() + 8ull * x, 8);
            }
            checked++;
            if (got[0] != want[0] || (wide && got[1] != want[1])) {
                if (differ++ == 0) fx = x, fy = y, fg = got[0], fc = want[0];
            }
        }
    }
    gXrEnc[3]++;
    if (differ != 0) gXrEnc[4]++;
    char line[320];
    snprintf(line, sizeof line, "xr: encode verify surface %u (%ux%u region): %llu of %llu texels differ%s%s", t.surface(), d.w, d.h,
             (unsigned long long)differ, (unsigned long long)checked, differ ? "" : " (GPU = processor)",
             differ && (d.target->state.load() != at || (d.target->state.load() & 1)) ? "; the companion was drawn again since" : "");
    std::string text(line);
    if (differ != 0) {
        char more[96];
        snprintf(more, sizeof more, "; first at (%u, %u): GPU %#x, processor %#x", fx, fy, fg, fc);
        text += more;
    }
    render::notify(text);
}
class XrWriteBacks {
public:
    static XrWriteBacks& the() {
        static XrWriteBacks* w = new XrWriteBacks;   // (never destroyed: its thread runs for the process)
        return *w;
    }
    void post(const XrDrawn& d) {
        {
            std::lock_guard<std::mutex> g(m_);
            for (XrDrawn& q : q_) {
                if (q.target == d.target) {   // queued already: the later state, and the source that drew it
                    q = d;
                    return;
                }
            }
            q_.push_back(d);
        }
        more_.notify_one();
    }
private:
    XrWriteBacks() : thread_([this] { run(); }) { thread_.detach(); }
    void run() {
        std::unique_lock<std::mutex> g(m_);
        for (;;) {
            more_.wait(g, [this] { return !q_.empty(); });
            XrDrawn d = q_.front();
            q_.pop_front();
            g.unlock();
            {
                std::lock_guard<std::mutex> w(d.target->wb);
                d.source->xrWriteBack(*d.target, d.w, d.h);
            }
            d.target->settled(d.at);
            d = XrDrawn{};
            g.lock();
        }
    }
    std::mutex m_;
    std::condition_variable more_;
    std::deque<XrDrawn> q_;
    std::thread thread_;
};
bool xrGpuOn();
}  // namespace

void CommandBuffer::recordXrDrawn(const Texture& dst, const std::shared_ptr<void>& targetVoid) {
    std::shared_ptr<Texture::XrTarget> x = std::static_pointer_cast<Texture::XrTarget>(targetVoid);
    const uint64_t at = x->drew();
    keepAlive(x);
    bool found = false;
    for (auto& [key, rec] : xrDrawn_) {
        if (key == x.get()) {
            XrDrawn* d = static_cast<XrDrawn*>(rec.get());
            d->at = at;
            d->w = std::max(d->w, dst.width());   // (redfin hm-int5) another texture of the same surface
            d->h = std::max(d->h, dst.height());
            found = true;
        }
    }
    if (!found) {
        Texture::xrLocalWrite();   // (redfin xrreuse) a pass or blit wrote an extended-range target
        auto rec = std::make_shared<XrDrawn>();
        rec->source = Texture::byResourceId(dst.resourceId());
        rec->target = x;
        rec->at = at;
        rec->w = dst.width();
        rec->h = dst.height();
        if (xrDrawn_.empty() && Texture::xrWriteBackMode() != 0) {
            addCompletedHandler([](CommandBuffer& cb) {
                if (cb.status() != kCompleted) return;
                for (auto& [key, r] : cb.xrDrawn_) {
                    const XrDrawn* d = static_cast<const XrDrawn*>(r.get());
                    if (d->source == nullptr) continue;
                    if (d->gpu) {   // (redfin hm-int5) HM_XR_WB=gpu: the rows were written by this buffer's xr_encode
                        xrEncodeVerify(*d);
                        d->target->settled(d->at);
                        continue;
                    }
                    if (!xrWbSyncOn()) {
                        XrWriteBacks::the().post(*d);
                        continue;
                    }
                    // (redfin hmv10) HM_XR_WB_SYNC: here, before the buffer's own handlers
                    const uint64_t t0 = cb.queue_.gpu().transport().nowNs();
                    {
                        std::lock_guard<std::mutex> w(d->target->wb);
                        d->source->xrWriteBack(*d->target, d->w, d->h);
                    }
                    d->target->settled(d->at);
                    const uint64_t us = (cb.queue_.gpu().transport().nowNs() - t0) / 1000;
                    gXrStats[8]++;
                    gXrStats[9] += us;
                    static std::atomic<uint32_t> said{0};
                    if (us > 8000 && said.fetch_add(1) < 40) {
                        render::notify("XR write-back of surface " + render::n(d->source->surface()) + " (" + render::n(d->source->width()) +
                                       "x" + render::n(d->source->height()) + ") on the completion thread: " + render::n(uint32_t(us / 1000)) +
                                       " ms (HM_XR_WB_SYNC)");
                    }
                }
                cb.xrDrawn_.clear();
            });
        }
        xrDrawn_.emplace_back(x.get(), rec);
    }
}

bool CommandBuffer::xrRedirect(const RenderPass& given, RenderPass* out, const RenderPass** use, std::string* why) {
    *use = &given;
    auto xrOf = [](const Texture* t) { return t != nullptr && t->info().xr != 0; };
    bool any = xrOf(given.color0);
    for (const ColorAttachment& a : given.more) any = any || xrOf(a.texture);
    if (!any) return true;
    *out = given;
    auto redirect = [&](const Texture*& t, uint32_t level, LoadAction load) -> bool {
        if (!xrOf(t)) return true;
        if (level != 0) return render::refuse(why, std::string("a ") + t->info().name + " colour attachment at level " + render::n(level) + ": its companion has one level");
        // (redfin ui90-xrenc) GPU xr_decode for XR render target LoadAction::kLoad:
        // Avoid synchronous 9-12 ms CPU xrDecodeRect() into write-combined memory inside CommandBuffer::draw()
        // for 1125x1536 Safari off-screen tiles. Queue into xrLate_ so xrDecodeDeferred() runs xr_decode on the GPU
        // before this buffer's first draw (and falls back to CPU if there is no compiler).
        std::shared_ptr<const Texture> srcRef;
        bool gpuLoad = false;
        if (load == LoadAction::kLoad && xrGpuOn() && hasCompiler() &&
            t->bytesPerRow() % 4 == 0 && t->buffer() != nullptr && !t->compressed()) {
            srcRef = Texture::byResourceId(t->resourceId());
            gpuLoad = srcRef != nullptr;
        }
        std::shared_ptr<Texture::XrTarget> x = t->xrTarget(queue_.gpu(), load == LoadAction::kLoad && !gpuLoad, why);
        if (x == nullptr) return false;
        if (gpuLoad && !x->live()) {
            if (x->tex->width() == t->width() && x->tex->height() == t->height() && x->tex->bytesPerRow() % 8 == 0) {
                XrLate l;
                l.source = std::move(srcRef);
                l.copy = x->tex;
                l.isTarget = true;
                xrLate_.push_back(std::move(l));
            } else {
                x = t->xrTarget(queue_.gpu(), true, why);
                if (x == nullptr) return false;
            }
        }
        recordXrDrawn(*t, x);
        t = t->xrRenderView(*x);   // (redfin hm-int5) the companion, or this texture's region of its surface's
        return true;
    };
    if (!redirect(out->color0, out->level, out->load)) return false;
    for (ColorAttachment& a : out->more) {
        if (!redirect(a.texture, a.level, a.load)) return false;
    }
    *use = out;
    return true;
}

// (GPU-26) Redirect extended-range textures (BGR10_XR / BGR10_XR_sRGB / BGRA10_XR / b3a8) bound to compute kernels:
//   - image writes (e.g. HDRProcessing hdr10_packed420_cif10 writing linear half4 into 'w30r' BGR10_XR_sRGB):
//     redirect into the RGBA16Float XrTarget companion and queue xrEncodeAppend() at commit (loads prior surface
//     contents first if the kernel also reads the image).
//   - sampled/read textures: redirect to the live companion or decoded RGBA16Float copy, matching draw().
bool CommandBuffer::xrRedirectCompute(const Kernel& k, const Bindings& given, Bindings* out, const Bindings** use, std::string* why) {
    *use = &given;
    if (xrMode() != 1) return true;
    for (size_t i = 0; i < given.textures.size(); i++) {
        const Texture* t = given.textures[i];
        if (t == nullptr || t->info().xr == 0) continue;
        const bool isImgWrite = i < kMaxTextureSlots && k.textures[i].kind == kTexImage && k.textures[i].write != 0;
        const bool isImgRead = i < kMaxTextureSlots && k.textures[i].kind == kTexImage && k.textures[i].read != 0;
        const Texture* sub = nullptr;
        if (isImgWrite) {
            std::shared_ptr<const Texture> srcRef;
            bool gpuLoad = false;
            if (isImgRead && xrGpuOn() && hasCompiler() &&
                t->bytesPerRow() % 4 == 0 && t->buffer() != nullptr && !t->compressed()) {
                srcRef = Texture::byResourceId(t->resourceId());
                gpuLoad = srcRef != nullptr;
            }
            std::shared_ptr<Texture::XrTarget> x = t->xrTarget(queue_.gpu(), isImgRead && !gpuLoad, why);
            if (x == nullptr) return false;
            if (gpuLoad && !x->live()) {
                if (x->tex->width() == t->width() && x->tex->height() == t->height() && x->tex->bytesPerRow() % 8 == 0) {
                    XrLate l;
                    l.source = std::move(srcRef);
                    l.copy = x->tex;
                    l.isTarget = true;
                    xrLate_.push_back(std::move(l));
                } else {
                    x = t->xrTarget(queue_.gpu(), true, why);
                    if (x == nullptr) return false;
                }
            }
            recordXrDrawn(*t, x);
            keepAlive(x);
            sub = t->xrRenderView(*x);
        } else {
            for (const auto& [src, copy] : xrDecoded_) {
                if (src == t) sub = copy.get();
            }
            if (sub == nullptr) {
                if (std::shared_ptr<Texture::XrTarget> live = t->xrLive()) {
                    keepAlive(live);
                    std::shared_ptr<Texture> view = t->xrSampleView(*live);
                    xrDecoded_.emplace_back(t, view);
                    sub = view.get();
                }
            }
            if (sub == nullptr && t->surface() != 0 && xrLateOn()) {
                bool decode = true;
                Texture::XrReuseKey key;
                std::shared_ptr<Texture> c = Texture::xrReuseMode() != 0 ? t->xrDecodeReuse(queue_.gpu(), &decode, &key, why)
                                                                         : t->xrDecode(queue_.gpu(), why, false);
                if (c == nullptr) return false;
                if (Texture::xrReuseMode() == 0) Texture::xrReuseCount(0);
                keepAlive(c);
                if (decode) {
                    XrLate l;
                    l.source = Texture::byResourceId(t->resourceId());
                    l.copy = c;
                    l.key = key;
                    xrLate_.push_back(std::move(l));
                    gXrStats[5]++;
                }
                xrDecoded_.emplace_back(t, c);
                sub = c.get();
            }
            if (sub == nullptr) {
                if (t->surface() != 0 && !xrSynced_ && xrSyncMs() > 0) {
                    xrSynced_ = true;
                    const uint64_t t0 = queue_.gpu().transport().nowNs();
                    const int e = queue_.ringBarrier(int64_t(xrSyncMs()) * 1000000);
                    gXrStats[2]++;
                    gXrStats[3] += (queue_.gpu().transport().nowNs() - t0) / 1000;
                    if (e != 0) gXrStats[4]++;
                }
                gXrStats[0]++;
                if (t->surface() != 0) gXrStats[1]++;
                std::shared_ptr<Texture> c = t->xrDecode(queue_.gpu(), why);
                if (c == nullptr) return false;
                keepAlive(c);
                xrDecoded_.emplace_back(t, c);
                sub = c.get();
            }
        }
        if (*use != out) {
            *out = given;
            *use = out;
        }
        out->textures[i] = sub;
    }
    return true;
}

// (redfin hm-int4) HM_DEADFILL=1 (default; 0: every draw recorded, as hm-int3): SweetMetal2's SWEET_DEADFILL mode 1 in
// the pass recording. A draw that a later draw of the same pass overwrites completely is taken back out of the stream:
// the later one has the same geometry (the same program, the same vertex bindings, or vertex bytes equal, the same draw
// numbers, viewport and scissor: the same pixels rasterised), and writes every one of them opaquely (no blending, all
// four channels, no discard, no sample mask, no framebuffer read, no depth or stencil, one sample); the earlier one
// writes nothing but colour 0 (no device buffer, image or visibility write). Only the pass's last draw is taken back
// (nothing recorded after it: the stream ends with its words), and only in sysmem with no per-draw stamps; HM_HANG_DUMP's
// marks move with it. CoreAnimation draws a full-screen opaque fill of a layer and then fills it again in the same
// pass; the first is
// ~1.7 ms of a sysmem pass on the A620 for nothing. Counted in Counts::fillsDropped and hakios_metal_fills_dropped().
std::atomic<uint64_t> gFillsDropped{0};
// (redfin hm-perf) HM_ENV_CACHE (default 1; 0: a getenv at every use, as before): the switches the draw path read with a
// getenv every draw (HM_DEADFILL, HM_DD -- up to three times a draw) or every pass (HM_CULL, HM_SKIP_CULL) read once.
// render::reloadDrawEnvForTesting reads them again (the tests' environment helpers call it after their setenv).
namespace {
constexpr int kEnvUnread = INT_MIN;
std::atomic<int> gEnvDeadFill{kEnvUnread}, gEnvCull{kEnvUnread}, gEnvDd{kEnvUnread}, gEnvSkipCull{kEnvUnread};
std::atomic<int> gEnvClearDce{kEnvUnread};   // (GPU-33) HM_CLEAR_DCE
bool envCacheOn() {
    static const bool on = [] {
        const char* e = getenv("HM_ENV_CACHE");
        return e == nullptr || e[0] == 0 || atoi(e) != 0;
    }();
    return on;
}
int parseDeadFill() {
    const char* e = getenv("HM_DEADFILL");
#ifdef __APPLE__
    return e == nullptr || e[0] == 0 ? 2 : atoi(e);
#else
    return e == nullptr || e[0] == 0 ? 1 : atoi(e);
#endif
}
int parseCull() {
    const char* e = getenv("HM_CULL");
#ifdef __APPLE__
    const int v = e != nullptr && e[0] != 0 ? atoi(e) : 2;
#else
    const int v = e != nullptr && e[0] != 0 ? atoi(e) : 0;
#endif
    return v < 0 ? 0 : v > 3 ? 3 : v;
}
int parseDd() {
    const char* e = getenv("HM_DD");
    return e != nullptr && atoi(e) != 0 ? 1 : 0;
}
int parseSkipCull() {   // 1 inv (default), 2 pin, 0 off
    const char* e = getenv("HM_SKIP_CULL");
    return e == nullptr || strcmp(e, "inv") == 0 ? 1 : strcmp(e, "pin") == 0 ? 2 : strcmp(e, "off") == 0 ? 0 : 1;
}
int cachedEnv(std::atomic<int>& slot, int (*parse)()) {
    if (!envCacheOn()) return parse();
    int v = slot.load(std::memory_order_relaxed);
    if (v == kEnvUnread) {
        v = parse();
        slot.store(v, std::memory_order_relaxed);
    }
    return v;
}
int parseClearDce() {
    const char* e = getenv("HM_CLEAR_DCE");
    const int v = e != nullptr && e[0] != 0 ? atoi(e) : 1;   // (GPU-33) default ON (0 disables)
    return v <= 0 ? 0 : v;
}
}  // namespace
namespace render {
void reloadDrawEnvForTesting() {
    for (std::atomic<int>* s : {&gEnvDeadFill, &gEnvCull, &gEnvDd, &gEnvSkipCull, &gEnvClearDce}) {
        s->store(kEnvUnread);
    }
    reloadFetchEnv();
}
}  // namespace render
// (redfin memless) HM_MEMLESS, HM_MEMLESS_LOG (render.hpp)
namespace {
std::atomic<int> gEnvMemless{kEnvUnread}, gEnvMemlessLog{kEnvUnread};
int parseMemless() {
    const char* e = getenv("HM_MEMLESS");
#ifdef __APPLE__
    return e != nullptr && e[0] != 0 ? atoi(e) : 1;
#else
    return e != nullptr && e[0] != 0 ? atoi(e) : 0;
#endif
}
int parseMemlessLog() {
    const char* e = getenv("HM_MEMLESS_LOG");
    return e != nullptr && e[0] != 0 ? atoi(e) : 0;
}
int envOnce(std::atomic<int>& slot, int (*parse)()) {
    int v = slot.load(std::memory_order_relaxed);
    if (v == kEnvUnread) {
        v = parse();
        slot.store(v, std::memory_order_relaxed);
    }
    return v;
}
}  // namespace
namespace render {
int memlessMode() { return envOnce(gEnvMemless, parseMemless); }
bool memlessLogOn() { return envOnce(gEnvMemlessLog, parseMemlessLog) != 0; }
void reloadMemlessForTesting() {
    gEnvMemless.store(kEnvUnread);
    gEnvMemlessLog.store(kEnvUnread);
}
uint32_t memlessAttachments(const RenderPass& pass) {
    uint32_t m = 0;
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const Texture* t = i == 0 ? pass.color0 : pass.more[i - 1].texture;
        // (one sample, one level, a plain 2D texture: what Metal makes memoryless for a colour attachment; a resolve
        // reads a multisample one's memory, and the rows past another's bottom are its next level or layer)
        if (t != nullptr && t->memoryless() && t->samples() == 1 && t->levels() == 1 && t->type() == TextureType::k2D) m |= 1u << i;
    }
    return m;
}
}  // namespace render
bool deadFillOn() { return cachedEnv(gEnvDeadFill, parseDeadFill) != 0; }
// a draw that writes colour 0 alone and nothing else (it may be taken back), and that writes every pixel it covers
// opaquely (it may take back another): bit 1 and bit 2
uint32_t deadFillRole(const Program& program, const RenderPass& pass, const Draw& d) {
    if (pass.color0 == nullptr || pass.depth != nullptr || pass.stencil != nullptr || pass.color0->samples() != 1 || program.samples > 1) return 0;
    if (d.visibilityMode != 0 || d.indirect != nullptr || d.instanceCount != 1) return 0;
    if (render::drawnAttachments(program, pass) != 1u) return 0;
    if ((program.vs.k.numSsbos != 0 && (program.ssboWrites & 1)) || (program.fs.k.numSsbos != 0 && (program.ssboWrites & 2))) return 0;
    for (const Stage* s : {&program.vs, &program.fs}) {
        for (uint32_t i = 0; i < kMaxTextureSlots; i++) {
            if (s->k.textures[i].kind == kTexImage) return 0;
        }
    }
    uint32_t role = 1;
    if (!program.blend.enabled && (program.blend.writeMask & 0xf) == 0xf && !program.fs.hasKill && !program.fs.writesSmask && !program.fs.fbRead &&
        program.fs.sampleMaskRegid == a6xx::kRegidNone) {
        role |= 2;
    }
    return role;
}
// the geometry a draw rasterises, as bytes: equal keys, equal pixels covered. A vertex buffer is named by its object and
// offset, or, when it is a small one (setVertexBytes: at most 4 KB from the offset), by its bytes
// (ws-hm-int13) into K, emptied first (its capacity kept: was a new vector grown from nothing every draw)
void deadFillKey(const Program& program, const Draw& d, const Bindings& vs, std::vector<uint8_t>& k) {
    k.clear();
    auto add = [&](const void* p, size_t n) { k.insert(k.end(), static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + n); };
    const Program* pp = &program;
    add(&pp, sizeof pp);
    const uint32_t nums[] = {uint32_t(d.primitive), d.cullMode, d.winding, d.vertexStart, d.vertexCount, d.instanceCount, d.indexType,
                             uint32_t(d.baseVertex), d.baseInstance};
    add(nums, sizeof nums);
    add(&d.indexBuffer, sizeof d.indexBuffer);
    add(&d.indexOffset, sizeof d.indexOffset);
    add(&d.viewport, sizeof d.viewport);
    add(&d.scissor, sizeof d.scissor);
    for (const Binding& b : vs.buffers) {
        const uint64_t len = b.buffer != nullptr && b.buffer->length() > b.offset ? b.buffer->length() - b.offset : 0;
        if (b.buffer != nullptr && len <= 4096 && b.buffer->contents() != nullptr) {
            const uint64_t tag = len;
            add(&tag, sizeof tag);
            // (ws-hm-int12) HM_NOUC: the shadow's bytes when the buffer has one (setBytes); else one bulk read as before
            bool cached = false;
            const uint8_t* p = render::cpuView(b.buffer, b.offset, len, &cached);
            render::ucCount(cached ? render::kUcShadow : render::kUcBulk, len);
            add(p, size_t(len));
        } else {
            add(&b.buffer, sizeof b.buffer);
            add(&b.offset, sizeof b.offset);
        }
    }
    for (const Texture* t : vs.textures) add(&t, sizeof t);
    for (const Sampler* s : vs.samplers) add(&s, sizeof s);
}
uint64_t fillsDropped() { return gFillsDropped.load(std::memory_order_relaxed); }

// (ws-hm-cull) HM_CULL=1..3 (default 0: off, every draw drawn) and HM_DEADFILL=2. SweetMetal2's SWEET_CULL=3 (m1, after
// Yofuness ios-flame's cull 3) and SWEET_DEADFILL's fill drop in hm, with hm's own knowledge of each shader instead of
// CoreAnimation's pipeline labels. A pass is noted draw by draw (cullNote) and, as it closes (cullResolve, before its
// tail), every draw a later cover hides has its draw packet turned into a CP_NOP of the same length: its state writes
// stay (the draws after it were deduplicated against them), the vertices and pixels go.
//   A cover: CoreAnimation's fixed_vert_lph_spc (clip position = the column-major 4x4 at the first other vertex binding
//   times attribute 0; float4 with w 1 or float2, one z), one instance, not indirect, cull mode none, exactly one
//   rectangle (six vertices: two triangles of its corners sharing a diagonal, or a four-vertex strip whose middle two
//   are opposite corners), the transform an axis-aligned 2D map (w 1, z into [0, 1]), and an opaque writer: every
//   attachment it writes with blending off and the full mask, no discard, no sample mask written, no framebuffer
//   fetch or [[color(n)]] read, no device-buffer or image write, no visibility, no stencil. Its pixels written for
//   certain: the rectangle through the transform and the viewport, rounded inward (pixel centres, kRasterSlack), within
//   its draw area (viewport and scissor).
//   A draw that may be culled (a victim): writes some attachment, no device-buffer or image write, no visibility, no
//   stencil, not indirect, its draw area known (render::drawArea; for fixed_vert_lph_spc also its vertices' box, rounded
//   outward by the pixel-centre rule with kRasterSlack), its draw packets found in the stream.
//   It is culled by a later cover that is not culled itself when it writes no attachment the cover does not overwrite,
//   its area lies inside the cover's pixels, and no surviving draw in between that may read what it drew writes an
//   attachment the cover leaves (where that draw's area meets the victim's: levels 2-3). A reader: a framebuffer fetch,
//   a [[color(n)]] argument, a texture over an attachment's memory; at levels 1-2 also blending on an attachment it
//   writes (SweetMetal2's rule: any draw not of the cover's kind may read the destination).
//   HM_CULL=1: only covers over the whole window; any such reader between keeps the victim.
//   HM_CULL=2: covers of part of the window too (SweetMetal2's SWEET_CULL=3); readers kept by overlap.
//   HM_CULL=3: as 2, but blending is not a read: a blended draw reads only the attachment it blends into, which the
//   victim never wrote unless the cover overwrites it.
// Passes that may cull: sysmem only (never GMEM or recorded both ways), no depth or stencil attachment, colour 0 of
// one sample. The level is read as a pass opens; nothing is reordered.
std::atomic<uint64_t> gCull[8];
std::atomic<uint64_t> gHoistDce[6];   // (GPU-33) [0] hoisted, [1] fused, [2] aborts, [3] clears shrunk, [4] clears noped, [5] clear px saved
void hoistDceStats(uint64_t out[6]) {
    for (int i = 0; i < 6; i++) out[i] = gHoistDce[i].load(std::memory_order_relaxed);
}
std::atomic<uint64_t> gSkipCullFixes{0};   // (ws-hm-int11) HLSQ_INVALIDATE_CMD writes zeroed by HM_SKIP_CULL=inv
int cullLevelEnv() { return cachedEnv(gEnvCull, parseCull); }
int deadFillMode() { return cachedEnv(gEnvDeadFill, parseDeadFill); }
bool cullDdOn() { return cachedEnv(gEnvDd, parseDd) != 0; }
// HM_DD's line for a culled draw: the first 400, then at most 40 every 5 s
void cullDd(const std::string& line) {
    static std::atomic<uint64_t> said{0}, window{0}, inWindow{0};
    const uint64_t n = said.fetch_add(1, std::memory_order_relaxed);
    if (n >= 400) {
        const uint64_t w = uint64_t(std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count() / 5);
        if (window.exchange(w) != w) inWindow = 0;
        if (inWindow.fetch_add(1) >= 40) return;
    }
    render::notify(line);
}
void cullStats(uint64_t out[8]) {
    for (int i = 0; i < 8; i++) out[i] = gCull[i].load(std::memory_order_relaxed);
}

namespace {

// (ws-hm-int12) HM_NOUC: a binding's bytes as caGeometry loads them. In place (HM_NOUC=0: each load a read of the
// write-combined mapping, as before; or the buffer's cacheable shadow), or with HM_NOUC=1 the range a draw needs copied
// once into WIN (prefetch) and the loads served from there; a load outside the window reads in place (counted).
template <size_t kWin = 2048>
struct GeoSrcT {
    const uint8_t* p = nullptr;
    uint64_t len = 0;
    bool cached = false;
    uint64_t lo = 0, hi = 0;   // [lo, hi) of p copied into win
    uint64_t shadowBytes = 0;
    uint8_t win[kWin];
    ~GeoSrcT() {
        if (shadowBytes != 0) render::ucCount(render::kUcShadow, shadowBytes);
    }
    bool open(const Buffer* b, uint64_t offset) {
        len = 0;
        if (b == nullptr || b->contents() == nullptr || b->length() <= offset) return false;
        len = b->length() - offset;
        p = render::cpuView(b, offset, len, &cached);
        return p != nullptr;
    }
    bool open(const Binding& b) { return open(b.buffer, b.offset); }
    // (HM_NOUC=1, not a shadow) [A, B) copied once, clamped to the binding
    void prefetch(uint64_t a, uint64_t b) {
        b = std::min(b, len);
        if (cached || !render::noUc() || b <= a || b - a > sizeof win) return;
        memcpy(win, p + a, size_t(b - a));
        lo = a, hi = b;
        render::ucCount(render::kUcBulk, b - a);
    }
    // N bytes at O (the caller checked O + N <= len)
    void get(uint64_t o, void* dst, size_t n) {
        if (cached) {
            shadowBytes += n;
            memcpy(dst, p + o, n);
        } else if (o >= lo && o + n <= hi) {
            memcpy(dst, win + (o - lo), n);
        } else {
            render::ucCount(render::kUcScattered, n);
            memcpy(dst, p + o, n);
        }
    }
};
using GeoSrc = GeoSrcT<2048>;

// CoreAnimation's fixed_vert_lph_spc geometry in pixels: the box of its vertices (X0 Y0 X1 Y1, not rounded), and
// whether they are exactly one rectangle drawn once (RECT). False when not known.
bool caGeometry(const Program& p, const Draw& d, const Bindings& vs, double box[4], bool* rect, const char** failWhy = nullptr, bool boundsOnly = false) {
    auto nope = [&](const char* w) {
        if (failWhy != nullptr) *failWhy = w;
        return false;
    };
    *rect = false;
    // (GPU-33) HM_CLEAR_DCE: CoreAnimation's path_blit_vert_lph (paired with attachment_clear_frag_lph) draws a 4-vertex
    // triangle-strip quad from a float4 rect in [[buffer(1)]] at 16 * baseInstance through the 2D affine matrix in [[buffer(2)]].
    if (p.vs.k.name != nullptr && p.vs.k.name[0] == 'p' && strcmp(p.vs.k.name, "path_blit_vert_lph") == 0) {
        if (CommandBuffer::clearDceMode() == 0) return nope("vs_name");
        if (d.indirect != nullptr || d.indexBuffer != nullptr || d.instanceCount != 1) return nope("inst_or_indirect");
        if (d.primitive != Primitive::kTriangleStrip || d.vertexStart != 0 || d.vertexCount != 4) return nope("prim_vcnt");
        if (vs.buffers.size() < 3 || vs.buffers[1].buffer == nullptr || vs.buffers[2].buffer == nullptr) return nope("no_mat");
        const uint64_t roff = uint64_t(d.baseInstance) * 16;
        GeoSrc rb, mb;
        if (!rb.open(vs.buffers[1]) || rb.len < roff + 16 || ((vs.buffers[1].offset + roff) & 3) != 0) return nope("src_open");
        if (!mb.open(vs.buffers[2]) || mb.len < 64 || (vs.buffers[2].offset & 3) != 0) return nope("mat_open");
        float r4[4], mat[16];
        rb.prefetch(roff, roff + 16);
        rb.get(roff, r4, sizeof r4);
        mb.prefetch(0, 64);
        mb.get(0, mat, sizeof mat);
        for (int i = 0; i < 4; i++) {
            if (!std::isfinite(r4[i])) return nope("src_nan");
        }
        if (!std::isfinite(mat[0]) || !std::isfinite(mat[1]) || !std::isfinite(mat[4]) || !std::isfinite(mat[5]) ||
            !std::isfinite(mat[12]) || !std::isfinite(mat[13])) {
            return nope("mat_nan");
        }
        const bool diag = mat[1] == 0 && mat[4] == 0 && mat[0] != 0 && mat[5] != 0;
        const bool anti = mat[0] == 0 && mat[5] == 0 && mat[1] != 0 && mat[4] != 0;
        if (!diag && !anti) return nope("mat_rot_persp");
        const Viewport& vp = d.viewport;
        if (!std::isfinite(vp.x) || !std::isfinite(vp.y) || !std::isfinite(vp.width) || !std::isfinite(vp.height) || !(vp.width > 0) || !(vp.height > 0)) {
            return nope("vp");
        }
        const double rx0 = std::min(double(r4[0]), double(r4[2])), rx1 = std::max(double(r4[0]), double(r4[2]));
        const double ry0 = std::min(double(r4[1]), double(r4[3])), ry1 = std::max(double(r4[1]), double(r4[3]));
        const double cx0 = diag ? double(mat[0]) * rx0 + mat[12] : double(mat[4]) * ry0 + mat[12];
        const double cx1 = diag ? double(mat[0]) * rx1 + mat[12] : double(mat[4]) * ry1 + mat[12];
        const double cy0 = diag ? double(mat[5]) * ry0 + mat[13] : double(mat[1]) * rx0 + mat[13];
        const double cy1 = diag ? double(mat[5]) * ry1 + mat[13] : double(mat[1]) * rx1 + mat[13];
        const double ax = vp.x + (cx0 + 1) * 0.5 * vp.width, bx = vp.x + (cx1 + 1) * 0.5 * vp.width;
        const double ay = vp.y + (1 - cy0) * 0.5 * vp.height, by = vp.y + (1 - cy1) * 0.5 * vp.height;
        box[0] = std::min(ax, bx), box[1] = std::min(ay, by), box[2] = std::max(ax, bx), box[3] = std::max(ay, by);
        for (int i = 0; i < 4; i++) {
            if (!(std::fabs(box[i]) < 1e6)) return false;
        }
        if (rx0 < rx1 && ry0 < ry1) *rect = true;
        return true;
    }
    const bool isFixed = p.vs.k.name != nullptr && p.vs.k.name[0] == 'f' && strcmp(p.vs.k.name, "fixed_vert_lph_spc") == 0;
    const bool isBlurVert = !isFixed && p.vs.k.name != nullptr && p.vs.k.name[0] == 'd' && strcmp(p.vs.k.name, "downsample_blur_vert_lph") == 0;
    if (!isFixed && !isBlurVert) return nope("vs_name");
    if (d.indirect != nullptr || d.instanceCount != 1) return nope("inst_or_indirect");
    const bool tri = d.primitive == Primitive::kTriangle, strip = d.primitive == Primitive::kTriangleStrip;
    const bool line = boundsOnly && (d.primitive == Primitive::kLine || d.primitive == Primitive::kLineStrip);
    const uint32_t maxVerts = boundsOnly ? 1024u : 64u;
    const bool primOk = tri ? (d.vertexCount >= 3 && d.vertexCount <= maxVerts && d.vertexCount % 3 == 0)
                      : strip ? (d.vertexCount == 4)
                      : line ? (d.vertexCount >= 2 && d.vertexCount <= maxVerts && (d.primitive == Primitive::kLineStrip || (d.vertexCount & 1u) == 0))
                      : false;
    if (!primOk) return nope("prim_vcnt");
    const VertexAttribute& a = p.vertexDescriptor.attributes[0];
    if ((a.format != VertexFormat::kFloat4 && a.format != VertexFormat::kFloat2) || a.bufferIndex >= vs.buffers.size()) return nope("attr0");
    const VertexLayout& layout = p.vertexDescriptor.layouts[a.bufferIndex];
    if (layout.step != VertexStep::kPerVertex || layout.stride == 0) return nope("layout");
    GeoSrc src;   // (ws-hm-int12) HM_NOUC: was the mapped bytes, loaded in place
    if (!src.open(vs.buffers[a.bufferIndex])) return nope("src_open");
    const uint64_t len = src.len;
    // the transform: 16 floats (fixed_vert_lph_spc: first binding != position; downsample_blur_vert_lph: buffer(2))
    const float* m = nullptr;
    float mat[16];
    const uint32_t kStart = isBlurVert ? 2u : 0u, kEnd = isBlurVert ? 3u : 8u;
    for (uint32_t k = kStart; k < kEnd && k < vs.buffers.size(); k++) {
        if (k == a.bufferIndex || vs.buffers[k].buffer == nullptr) continue;
        const Binding& kb = vs.buffers[k];
        if (kb.buffer->contents() == nullptr || kb.buffer->length() <= kb.offset || kb.buffer->length() - kb.offset < 64 || (kb.offset & 3) != 0) return nope("mat_open");
        bool mcached = false;
        const uint8_t* mp = render::cpuView(kb.buffer, kb.offset, 64, &mcached);
        if (mp == nullptr) return nope("mat_open");
        memcpy(mat, mp, sizeof mat);
        render::ucCount(mcached ? render::kUcShadow : (render::noUc() ? render::kUcBulk : render::kUcScattered), sizeof mat);
        m = mat;
        break;
    }
    if (m == nullptr) return nope("no_mat");
    for (int i = 0; i < 16; i++) {
        if (!std::isfinite(m[i])) return nope("mat_nan");
    }
    if (m[0] == 0 || m[5] == 0 || m[1] != 0 || m[2] != 0 || m[3] != 0 || m[4] != 0 || m[6] != 0 || m[7] != 0 || m[8] != 0 || m[9] != 0 ||
        m[11] != 0 || m[15] != 1) {
        return nope("mat_rot_persp");
    }
    const Viewport& vp = d.viewport;
    if (!std::isfinite(vp.x) || !std::isfinite(vp.y) || !std::isfinite(vp.width) || !std::isfinite(vp.height) || !(vp.width > 0) || !(vp.height > 0)) {
        return nope("vp");
    }
    GeoSrcT<256> ixs;   // (GPU-34: vertexCount <= 64, max 256 B indices)
    const bool indexed = d.indexBuffer != nullptr;
    uint64_t ilen = 0;
    if (indexed) {
        if (d.indexBuffer->contents() == nullptr || d.indexOffset >= d.indexBuffer->length()) return false;
        if (!ixs.open(d.indexBuffer, d.indexOffset)) return false;
        ilen = ixs.len;
        ixs.prefetch(0, uint64_t(d.vertexCount) * (d.indexType == 0 ? 2 : 4));
    }
    if (render::noUc() && !src.cached) {
        // the vertices' span (the loop below still checks every index and vertex as before)
        int64_t vmin = INT64_MAX, vmax = -1;
        for (uint32_t k = 0; k < d.vertexCount; k++) {
            int64_t v;
            if (indexed) {
                const uint64_t isz = d.indexType == 0 ? 2 : 4;
                if ((k + 1) * isz > ilen) break;
                uint32_t t = 0;
                ixs.get(k * isz, &t, size_t(isz));
                v = int64_t(t) + d.baseVertex;
            } else {
                v = int64_t(d.vertexStart) + k;
            }
            if (v < 0) continue;
            vmin = std::min(vmin, v), vmax = std::max(vmax, v);
        }
        if (vmax >= 0) src.prefetch(uint64_t(vmin) * layout.stride + a.offset, uint64_t(vmax) * layout.stride + a.offset + (a.format == VertexFormat::kFloat4 ? 16 : 8));
    }
    const uint32_t comps = a.format == VertexFormat::kFloat4 ? 4 : 2;
    double x0 = 1e30, y0 = 1e30, x1 = -1e30, y1 = -1e30;
    float vx[6] = {}, vy[6] = {}, z0 = 0;
    for (uint32_t k = 0; k < d.vertexCount; k++) {
        int64_t v;
        if (indexed) {
            if (d.indexType == 0) {
                if ((k + 1) * 2 > ilen) return false;
                uint16_t t;
                ixs.get(k * 2, &t, 2);
                if (t == 0xffff) return false;   // (primitive restart)
                v = t;
            } else {
                if ((k + 1) * 4 > ilen) return false;
                uint32_t t;
                ixs.get(k * 4, &t, 4);
                if (t == 0xffffffffu) return false;
                v = t;
            }
            v += d.baseVertex;
        } else {
            v = int64_t(d.vertexStart) + k;
        }
        if (v < 0) return false;
        const uint64_t o = uint64_t(v) * layout.stride + a.offset;
        if (o + comps * 4 > len) return false;
        float q[4] = {0, 0, 0, 1};
        src.get(o, q, comps * 4);
        if (q[3] != 1 || !std::isfinite(q[0]) || !std::isfinite(q[1]) || !std::isfinite(q[2])) return false;
        if (k == 0) {
            z0 = q[2];
        } else if (q[2] != z0) {
            return false;
        }
        if (k < 6) vx[k] = q[0], vy[k] = q[1];
        x0 = std::min(x0, double(q[0])), x1 = std::max(x1, double(q[0]));
        y0 = std::min(y0, double(q[1])), y1 = std::max(y1, double(q[1]));
    }
    const double cz = double(m[10]) * z0 + m[14];
    if (!(cz >= 0 && cz <= 1)) return false;   // (outside Metal's clip volume: nothing, or clipped)
    // clip to pixels: Metal's NDC y up, the viewport's origin top-left
    const double ax = vp.x + (double(m[0]) * x0 + m[12] + 1) * 0.5 * vp.width, bx = vp.x + (double(m[0]) * x1 + m[12] + 1) * 0.5 * vp.width;
    const double ay = vp.y + (1 - (double(m[5]) * y0 + m[13])) * 0.5 * vp.height, by = vp.y + (1 - (double(m[5]) * y1 + m[13])) * 0.5 * vp.height;
    box[0] = std::min(ax, bx), box[1] = std::min(ay, by), box[2] = std::max(ax, bx), box[3] = std::max(ay, by);
    if (line) {
        box[0] -= 1.5; box[1] -= 1.5; box[2] += 1.5; box[3] += 1.5;
    }
    for (int i = 0; i < 4; i++) {
        if (!(std::fabs(box[i]) < 1e6)) return false;
    }
    if (boundsOnly || line) return true;
    // one rectangle: every vertex a corner; two triangles of three distinct corners sharing a diagonal (or a strip of
    // the four whose middle two are opposite)
    if (!(x0 < x1 && y0 < y1) || d.vertexCount != (tri ? 6u : 4u)) return true;
    unsigned id[6];
    for (uint32_t k = 0; k < d.vertexCount; k++) {
        const bool lx = vx[k] == float(x0), hx = vx[k] == float(x1), ly = vy[k] == float(y0), hy = vy[k] == float(y1);
        if (!(lx || hx) || !(ly || hy)) return true;
        id[k] = (hx ? 1u : 0u) | (hy ? 2u : 0u);
    }
    if (tri) {
        if (id[0] == id[1] || id[0] == id[2] || id[1] == id[2] || id[3] == id[4] || id[3] == id[5] || id[4] == id[5]) return true;
        const unsigned ma = (1u << id[0]) | (1u << id[1]) | (1u << id[2]), mb = (1u << id[3]) | (1u << id[4]) | (1u << id[5]), sh = ma & mb;
        if ((ma | mb) != 15 || __builtin_popcount(sh) != 2 || ((unsigned(__builtin_ctz(sh)) ^ unsigned(31 - __builtin_clz(sh))) != 3)) return true;
    } else {
        const unsigned all = (1u << id[0]) | (1u << id[1]) | (1u << id[2]) | (1u << id[3]);
        if (all != 15 || (id[1] ^ id[2]) != 3) return true;
    }
    *rect = true;
    return true;
}

// a stage that writes memory other than its attachments, or a draw that counts or tests: never culled, never a cover
bool sideEffects(const Program& program, const Draw& d) {
    if ((program.vs.k.numSsbos != 0 && (program.ssboWrites & 1)) || (program.fs.k.numSsbos != 0 && (program.ssboWrites & 2))) return true;
    for (const Stage* s : {&program.vs, &program.fs}) {
        for (uint32_t i = 0; i < kMaxTextureSlots; i++) {
            if (s->k.textures[i].kind == kTexImage) return true;
        }
    }
    return d.visibilityMode != 0 || d.stencil.enabled || d.depth.write || d.indirect != nullptr;
}

// the attachments a draw writes opaquely: all it writes when every one has blending off and the full mask and the
// fragment stage neither discards nor writes a sample mask nor reads its target (0: not an opaque writer)
uint32_t opaqueWrites(const Program& program, const RenderPass& pass) {
    const uint32_t w = render::drawnAttachments(program, pass);
    if (w == 0 || program.samples > 1 || program.fs.hasKill || program.fs.writesSmask || program.fs.fbRead ||
        program.fs.sampleMaskRegid != a6xx::kRegidNone) {
        return 0;
    }
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        if (!((w >> i) & 1)) continue;
        const ColorBlend& cb = i == 0 ? program.blend : program.moreBlend[i - 1];
        if (cb.enabled || (cb.writeMask & 0xf) != 0xf) return 0;
    }
    for (uint32_t i = 0; i < kMaxTextureSlots && i < program.fs.k.numTextureSlots; i++) {
        if (program.fs.k.textures[i].fbTarget != 0) return 0;
    }
    return w;
}

// a pass that may cull: sysmem decided by the caller, no depth or stencil, colour 0 of one sample
bool cullPassOk(const RenderPass& pass) {
    return pass.color0 != nullptr && pass.depth == nullptr && pass.stencil == nullptr && pass.color0->samples() == 1;
}

}  // namespace

// (GPU-03) how far (in pixels) a vertex may land from where caGeometry computes it: the A6xx snaps vertices to 1/256
// pixel (8 subpixel bits), plus float rounding of the transform at ~2500 pixels (~3e-4). 1/64 is ample, and still far
// from any half-pixel boundary CoreAnimation draws on.
constexpr double kRasterSlack = 1.0 / 64.0;

// (ws-hm-cull) one draw's note (before its words are appended at stream word START)
PassCullNote cullNote(const Program& program, const RenderPass& pass, const Draw& d, const Bindings& vs, const Bindings& fs, size_t start,
                          bool dd) {
    PassCullNote n;
    n.start = start;
    const auto [W, H] = render::windowOf(pass);
    n.writes = uint8_t(render::drawnAttachments(program, pass));
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        if (!((n.writes >> i) & 1)) continue;
        const ColorBlend& cb = i == 0 ? program.blend : program.moreBlend[i - 1];
        if (cb.enabled) n.blends = true;
    }
    n.fetch = program.fs.fbRead != 0;
    for (uint32_t i = 0; i < kMaxTextureSlots && i < program.fs.k.numTextureSlots; i++) {
        if (program.fs.k.textures[i].fbTarget != 0) {
            n.fetch = true;
            const uint32_t ti = program.fs.k.textures[i].fbTarget - 1u;
            if (ti < kMaxColorOutputs) n.reads |= uint8_t(1u << ti);
        }
    }
    if (program.fs.fbRead != 0 && n.reads == 0) n.reads |= 1u;
    const Buffer* attBufs[kMaxColorOutputs];
    uint32_t nAtt = 0;
    uint8_t attIdx[kMaxColorOutputs];
    if (pass.color0 != nullptr) { attBufs[nAtt] = pass.color0->buffer().get(); attIdx[nAtt++] = 0; }
    for (uint32_t i = 0; i < kMaxColorOutputs - 1; i++) {
        if (pass.more[i].texture != nullptr) {
            attBufs[nAtt] = pass.more[i].texture->buffer().get();
            attIdx[nAtt++] = uint8_t(i + 1);
        }
    }
    if (nAtt != 0) {
        for (const Bindings* b : {&vs, &fs}) {
            for (const Texture* t : b->textures) {
                if (t == nullptr) continue;
                const Buffer* tb = t->buffer().get();
                for (uint32_t j = 0; j < nAtt; j++) {
                    if (tb == attBufs[j]) {
                        n.fetch = true;
                        n.reads |= uint8_t(1u << attIdx[j]);
                        n.readsFull |= uint8_t(1u << attIdx[j]);
                    }
                }
            }
        }
    }
    uint32_t area[4];
    const bool areaOk = render::drawArea(pass, d, area);
    if (areaOk) {
        n.r[0] = int32_t(area[0]), n.r[1] = int32_t(area[1]), n.r[2] = int32_t(area[2]) + 1, n.r[3] = int32_t(area[3]) + 1;
    } else {
        n.r[0] = 0, n.r[1] = 0, n.r[2] = int32_t(W), n.r[3] = int32_t(H);
    }
    double box[4];
    bool rect = false;
    const bool geo = areaOk && pass.rotation == 0 && caGeometry(program, d, vs, box, &rect);
    n.geomKnown = geo && areaOk;
    if (geo && areaOk) {
        // the vertices' box rounded outward, within the area: (GPU-03) the pixels whose centres may lie inside it (single
        // sample: a pixel is drawn only when its centre is inside a triangle), with kRasterSlack for the GPU's snapping
        // of vertices to 1/256 pixel and float error. Was floor-1 / ceil+1, a pixel to spare each side: CoreAnimation's
        // dirty-rectangle fills on whole pixels then reached one pixel past the cover drawn over them and were never culled.
        n.r[0] = std::max(n.r[0], int32_t(std::ceil(box[0] - 0.5 - kRasterSlack)));
        n.r[1] = std::max(n.r[1], int32_t(std::ceil(box[1] - 0.5 - kRasterSlack)));
        n.r[2] = std::min(n.r[2], int32_t(std::floor(box[2] - 0.5 + kRasterSlack)) + 1);
        n.r[3] = std::min(n.r[3], int32_t(std::floor(box[3] - 0.5 + kRasterSlack)) + 1);
        if (n.r[0] >= n.r[2] || n.r[1] >= n.r[3]) n.r[0] = n.r[1] = n.r[2] = n.r[3] = 0;   // (nothing drawn)
    }
    const bool fx = sideEffects(program, d);
    n.victim = areaOk && !fx && n.writes != 0 && program.samples == 1;
    if (geo && rect && areaOk && !fx && d.cullMode == 0) {
        const uint32_t over = opaqueWrites(program, pass);
        if (over != 0) {
            // the pixels whose centres lie inside the rectangle for certain: rounded inward, within the area
            // (and within the viewport rounded inward: drawArea's is rounded outward, and the rectangle is clipped at the
            // viewport's own edges)
            const Viewport& vp = d.viewport;
            // (GPU-03: the box by the pixel-centre rule with kRasterSlack inward, as the outward one above; was ceil/floor,
            // which lost a whole pixel to a box edge a float error past a pixel boundary)
            const int32_t c0 = std::max({int32_t(area[0]), int32_t(std::ceil(box[0] - 0.5 + kRasterSlack)), int32_t(std::ceil(vp.x))});
            const int32_t c1 = std::max({int32_t(area[1]), int32_t(std::ceil(box[1] - 0.5 + kRasterSlack)), int32_t(std::ceil(vp.y))});
            const int32_t c2 = std::min({int32_t(area[2]) + 1, int32_t(std::floor(box[2] - 0.5 - kRasterSlack)) + 1, int32_t(std::floor(vp.x + vp.width))});
            const int32_t c3 = std::min({int32_t(area[3]) + 1, int32_t(std::floor(box[3] - 0.5 - kRasterSlack)) + 1, int32_t(std::floor(vp.y + vp.height))});
            if (c0 < c2 && c1 < c3) {
                n.cover = true;
                n.over = uint8_t(over);
                n.c[0] = c0, n.c[1] = c1, n.c[2] = c2, n.c[3] = c3;
                n.full = c0 == 0 && c1 == 0 && c2 == int32_t(W) && c3 == int32_t(H);
            }
        }
    }
    if (dd) n.name = program.name != nullptr ? program.name : "?";
    return n;
}


// (ws-hm-cull) the draw packets among stream words FROM..end (a draw's words just appended); false when a header does
// not read back
bool cullFindDraws(const pm4::Stream& s, size_t from, PassCullNote* n) {
    const std::vector<uint32_t>& w = s.words();
    const uint32_t scReg = a6xx::regGrasScScreenScissor(a6xx::REG_A6XX_GRAS_SC_SCREEN_SCISSOR_TL, 0);
    n->nAt = 0;
    n->hasInv = false;
    n->hasSc = false;
    for (size_t i = from; i < w.size();) {
        const pm4::Header h = pm4::decode(w[i]);
        if (h.kind == pm4::Header::kBad) return false;
        // (ws-hm-int11) the HLSQ_INVALIDATE_CMD write's value word (programConfig's, every draw)
        if (h.kind == pm4::Header::kRegisters && h.reg <= a6xx::REG_A6XX_HLSQ_INVALIDATE_CMD && a6xx::REG_A6XX_HLSQ_INVALIDATE_CMD < h.reg + h.count) {
            n->inv = uint32_t(i + 1 + (a6xx::REG_A6XX_HLSQ_INVALIDATE_CMD - h.reg));
            n->hasInv = true;
        }
        // (GPU-33) HM_CLEAR_DCE: the screen scissor's TL and BR words
        if (h.kind == pm4::Header::kRegisters && h.reg <= scReg && scReg + 1 < h.reg + h.count) {
            n->scTl = uint32_t(i + 1 + (scReg - h.reg));
            n->scBr = n->scTl + 1;
            n->hasSc = true;
        }
        if (h.kind == pm4::Header::kCommand && (h.opcode == a6xx::CP_DRAW_INDX_OFFSET || h.opcode == a6xx::CP_DRAW_INDIRECT_MULTI)) {
            if (n->nAt >= 2) return false;
            n->at[n->nAt++] = uint32_t(i);
        }
        i += 1 + h.count;
    }
    return n->nAt != 0;
}

namespace {
const char* loadName(LoadAction a) { return a == LoadAction::kClear ? "clear" : a == LoadAction::kLoad ? "load" : "dontcare"; }

// (ws-hm-ubwc2) HM_UBWC_LOG's lines for a draw into a compressed target: its first use when that is not a Clear (zero
// flags at creation over whatever the pixels are), a fetching draw (and the SINGLE_PRIM_MODE it gets in sysmem), and a
// draw whose viewport or scissor covers only part of the target
void ubwcDrawLog(const Program& program, const RenderPass& pass, const Draw& d) {
    auto one = [&](const Texture* t, uint32_t index, LoadAction load) {
        if (t == nullptr || !t->compressed()) return;
        const uint32_t W = t->width(), H = t->height();
        char line[400];
        const bool first = t->ubwcFirstUse();
        if (first && load != LoadAction::kClear) {
            std::snprintf(line, sizeof line, "first use of UBWC %ux%u (attachment %u) by a %s pass, not a Clear: its pixels as made (%s)", W, H, index,
                          loadName(load), uint64_t(t->buffer()->length()) <= uint64_t(ubwcRules().zeroKiB) * 1024 ? "zeroed" : "flags zeroed over the buffer's bytes");
            ubwcLog(line);
        }
        if (program.fs.fbRead) {
            std::snprintf(line, sizeof line, "fetch from UBWC %ux%u (attachment %u, %s pass, %s): sysmem SINGLE_PRIM_MODE %s", W, H, index, loadName(load),
                          program.name != nullptr ? program.name : "?", render::sysmemFetchFlush(true, pass) ? "FLUSH_PER_OVERLAP_AND_OVERWRITE" : "NO_FLUSH (HM_UBWC_FETCH=0)");
            ubwcLog(line);
        }
        const bool scissorPart = d.scissor.width != 0 && (d.scissor.x != 0 || d.scissor.y != 0 || d.scissor.width < W || d.scissor.height < H);
        const bool viewportPart = d.viewport.width != 0 && (d.viewport.x > 0 || d.viewport.y > 0 || d.viewport.x + d.viewport.width < W || d.viewport.y + d.viewport.height < H);
        if (scissorPart || viewportPart) {
            std::snprintf(line, sizeof line, "part of UBWC %ux%u drawn (%s pass): scissor %u,%u %ux%u viewport %.0f,%.0f %.0fx%.0f%s", W, H, loadName(load),
                          d.scissor.x, d.scissor.y, d.scissor.width, d.scissor.height, d.viewport.x, d.viewport.y, d.viewport.width, d.viewport.height,
                          first ? ", its first use" : "");
            ubwcLog(line);
        }
    };
    one(pass.color0, 0, pass.load);
    for (uint32_t i = 0; i < kMaxColorOutputs - 1; i++) one(pass.more[i].texture, i + 1, pass.more[i].load);
}
}  // namespace

// (redfin memless) a memoryless texture something reads as a texture (a draw's binding, a copy's source) is not one in
// practice -- the plug-in answers storageMode Shared, and a client may keep what it drew there -- so it is memory like
// any other from then on: stored by the passes that draw into it, loaded by those that load it
static void memlessDemote(const Texture* t) {
    if (t == nullptr || !t->memoryless()) return;
    t->setMemoryless(false);
    static std::atomic<uint32_t> said{0};
    if (render::memlessMode() != 0 && said.fetch_add(1, std::memory_order_relaxed) < 16) {
        render::notify("memless: a memoryless " + std::to_string(t->width()) + "x" + std::to_string(t->height()) +
                       " texture is read as a texture: kept in memory from now on");
    }
}

bool CommandBuffer::ensureUbwcZeroed(const Texture& t, const render::Options& options) {
    if (!t.compressed() || !t.takeUbwcZero()) return true;
    RenderPass zp;
    zp.color0 = &t;
    zp.load = LoadAction::kClear;
    zp.store = StoreAction::kStore;
    zp.clearColor[0] = zp.clearColor[1] = zp.clearColor[2] = zp.clearColor[3] = 0.0;
    return clear(zp, options);
}

bool CommandBuffer::draw(const Program& program, const RenderPass& passGiven, const Draw& d, const Bindings& vsGiven, const Bindings& fsGiven,
                         const render::Options& options) {
    const uint64_t pT0 = prof::on() ? prof::now() : 0;
    if (status_ > kEnqueued) {
        return fail("draw after commit");
    }
    if (csOpen_) closeCompute();
    for (const Bindings* b : {&vsGiven, &fsGiven}) {   // (redfin memless)
        for (const Texture* t : b->textures) memlessDemote(t);
    }
    std::string why;
    RenderPass xrPass;
    const RenderPass* passIn = &passGiven;
    if (!xrRedirect(passGiven, &xrPass, &passIn, &why)) return refuseWork(why);
    const RenderPass& pass = *passIn;
    if (ubwcRules().log) ubwcDrawLog(program, pass, d);   // (ws-hm-ubwc2) HM_UBWC_LOG
    if (hangDumpOn()) {   // (redfin hmv6) HM_HANG_DUMP
        const Texture* t = pass.color0;
        mark(Mark{uint32_t(stream_.words().size()), kMarkDraw, 0, t != nullptr ? t->width() : 0, t != nullptr ? t->height() : 0,
                  t != nullptr ? uint32_t(t->format()) : 0, d.vertexCount * std::max(d.instanceCount, 1u), program.fs.k.numWords,
                  std::max(program.vs.k.pvtmemSize, program.fs.k.pvtmemSize) | (program.fs.k.pvtmemPerWave ? 0x80000000u : 0u), &program,
                  program.name});
    }
    // (redfin hmv2) an extended-range texture (BGR10_XR...) is sampled through its decoded copy (Texture::xrDecode, HM_XR=1),
    // decoded once per command buffer and kept until it completes
    Bindings vsXr, fsXr;
    const Bindings* vsIn = &vsGiven;
    const Bindings* fsIn = &fsGiven;
    if (xrMode() == 1) {
        for (const auto& [given, with, at] : {std::tuple<const Bindings*, Bindings*, const Bindings**>{&vsGiven, &vsXr, &vsIn}, {&fsGiven, &fsXr, &fsIn}}) {
            for (size_t i = 0; i < given->textures.size(); i++) {
                const Texture* t = given->textures[i];
                if (t == nullptr || t->info().xr == 0) continue;
                const Texture* decoded = nullptr;
                for (const auto& [src, copy] : xrDecoded_) {
                    if (src == t) decoded = copy.get();
                }
                // (redfin hmv4) what a pass drew into it last, not yet in its rows: the companion itself
                if (decoded == nullptr) {
                    if (std::shared_ptr<Texture::XrTarget> live = t->xrLive()) {
                        keepAlive(live);
                        std::shared_ptr<Texture> view = t->xrSampleView(*live);   // (redfin hm-int5)
                        xrDecoded_.emplace_back(t, view);
                        decoded = view.get();
                    }
                }
                if (decoded == nullptr && t->surface() != 0 && xrLateOn()) {
                    // (redfin hmv10) HM_XR_LATE: the copy now, its texels at the commit (xrDecodeDeferred)
                    // (redfin xrreuse) HM_XR_REUSE: or the copy decoded last, drawn as it is while the surface has not moved
                    bool decode = true;
                    Texture::XrReuseKey key;
                    std::shared_ptr<Texture> c = Texture::xrReuseMode() != 0 ? t->xrDecodeReuse(queue_.gpu(), &decode, &key, &why)
                                                                             : t->xrDecode(queue_.gpu(), &why, false);
                    if (c == nullptr) return refuseWork("an extended-range texture: " + why);
                    if (Texture::xrReuseMode() == 0) Texture::xrReuseCount(0);   // (decodes counted either way)
                    if (!decode) {
                        keepAlive(c);
                        xrDecoded_.emplace_back(t, c);
                        decoded = c.get();
                    } else {
                        if (xrLate_.empty() && xrCheckOn()) {
                            addCompletedHandler([](CommandBuffer& cb) {
                                if (cb.status() != kCompleted) return;
                                for (XrLate& l : cb.xrLate_) {
                                    if (!l.decoded || l.source == nullptr) continue;
                                    gXrStats[6]++;
                                    if (l.source->xrRowsSum() == l.sum) continue;
                                    gXrStats[7]++;
                                    l.source->xrForget();   // (redfin xrreuse) never drawn again
                                    static std::atomic<uint32_t> said{0};
                                    if (said.fetch_add(1) < 40) {
                                        render::notify("XR surface " + render::n(l.source->surface()) + " (" + render::n(l.source->width()) + "x" +
                                                       render::n(l.source->height()) + ") changed after its decode: another process's GPU wrote it "
                                                       "after the ring barrier; the copy drawn was stale (HM_XR_CHECK)");
                                    }
                                }
                                cb.xrLate_.clear();
                            });
                        }
                        keepAlive(c);
                        XrLate l;
                        l.source = Texture::byResourceId(t->resourceId());
                        l.copy = c;
                        l.key = key;   // (redfin xrreuse)
                        xrLate_.push_back(std::move(l));
                        xrDecoded_.emplace_back(t, c);
                        decoded = c.get();
                        gXrStats[5]++;
                    }
                }
                if (decoded == nullptr) {
                    // (redfin hmv8) HM_XR_SYNC=1 (default): a surface's rows are read on the processor here, at encode
                    // time, while what the GPU reads is ordered on the ring; another process's GPU writes into the
                    // surface (submitted before CoreAnimation got its commit) may not have run yet. Once a buffer, before
                    // its first decode of a surface: the ring passed everything submitted until now.
                    if (t->surface() != 0 && !xrSynced_ && xrSyncMs() > 0) {
                        xrSynced_ = true;
                        const uint64_t t0 = queue_.gpu().transport().nowNs();
                        const int e = queue_.ringBarrier(int64_t(xrSyncMs()) * 1000000);
                        gXrStats[2]++;
                        gXrStats[3] += (queue_.gpu().transport().nowNs() - t0) / 1000;
                        if (e != 0) gXrStats[4]++;
                    }
                    gXrStats[0]++;
                    if (t->surface() != 0) gXrStats[1]++;
                    std::shared_ptr<Texture> c = t->xrDecode(queue_.gpu(), &why);
                    if (c == nullptr) return refuseWork("an extended-range texture: " + why);
                    keepAlive(c);
                    xrDecoded_.emplace_back(t, c);
                    decoded = c.get();
                }
                if (*at != with) {
                    *with = *given;
                    *at = with;
                }
                with->textures[i] = decoded;
            }
        }
    }
    // (redfin hmyc) a two-plane YCbCr surface (Texture::wrapSurfaceYcbcr, HM_YCBCR=native) is sampled through its RGBA8
    // copy: decoded on the GPU at commit (ycbcrDecodeDeferred) when the surface changed since the copy was decoded, else
    // that copy as it is. Once per buffer and texture.
    Bindings vsYc, fsYc;
    for (const auto& [with, at] : {std::pair<Bindings*, const Bindings**>{&vsYc, &vsIn}, {&fsYc, &fsIn}}) {
        const Bindings* given = *at;
        for (size_t i = 0; i < given->textures.size(); i++) {
            const Texture* t = given->textures[i];
            if (t == nullptr || !t->ycbcrDecoded()) continue;
            const Texture* decoded = nullptr;
            for (const auto& [src, copy] : ycDecoded_) {
                if (src == t) decoded = copy.get();
            }
            if (decoded == nullptr) {
                bool decode = false;
                uint64_t gen = 0;
                std::shared_ptr<Texture> c = t->ycbcrCopyFor(queue_.gpu(), &decode, &gen, &why);
                if (c == nullptr) return refuseWork("a two-plane YCbCr texture's RGBA8 copy: " + why);
                keepAlive(c);
                if (decode) {
                    YcLate l;
                    l.source = Texture::byResourceId(t->resourceId());
                    l.copy = c;
                    l.gen = gen;
                    ycLate_.push_back(std::move(l));
                } else {
                    ycbcrCountReuse();
                }
                ycDecoded_.emplace_back(t, c);
                decoded = c.get();
            }
            if (*at != with) {
                *with = **at;
                *at = with;
            }
            with->textures[i] = decoded;
        }
    }
    const Bindings& vsBindings = *vsIn;
    const Bindings& fsBindings = *fsIn;
    // A compressed texture whose rows this processor changed since the GPU last copied them in (Texture::staging): the
    // copy first, by the 2D engine into the UBWC layout, in a pass of its own before this draw's
    for (const Bindings* sb : {&vsBindings, &fsBindings}) {
        for (const Texture* t : sb->textures) {
            if (t != nullptr && t->compressed() && t->needsUbwcZero()) {
                if (!ensureUbwcZeroed(*t, options)) return false;
            }
        }
    }
    if (!freshen(vsBindings, options) || !freshen(fsBindings, options)) return false;
    // the null texture's slot is the front end's, not the application's: the queue's texture goes there, over anything
    // bound at that index (an application cannot know the index, so whatever it bound there was not meant for it)
    Bindings vsWithNull, fsWithNull;
    const Bindings* vsb = &vsBindings;
    const Bindings* fsb = &fsBindings;
    std::shared_ptr<Texture> null;
    // And so does a sampled slot the application left empty: an uber shader (chronod's widget renderer) declares
    // textures that the branches a given draw takes never read, and Metal lets such a slot go unbound. What a read of
    // it gives is undefined in Metal; here it is the null texture's zero, as Apple's GPUs answer. Both stages alike.
    for (const auto& [k, given, with, at] : {std::tuple<const Kernel*, const Bindings*, Bindings*, const Bindings**>{&program.vs.k, &vsBindings, &vsWithNull, &vsb},
                                             {&program.fs.k, &fsBindings, &fsWithNull, &fsb}}) {
        for (uint32_t i = 0; i < kMaxTextureSlots && i < k->numTextureSlots; i++) {
            const KernelTexture& kt = k->textures[i];
            if (kt.kind != kTexSampled || kt.fbTarget != 0) continue;
            if (kt.lutBuffer != 0) {
                const uint32_t bi = kt.lutBuffer - 1u;
                const bool bufUnbound = render::zeroUnboundOn() && (bi >= given->buffers.size() || given->buffers[bi].buffer == nullptr);
                const bool measured = nullFsTextures_ && k == &program.fs.k;
                if (!bufUnbound && !measured) continue;
                if (null == nullptr && (null = queue_.nullTexture(&why)) == nullptr) {
                    return fail(std::string("no null texture: ") + why);
                }
                if (*at != with) {
                    *with = *given;
                    *at = with;
                }
                if (with->textures.size() <= i) with->textures.resize(i + 1, nullptr);
                with->textures[i] = null.get();
                with->nullMask |= 1u << i;
                continue;
            }
            const bool unbound = i >= given->textures.size() || given->textures[i] == nullptr;
            const bool measured = nullFsTextures_ && k == &program.fs.k;   // (setNullFsTextures: what a draw costs without its reads)
            if (!kt.isNull && !unbound && !measured) continue;
            if (null == nullptr && (null = queue_.nullTexture(&why)) == nullptr) {
                return fail(std::string("no null texture: ") + why);
            }
            if (*at != with) {
                *with = *given;
                *at = with;
            }
            if (with->textures.size() <= i) with->textures.resize(i + 1, nullptr);
            with->textures[i] = null.get();
            if (!kt.isNull) with->nullMask |= 1u << i;
        }
    }
    // private memory is the queue's too: a stage that wants some is given the queue's buffer, which the submission
    // names for writing (the stage spills into it)
    for (const auto& [k, from, to] : {std::tuple<const Kernel*, const Bindings**, Bindings*>{&program.vs.k, &vsb, &vsWithNull}, {&program.fs.k, &fsb, &fsWithNull}}) {
        if (k->pvtmemSize == 0) continue;
        PrivateMemory pm;
        std::shared_ptr<Buffer> scratch = queue_.privateMemory(k->pvtmemSize, k->pvtmemPerWave, &pm, &why);
        if (scratch == nullptr) {
            return fail(std::string("no private memory: ") + why);
        }
        if (*from != to) {
            *to = **from;
            *from = to;
        }
        to->privateMemory = pm;
        use(*scratch, true);
        keepAlive(scratch);   // (redfin hm-int4) the queue may let an outgrown or idle one go (CommandQueue::trim)
    }
    // the two programs' words, once per command buffer, and the draw's table, in pieces (command.hpp: Piece): a piece is
    // 256-byte aligned, so SP_xS_OBJ_START is 128-byte aligned as the ST6_SHADER preload wants it (tu_shader.cc:1313-1316)
    const uint64_t vsProgram = programAddress(program.vs.k, &why);
    if (vsProgram == 0) {
        return fail(std::string("no memory for the vertex program: ") + why);
    }
    const uint64_t fsProgram = programAddress(program.fs.k, &why);
    if (fsProgram == 0) {
        return fail(std::string("no memory for the fragment program: ") + why);
    }
    if (pT0 != 0) prof::add(prof::kDrawPrologue, prof::now() - pT0);
    // (ws-hm-drawcpu) HM_DRAW_SKIP=table: a sysmem draw's table is taken by the encoder once it knows the parts it uses
    const uint32_t skip = render::drawSkip();
    Piece table;
    if (!(skip & render::kSkipTable) && !piece(render::kTableBytes, &table, &why)) {
        return fail(std::string("no memory for the draw's table: ") + why);
    }
    // A draw into the open pass's attachments joins it: no batch start, no pass begin and no tail of its own, which a
    // pass per draw spent on every draw (the CCU flush and the cache flush waited for, each time). It joins when the
    // attachments are the same textures, it asks for no Clear (a Clear begins a pass), and the options are the same.
    // (ws-hm-perf2) HM_PASS_MERGE: into an open sysmem pass the store actions do not matter -- its draws write memory
    // whatever they are, and only a GMEM pass stores -- so a pass that differs from the open one by them alone joins it
    // (Store kept where either asks for it); and the slices are compared, which a pass into another layer differs by
    auto canJoinPass = [&](const OpenPass* p) {
        const bool m = passMerge() && p != nullptr && !p->gmem && !p->dual;
        bool j = p != nullptr && p->pass.color0 == pass.color0 && p->pass.level == pass.level && p->pass.slice == pass.slice &&
                 p->pass.rotation == pass.rotation &&
                 p->pass.depth == pass.depth && p->pass.depthLevel == pass.depthLevel && p->pass.depthSlice == pass.depthSlice &&
                 p->pass.stencil == pass.stencil && !(pass.stencil != nullptr && pass.stencilLoad == LoadAction::kClear) &&
                 pass.load != LoadAction::kClear &&
                 !(pass.depth != nullptr && pass.depthLoad == LoadAction::kClear) && (m || pass.store == p->pass.store) &&
                 (m || pass.depthStore == p->pass.depthStore) && std::memcmp(&p->options, &options, sizeof options) == 0;
        for (uint32_t i = 0; j && i < kMaxColorOutputs - 1; i++) {
            const ColorAttachment &a = pass.more[i], &b = p->pass.more[i];
            j = a.texture == b.texture && a.level == b.level && a.slice == b.slice && (m || a.store == b.store) &&
                (a.texture == nullptr || a.load != LoadAction::kClear);
        }
        return j;
    };
    const bool merge = passMerge() && open_ != nullptr && !open_->gmem && !open_->dual;
    bool joins = canJoinPass(open_.get());
    if (joins && merge) {
        bool differed = false;
        auto keepStore = [&differed](StoreAction& open, StoreAction now) {
            if (open == now) return;
            differed = true;
            open = StoreAction::kStore;
        };
        keepStore(open_->pass.store, pass.store);
        keepStore(open_->pass.depthStore, pass.depthStore);
        keepStore(open_->pass.stencilStore, pass.stencilStore);
        for (uint32_t i = 0; i < kMaxColorOutputs - 1; i++) keepStore(open_->pass.more[i].store, pass.more[i].store);
        if (differed) counts_.storeMerges++;
    }
    // GMEM is decided as a pass opens, before its first draw is encoded (a draw in a tile is encoded for the tile:
    // encodeInPass). A draw a tile cannot replay ends a GMEM pass and opens a sysmem one of its own.
    std::string gmemWhy;
    const bool tileable = options.gmem && gmem_ && render::gmemDrawOk(program, pass, d, *vsb, *fsb, &gmemWhy);
    const uint32_t needs = render::gmemNeeds(program, pass);
    const bool missed = tileable && joins && open_->gmem && (needs & open_->plan.unplanned) != 0;
    if (missed) {
        open_->missed |= needs & open_->plan.unplanned;
        gmemWhy = "a draw into attachments " + std::to_string(needs & open_->plan.unplanned) + ", which the pass's like had not touched: no bin";
    }
    // (redfin memless) the attachments this draw writes or fetches; one the open GMEM pass's bins leave out (GmemPlan::skip)
    // ends that pass here (the part after has it in its bins)
    uint32_t memTouch = 0;
    bool lean = false;   // (it may open a pass of its own in tiles)
    if (render::memlessMode() != 0) {
        memTouch = render::drawnAttachments(program, pass);
        for (uint32_t i = 0; i < kMaxTextureSlots && i < program.fs.k.numTextureSlots; i++) {
            if (program.fs.k.textures[i].fbTarget != 0) memTouch |= 1u << (program.fs.k.textures[i].fbTarget - 1u);
        }
        if (tileable && joins && (open_->gmem || open_->dual) && (memTouch & open_->plan.skip) != 0) {
            lean = true;
            gmemWhy = "a draw into a memoryless attachment the pass's bins left out";
        }
    }
    if (joins && open_->dual && (!tileable || lean)) {
        // (recorded both ways: the pass goes on in sysmem, what it has so far onto the stream)
        gmemWhy_ = gmemWhy;
        appendStream(stream_, open_->sysStream);
        open_->sysStream.clear();
        open_->bodies.clear();
        open_->dual = open_->gmem = false;
    }
    if (joins && open_->gmem && (!tileable || missed || lean)) {
        gmemWhy_ = gmemWhy;
        joins = false;
        open_->goesOn = true;
    }
    if (!joins && open_ != nullptr && open_->gmem &&
        ((open_->pass.depth != nullptr && open_->pass.depth == pass.depth && pass.depthLoad == LoadAction::kLoad) ||
         (open_->pass.stencil != nullptr && open_->pass.stencil == pass.stencil && pass.stencilLoad == LoadAction::kLoad))) {
        open_->goesOn = true;
    }
    const uint64_t pPassT0 = (!joins && prof::on()) ? prof::now() : 0;
    if (!joins) {
            // (redfin hmv4) why a pass on the same target as the last did not go on (CommandBuffer::passSplits)
            const Texture* before = open_ != nullptr ? open_->pass.color0 : lastClosed_;
            if (pass.color0 != nullptr && before == pass.color0) {
                const int why = open_ == nullptr ? 3 : pass.load == LoadAction::kClear ? 0 : (open_->gmem && (!tileable || missed || lean)) ? 2 : 1;
                gPassSplits[why].fetch_add(1, std::memory_order_relaxed);
            }
            closePass(true);   // (ws-hm-perf2) another draw pass follows: HM_PASS_FLUSH=lazy may leave the tail out
    }
    render::GmemPlan plan;
    bool gmem = false, dual = false;
    uint64_t tuneKey = 0, kind = 0, memlessKey = 0;
    uint32_t ordinal = 0;
    if (joins) {
        gmem = open_->gmem;
        dual = open_->dual;
        plan = open_->plan;
    } else if (options.gmem && gmem_) {
        // (redfin memless) HM_MEMLESS: the memoryless attachments the pass at this place did not touch last time (nor
        // this first draw, nor a Clear) are left out of the bins, and a pass that keeps one in them is let past
        // HM_GMEM's tile limit (=2: any pass with one), for the tuner to measure: in tiles a memoryless attachment
        // costs no memory traffic at all, in sysmem every write and fetch of it is memory's
        uint32_t skip = 0, memless = 0;
        if (render::memlessMode() != 0 && (memless = render::memlessAttachments(pass)) != 0) {
            const uint64_t mk = render::tuneKeyOf(pass);
            memlessKey = (mk * 0x100000001b3ull ^ (uint64_t(memlessOrdinals_[mk]++) << 8 | 0x4d)) | 1;
            uint32_t clears = 0;
            for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
                if ((i == 0 ? pass.load : pass.more[i - 1].load) == LoadAction::kClear) clears |= 1u << i;
            }
            skip = memless & ~queue_.memlessTouched(memlessKey) & ~memTouch & ~clears;
        }
        gmem = render::gmemPlan(pass, &plan, &gmemWhy_, ~0u, skip) && tileable;
        if (!tileable) gmemWhy_ = gmemWhy;
        // (upstream c9fee7b0e) narrow GMEM to likely-touched attachments before checking gmemMaxTiles_
        if (gmem && !(gmemOff_ & (kGmemEveryAttachment | kGmemNoLikely))) {
            const uint64_t peekKind = render::tuneKeyOf(pass);
            const uint32_t peekOrd = ordinals_[peekKind];
            uint32_t likely = queue_.likelyTouched(peekKind, peekOrd), attached = 0;
            for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
                const Texture* t = i == 0 ? pass.color0 : pass.more[i - 1].texture;
                if (t == nullptr) continue;
                attached |= 1u << i;
                if ((i == 0 ? pass.load : pass.more[i - 1].load) == LoadAction::kClear) likely |= 1u << i;
            }
            likely |= needs;
            render::GmemPlan narrow;
            std::string unused;
            if ((attached & ~likely) != 0 && render::gmemPlan(pass, &narrow, &unused, likely, skip)) plan = narrow;
        }
        const bool memlessDepth = pass.depth != nullptr && pass.depth->memoryless() && pass.depth->samples() == 1;
        const bool memlessLift = (memless != 0 && (render::memlessMode() >= 2 || (memless & ~plan.skip) != 0)) || memlessDepth;
        if (gmem && gmemMaxTiles_ != 0 && plan.tiles() > gmemMaxTiles_ && !memlessLift) {
            // (redfin hmv3, HM_GMEM=N,T) too many bins: each loads and stores its share and replays the draws
            gmem = false;
            gmemWhy_ = std::to_string(plan.tiles()) + " tiles, more than HM_GMEM's limit of " + std::to_string(gmemMaxTiles_);
        }
        if (gmem && (gmemMinDraws_ != 0 || tuning_)) {
            kind = render::tuneKeyOf(pass);
            ordinal = ordinals_[kind]++;
        }
        if (gmem && gmemMinDraws_ != 0) {
            const uint32_t peak = queue_.peakDraws(kind, ordinal), last = queue_.lastDraws(kind, ordinal);
            uint32_t steady = 0;
            if (peak != 0 && peak < gmemMinDraws_ / 2) {
                gmem = false;
                gmemWhy_ = "its like weighed " + std::to_string(peak) + " at most lately (draws, fetching ones weighted)";
            } else if (queue_.stableDraws(kind, ordinal, &steady)) {
                if (steady < gmemMinDraws_) {
                    gmem = false;
                    gmemWhy_ = "its like had " + std::to_string(steady) + " draws the last 4 times";
                }
            } else if (last >= gmemMinDraws_ && !(gmemOff_ & kGmemAlwaysDual)) {
                // (upstream 2c451a20a) last pass cleared bar: record for tiles alone
            } else {
                dual = true;
            }
        } else if (gmem && tuning_) {
            const uint32_t last = queue_.lastDraws(kind, ordinal);
            const uint32_t cls = last <= 1 ? 0 : last < 16 ? 1 : last < 64 ? 2 : last < 128 ? 3 : 4;
            bool hasIntColor = false;
            for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
                const Texture* t = i == 0 ? pass.color0 : pass.more[i - 1].texture;
                if (t != nullptr && t->info().element != kElemFloat) hasIntColor = true;
            }
            const bool intFbSmall = program.fs.fbRead != 0 && hasIntColor && pass.color0 != nullptr && !pass.color0->compressed() &&
                                    (plan.tiles() <= 8 || memlessLift) && last >= 2;
            if (gmemAuto_ && last <= 5 && !intFbSmall) {
                gmem = false;
                gmemWhy_ = "auto: its like had " + std::to_string(last) + " draws last time (5 or fewer: sysmem)";
            } else {
                tuneKey = (kind * 0x100000001b3ull ^ (uint64_t(ordinal) << 8 | cls)) | 1;
                gmem = queue_.preferGmem(tuneKey);
            }
        }
    }
    // (ws-hm-perf2) what earlier passes of this buffer left in the CCU (HM_PASS_FLUSH=lazy) or flushed without the texture
    // caches dropped since (a pass that went on from the last, HM_PASS_STATIC) is made safe to read before this draw
    // reads it: its textures, buffers, index and indirect buffers. A new pass whose attachments meet such memory in the
    // other CCU (colour drawn as depth or the other way), or a GMEM pass (its tiles load through the caches), gets the
    // full barrier too.
    const bool carried = !joins && !gmem && !dual && passStatic() && carryOk_ && stream_.size() == carryEnd_;
    if (!dirty_.empty() || (!flushed_.empty() && (carried || joins))) {
        bool full = false, inval = false;
        auto meet = [&](uint64_t lo, uint64_t hi) {
            for (const Range& r : dirty_) full = full || (lo < r.hi && r.lo < hi);
            for (const Range& r : flushed_) inval = inval || (lo < r.hi && r.lo < hi);
        };
        uint64_t lo, hi;
        for (const Bindings* b : {vsb, fsb}) {
            for (const Texture* t : b->textures) {
                if (memoryOf(t, &lo, &hi)) meet(lo, hi);
            }
            for (const Binding& x : b->buffers) {
                if (memoryOf(x.buffer, &lo, &hi)) meet(lo, hi);
            }
        }
        if (memoryOf(d.indexBuffer, &lo, &hi)) meet(lo, hi);
        if (memoryOf(d.indirect, &lo, &hi)) meet(lo, hi);
        if (!joins) {
            auto other = [&](const Texture* t, bool depth) {
                if (!memoryOf(t, &lo, &hi)) return;
                for (const Range& r : dirty_) full = full || (r.depth != depth && lo < r.hi && r.lo < hi);
            };
            other(pass.color0, false);
            for (const ColorAttachment& a : pass.more) other(a.texture, false);
            other(pass.depth, true);
            other(pass.stencil, true);
            if (gmem || dual) full = full || !dirty_.empty();
        }
        if (full) {
            if (!barrier(true)) return false;
        } else if (inval && (carried || joins)) {
            if (!barrier(false)) return false;
        }
    }
    // (redfin ws-hm-perf) the command buffer's scratch streams, emptied, not four new vectors a draw: each grew from
    // nothing by doubling, a dozen allocations and copies a draw (HM_SCRATCH=0: new ones)
    pm4::Stream localStreams[4];
    pm4::Stream* streams = scratchOn() ? scratch_ : localStreams;
    for (int i = 0; i < 4; i++) streams[i].clear();
    pm4::Stream &head = streams[0], &body = streams[1], &headSys = streams[2], &bodySys = streams[3];
    Piece passTable;
    if (!joins) {
        if (!piece(render::kTableBytes, &passTable, &why)) {
            return fail(std::string("no memory for the pass's table: ") + why);
        }
        if (gmem) {
            for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
                const Texture* t = i == 0 ? pass.color0 : pass.more[i - 1].texture;
                const LoadAction la = i == 0 ? pass.load : pass.more[i - 1].load;
                const double* cc = i == 0 ? pass.clearColor : pass.more[i - 1].clearColor;
                if (t != nullptr && !((plan.skip >> i) & 1) && la == LoadAction::kClear && render::gmemClearWords(t->info(), cc, gmemClearWords_[i])) gmemClears_ |= 1u << i;
            }
            if (pass.depth != nullptr && pass.depthLoad == LoadAction::kClear) gmemClears_ |= 1u << 8;
            if (pass.stencil != nullptr && pass.stencilLoad == LoadAction::kClear) gmemClears_ |= 1u << 9;
        }
        // (ws-hm-perf2) HM_PASS_STATIC: going on from the sysmem pass just closed, the batch start (the invalidates, the
        // static tables, the draw-state reset, the VFD sizes, the border colour bases) and the CCU's sysmem set-up with
        // its WFI are what that pass's head already put in the registers: left out, and the window, MRT and draw
        // state deduplicated against what that pass's draws left there
        render::Options headOptions = options;
        if (carried) headOptions.batchStart = headOptions.ccuCntl = false;
        if (!carried && options.batchStart) flushed_.clear();   // (the batch start's CACHE_INVALIDATE)
        uint32_t forceZero = 0;
        for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
            const Texture* t = i == 0 ? pass.color0 : pass.more[i - 1].texture;
            const LoadAction la = i == 0 ? pass.load : pass.more[i - 1].load;
            if (t == nullptr || !t->compressed() || !t->needsUbwcZero()) continue;
            if (la == LoadAction::kClear) {
                // Full-RT sysmem CP_BLIT clear overwrites every UBWC block; for GMEM, run full-RT clearStream
                // on first use so tiles outside a partial plan.area are zeroed too.
                gmemClears_ &= ~(1u << i);
                t->clearUbwcZero();
            } else if (t->takeUbwcZero()) {
                forceZero |= 1u << i;
            }
        }
        if (!render::encodeBegin(head, pass, passTable.gpuAddress(), passTable.contents(), &why, headOptions, gmemClears_, forceZero) ||
            (dual && !render::encodeBegin(headSys, pass, passTable.gpuAddress(), passTable.contents(), &why, options, 0, forceZero))) {
            gmemClears_ = 0;
            return refuseWork(why);
        }
    }
    if (pPassT0 != 0) prof::add(prof::kDrawPassOpen, prof::now() - pPassT0);
    const uint64_t pCullT0 = prof::on() ? prof::now() : 0;
    // (redfin hm-int4) HM_DEADFILL: the pass's last draw taken back when this one overwrites every pixel of it
    const int dfMode = !profileDraws_ ? deadFillMode() : 0;
    const uint32_t dfRole = dfMode != 0 ? deadFillRole(program, pass, d) : 0;
    std::vector<uint8_t>& dfKey = dfKeyScratch_;   // (ws-hm-int13: reused)
    dfKey.clear();
    if (dfRole != 0) deadFillKey(program, d, *vsb, dfKey);
    // (ws-hm-cull) HM_DEADFILL=2: a draw of no side effect that writes any attachments may be held too (dfVictim,
    // dfWrites), and the next draw takes it back when it is a cover over the whole window (cullNote: CoreAnimation's
    // opaque rectangle) overwriting every attachment the held one writes, whatever either's geometry. CoreAnimation's
    // full-screen fills differ in their colour, which is in their vertex bytes: deadFillKey never matched them.
    bool df2Victim = false, df2Full = false;
    uint8_t df2Writes = 0, df2Over = 0;
    uint64_t df2Px = 0;
    PassCullNote df2Note;   // (ws-hm-int12) HM_NOUC: HM_CULL's note of this draw is this one (start and label aside)
    bool df2Noted = false;
    if (dfMode >= 2 && cullPassOk(pass)) {
        const PassCullNote cn = cullNote(program, pass, d, *vsb, *fsb, 0, false);
        df2Note = cn, df2Noted = true;   // (ws-hm-int13: whatever HM_NOUC; was HM_NOUC=1 alone, HM_CULL's cullNote of it a second time)
        df2Victim = cn.victim && cn.r[0] < cn.r[2] && cn.r[1] < cn.r[3];
        df2Writes = cn.writes;
        df2Full = cn.cover && cn.full;
        df2Over = cn.over;
        df2Px = uint64_t(cn.r[2] - cn.r[0]) * uint64_t(cn.r[3] - cn.r[1]);
    }
    if (pCullT0 != 0) prof::add(prof::kDrawCullNote, prof::now() - pCullT0);
    const bool dfKeyed = joins && (dfRole & 2) && open_->df.key == dfKey && !dfKey.empty();
    const bool dfCovered = joins && df2Full && open_->dfVictim && (open_->dfWrites & ~df2Over) == 0;
    if (joins && (dfKeyed || dfCovered) && !open_->gmem && !open_->dual && open_->df.armed && stream_.size() == open_->df.end) {
        if (!dfKeyed) {
            gCull[6].fetch_add(1, std::memory_order_relaxed);
            gCull[7].fetch_add(open_->dfPx, std::memory_order_relaxed);
            if (cullDdOn()) cullDd(std::string("dd: deadfill2: taken back under the full-target ") + (program.name != nullptr ? program.name : "?"));
        }
        // (ws-hm-cull) its HM_CULL note goes with it
        if (!open_->cull.empty() && open_->cull.back().start >= open_->df.start) open_->cull.pop_back();
        if (hangDumpOn() && !marks_.empty() && marks_.back().word == open_->df.end) {
            // (HM_HANG_DUMP's marks: the one of the draw taken back goes, this draw's starts where that one did)
            Mark cur = marks_.back();
            marks_.pop_back();
            if (!marks_.empty() && marks_.back().kind == kMarkDraw && marks_.back().word >= open_->df.start) marks_.pop_back();
            cur.word = uint32_t(open_->df.start);
            marks_.push_back(cur);
        }
        stream_.truncate(open_->df.start);
        open_->regs.rollback();   // (ws-hm-int13: was a copy of the table saved as the draw was armed)
        open_->staticKey.clear();
        open_->cache = render::DrawCache{};   // (GPU-31) invalidate on rare deadfill take-back instead of copying 1.2KB every draw
        open_->groups.known = 0;
        open_->lastFetched = open_->df.lastFetched;
        open_->fetchDirtyFull = true;
        open_->fetchDirtyCount = 0;
        open_->draws--;
        counts_.draws--;
        if ((profile_ || tuning_) && !profiled_.empty() && profiled_.back().draws != 0) profiled_.back().draws--;
        counts_.fillsDropped++;
        gFillsDropped.fetch_add(1, std::memory_order_relaxed);
    }
    if (open_ != nullptr) {
        open_->df.armed = false;
        open_->regs.unmark();   // (ws-hm-int13)
    }
    render::Options encodeOptions = options;
    // The state a draw's program and pass alone decide (render::Options' zsNone, mrt, msaaOff, renderCntl, lrzOff, vpc,
    // fsInputs, fsOutputs: register writes and nothing else) is not encoded again for a draw whose program, blending,
    // sample count and options are the last draw's in this pass: deduplication dropped every word of it anyway, and
    // making the words was most of a draw's encoding (some 190 of its 350). Not after a packet that made the
    // deduplication forget what the registers hold (staticKey emptied then).
    StaticKey staticKey;   // (ws-hm-int13: in place)
    bool staticSame = false;   // (ws-hm-drawcpu)
    if (options.dedupRegs) {
        const void* ptrs[2] = {program.vs.k.words, program.fs.k.words};
        const uint32_t sizes[3] = {program.vs.k.numWords, program.fs.k.numWords, program.samples};
        auto add = [&](const void* p, size_t n) { staticKey.add(p, n); };
        add(ptrs, sizeof ptrs);
        add(sizes, sizeof sizes);
        add(&program.blend, sizeof program.blend);
        add(program.moreBlend, sizeof program.moreBlend);
        add(&encodeOptions, sizeof encodeOptions);
        if (joins && !open_->staticKey.empty() && open_->staticKey == staticKey) {
            staticSame = true;
            encodeOptions.zsNone = encodeOptions.mrt = encodeOptions.msaaOff = encodeOptions.renderCntl = encodeOptions.lrzOff = false;
            encodeOptions.vpc = encodeOptions.fsInputs = encodeOptions.fsOutputs = false;
        }
    }
    if (gmemOff_ & kGmemFetchBarrier) encodeOptions.fbReadOrdered = false;
    // (a binned pass's draws are skipped by the tiles they miss: USE_VISIBILITY, which an override of 1 ignores)
    if (gmem && (options.gmemBinning || gmemBinning_) && queue_.binningOk() && options.gmemBinningStage < 3) encodeOptions.visCullUse = true;
    // (ws-hm-drawcpu) HM_DRAW_SKIP: in a sysmem pass going on with the same program (staticKey), what the last draw left
    // loaded; in any other pass, or HM_DRAW_SKIP=table there, the whole table as before
    const uint32_t scTlReg = a6xx::regGrasScScreenScissor(a6xx::REG_A6XX_GRAS_SC_SCREEN_SCISSOR_TL, 0);
    const uint32_t scBrReg = scTlReg + 1;
    const uint32_t mlDceMask = clearDceMode() != 0 && !gmem && !dual && cullPassOk(pass) ? (render::memlessAttachments(pass) & ~1u) : 0;
    const uint32_t drawnForDce = mlDceMask != 0 ? render::drawnAttachments(program, pass) : 0;
    const bool isMlOnly = mlDceMask != 0 && drawnForDce != 0 && (drawnForDce & ~mlDceMask) == 0 && !sideEffects(program, d);
    if (isMlOnly && joins) {
        open_->regs.forget(scTlReg);
        open_->regs.forget(scBrReg);
    }
    // (GPU-31) On joins into an open sysmem pass, update open_->cache & open_->groups in place (avoids ~2KB memset+memcpy/draw)
    const bool inPlace = joins && !gmem && !dual && !open_->gmem && !open_->dual && options.dedupRegs;
    static thread_local render::DrawCache freshCache;
    render::DrawCache* cache = nullptr;
    if ((skip & (render::kSkipProgram | render::kSkipTextures)) && !gmem && !dual && options.dedupRegs) {
        if (inPlace) {
            if (!staticSame) {
                open_->cache.valid = false;
                open_->cache.vsProgram = open_->cache.fsProgram = 0;
                open_->cache.fsTexKnown = false;
                open_->cache.progLoader = open_->cache.texLoader = -1;
                open_->cache.skippedProg = open_->cache.skippedTex = false;
            }
            cache = &open_->cache;
        } else {
            freshCache.valid = false;
            freshCache.vsProgram = freshCache.fsProgram = 0;
            freshCache.fsTexKnown = false;
            freshCache.progLoader = freshCache.texLoader = -1;
            freshCache.skippedProg = freshCache.skippedTex = false;
            cache = &freshCache;
        }
        if (!(skip & render::kSkipProgram)) cache->vsProgram = cache->fsProgram = 0;
        if (!(skip & render::kSkipTextures)) cache->fsTexKnown = false;
    }
    static thread_local render::GroupKeys freshGroups;
    render::GroupKeys* groups = nullptr;
    if (render::groupSkipOn() && !gmem && !dual && options.dedupRegs) {
        if (inPlace) {
            if (!open_->options.dedupRegs || open_->staticKey.empty()) open_->groups.known = 0;
            groups = &open_->groups;
        } else {
            freshGroups.known = 0;
            groups = &freshGroups;
        }
        if (isMlOnly) groups->known &= ~render::GroupKeys::kViewport;
    }
    struct TakeCtx {
        CommandBuffer* cb;
        Piece* piece;
    } takeCtx{this, &table};
    const render::TableTaker taker{[](void* c, uint32_t lo, uint32_t hi, uint64_t* gpu, uint8_t** cpu, std::string* w) {
                                       TakeCtx* x = static_cast<TakeCtx*>(c);
                                       if (!x->cb->piece(hi - lo, x->piece, w)) {
                                           *w = "no memory for the draw's table: " + *w;
                                           return false;
                                       }
                                       *gpu = x->piece->gpuAddress();
                                       *cpu = x->piece->contents();
                                       return true;
                                   },
                                   &takeCtx};
    const bool compact = (skip & render::kSkipTable) && !gmem && !dual;
    if ((skip & render::kSkipTable) && !compact && !piece(render::kTableBytes, &table, &why)) {
        gmemClears_ = 0;
        return fail(std::string("no memory for the draw's table: ") + why);
    }
    // (redfin hm-perf) HM_DRAW_DIRECT: a draw going on in the open sysmem pass written straight onto the stream, deduplicated
    // as it is written (not with the profiling stamps of HM_PROF=3 or HM_TRACE=2, which go between the two). The register
    // table's journal is on from before its first write, so that a refusal (none comes after the first write) or HM_DEADFILL
    // can take the writes back; a draw that is not armed for HM_DEADFILL turns it off again once written.
    const bool direct = joins && !gmem && !dual && !open_->gmem && !open_->dual && options.dedupRegs && open_->options.dedupRegs &&
                        !(profileDraws_ && drawsProfiled_.size() < kMaxProfiledDraws) && traceDrawMode_ < 2 && drawDirectOn();
    const size_t directStart = stream_.size();
    DirectDedup directDedup{direct ? &open_->regs : nullptr, false, scTlReg};
    const pm4::RegFilter directFilter{&DirectDedup::hold, &DirectDedup::packet, &directDedup, &DirectDedup::onRegWrite, &DirectDedup::onPacketAt};
    if (direct) {
        open_->regs.mark();
        stream_.packet(pm4::kNop, nullptr, 0);   // (appendDeduped's marker of where an encoder began)
        stream_.setFilter(&directFilter);
    }
    // (GPU-35) HM_FETCH_ORDER=3: disjoint-rect UBWC fbRead barrier elision in sysmem
    bool skipFbBarrier = false, didFbBarrier = false, fetchRectKnown = false;
    int32_t fetchPad[4] = {0, 0, 0, 0};
    const bool trackFetchDirty = !gmem && !dual && render::fetchOrderMode() >= 3;
    // Fast-skip geometry extraction when fetchDirtyFull is already true and this draw is not an fbRead
    // (~95% of draws in passes without fbRead, avoiding redundant CPU vertex transforms).
    const bool needFetchRect = trackFetchDirty && (program.fs.fbRead != 0 || (joins && !open_->fetchDirtyFull));
    if (needFetchRect) {
        const PassCullNote* cnPtr = nullptr;
        if (df2Noted) {
            cnPtr = &df2Note;
        } else if (cullPassOk(pass)) {
            df2Note = cullNote(program, pass, d, *vsb, *fsb, 0, false);
            df2Noted = true;
            cnPtr = &df2Note;
        }
        int32_t fr[4] = {0, 0, 0, 0};
        bool fHave = false;
        if (cnPtr != nullptr && cnPtr->geomKnown) {
            for (int i = 0; i < 4; i++) fr[i] = cnPtr->r[i];
            fHave = true;
        } else if (cullPassOk(pass)) {
            double fbox[4];
            bool frect = false;
            if (caGeometry(program, d, *vsb, fbox, &frect, nullptr, true)) {
                const auto [fW, fH] = render::windowOf(pass);
                int32_t sx0 = 0, sy0 = 0, sx1 = int32_t(fW), sy1 = int32_t(fH);
                if (d.scissor.width != 0) {
                    sx0 = std::max<int32_t>(sx0, int32_t(d.scissor.x));
                    sy0 = std::max<int32_t>(sy0, int32_t(d.scissor.y));
                    sx1 = std::min<int32_t>(sx1, int32_t(d.scissor.x + d.scissor.width));
                    sy1 = std::min<int32_t>(sy1, int32_t(d.scissor.y + d.scissor.height));
                }
                fr[0] = std::max<int32_t>(sx0, int32_t(std::floor(fbox[0] + 0.5 - kRasterSlack)));
                fr[1] = std::max<int32_t>(sy0, int32_t(std::floor(fbox[1] + 0.5 - kRasterSlack)));
                fr[2] = std::min<int32_t>(sx1, int32_t(std::ceil(fbox[2] - 0.5 + kRasterSlack)));
                fr[3] = std::min<int32_t>(sy1, int32_t(std::ceil(fbox[3] - 0.5 + kRasterSlack)));
                fHave = true;
            }
        }
        if (fHave && fr[0] < fr[2] && fr[1] < fr[3]) {
            int32_t gx = 64, gy = 16;
            render::fetchGranuleOut(&gx, &gy);
            const auto [W, H] = render::windowOf(pass);
            fetchPad[0] = (fr[0] / gx) * gx;
            fetchPad[1] = (fr[1] / gy) * gy;
            fetchPad[2] = std::min(int32_t(W), ((fr[2] + gx - 1) / gx) * gx);
            fetchPad[3] = std::min(int32_t(H), ((fr[3] + gy - 1) / gy) * gy);
            fetchRectKnown = true;
        }
        if (program.fs.fbRead != 0 && encodeOptions.fbReadBarrier) {
            if (joins && fetchRectKnown && !open_->fetchDirtyFull) {
                bool hit = false;
                for (uint32_t i = 0; i < open_->fetchDirtyCount; i++) {
                    const int32_t* b = open_->fetchDirtyRects[i];
                    if (!(fetchPad[2] <= b[0] || b[2] <= fetchPad[0] || fetchPad[3] <= b[1] || b[3] <= fetchPad[1])) {
                        hit = true;
                        break;
                    }
                }
                if (!hit) skipFbBarrier = true;
            }
            if (!skipFbBarrier) didFbBarrier = true;
        }
    }
    // (GPU-39) Adreno 620 hardware LRZ for GMEM depth+clear passes and CP_SET_DRAW_STATE static block uploader
    render::LrzState newLrz{};
    render::LrzState* lrzPtr = nullptr;
    if (gmem && !dual) {
        if (joins) {
            if (open_->lrz.base != 0) lrzPtr = &open_->lrz;
        } else if (pass.depth != nullptr && pass.depth->samples() == 1 && pass.depthLoad == LoadAction::kClear && render::lrzOn()) {
            uint32_t lp = 0, lh = 0;
            std::shared_ptr<Buffer> lrzBuf = pass.depth->ensureLrz(queue_.gpu(), &lp, &lh);
            if (lrzBuf != nullptr) {
                use(*lrzBuf, true);
                keepOnce(lrzBuf);
                newLrz.base = lrzBuf->gpuAddress();
                newLrz.pitch = lp;
                newLrz.height = lh;
                newLrz.dir = 0;
                newLrz.valid = true;
                lrzPtr = &newLrz;
            }
        }
    }
    render::StateBlockUploader sbUp{};
    const render::StateBlockUploader* sbUpPtr = nullptr;
    if (render::drawStateOn()) {
        sbUp.context = this;
        sbUp.upload = [](void* ctx, const uint32_t* words, uint32_t count, const Bo** outBo) -> uint64_t {
            CommandBuffer* self = static_cast<CommandBuffer*>(ctx);
            Gpu::StateBlockSlice sl = self->queue_.gpu().allocStateBlock(words, count);
            if (outBo != nullptr) *outBo = sl.bo;
            return sl.gpuAddr;
        };
        sbUp.useBo = [](void* ctx, const Bo* bo) {
            if (bo != nullptr) static_cast<CommandBuffer*>(ctx)->useBo(*bo, false);
        };
        sbUpPtr = &sbUp;
    }
    bool encoded = false;
    {
        prof::Scope tEncode(prof::kDeferEncode);
        encoded = render::encodeInPass(direct ? stream_ : body, program, pass, d, *vsb, *fsb, vsProgram, fsProgram, compact ? 0 : table.gpuAddress(),
                                       compact ? nullptr : table.contents(), &why, encodeOptions, gmem ? &plan : nullptr,
                                       joins && (open_->lastFetched || render::fetchOrderMode() == 2), cache, compact ? &taker : nullptr, groups,
                                       skipFbBarrier, lrzPtr, sbUpPtr);
    }
    if (direct) stream_.setFilter(nullptr);
    if (!encoded) {
        if (direct) {
            open_->regs.rollback();
            stream_.truncate(directStart);
        }
        if (inPlace) {
            open_->cache.valid = false;
            open_->groups.known = 0;
        }
        gmemClears_ = 0;
        return refuseWork(why);
    }
    if (dual) {
        // the same draw for sysmem: its table the same words but for a fetch's descriptor, which reads memory there
        Piece sysTable = table;
        if (program.fs.fbRead && !piece(render::kTableBytes, &sysTable, &why)) {
            gmemClears_ = 0;
            return fail(std::string("no memory for the draw's table: ") + why);
        }
        render::Options sysOptions = encodeOptions;
        sysOptions.visCullUse = options.visCullUse;
        if (!render::encodeInPass(bodySys, program, pass, d, *vsb, *fsb, vsProgram, fsProgram, sysTable.gpuAddress(), sysTable.contents(), &why,
                                  sysOptions, nullptr, joins && (open_->lastFetched || render::fetchOrderMode() == 2))) {
            gmemClears_ = 0;
            return refuseWork(why);
        }
    }
    if (!joins) {
        {
            const Texture* first = pass.color0 != nullptr ? pass.color0 : pass.depth;
            const size_t stamped = profiled_.size();
            stampStart(kPassDraw, first ? first->width() : 0, first ? first->height() : 0);
            tracePass_ = profiled_.size() > stamped ? uint32_t(profiled_.size() - 1) : 0xffffffffu;   // (redfin hm-trace)
            if (profiled_.size() > stamped) {
                profiled_.back().tuneKey = tuneKey;
                // (redfin hmv2, HM_PROF) the targets' format, layout and cleared bytes (load and store: the GMEM tail's)
                PassTime& pt = profiled_.back();
                for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
                    const Texture* t = i == 0 ? pass.color0 : pass.more[i - 1].texture;
                    if (t == nullptr) continue;
                    if (i == 0) pt.format = uint32_t(t->format()), pt.tiling = t->compressed() ? 1 : 0;
                    if (i == 0) pt.loadAction = uint8_t(pass.load), pt.storeAction = uint8_t(pass.store);   // (redfin hmv3, HM_PROF)
                    const LoadAction la = i == 0 ? pass.load : pass.more[i - 1].load;
                    if (la == LoadAction::kClear) pt.clearBytes += uint64_t(t->width()) * t->height() * t->samples() * t->info().bytesPerPixel;
                }
                // (why not GMEM, pass by pass: the last reason alone named whichever pass came last, and the heavy
                // full-screen pass of SpringBoard's "home" stayed in sysmem without its reason ever being seen)
                if (!gmem) {
                    profiled_.back().sysmemWhy = !(options.gmem && gmem_) ? std::string("GMEM off (metal_gmem=1 turns it on)")
                                                 : tuneKey != 0           ? std::string("the queue measured such passes cheaper in sysmem")
                                                 : gmemWhy_.empty()       ? std::string("not said")
                                                                          : gmemWhy_;
                }
            }
        }
        open_ = takePass();
        open_->perfEnc = perfCur_;   // (ws-hm-perf)
        open_->tracePass = tracePass_;
        open_->pass = pass;
        open_->options = options;
        open_->table = passTable.gpuAddress();
        if (carried) {
            open_->regs = std::move(carryRegs_);
            open_->regs.unmark();   // (ws-hm-int13)
            counts_.headsCarried++;
        }
        carryOk_ = false;
        const size_t headStart = stream_.size();
        if (dual) {
            appendDeduped(open_->sysStream, headSys, open_->regs);
            open_->headGmem = std::move(head);
        } else if (options.dedupRegs) {
            appendDeduped(stream_, head, open_->regs);
        } else {
            appendStream(stream_, head);
        }
        const size_t headEnd = stream_.size();
        open_->dual = dual;
        open_->gmem = gmem;
        open_->lrz = newLrz;
        open_->cullLevel = cullLevelEnv();   // (ws-hm-cull) HM_CULL, for the whole pass
        open_->cullOk = open_->cullLevel != 0 && !gmem && !dual && cullPassOk(pass);
        open_->dceOk = mlDceMask != 0;
        const bool c0ClearDce = clearDceMode() >= 2 && open_->cullOk && pass.color0 != nullptr && pass.load == LoadAction::kClear && !((gmemClears_) & 1);
        if ((open_->dceOk || c0ClearDce) && headEnd > headStart) {
            // (GPU-33/GPU-35) locate each sysmem clearStream's [CP_BLIT .. WFI) span in head so an unread Clear can be CP_NOP'd
            uint32_t clearedSlots[kMaxColorOutputs] = {}, nCleared = 0;
            for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
                const render::Attachment a = render::attachmentOf(pass, i);
                if (a.texture != nullptr && a.load == LoadAction::kClear && !((gmemClears_ >> i) & 1)) clearedSlots[nCleared++] = i;
            }
            const std::vector<uint32_t>& sw = stream_.words();
            uint32_t ord = 0;
            for (size_t wi = headStart; wi < headEnd && ord < nCleared;) {
                const pm4::Header h = pm4::decode(sw[wi]);
                if (h.kind == pm4::Header::kBad) break;
                const size_t next = wi + 1 + h.count;
                if (h.kind == pm4::Header::kCommand && h.opcode == a6xx::CP_BLIT) {
                    const uint32_t slot = clearedSlots[ord++];
                    size_t end = next;
                    while (end < headEnd) {
                        const pm4::Header th = pm4::decode(sw[end]);
                        if (th.kind != pm4::Header::kCommand) break;
                        end += 1 + th.count;
                        if (th.opcode == pm4::kWaitForIdle) break;
                    }
                    if ((slot >= 1 && ((mlDceMask >> slot) & 1)) || (slot == 0 && c0ClearDce)) {
                        open_->memlessClears[slot] = {uint32_t(wi), uint32_t(end)};
                    }
                    wi = end;
                    continue;
                }
                wi = next;
            }
        }
        open_->plan = plan;
        open_->clears = gmemClears_;
        memcpy(open_->clearWords, gmemClearWords_, sizeof open_->clearWords);
        gmemClears_ = 0;
        open_->kind = kind;
        open_->ordinal = ordinal;
        open_->memlessKey = memlessKey;   // (redfin memless)
        useAttachments(pass);
        counts_.passes++;
        {   // (ws-hm-int6) the UBWC pass classes
            bool ubwc = pass.color0 != nullptr && pass.color0->compressed();
            for (const ColorAttachment& a : pass.more) ubwc = ubwc || (a.texture != nullptr && a.texture->compressed());
            if (ubwc) counts_.ubwcPasses++;
            if (lastPassUbwc_ >= 0 && lastPassUbwc_ != int(ubwc)) counts_.ubwcSwitches++;
            lastPassUbwc_ = int(ubwc);
        }
    }
    if (open_->gmem) {
        uint32_t a[4];
        if (render::drawArea(pass, d, a)) {
            open_->area[0] = std::min(open_->area[0], a[0]);
            open_->area[1] = std::min(open_->area[1], a[1]);
            open_->area[2] = std::max(open_->area[2], a[2]);
            open_->area[3] = std::max(open_->area[3], a[3]);
        }
    }
    // (redfin memless) what the draws write and read (a framebuffer fetch) in any pass, not only GMEM's: closePass's
    // loads and stores, and HM_MEMLESS's
    open_->written |= render::drawnAttachments(program, pass);
    for (uint32_t i = 0; i < kMaxTextureSlots && i < program.fs.k.numTextureSlots; i++) {
        if (program.fs.k.textures[i].fbTarget != 0) open_->read |= 1u << (program.fs.k.textures[i].fbTarget - 1u);
    }
    open_->encoderEnded = false;
    open_->lastFetched = program.fs.fbRead != 0;
    if (trackFetchDirty) {
        if (didFbBarrier) {
            open_->fetchDirtyFull = false;
            open_->fetchDirtyCount = 0;
        }
        if (render::drawnAttachments(program, pass) != 0) {
            const auto [W, H] = render::windowOf(pass);
            const bool coversAll = !fetchRectKnown || (fetchPad[0] <= 0 && fetchPad[1] <= 0 && fetchPad[2] >= int32_t(W) && fetchPad[3] >= int32_t(H));
            if (coversAll || open_->fetchDirtyCount >= 32) {
                open_->fetchDirtyFull = true;
                open_->fetchDirtyCount = 0;
            } else if (!open_->fetchDirtyFull) {
                int32_t* dst = open_->fetchDirtyRects[open_->fetchDirtyCount++];
                dst[0] = fetchPad[0], dst[1] = fetchPad[1], dst[2] = fetchPad[2], dst[3] = fetchPad[3];
            }
        }
    }
    if (program.fs.fbRead != 0) open_->fetches++;
    open_->draws++;
    pm4::Stream& into = open_->gmem ? open_->bodies : stream_;
    const bool timed = profileDraws_ && !open_->gmem && drawsProfiled_.size() < kMaxProfiledDraws;
    if (timed) {
        DrawTime dt{program.name != nullptr ? program.name : "?", 0};
        dt.name += " fs:" + std::to_string(program.fs.k.numWords) + "w v:" + std::to_string(d.vertexCount) + (program.blend.enabled ? " blend" : "") + (program.fs.fbRead ? " FETCH" : "");   // (ws-hm-sbar)   // (which variant: one function's pipelines differ by their constants)
        // (and what its fragment stage samples: a draw's cost is mostly its texture reads, which the name does not tell)
        for (size_t i = 0; i < fsBindings.textures.size(); i++) {
            const Texture* t = fsBindings.textures[i];
            if (t == nullptr || ((fsBindings.nullMask >> i) & 1)) continue;
            dt.name += " " + std::to_string(i) + ":" + std::to_string(t->width()) + "x" + std::to_string(t->height()) + "/" + t->info().name +
                       (t->levels() > 1 ? "/" + std::to_string(t->levels()) + "levels" : std::string());
        }
        // ...and how: each sampler's first word (its filters, a6xx TEX_SAMP_0), in hex
        for (size_t i = 0; i < fsBindings.samplers.size(); i++) {
            const Sampler* sm = fsBindings.samplers[i];
            if (sm == nullptr) continue;
            char w[40];
            snprintf(w, sizeof w, " s%zu:%x", i, sm->words[0]);
            dt.name += w;
        }
        dt.pass = profiled_.empty() ? 0 : uint32_t(profiled_.size() - 1);
        render::drawArea(pass, d, dt.area);
        drawsProfiled_.push_back(dt);
        drawStamp(uint32_t(2 * (drawsProfiled_.size() - 1)));
    }
    // (redfin hm-trace) HM_TRACE=2: the draw named (mode 1) and stamped after it (mode 2, sysmem alone)
    const bool traced = traceDrawMode_ != 0 && !timed && traceDraws_.size() < kMaxTraceDraws;
    const bool traceTs = traced && traceDrawMode_ >= 2 && !open_->gmem;
    if (traced) {
        TraceDraw t;
        t.name = program.name != nullptr ? program.name : "?";
        t.fsWords = program.fs.k.numWords;
        t.vertices = d.vertexCount;
        t.pass = tracePass_;
        t.gmem = open_->gmem;
        t.stamped = traceTs;
        render::drawArea(pass, d, t.area);
        traceDraws_.push_back(std::move(t));
    }
    // (redfin hm-int4) HM_DEADFILL: this draw may be taken back by the next: the stream and dedup state from before it
    const bool dfArm = !isMlOnly && (dfRole != 0 || df2Victim) && !open_->gmem && !open_->dual && &into == &stream_ && !timed && !traceTs;   // (hm-trace: a stamped draw is not taken back)
    const size_t cullStart = direct ? directStart : stream_.size();   // (ws-hm-cull)
    if (dfArm) {
        open_->dfVictim = df2Victim;   // (ws-hm-cull) HM_DEADFILL=2
        open_->dfWrites = df2Writes;
        open_->dfPx = df2Px;
        open_->df.start = cullStart;
        if (!direct) open_->regs.mark();   // (ws-hm-int13: was open_->df.regs = open_->regs, the whole table copied every draw; HM_DRAW_DIRECT: marked before its writes)
        open_->df.lastFetched = open_->lastFetched;
    }
    if (direct) {
        if (!dfArm) open_->regs.unmark();
        open_->staticKey = directDedup.forgot ? StaticKey() : staticKey;
        if (cache == nullptr || directDedup.forgot) open_->cache.valid = false;
        if (groups == nullptr || directDedup.forgot) open_->groups.known = 0;
    } else if (options.dedupRegs && open_->options.dedupRegs) {
        bool forgot = appendDeduped(into, body, open_->gmem ? open_->bodyRegs : open_->regs);
        if (open_->dual) forgot = appendDeduped(open_->sysStream, bodySys, open_->regs) || forgot;
        open_->staticKey = forgot ? StaticKey() : staticKey;
        if (cache != nullptr && !forgot) {
            if (!inPlace) open_->cache = freshCache;
        } else {
            open_->cache.valid = false;
        }
        if (groups != nullptr && !forgot && !open_->gmem && !open_->dual) {
            if (!inPlace) open_->groups = freshGroups;
        } else {
            open_->groups.known = 0;
        }
    } else {
        appendStream(into, body);
        if (open_->dual) appendStream(open_->sysStream, bodySys);
        open_->cache.valid = false;
        open_->groups.known = 0;
    }
    if ((open_->cullOk || open_->dceOk) && &into == &stream_) {
        // (ws-hm-cull) HM_CULL / (GPU-33) HM_CLEAR_DCE: this draw noted, with where its draw & scissor packets are
        if (df2Noted) {
            // (ws-hm-int12) HM_NOUC: the note HM_DEADFILL=2 made of this draw above (the same draw, bindings and pass:
            // cullNote again would load its geometry a second time)
            df2Note.start = cullStart;
            if (cullDdOn()) df2Note.name = program.name != nullptr ? program.name : "?";
            open_->cull.push_back(std::move(df2Note));
        } else {
            open_->cull.push_back(cullNote(program, pass, d, *vsb, *fsb, cullStart, cullDdOn()));
        }
        PassCullNote& cn = open_->cull.back();
        if (direct) {
            cn.nAt = directDedup.nAt;
            cn.at[0] = directDedup.at[0];
            cn.at[1] = directDedup.at[1];
            cn.inv = directDedup.inv;
            cn.hasInv = directDedup.hasInv;
            cn.scTl = directDedup.scTl;
            cn.scBr = directDedup.scBr;
            cn.hasSc = directDedup.hasSc;
            if (directDedup.tooManyDraws || cn.nAt == 0) cn.victim = false;
        } else {
            if (!cullFindDraws(stream_, cullStart, &cn)) cn.victim = false;
        }
    }
    if (isMlOnly) {
        open_->regs.forget(scTlReg);
        open_->regs.forget(scBrReg);
        open_->groups.known &= ~render::GroupKeys::kViewport;
    }
    // (ws-hm-int11) HM_DRAW_SKIP under HM_CULL: whose loads this draw relies on (its note), and which draw holds the
    // pass's program / fragment-texture loads from here on (cullResolve keeps a culled loader's loads alive for them)
    if (cache != nullptr && open_->cache.valid) {
        const bool noted = (open_->cullOk || open_->dceOk) && &into == &stream_ && !open_->cull.empty() && open_->cull.back().start == cullStart;
        const int32_t me = noted ? int32_t(open_->cull.size() - 1) : -1;
        if (noted) {
            open_->cull.back().progLoader = cache->skippedProg ? cache->progLoader : -1;
            open_->cull.back().texLoader = cache->skippedTex ? cache->texLoader : -1;
        }
        if (!cache->skippedProg) open_->cache.progLoader = me;
        if (!cache->skippedTex) open_->cache.texLoader = me;
    }
    if (timed) drawStamp(uint32_t(2 * (drawsProfiled_.size() - 1) + 1));
    if (traceTs) traceStamp(uint32_t(traceDraws_.size() - 1));   // (redfin hm-trace)
    if (dfArm) {
        open_->df.end = stream_.size();
        std::swap(open_->df.key, dfKey);   // (ws-hm-int13: the old key's storage reused next draw)
        open_->df.armed = true;
    }
    prof::Scope tEpi(prof::kDrawEpilogue);
    counts_.draws++;
    if ((profile_ || tuning_) && open_->tracePass < profiled_.size()) profiled_[open_->tracePass].draws++;
    // a stage with device buffers may write them (ldib's table is stib's): respect per-slot bufferWriteMask
    for (const auto& [k, b] : {std::pair<const Kernel*, const Bindings*>{&program.vs.k, vsb}, {&program.fs.k, fsb}}) {
        for (size_t i = 0; i < b->buffers.size(); i++) {
            const Binding& x = b->buffers[i];
            if (x.buffer != nullptr) {
                const bool writes = k->numSsbos != 0 && (i >= 64 || ((k->bufferWriteMask >> i) & 1ull) != 0);
                use(*x.buffer, writes);
            }
        }
    }
    if (d.indexBuffer != nullptr) {
        use(*d.indexBuffer, false);
    }
    if (d.indirect != nullptr) {
        use(*d.indirect, false);
    }
    if (d.visibilityMode != 0 && d.visibility != nullptr) {
        use(*d.visibility, true);   // the result word is written; the command buffer keeps the buffer until it is
    }
    // both stages' textures: read (or written when kTexImage), and alive until the GPU is done
    for (const auto& [k, b] : {std::pair<const Kernel*, const Bindings*>{&program.vs.k, vsb}, {&program.fs.k, fsb}}) {
        for (size_t i = 0; i < b->textures.size(); i++) {
            const Texture* t = b->textures[i];
            if (t != nullptr) {
                const bool writes = i < kMaxTextureSlots && k->textures[i].kind == kTexImage && k->textures[i].write;
                use(*t->buffer(), writes);
                keepOnce(t->buffer());
                if (writes) {
                    uint64_t lo, hi;
                    if (memoryOf(t, &lo, &hi)) dirty_.push_back(Range{lo, hi, false});
                }
            }
        }
    }
    return true;
}

bool CommandBuffer::blit(const Texture& src, uint32_t srcLevel, render::BlitRect s, const Texture& dst, uint32_t dstLevel, render::BlitRect d, bool linear,
                         const render::Options& options) {
    memlessDemote(&src);   // (redfin memless)
    // (DSP-14) Extended-range ('b3a8' / 'w30r' / '&w4a') rotated/copied blits go through their RGBA16Float companions,
    // decoded on the GPU beforehand when reading an unsettled surface and written back by xrEncodeAppend at commit.
    if (src.info().xr != 0 || dst.info().xr != 0) {
        std::string why;
        const Texture* srcUse = &src;
        const Texture* dstUse = &dst;
        std::shared_ptr<Texture::XrTarget> srcX, dstX;
        if (src.info().xr != 0) {
            if (srcLevel != 0) return refuseWork(std::string("a ") + src.info().name + " blit source at mip level " + render::n(srcLevel));
            srcX = src.xrLive();
            if (srcX == nullptr) {
                std::shared_ptr<const Texture> srcRef;
                bool gpuLoad = false;
                if (xrGpuOn() && hasCompiler() && src.bytesPerRow() % 4 == 0 && src.buffer() != nullptr && !src.compressed()) {
                    srcRef = Texture::byResourceId(src.resourceId());
                    gpuLoad = srcRef != nullptr;
                }
                srcX = src.xrTarget(queue_.gpu(), !gpuLoad, &why);
                if (srcX == nullptr) return refuseWork(why);
                if (gpuLoad && !srcX->live()) {
                    if (srcX->tex->width() == src.width() && srcX->tex->height() == src.height() && srcX->tex->bytesPerRow() % 8 == 0) {
                        XrLate l;
                        l.source = std::move(srcRef);
                        l.copy = srcX->tex;
                        l.isTarget = true;
                        xrLate_.push_back(std::move(l));
                    } else {
                        srcX = src.xrTarget(queue_.gpu(), true, &why);
                        if (srcX == nullptr) return refuseWork(why);
                    }
                }
            }
            keepAlive(srcX);
            srcUse = src.xrRenderView(*srcX);
        }
        if (dst.info().xr != 0) {
            if (dstLevel != 0) return refuseWork(std::string("a ") + dst.info().name + " blit destination at mip level " + render::n(dstLevel));
            const bool fullOverwrite = (d.x == 0 && d.y == 0 && d.w == dst.width() && d.h == dst.height());
            std::shared_ptr<const Texture> dstRef;
            bool gpuLoad = false;
            if (!fullOverwrite && xrGpuOn() && hasCompiler() && dst.bytesPerRow() % 4 == 0 && dst.buffer() != nullptr && !dst.compressed()) {
                dstRef = Texture::byResourceId(dst.resourceId());
                gpuLoad = dstRef != nullptr;
            }
            dstX = dst.xrTarget(queue_.gpu(), !fullOverwrite && !gpuLoad, &why);
            if (dstX == nullptr) return refuseWork(why);
            if (gpuLoad && !dstX->live()) {
                if (dstX->tex->width() == dst.width() && dstX->tex->height() == dst.height() && dstX->tex->bytesPerRow() % 8 == 0) {
                    XrLate l;
                    l.source = std::move(dstRef);
                    l.copy = dstX->tex;
                    l.isTarget = true;
                    xrLate_.push_back(std::move(l));
                } else {
                    dstX = dst.xrTarget(queue_.gpu(), true, &why);
                    if (dstX == nullptr) return refuseWork(why);
                }
            }
            dstUse = dst.xrRenderView(*dstX);
        }
        const bool ok = blitInto(*srcUse, srcLevel, s, *dstUse, dstLevel, d, linear, options);
        if (ok && dstX != nullptr) recordXrDrawn(dst, dstX);
        return ok;
    }
    // A compressed texture's rows are its truth (Texture::staging): a copy reads them and writes them, and a draw that
    // samples it after one wrote copies them into the compressed layout first (freshen)
    if (src.staging() != nullptr || dst.staging() != nullptr) {
        const bool ok = blitInto(src.staging() != nullptr ? *src.staging() : src, srcLevel, s, dst.staging() != nullptr ? *dst.staging() : dst, dstLevel, d,
                                 linear, options);
        if (ok && dst.staging() != nullptr) dst.markStale();
        return ok;
    }
    return blitInto(src, srcLevel, s, dst, dstLevel, d, linear, options);
}

// the textures' compressed copies in, for a draw or a dispatch about to sample them (Texture::staging): each one whose
// rows changed since the last copy, by the 2D engine, in a pass of its own before the work's
bool CommandBuffer::freshen(const Bindings& b, const render::Options& options) {
    for (const Texture* t : b.textures) {
        if (t == nullptr || t->staging() == nullptr || !t->takeStale()) continue;
        // (GPU-18) If a render pass is already open and nothing earlier in this command buffer wrote staging_ on the GPU
        // (it was updated by CPU Texture::replace() before this buffer), defer the UBWC blit to a pre-submit command buffer
        // so we do not split an open GMEM pass mid-encoder (Photos thumbnail pop-in).
        bool gpuWroteStaging = false;
        if (open_ != nullptr && t->staging()->buffer() != nullptr) {
            const Bo* bo = &t->staging()->buffer()->bo();
            for (const BoUse& u : uses_) {
                if (u.write && u.bo == bo) {
                    gpuWroteStaging = true;
                    break;
                }
            }
        }
        if (open_ != nullptr && !gpuWroteStaging) {
            if (std::shared_ptr<Texture> self = Texture::byResourceId(t->resourceId())) {
                freshenLate_.push_back(FreshenLate{self, options});
                keepAlive(self);
                if (self->buffer() != nullptr) keep(self->buffer());
                if (self->staging() != nullptr && self->staging()->buffer() != nullptr) keep(self->staging()->buffer());
                continue;
            }
        }
        if (open_ != nullptr) open_->goesOn = true;   // mid-encoder split: preserve DontCare color/depth/stencil
        const render::BlitRect all{0, 0, t->width(), t->height()};
        if (!blitInto(*t->staging(), 0, all, *t, 0, all, false, options)) {
            t->markStale();
            return false;
        }
    }
    return true;
}

std::shared_ptr<CommandBuffer> CommandBuffer::freshenDeferred() {
    if (freshenLate_.empty()) return nullptr;
    std::shared_ptr<CommandBuffer> pre = queue_.commandBuffer();
    for (const FreshenLate& f : freshenLate_) {
        if (f.tex == nullptr || f.tex->staging() == nullptr) continue;
        const render::BlitRect all{0, 0, f.tex->width(), f.tex->height()};
        if (!pre->blitInto(*f.tex->staging(), 0, all, *f.tex, 0, all, false, f.options)) {
            f.tex->markStale();
        }
    }
    freshenLate_.clear();
    return pre->counts().copies != 0 ? pre : nullptr;
}

bool CommandBuffer::blitInto(const Texture& src, uint32_t srcLevel, render::BlitRect s, const Texture& dst, uint32_t dstLevel, render::BlitRect d, bool linear,
                             const render::Options& options) {
    if (status_ > kEnqueued) {
        return fail("blit after commit");
    }
    if ((src.compressed() || dst.compressed()) && ubwcRules().log) {   // (ws-hm-ubwc2) HM_UBWC_LOG
        const bool srcPart = s.x != 0 || s.y != 0 || s.w != src.width() || s.h != src.height();
        const bool dstPart = d.x != 0 || d.y != 0 || d.w != dst.width() || d.h != dst.height();
        const bool unaligned = dst.compressed() && (d.x % 16 != 0 || d.y % 4 != 0 || (d.w % 16 != 0 && d.x + d.w != dst.width()) ||
                                                    (d.h % 4 != 0 && d.y + d.h != dst.height()));
        const bool first = dst.compressed() && dst.ubwcFirstUse();
        if (srcPart || dstPart || unaligned || s.w != d.w || s.h != d.h) {
            char line[400];
            std::snprintf(line, sizeof line, "copy %s %ux%u [%u,%u %ux%u] -> %s %ux%u [%u,%u %ux%u]%s%s%s", src.compressed() ? "UBWC" : "linear", src.width(), src.height(),
                          s.x, s.y, s.w, s.h, dst.compressed() ? "UBWC" : "linear", dst.width(), dst.height(), d.x, d.y, d.w, d.h,
                          (s.w != d.w || s.h != d.h) ? ", scaled" : "", unaligned ? ", not on 16x4 block bounds" : "", first && dstPart ? ", part of a UBWC target's first use" : "");
            ubwcLog(line);
        }
    }
    if (hangDumpOn()) {   // (redfin hmv6) HM_HANG_DUMP: the source's size and format, the destination's in COUNT (w<<16|h)
        mark(Mark{uint32_t(stream_.words().size()), kMarkBlit, 0, src.width(), src.height(), uint32_t(src.format()),
                  (dst.width() << 16) | (dst.height() & 0xffff), 0, 0, &dst, nullptr});
    }
    if (src.compressed() && src.needsUbwcZero()) {
        if (!ensureUbwcZeroed(src, options)) return false;
    }
    if (dst.compressed() && dst.needsUbwcZero()) {
        const bool dstFull = dstLevel == 0 && d.x == 0 && d.y == 0 && d.w == dst.width() && d.h == dst.height();
        if (dstFull) {
            dst.clearUbwcZero();
        } else if (!ensureUbwcZeroed(dst, options)) {
            return false;
        }
    }
    closeCompute();
    closePass();   // the copy reads what the draws before it wrote: their pass's tail first
    std::string why;
    // A copy of a level onto itself. Metal leaves it to the GPU, and an Apple GPU does it -- VectorKit (MapKit's snapshot
    // service) copies its glyph textures onto themselves, in place and shifted by part of their width. The rectangle onto
    // itself is nothing to do; overlapping ones go through a texture of their own, so the result is that of a memmove.
    if (&src == &dst && srcLevel == dstLevel && s.x < d.x + d.w && d.x < s.x + s.w && s.y < d.y + d.h && d.y < s.y + s.h) {
        const TextureLevel L = src.level(srcLevel);
        if (uint64_t(s.x) + s.w > L.width || uint64_t(s.y) + s.h > L.height || uint64_t(d.x) + d.w > L.width || uint64_t(d.y) + d.h > L.height) {
            return fail("a copy within one level whose rectangles fall outside it");
        }
        if (s.x == d.x && s.y == d.y && s.w == d.w && s.h == d.h) {
            return true;
        }
        TextureDesc between;
        between.format = src.format();
        between.width = s.w;
        between.height = s.h;
        std::shared_ptr<Texture> t = Texture::make(queue_.gpu(), between, &why);
        if (t == nullptr) {
            return fail("no texture to copy an overlapping rectangle through: " + why);
        }
        keep(t->buffer());
        return blit(src, srcLevel, s, *t, 0, render::BlitRect{0, 0, s.w, s.h}, false, options) &&
               blit(*t, 0, render::BlitRect{0, 0, s.w, s.h}, dst, dstLevel, d, linear, options);
    }
    Piece table;
    if (!piece(render::kTableBytes, &table, &why)) {
        return fail(std::string("no memory for the copy's table: ") + why);
    }
    pm4::Stream added;
    if (!render::encodeBlit(added, src, srcLevel, s, dst, dstLevel, d, linear, table.gpuAddress(), table.contents(), &why, options)) {
        return refuseWork(why);
    }
    counts_.copies++;
    if (src.compressed() || dst.compressed()) counts_.ubwcCopies++;   // (ws-hm-int6)
    stampStart(kPassCopy, d.w, d.h);
    appendStream(stream_, added);
    stampEnd();
    use(*src.buffer(), false);
    use(*dst.buffer(), true);
    keep(src.buffer());
    keep(dst.buffer());
    return true;
}

bool CommandBuffer::generateMipmaps(const Texture& t, const render::Options& options) {
    // an array's or a cube's levels are every layer's: level by level, slice by slice, each (level, slice) the one-level
    // 2D view of it -- the blit addresses a level of slice 0 only
    const bool layered = t.type() == TextureType::k2DArray || t.type() == TextureType::kCube || t.type() == TextureType::kCubeArray;
    if (layered && t.depth() > 1 && t.levels() > 1) {
        std::shared_ptr<Texture> self = Texture::byResourceId(t.resourceId());
        if (self == nullptr) return fail("generateMipmaps of a texture the registry does not know");
        for (uint32_t z = 0; z < t.depth(); z++) {
            for (uint32_t l = 1; l < t.levels(); l++) {
                std::string why;
                std::shared_ptr<Texture> a = Texture::view(self, t.format(), TextureType::k2D, l - 1, 1, z, 1, &why);
                std::shared_ptr<Texture> b = a != nullptr ? Texture::view(self, t.format(), TextureType::k2D, l, 1, z, 1, &why) : nullptr;
                if (b == nullptr) return fail("generateMipmaps of slice " + std::to_string(z) + ": " + why);
                keepAlive(a);
                keepAlive(b);
                if (!blit(*a, 0, render::BlitRect{0, 0, a->width(), a->height()}, *b, 0, render::BlitRect{0, 0, b->width(), b->height()}, true, options)) {
                    return false;
                }
            }
        }
        return true;
    }
    for (uint32_t l = 1; l < t.levels(); l++) {
        const TextureLevel a = t.level(l - 1), b = t.level(l);
        if (!blit(t, l - 1, render::BlitRect{0, 0, a.width, a.height}, t, l, render::BlitRect{0, 0, b.width, b.height}, true, options)) {
            return false;
        }
    }
    return true;
}

// every attachment of a pass, used for writing and kept until completion
void CommandBuffer::useAttachments(const RenderPass& pass) {
    for (const Texture* t : {pass.color0, pass.depth}) {
        if (t == nullptr) continue;
        use(*t->buffer(), true);
        keep(t->buffer());
    }
    for (const ColorAttachment& a : pass.more) {
        if (a.texture == nullptr) continue;
        use(*a.texture->buffer(), true);
        keep(a.texture->buffer());
    }
}

// the open pass's tail: what puts its colour and depth in memory, before anything else is recorded or the buffer runs
bool CommandBuffer::append(CommandBuffer& other) {
    if (status_ > kEnqueued || other.status_ > kEnqueued) {
        return fail("append after commit");
    }
    if (!other.error_.empty()) {
        return fail(other.error_);
    }
    closeCompute();
    other.closeCompute();
    closePass();         // each pass ends in its own stream: nothing of this one's continues into the other's
    other.closePass();
    appendStream(stream_, other.stream_);
    other.stream_ = pm4::Stream{};
    uses_.insert(uses_.end(), other.uses_.begin(), other.uses_.end());
    kept_.insert(kept_.end(), other.kept_.begin(), other.kept_.end());
    keptAny_.insert(keptAny_.end(), other.keptAny_.begin(), other.keptAny_.end());
    other.uses_.clear();
    other.kept_.clear();
    other.keptAny_.clear();
    other.forgetKeeps();   // (ws-hm-plugcpu) what it kept is this one's now
    counts_.passes += other.counts_.passes;
    counts_.draws += other.counts_.draws;
    counts_.dispatches += other.counts_.dispatches;
    counts_.copies += other.counts_.copies;
    counts_.clears += other.counts_.clears;
    counts_.gmemPasses += other.counts_.gmemPasses;
    counts_.binnedPasses += other.counts_.binnedPasses;
    counts_.tiles += other.counts_.tiles;
    other.counts_ = Counts{};
    return true;
}

void CommandBuffer::xrStats(uint64_t out[10]) {
    for (int i = 0; i < 10; i++) out[i] = gXrStats[i].load();
}

// (redfin hmv11) HM_XR_GPU=1 (default): the deferred decodes on the GPU (xr_decode); 0: on the processor (hmv10)
namespace {
std::atomic<int> gXrGpuForce{-1};   // (CommandBuffer::setXrGpuForTesting) -1: the environment's
bool xrGpuOn() {
    static const bool on = [] { const char* e = getenv("HM_XR_GPU"); return e == nullptr || e[0] != '0'; }();
    const int f = gXrGpuForce.load();
    return f < 0 ? on : f != 0;
}
// (redfin hmv11) HM_XR_GPU_VERIFY=N (default 4): the first N GPU decodes compared, at their completion, with a
// processor decode of the same rows (every 8th row) and said; 0 none
uint32_t xrGpuVerifyCount() {
    static const uint32_t n = [] { const char* e = getenv("HM_XR_GPU_VERIFY"); return e != nullptr && e[0] != 0 ? uint32_t(strtoul(e, nullptr, 0)) : 0u; }();
    return n;
}
std::atomic<uint64_t> gXrGpu[6];
// (redfin) a kernel's table made on a Gpu that has since gone (the host tests' rigs, one after another): never released,
// as its Gpu (and whatever now sits at its address) must not be told of it; a phone process has one Gpu, so never here
void parkStaleTable(std::shared_ptr<Buffer> t) {
    static auto* parked = new std::vector<std::shared_ptr<Buffer>>();
    if (t != nullptr) parked->push_back(std::move(t));
}
// xr_decode compiled once a process (nullptr: no compiler, or it refused -- said once) and its tables in a buffer
struct XrKernel {
    std::unique_ptr<CompiledKernel> k;
    std::shared_ptr<Buffer> table;
    std::shared_ptr<Texture> tableTex;   // (DSP-14) 1024x4 R32Uint TP texture view over table (16384 B)
};
bool xrRbOn() {
    static const bool on = [] {
        const char* e = getenv("HM_XR_RB");
        return e == nullptr || e[0] == 0 || strcmp(e, "0") != 0;
    }();
    return on;
}
const CompiledProgram* xrRbProgram() {
    static std::mutex m;
    static CompiledProgram* made = nullptr;
    static bool tried = false;
    std::lock_guard<std::mutex> g(m);
    if (tried) return made;
    tried = true;
    if (!hasCompiler()) return nullptr;
    std::string why;
    std::shared_ptr<CompiledStage> vs = compileStage(kernels::p010_rb_vs_bc, sizeof kernels::p010_rb_vs_bc, &why);
    if (vs == nullptr) {
        render::notify("HM_XR_GPU: xr_rb vs refused (" + why + "); using compute xr_decode");
        return nullptr;
    }
    std::shared_ptr<CompiledStage> fs = compileStage(kernels::xr_rb_fs_bc, sizeof kernels::xr_rb_fs_bc, &why);
    if (fs == nullptr) {
        render::notify("HM_XR_GPU: xr_rb_fs refused (" + why + "); using compute xr_decode");
        return nullptr;
    }
    std::unique_ptr<CompiledProgram> prog = linkProgram(vs, fs, PixelFormat::kRGBA16Float, &why);
    if (prog == nullptr) {
        render::notify("HM_XR_GPU: xr_rb link refused (" + why + "); using compute xr_decode");
        return nullptr;
    }
    render::notify("HM_XR_GPU: xr_rb compiled (VS " + std::to_string(vs->stage.k.numWords) + " words, FS " +
                   std::to_string(fs->stage.k.numWords) + " words, dbl=" + std::to_string(fs->stage.k.doubleThreadsize ? 1 : 0) +
                   "); extended-range surfaces decoded through TP+RB into RGBA16Float");
    made = prog.release();
    return made;
}
const XrKernel* xrKernel(Gpu& gpu) {
    static std::mutex m;
    static XrKernel* made = nullptr;
    static uint64_t madeGpuId = 0;
    static bool tried = false;
    std::lock_guard<std::mutex> g(m);
    if (tried && (made == nullptr || madeGpuId == gpu.id())) return made;
    if (made != nullptr && madeGpuId != gpu.id()) {
        std::string why;
        const std::vector<uint32_t>& t = Texture::xrGpuTable();
        const size_t tabBytes = std::max<size_t>(16384u, 4u * t.size());
        std::shared_ptr<Buffer> tb = newBuffer(gpu, tabBytes, &why, kPoolTable);
        if (tb == nullptr || tb->contents() == nullptr) return nullptr;
        memset(tb->contents(), 0, tabBytes);
        memcpy(tb->contents(), t.data(), 4 * t.size());
        TextureDesc td;
        td.format = PixelFormat::kR32Uint;
        td.width = 1024;
        td.height = 4;
        td.usage = kTextureUsageRead;
        made->tableTex = Texture::overBuffer(tb, 0, 4096, td, &why);
        parkStaleTable(std::move(made->table));
        made->table = std::move(tb);
        madeGpuId = gpu.id();
        return made;
    }
    tried = true;
    std::string why;
    if (!hasCompiler()) {
        render::notify("HM_XR_GPU: no shader compiler in this build; extended-range surfaces decoded on the processor");
        return nullptr;
    }
    auto x = std::make_unique<XrKernel>();
    x->k = compileAir(kernels::xr_decode_bc, sizeof kernels::xr_decode_bc, &why);
    if (x->k == nullptr) {
        render::notify("HM_XR_GPU: xr_decode refused by the compiler (" + why + "); extended-range surfaces decoded on the processor");
        return nullptr;
    }
    const std::vector<uint32_t>& t = Texture::xrGpuTable();
    const size_t tabBytes = std::max<size_t>(16384u, 4u * t.size());
    x->table = newBuffer(gpu, tabBytes, &why, kPoolTable);
    if (x->table == nullptr || x->table->contents() == nullptr) {
        render::notify("HM_XR_GPU: no buffer for xr_decode's tables (" + why + "); extended-range surfaces decoded on the processor");
        return nullptr;
    }
    memset(x->table->contents(), 0, tabBytes);
    memcpy(x->table->contents(), t.data(), 4 * t.size());
    {
        TextureDesc td;
        td.format = PixelFormat::kR32Uint;
        td.width = 1024;
        td.height = 4;
        td.usage = kTextureUsageRead;
        x->tableTex = Texture::overBuffer(x->table, 0, 4096, td, &why);
    }
    render::notify("HM_XR_GPU: xr_decode compiled (" + std::to_string(x->k->kernel.numWords) + " words, " + std::to_string(x->k->resources.size()) +
                   " resources); extended-range surfaces decoded on the GPU, ordered on the ring (no barrier wait)");
    made = x.release();
    madeGpuId = gpu.id();
    return made;
}
}  // namespace

void CommandBuffer::setXrGpuForTesting(int on) { gXrGpuForce = on; }

void CommandBuffer::xrGpuStats(uint64_t out[6]) {
    for (int i = 0; i < 6; i++) out[i] = gXrGpu[i].load();
}

// (redfin hm-int5) HM_XR_WB=gpu: xr_encode compiled once a process (through the stage cache's kernel path, as
// xr_decode), its 512 KB table in a buffer; nullptr: no compiler or refused (said once): the processor writes back
namespace {
struct XrEncKernel {
    std::unique_ptr<CompiledKernel> k;
    std::shared_ptr<Buffer> table;
};
const XrEncKernel* xrEncodeKernel(Gpu& gpu) {
    static std::mutex m;
    static XrEncKernel* made = nullptr;
    static uint64_t madeGpuId = 0;
    static bool tried = false;
    std::lock_guard<std::mutex> g(m);
    if (tried) {
        if (made != nullptr && madeGpuId != gpu.id()) {
            // (a new Gpu, e.g. the host tests' next rig: the table rebuilt whole on it; it is read up to 512 KB)
            std::string why;
            const std::vector<uint32_t>& t = Texture::xrEncodeTable();
            std::shared_ptr<Buffer> tb = newBuffer(gpu, 4 * t.size(), &why, kPoolTable);
            if (tb == nullptr || tb->contents() == nullptr) return nullptr;
            memcpy(tb->contents(), t.data(), 4 * t.size());
            parkStaleTable(std::move(made->table));
            made->table = std::move(tb);
            madeGpuId = gpu.id();
        }
        return made;
    }
    tried = true;
    madeGpuId = gpu.id();
    std::string why;
    if (!hasCompiler()) {
        render::notify("HM_XR_WB=gpu: no shader compiler in this build; extended-range targets written back on the processor");
        return nullptr;
    }
    auto x = std::make_unique<XrEncKernel>();
    x->k = compileAir(kernels::xr_encode_bc, sizeof kernels::xr_encode_bc, &why);
    if (x->k == nullptr) {
        render::notify("HM_XR_WB=gpu: xr_encode refused by the compiler (" + why + "); extended-range targets written back on the processor");
        return nullptr;
    }
    const std::vector<uint32_t>& t = Texture::xrEncodeTable();
    x->table = newBuffer(gpu, 4 * t.size(), &why, kPoolTable);
    if (x->table == nullptr || x->table->contents() == nullptr) {
        render::notify("HM_XR_WB=gpu: no buffer for xr_encode's table (" + why + "); extended-range targets written back on the processor");
        return nullptr;
    }
    memcpy(x->table->contents(), t.data(), 4 * t.size());
    render::notify("HM_XR_WB=gpu: xr_encode compiled (" + std::to_string(x->k->kernel.numWords) +
                   " words); extended-range targets written back on the GPU at the end of the buffer that drew them");
    made = x.release();
    return made;
}
}  // namespace

void CommandBuffer::xrEncodeStats(uint64_t out[5]) {
    for (int i = 0; i < 5; i++) out[i] = gXrEnc[i].load();
}

void CommandBuffer::xrEncodeAppend() {
    if (xrDrawn_.empty() || Texture::xrWriteBackMode() != 2 || !error_.empty()) return;
    Texture::xrLocalWrite();   // (redfin xrreuse)
    const XrEncKernel* xk = xrEncodeKernel(queue_.gpu());
    bool any = false;
    for (auto& [key, r] : xrDrawn_) {
        XrDrawn* d = static_cast<XrDrawn*>(r.get());
        if (d->source == nullptr || d->target == nullptr || d->gpu) continue;
        const Texture& comp = *d->target->tex;
        const Texture& dst = *d->source;
        const uint32_t bpp = dst.info().bytesPerPixel;
        const uint8_t xr = dst.info().xr;
        const bool two = xr >= 5;
        const Texture::SurfacePlane ap = dst.secondPlane();
        if (xk == nullptr || xr == 0 || (bpp != 4 && bpp != 8) || dst.bytesPerRow() % 4 != 0 || comp.bytesPerRow() % 8 != 0 || dst.buffer() == nullptr ||
            comp.buffer() == nullptr || dst.compressed() || comp.compressed() || d->w == 0 || d->h == 0 || d->w > comp.width() || d->h > comp.height() ||
            (two && (ap.rowBytes < d->w || ap.offset + uint64_t(ap.rowBytes) * d->h > dst.buffer()->length()))) {
            gXrEnc[2]++;
            continue;
        }
        std::string why;
        Piece params;
        if (!piece(32, &params, &why)) {
            gXrEnc[2]++;
            continue;
        }
        // (ui90 xrenc v3) b3a8: 4 pixels a thread, the alpha in one aligned 4-byte store; each row's groups shifted by its
        // alpha phase in the kernel, so any pitch (WebKit's 1125-wide tiles) takes it; HM_XR_ENC_X4=0: one pixel a thread
        static const bool x4On = [] { const char* e = getenv("HM_XR_ENC_X4"); return e == nullptr || strcmp(e, "0") != 0; }();
        const bool twoX4 = two && x4On;
        const uint32_t wide = twoX4 ? 3u : (two ? 2u : (bpp == 8 ? 1u : 0u));
        const uint32_t p[8] = {d->w,
                               d->h,
                               uint32_t(comp.bytesPerRow() / 4),
                               uint32_t(dst.bytesPerRow() / 4),
                               wide,
                               (xr == 2 || xr == 4 || xr == 6) ? 65536u : 0u,
                               two ? uint32_t(ap.offset & 3ull) : 0u,
                               two ? ap.rowBytes : 0u};
        memcpy(params.contents(), p, sizeof p);
        std::vector<Binding> b(5);
        b[0] = Binding{params.buffer.get(), params.offset};
        b[1] = Binding{comp.buffer().get(), comp.gpuAddress() - comp.buffer()->gpuAddress()};
        b[2] = Binding{dst.buffer().get(), dst.gpuAddress() - dst.buffer()->gpuAddress()};
        b[3] = Binding{xk->table.get(), 0};
        b[4] = two ? Binding{dst.buffer().get(), ap.offset & ~3ull} : Binding{xk->table.get(), 0};
        const uint32_t local[3] = {8u, 8u, 1};
        const uint32_t gxTotal = twoX4 ? (d->w + 3 + 3) / 4 : d->w;   // (+3: a row shifted by up to 3 by its phase)
        const uint32_t groups[3] = {(gxTotal + local[0] - 1) / local[0], (d->h + local[1] - 1) / local[1], 1};
        if (!dispatch(xk->k->kernel, groups, local, b)) {
            // (a refused dispatch leaves this buffer in error: what it drew is lost either way; said)
            static std::atomic<uint32_t> said{0};
            if (said.fetch_add(1) < 8) render::notify("HM_XR_WB=gpu: xr_encode dispatch refused (" + error() + ")");
            gXrEnc[2]++;
            return;
        }
        keep(xk->table);
        keep(comp.buffer());
        keep(dst.buffer());
        keepAlive(d->target);
        d->gpu = true;
        any = true;
        gXrEnc[0]++;
    }
    if (any) gXrEnc[1]++;
}

// (redfin hmv10) HM_XR_LATE: everything the GPU ran before now (any process's), then the rows decoded
// (redfin hmv11) HM_XR_GPU: or, without any wait, a buffer of xr_decode dispatches for the queue to send just before this one
std::shared_ptr<CommandBuffer> CommandBuffer::xrDecodeDeferred() {
    if (xrLate_.empty()) return nullptr;
    std::shared_ptr<CommandBuffer> pre;
    if (xrGpuOn()) {
        const uint64_t t0 = queue_.gpu().transport().nowNs();
        const XrKernel* xk = xrKernel(queue_.gpu());
        for (XrLate& l : xrLate_) {
            if (l.source == nullptr || l.copy == nullptr) continue;
            if (xk == nullptr) {
                gXrGpu[2]++;
                continue;
            }
            const Texture& src = *l.source;
            const Texture& dst = *l.copy;
            const uint8_t xr = src.info().xr;
            const uint32_t bpp = src.info().bytesPerPixel;
            const bool two = xr >= 5;
            const Texture::SurfacePlane ap = src.secondPlane();
            if (xr == 0 || (bpp != 4 && bpp != 8) || src.bytesPerRow() % 4 != 0 || dst.bytesPerRow() % 8 != 0 || src.buffer() == nullptr ||
                dst.buffer() == nullptr || dst.compressed() || src.compressed() || dst.width() < src.width() || dst.height() < src.height() ||
                (two && (ap.rowBytes < src.width() || ap.offset + uint64_t(ap.rowBytes) * src.height() > src.buffer()->length()))) {
                gXrGpu[2]++;
                continue;
            }
            const uint64_t srcOff = src.gpuAddress() - src.buffer()->gpuAddress();
            const uint32_t wide = two ? 2u : (bpp == 8 ? 1u : 0u);
            const uint32_t lutRow = (xr == 2 || xr == 4 || xr == 6) ? 1u : 0u;
            auto fitsTp2d = [](const Buffer& buf, uint64_t off, uint64_t pitch, uint32_t w, uint32_t h, uint32_t elemBpp) {
                if (off % 64 != 0 || pitch % 64 != 0) return false;
                const uint64_t rows = (uint64_t(h) + 3ull) & ~uint64_t(3);
                return off + (rows - 1ull) * pitch + uint64_t(w) * elemBpp <= buf.length();
            };
            if (xrRbOn() && xk->tableTex != nullptr && (dst.usage() & kTextureUsageRenderTarget) != 0 &&
                fitsTp2d(*src.buffer(), srcOff, src.bytesPerRow(), src.width(), src.height(), bpp) &&
                (!two || fitsTp2d(*src.buffer(), ap.offset, ap.rowBytes, src.width(), src.height(), 1u))) {
                if (const CompiledProgram* rpProg = xrRbProgram()) {
                    TextureDesc sd;
                    sd.format = (wide == 1u) ? PixelFormat::kRG32Uint : PixelFormat::kR32Uint;
                    sd.width = src.width();
                    sd.height = src.height();
                    sd.usage = kTextureUsageRead;
                    std::string why;
                    std::shared_ptr<Texture> srcTex = Texture::overBuffer(src.buffer(), srcOff, src.bytesPerRow(), sd, &why);
                    std::shared_ptr<Texture> alphaTex = srcTex;
                    if (two && srcTex != nullptr) {
                        TextureDesc ad;
                        ad.format = PixelFormat::kR8Uint;
                        ad.width = src.width();
                        ad.height = src.height();
                        ad.usage = kTextureUsageRead;
                        alphaTex = Texture::overBuffer(src.buffer(), ap.offset, ap.rowBytes, ad, &why);
                    }
                    if (srcTex != nullptr && alphaTex != nullptr) {
                        if (pre == nullptr) {
                            pre = queue_.commandBuffer();
                            std::shared_ptr<Buffer> params = queue_.takeBuffer(4096, &why);
                            if (params == nullptr || params->contents() == nullptr) {
                                pre = nullptr;
                                break;
                            }
                            pre->keep(xk->table);
                            pre->paramsXr_ = params;
                        }
                        const uint64_t atRb = 32ull * pre->paramsXrUsed_;
                        if (atRb + 16 <= pre->paramsXr_->length()) {
                            pre->paramsXrUsed_++;
                            const uint32_t prb[4] = {wide, lutRow, 0u, 0u};
                            memcpy(static_cast<uint8_t*>(pre->paramsXr_->contents()) + atRb, prb, sizeof prb);
                            RenderPass rp;
                            rp.color0 = &dst;
                            rp.load = LoadAction::kDontCare;
                            rp.store = StoreAction::kStore;
                            Draw dc;
                            dc.vertexCount = 3;
                            dc.viewport = Viewport{0.0, 0.0, double(src.width()), double(src.height()), 0.0, 1.0};
                            Bindings fsb;
                            fsb.buffers = {Binding{pre->paramsXr_.get(), atRb}};
                            fsb.textures = {srcTex.get(), xk->tableTex.get(), alphaTex.get()};
                            if (pre->draw(rpProg->program, rp, dc, Bindings{}, fsb)) {
                                pre->keepAlive(srcTex);
                                pre->keepAlive(xk->tableTex);
                                if (two) pre->keepAlive(alphaTex);
                                pre->keep(src.buffer());
                                pre->keep(dst.buffer());
                                pre->keepAlive(l.source);
                                pre->keepAlive(l.copy);
                                l.gpu = true;
                                gXrGpu[0]++;
                                continue;
                            }
                            static std::atomic<uint32_t> saidRb{0};
                            if (saidRb.fetch_add(1) < 8) render::notify("HM_XR_GPU: xr_rb draw refused (" + pre->error() + "); falling back");
                            pre = nullptr;
                            break;
                        }
                    }
                }
            }
            if (pre == nullptr) {
                pre = queue_.commandBuffer();
                std::string why;
                std::shared_ptr<Buffer> params = queue_.takeBuffer(4096, &why);
                if (params == nullptr || params->contents() == nullptr) {
                    pre = nullptr;
                    break;
                }
                pre->keep(xk->table);
                pre->paramsXr_ = params;
            }
            // each dispatch its own 32 bytes of the parameters' page (128 dispatches a page: a frame has a handful)
            const uint64_t at = 32ull * pre->paramsXrUsed_;
            if (at + 32 > pre->paramsXr_->length()) {
                gXrGpu[2]++;
                continue;
            }
            pre->paramsXrUsed_++;
            const uint32_t p[8] = {src.width(),
                                   src.height(),
                                   uint32_t(src.bytesPerRow() / 4),
                                   uint32_t(dst.bytesPerRow() / 4),
                                   wide,
                                   lutRow * 1024u,
                                   two ? uint32_t(ap.offset & 3ull) : 0u,
                                   two ? ap.rowBytes : 0u};
            memcpy(static_cast<uint8_t*>(pre->paramsXr_->contents()) + at, p, sizeof p);
            const uint64_t dstOff = dst.gpuAddress() - dst.buffer()->gpuAddress();
            std::vector<Binding> b(5);
            b[0] = Binding{pre->paramsXr_.get(), at};
            b[1] = Binding{src.buffer().get(), srcOff};
            b[2] = Binding{dst.buffer().get(), dstOff};
            b[3] = Binding{xk->table.get(), 0};
            b[4] = two ? Binding{src.buffer().get(), ap.offset & ~3ull} : Binding{xk->table.get(), 0};
            const uint32_t local[3] = {8u, 8u, 1};
            const uint32_t groups[3] = {(src.width() + local[0] - 1) / local[0], (src.height() + local[1] - 1) / local[1], 1};
            if (!pre->dispatch(xk->k->kernel, groups, local, b)) {
                static std::atomic<uint32_t> said{0};
                if (said.fetch_add(1) < 8) render::notify("HM_XR_GPU: xr_decode dispatch refused (" + pre->error() + "); that surface decoded on the processor");
                gXrGpu[2]++;
                // (a buffer in error sends nothing: every surface of this one goes to the processor)
                pre = nullptr;
                break;
            }
            pre->keep(src.buffer());
            pre->keep(dst.buffer());
            pre->keepAlive(l.source);
            pre->keepAlive(l.copy);
            l.gpu = true;
            gXrGpu[0]++;   // (gXrStats[5], deferred decodes, counted at the draw)
        }
        if (pre != nullptr && pre->counts().dispatches == 0 && pre->counts().draws == 0) pre = nullptr;
        if (pre == nullptr) {
            for (XrLate& l : xrLate_) l.gpu = false;
        } else {
            gXrGpu[1]++;
            // (GPU-16) HM_XR_REUSE: publish xrDone after submit puts this decode buffer on the ring (xrPublish),
            // closing the cross-thread window where another thread could sample the copy undecoded
            std::vector<std::shared_ptr<const Texture>> kept;
            for (XrLate& l : xrLate_) {
                if (!l.gpu || !l.key.keyed) continue;
                xrPublish_.push_back(l);
                kept.push_back(l.source);
            }
            if (!kept.empty()) {
                pre->addCompletedHandler([kept](CommandBuffer& cb) {
                    if (cb.status() != kCompleted) {
                        for (const auto& k : kept) k->xrForget();
                    }
                });
            }
            // (the parameters' page back to the pool once the GPU is done; the verify on the first few)
            std::vector<std::pair<std::shared_ptr<const Texture>, std::shared_ptr<Texture>>> verify;
            for (XrLate& l : xrLate_) {
                if (!l.gpu || l.isTarget) continue;
                static std::atomic<uint32_t> verified{0};
                if (verified.load() < xrGpuVerifyCount() && verified.fetch_add(1) < xrGpuVerifyCount()) verify.emplace_back(l.source, l.copy);
            }
            CommandQueue* q = &queue_;
            pre->addCompletedHandler([q, verify](CommandBuffer& cb) {
                if (cb.status() == kCompleted) {
                    for (const auto& [s, c] : verify) {
                        uint64_t checked = 0;
                        const uint64_t bad = s->xrVerify(*c, &checked);
                        gXrGpu[3]++;
                        if (bad != 0) gXrGpu[4]++;
                        render::notify("HM_XR_GPU_VERIFY: surface " + render::n(s->surface()) + " (" + render::n(s->width()) + "x" + render::n(s->height()) +
                                       " " + s->info().name + "): " + std::to_string(bad) + " of " + std::to_string(checked) +
                                       " texels differ from the processor's decode" + (bad != 0 ? " (or WebKit wrote it again since)" : ""));
                    }
                } else {
                    render::notify("HM_XR_GPU: the decode buffer failed: " + cb.error());
                }
                q->giveBuffer(std::move(cb.paramsXr_));
            });
        }
        gXrGpu[5] += (queue_.gpu().transport().nowNs() - t0) / 1000;
    }
    bool cpu = false;
    for (const XrLate& l : xrLate_) cpu = cpu || (!l.gpu && l.source != nullptr && l.copy != nullptr);
    if (!cpu) {
        if (!xrCheckOn()) xrLate_.clear();
        return pre;
    }
    if (xrSyncMs() > 0) {
        const uint64_t t0 = queue_.gpu().transport().nowNs();
        const int e = queue_.ringBarrier(int64_t(xrSyncMs()) * 1000000);
        gXrStats[2]++;
        gXrStats[3] += (queue_.gpu().transport().nowNs() - t0) / 1000;
        if (e != 0) gXrStats[4]++;
    }
    for (XrLate& l : xrLate_) {
        if (l.gpu || l.source == nullptr || l.copy == nullptr) continue;
        gXrStats[0]++;
        gXrStats[1]++;
        l.decoded = l.source->xrDecodeLate(*l.copy, xrCheckOn() ? &l.sum : nullptr);
        if (l.decoded) l.source->xrDone(l.copy, l.key);   // (redfin xrreuse) HM_XR_REUSE
    }
    if (!xrCheckOn()) xrLate_.clear();
    return pre;
}

// (redfin hmyc) HM_YCBCR=native: ycbcr_decode compiled once a process (nullptr: no compiler, or it refused -- said once)
namespace {
// [0] decodes on the GPU, [1] decode buffers sent, [2] decodes on the processor (no kernel / a dispatch refused / no
// parameters page), [3] GPU decodes checked (HM_YCBCR_VERIFY), [4] of them that differed, [5] microseconds encoding,
// [6] draws that took a copy decoded before (no decode), [7] copies the processor could not decode either
std::atomic<uint64_t> gYc[8];
std::atomic<int> gYcGpuForce{-1};
bool ycbcrGpuOn() {
    static const bool on = [] { const char* e = getenv("HM_YCBCR_GPU"); return e == nullptr || e[0] != '0'; }();
    const int f = gYcGpuForce.load();
    return f < 0 ? on : f != 0;
}
uint32_t ycbcrVerifyCount() {
    static const uint32_t n = [] { const char* e = getenv("HM_YCBCR_VERIFY"); return e != nullptr && e[0] != 0 ? uint32_t(strtoul(e, nullptr, 0)) : 0u; }();
    return n;
}
const CompiledKernel* ycKernel() {
    static std::mutex m;
    static CompiledKernel* made = nullptr;
    static bool tried = false;
    std::lock_guard<std::mutex> g(m);
    if (tried) return made;
    tried = true;
    std::string why;
    if (!hasCompiler()) {
        render::notify("HM_YCBCR: no shader compiler in this build; two-plane YCbCr surfaces converted on the processor");
        return nullptr;
    }
    std::unique_ptr<CompiledKernel> k = compileAir(kernels::ycbcr_decode_bc, sizeof kernels::ycbcr_decode_bc, &why);
    if (k == nullptr) {
        render::notify("HM_YCBCR: ycbcr_decode refused by the compiler (" + why + "); two-plane YCbCr surfaces converted on the processor");
        return nullptr;
    }
    render::notify("HM_YCBCR: ycbcr_decode compiled (" + std::to_string(k->kernel.numWords) + " words, " + std::to_string(k->resources.size()) +
                   " resources); two-plane YCbCr surfaces converted on the GPU from their planes, ordered on the ring");
    made = k.release();
    return made;
}
const CompiledKernel* p010Kernel() {
    static std::mutex m;
    static CompiledKernel* made = nullptr;
    static bool tried = false;
    std::lock_guard<std::mutex> g(m);
    if (tried) return made;
    tried = true;
    std::string why;
    if (!hasCompiler()) {
        render::notify("HM_YCBCR: no shader compiler in this build; P010 surfaces converted on the processor");
        return nullptr;
    }
    std::unique_ptr<CompiledKernel> k = compileAir(kernels::p010_decode_bc, sizeof kernels::p010_decode_bc, &why);
    if (k == nullptr) {
        render::notify("HM_YCBCR: p010_decode refused by the compiler (" + why + "); P010 surfaces converted on the processor");
        return nullptr;
    }
    render::notify("HM_YCBCR: p010_decode compiled (" + std::to_string(k->kernel.numWords) + " words, " + std::to_string(k->resources.size()) +
                   " resources); 10-bit P010 surfaces unpacked to RGBA16Unorm on the GPU, ordered on the ring");
    made = k.release();
    return made;
}
// (DSP-14) RB-accelerated P010 -> RGBA16Unorm fullscreen draw (TP L1 texture reads + RB CCU wide burst writes at
// THREAD128, bypassing the ~2 GB/s Adreno 620 stib SSBO write bottleneck). HM_YCBCR_P010_RB=0 forces compute fallback.
bool p010RbOn() {
    static const bool on = [] {
        const char* e = getenv("HM_YCBCR_P010_RB");
        return e == nullptr || e[0] == 0 || strcmp(e, "0") != 0;
    }();
    return on;
}
const CompiledProgram* p010RbProgram() {
    static std::mutex m;
    static CompiledProgram* made = nullptr;
    static bool tried = false;
    std::lock_guard<std::mutex> g(m);
    if (tried) return made;
    tried = true;
    if (!hasCompiler()) return nullptr;
    std::string why;
    std::shared_ptr<CompiledStage> vs = compileStage(kernels::p010_rb_vs_bc, sizeof kernels::p010_rb_vs_bc, &why);
    if (vs == nullptr) {
        render::notify("HM_YCBCR: p010_rb_vs refused (" + why + "); using compute p010_decode");
        return nullptr;
    }
    std::shared_ptr<CompiledStage> fs = compileStage(kernels::p010_rb_fs_bc, sizeof kernels::p010_rb_fs_bc, &why);
    if (fs == nullptr) {
        render::notify("HM_YCBCR: p010_rb_fs refused (" + why + "); using compute p010_decode");
        return nullptr;
    }
    std::unique_ptr<CompiledProgram> prog = linkProgram(vs, fs, PixelFormat::kRGBA16Unorm, &why);
    if (prog == nullptr) {
        render::notify("HM_YCBCR: p010_rb link refused (" + why + "); using compute p010_decode");
        return nullptr;
    }
    render::notify("HM_YCBCR: p010_rb compiled (VS " + std::to_string(vs->stage.k.numWords) + " words, FS " +
                   std::to_string(fs->stage.k.numWords) + " words, dbl=" + std::to_string(fs->stage.k.doubleThreadsize ? 1 : 0) +
                   "); 10-bit P010 unpacked through TP+RB into RGBA16Unorm");
    made = prog.release();
    return made;
}
}  // namespace

void CommandBuffer::ycbcrCountReuse() { gYc[6]++; }
void CommandBuffer::ycbcrPublish(bool sent) {
    if (sent) {
        for (YcLate& l : ycPublish_) l.source->ycbcrDone(l.copy, l.gen);
    }
    ycPublish_.clear();
}
void CommandBuffer::xrPublish(bool sent) {
    if (sent) {
        for (XrLate& l : xrPublish_) l.source->xrDone(l.copy, l.key);
    }
    xrPublish_.clear();
}
void CommandBuffer::setYcbcrGpuForTesting(int on) { gYcGpuForce = on; }
void CommandBuffer::ycbcrStats(uint64_t out[8]) {
    for (int i = 0; i < 8; i++) out[i] = gYc[i].load();
}

// (redfin hmyc) the two-plane YCbCr copies this buffer's draws sample, decoded by ycbcr_decode in a buffer of their own
// that the queue sends just before this one (the one kernel ring runs it after every write submitted before, and this
// buffer's draws after it); whatever could not go to the GPU is converted here, on the processor, the same integers
std::shared_ptr<CommandBuffer> CommandBuffer::ycbcrDecodeDeferred() {
    if (ycLate_.empty()) return nullptr;
    const uint64_t t0 = queue_.gpu().transport().nowNs();
    std::shared_ptr<CommandBuffer> pre;
    const bool gpuOn = ycbcrGpuOn();
    for (YcLate& l : ycLate_) {
        if (!gpuOn || l.source == nullptr || l.copy == nullptr) break;
        const Texture& src = *l.source;
        const Texture& dst = *l.copy;
        const Texture::Ycbcr& yc = src.ycbcr();
        const bool isP010 = (yc.planes == 2);
        if (src.buffer() == nullptr || dst.buffer() == nullptr || dst.compressed() || dst.width() < src.width() ||
            dst.height() < src.height() || yc.matrix == 0) {
            continue;
        }
        // (DSP-14) Fast RB fullscreen triangle path for even-sized 64-byte-aligned P010 surfaces (1920x1080, 4K, etc.)
        if (isP010 && p010RbOn() && (src.width() & 1u) == 0 && (src.height() & 1u) == 0 &&
            (dst.usage() & kTextureUsageRenderTarget) != 0 &&
            yc.lumaOffset % 64 == 0 && yc.lumaRow % 64 == 0 && yc.chromaOffset % 64 == 0 && yc.chromaRow % 64 == 0) {
            if (const CompiledProgram* rpProg = p010RbProgram()) {
                TextureDesc yd;
                yd.format = PixelFormat::kR16Unorm;
                yd.width = src.width();
                yd.height = src.height();
                yd.usage = kTextureUsageRead;
                TextureDesc uvd;
                uvd.format = PixelFormat::kRG16Unorm;
                uvd.width = src.width() / 2;
                uvd.height = src.height() / 2;
                uvd.usage = kTextureUsageRead;
                std::string why;
                std::shared_ptr<Texture> yTex = Texture::overBuffer(src.buffer(), yc.lumaOffset, yc.lumaRow, yd, &why);
                std::shared_ptr<Texture> uvTex = yTex != nullptr ? Texture::overBuffer(src.buffer(), yc.chromaOffset, yc.chromaRow, uvd, &why) : nullptr;
                if (yTex != nullptr && uvTex != nullptr) {
                    if (pre == nullptr) pre = queue_.commandBuffer();
                    RenderPass rp;
                    rp.color0 = &dst;
                    rp.load = LoadAction::kDontCare;
                    rp.store = StoreAction::kStore;
                    Draw dc;
                    dc.vertexCount = 3;
                    dc.viewport = Viewport{0.0, 0.0, double(src.width()), double(src.height()), 0.0, 1.0};
                    Bindings fsb;
                    fsb.textures = {yTex.get(), uvTex.get()};
                    if (pre->draw(rpProg->program, rp, dc, Bindings{}, fsb)) {
                        pre->keepAlive(yTex);
                        pre->keepAlive(uvTex);
                        pre->keepAlive(l.source);
                        pre->keepAlive(l.copy);
                        l.gpu = true;
                        continue;
                    } else {
                        static std::atomic<uint32_t> saidRb{0};
                        if (saidRb.fetch_add(1) < 8) render::notify("HM_YCBCR: p010_rb draw refused (" + pre->error() + "); falling back");
                        pre = nullptr;
                        break;
                    }
                }
            }
        }
        const CompiledKernel* yk = isP010 ? p010Kernel() : ycKernel();
        if (yk == nullptr) continue;
        if (dst.bytesPerRow() % (isP010 ? 16 : 4) != 0) {
            continue;
        }
        if (pre == nullptr) pre = queue_.commandBuffer();
        if (pre->paramsYc_ == nullptr) {
            std::string why;
            std::shared_ptr<Buffer> params = queue_.takeBuffer(4096, &why);
            if (params == nullptr || params->contents() == nullptr) {
                pre = nullptr;
                break;
            }
            pre->paramsYc_ = params;
        }
        // each dispatch its own 64 bytes of the parameters' page (64 a page: a frame has one or two)
        const uint64_t at = 64ull * pre->paramsYcUsed_;
        if (at + 64 > pre->paramsYc_->length()) continue;
        pre->paramsYcUsed_++;
        // the surface bound from the 64-byte line where its first plane starts (a storage buffer's start is 64-aligned);
        // the planes as word offsets from there
        const uint64_t base = std::min(yc.lumaOffset, yc.chromaOffset) & ~uint64_t(63);
        int32_t p[16] = {int32_t(src.width()), int32_t(src.height()), int32_t((yc.lumaOffset - base) / 4), int32_t(yc.lumaRow / 4),
                         int32_t((yc.chromaOffset - base) / 4), int32_t(yc.chromaRow / 4), int32_t(dst.bytesPerRow() / 4), yc.planes ? 1 : 0};
        if (!isP010) Texture::ycbcrCoefficients(yc.matrix, yc.full, p + 8);
        memcpy(static_cast<uint8_t*>(pre->paramsYc_->contents()) + at, p, sizeof p);
        const uint64_t dstOff = dst.gpuAddress() - dst.buffer()->gpuAddress();
        std::vector<Binding> b(3);
        b[0] = Binding{pre->paramsYc_.get(), at};
        b[1] = Binding{src.buffer().get(), base};
        b[2] = Binding{dst.buffer().get(), dstOff};
        const uint32_t local[3] = {isP010 ? 64u : 8u, isP010 ? 1u : 8u, 1u};
        const uint32_t groups[3] = {isP010 ? (((src.width() + 1) / 2 + 63) / 64) : (((src.width() + 3) / 4 + 7) / 8),
                                    isP010 ? ((src.height() + 1) / 2) : ((src.height() + 7) / 8), 1u};
        if (!pre->dispatch(yk->kernel, groups, local, b)) {
            static std::atomic<uint32_t> said{0};
            if (said.fetch_add(1) < 8) render::notify("HM_YCBCR: ycbcr_decode dispatch refused (" + pre->error() + "); converted on the processor");
            // (a buffer in error sends nothing: every surface of this one goes to the processor)
            pre = nullptr;
            break;
        }
        pre->keep(src.buffer());
        pre->keep(dst.buffer());
        pre->keepAlive(l.source);
        pre->keepAlive(l.copy);
        l.gpu = true;
    }
    if (pre != nullptr && pre->counts().dispatches == 0 && pre->counts().draws == 0) pre = nullptr;
    if (pre == nullptr) {
        for (YcLate& l : ycLate_) l.gpu = false;
    } else {
        gYc[1]++;
        std::vector<std::pair<std::shared_ptr<const Texture>, std::shared_ptr<Texture>>> verify;
        for (YcLate& l : ycLate_) {
            if (!l.gpu) continue;
            gYc[0]++;
            static std::atomic<uint32_t> verified{0};
            if (l.source->ycbcr().planes != 2 && verified.load() < ycbcrVerifyCount() && verified.fetch_add(1) < ycbcrVerifyCount())
                verify.emplace_back(l.source, l.copy);
        }
        CommandQueue* q = &queue_;
        pre->addCompletedHandler([q, verify](CommandBuffer& cb) {
            if (cb.status() == kCompleted) {
                // (redfin hmyc) HM_YCBCR_VERIFY=N (default 2): the first N GPU decodes against the processor's conversion
                // of the surface as it is now (a decoder that wrote it again since shows as a difference)
                for (const auto& [s, c] : verify) {
                    const Texture::Ycbcr& yc = s->ycbcr();
                    std::vector<uint8_t> want(uint64_t(s->width()) * s->height() * 4);
                    Texture& cc = *c;
                    const uint8_t* got = static_cast<const uint8_t*>(cc.contents());
                    const uint8_t* base = s->buffer() != nullptr ? static_cast<const uint8_t*>(s->buffer()->contents()) : nullptr;
                    if (got == nullptr || base == nullptr) continue;
                    Texture::ycbcrConvertRows(base + yc.lumaOffset, yc.lumaRow, base + yc.chromaOffset, yc.chromaRow, s->width(), s->height(),
                                              yc.matrix, yc.full, yc.planes != 0, want.data(), uint64_t(s->width()) * 4);
                    uint64_t bad = 0, worst = 0;
                    for (uint32_t y = 0; y < s->height(); y++) {
                        const uint8_t* g = got + uint64_t(y) * cc.bytesPerRow();
                        const uint8_t* w = want.data() + uint64_t(y) * s->width() * 4;
                        for (uint64_t i = 0; i < uint64_t(s->width()) * 4; i++) {
                            const uint64_t d = g[i] > w[i] ? g[i] - w[i] : w[i] - g[i];
                            if (d != 0) bad++;
                            if (d > worst) worst = d;
                        }
                    }
                    gYc[3]++;
                    if (bad != 0) gYc[4]++;
                    render::notify("HM_YCBCR_VERIFY: surface " + render::n(s->surface()) + " (" + render::n(s->width()) + "x" + render::n(s->height()) +
                                   (yc.planes ? " planes" : yc.matrix == 2 ? " BT.709" : " BT.601") + (yc.full ? " full" : " video") + "): " +
                                   std::to_string(bad) + " of " + std::to_string(uint64_t(s->width()) * s->height() * 4) +
                                   " bytes differ from the processor's conversion, worst " + std::to_string(worst) +
                                   (bad != 0 ? " (or the surface was written again since)" : ""));
                }
            } else {
                render::notify("HM_YCBCR: the decode buffer failed: " + cb.error());
            }
            q->giveBuffer(std::move(cb.paramsYc_));
        });
    }
    for (YcLate& l : ycLate_) {
        if (l.source == nullptr || l.copy == nullptr) continue;
        if (!l.gpu) {
            gYc[2]++;
            if (!l.source->ycbcrDecodeInto(*l.copy)) {
                gYc[7]++;
                continue;
            }
        } else if ((Texture::ycbcrSync() & 2) != 0) {
            // (redfin hm-ycsync) published by submit once the decode buffer is on the ring (ycbcrPublish)
            ycPublish_.push_back(l);
            continue;
        }
        l.source->ycbcrDone(l.copy, l.gen);
    }
    ycLate_.clear();
    {
        // (redfin hm-ycsync) every 600th decode buffer: how the copies came (new buffers from the kernel or recycled)
        static std::atomic<uint64_t> told{0};
        if (pre != nullptr && told.fetch_add(1) % 600 == 0) {
            uint64_t c[4];
            Texture::ycbcrCopyStats(c);
            render::notify("HM_YCBCR: " + std::to_string(gYc[0].load()) + " GPU decodes, " + std::to_string(gYc[6].load()) + " reused; copies " +
                           std::to_string(c[0]) + " made (" + std::to_string(c[1]) + " into empty slots), " + std::to_string(c[2]) +
                           " decoded in place (HM_YCBCR_SYNC=" + std::to_string(Texture::ycbcrSync()) + ")");
        }
    }
    gYc[5] += (queue_.gpu().transport().nowNs() - t0) / 1000;
    return pre;
}

void CommandBuffer::passSplits(uint64_t out[4]) {
    for (int i = 0; i < 4; i++) out[i] = gPassSplits[i].load(std::memory_order_relaxed);
}

bool CommandBuffer::passFlushLazy() {
    static const bool env = envSwitch("HM_PASS_FLUSH", "always");
    const int f = gPassLazyForce.load(std::memory_order_relaxed);
    return f < 0 ? env : f != 0;
}
bool CommandBuffer::passStatic() {
    static const bool env = envSwitch("HM_PASS_STATIC", "0");
    const int f = gPassStaticForce.load(std::memory_order_relaxed);
    return f < 0 ? env : f != 0;
}
bool CommandBuffer::passMerge() {
    static const bool env = envSwitch("HM_PASS_MERGE", "0");
    const int f = gPassMergeForce.load(std::memory_order_relaxed);
    return f < 0 ? env : f != 0;
}
void CommandBuffer::setDrawDirectForTesting(int on) { gDrawDirectForce = on; }   // (redfin hm-perf)
void CommandBuffer::setPassModesForTesting(int lazy, int carry, int merge) {
    gPassLazyForce = lazy;
    gPassStaticForce = carry;
    gPassMergeForce = merge;
}
int CommandBuffer::clearDceMode() {
    const int f = gClearDceForce.load(std::memory_order_relaxed);
    return f < 0 ? cachedEnv(gEnvClearDce, parseClearDce) : f;
}
void CommandBuffer::setClearDceForTesting(int mode) { gClearDceForce.store(mode, std::memory_order_relaxed); }

bool CommandBuffer::appendRawForTesting(const pm4::Stream& stream) {   // (ws-hm-int6)
    appendStream(stream_, stream);
    return true;
}

void CommandBuffer::noteFlushed(const RenderPass& pass) {
    for (const Range& r : dirty_) flushed_.push_back(r);
    dirty_.clear();
    uint64_t lo, hi;
    for (const Texture* t : {pass.color0, pass.depth, pass.stencil}) {
        if (memoryOf(t, &lo, &hi)) flushed_.push_back(Range{lo, hi, false});
    }
    for (const ColorAttachment& a : pass.more) {
        if (memoryOf(a.texture, &lo, &hi)) flushed_.push_back(Range{lo, hi, false});
    }
}

void CommandBuffer::flushDirty() {
    if (dirty_.empty()) return;
    std::string why;
    Piece table;
    if (!piece(render::kTableBytes, &table, &why)) {
        fail(std::string("no memory for a pass's tail: ") + why);
        return;
    }
    render::tableStart(table.contents());
    bool depth = false;
    for (const Range& r : dirty_) depth = depth || r.depth;
    pm4::Stream tail;
    render::encodeTail(tail, table.gpuAddress(), dirtyOptions_, depth);
    appendStream(stream_, tail);
    counts_.lazyTails++;
    noteFlushed(RenderPass{});
    carryOk_ = false;
}

bool CommandBuffer::barrier(bool full) {
    std::string why;
    Piece words;
    if (!piece(64, &words, &why)) {
        fail(std::string("no memory for a barrier: ") + why);
        return false;
    }
    memset(words.contents(), 0, 16);
    bool depth = false;
    for (const Range& r : dirty_) depth = depth || r.depth;
    const size_t before = stream_.size();
    render::encodeBarrier(stream_, words.gpuAddress(), full, full && depth);
    carryKeep(before);
    if (full) {
        counts_.barriers++;
        dirty_.clear();
    } else {
        counts_.invalidates++;
    }
    flushed_.clear();
    return true;
}

// (ws-hm-cull) HM_CULL: the open pass's draws a later cover hides become CP_NOPs (the rules: cullNote's comment). Covers
// from the last back; a culled cover hides nothing.
void CommandBuffer::cullResolve() {
    if (open_ == nullptr) return;
    std::vector<PassCullNote> v;
    v.swap(open_->cull);
    const uint32_t mlDead = open_->dceOk && open_->encoderEnded && !open_->goesOn
                                ? (render::memlessAttachments(open_->pass) & ~1u)
                                : 0;
    if ((!open_->cullOk && mlDead == 0) || open_->gmem || open_->dual) return;
    if (v.empty() && mlDead == 0) return;
    const int level = open_->cullOk ? open_->cullLevel : 0;
    if (level != 0) gCull[2].fetch_add(1, std::memory_order_relaxed);
    const bool dd = cullDdOn();
    // (ws-hm-int11) HM_DRAW_SKIP's draws rely on the program / fragment-texture loads of an earlier draw of the pass
    // (its loader). A culled draw's CP_LOAD_STATE6 loads stay queued (no draw consumes them), and the next draw's
    // HLSQ_INVALIDATE_CMD (programConfig, every draw) drops them: a relying draw then ran with the state of the last
    // draw that did draw -- another program's immediates (SpringBoard's dock platter with HM_DRAW_SKIP=prog,
    // HM_CULL=2). HM_SKIP_CULL: inv (default) -- where a loader is culled, the invalidates of the draws from it up to
    // each surviving draw relying on it are written 0, so its queued loads reach that draw (all the same program and
    // pass: nothing of another program is queued); pin -- a loader something relies on is never culled; off -- as
    // ws-hm-drawcpu (the defect, for comparison)
    const int fix = cachedEnv(gEnvSkipCull, parseSkipCull);   // (redfin hm-perf) HM_ENV_CACHE
    if (fix == 2) {
        for (const PassCullNote& q : v) {
            for (int32_t l : {q.progLoader, q.texLoader}) {
                if (l >= 0 && size_t(l) < v.size()) v[size_t(l)].victim = false;
            }
        }
    }
    for (size_t di = level != 0 ? v.size() : 0; di-- > 0;) {
        const PassCullNote& o = v[di];
        if (o.dead || !o.cover || (level == 1 && !o.full)) continue;
        for (size_t ei = di; ei-- > 0;) {
            PassCullNote& f = v[ei];
            if (f.dead || !f.victim || (f.writes & ~o.over) != 0 || f.r[0] >= f.r[2] || f.r[1] >= f.r[3]) continue;
            if (f.r[0] < o.c[0] || f.r[1] < o.c[1] || f.r[2] > o.c[2] || f.r[3] > o.c[3]) continue;
            // a surviving draw in between that may read what F drew and writes an attachment the cover leaves keeps F
            // (level 1: wherever it draws; 2-3: where its area meets F's)
            bool keep = false;
            for (size_t m = ei + 1; m < di && !keep; m++) {
                const PassCullNote& q = v[m];
                if (q.dead || !(q.fetch || (level < 3 && q.blends)) || (q.writes & ~o.over) == 0) continue;
                keep = level == 1 || (q.r[0] < f.r[2] && f.r[0] < q.r[2] && q.r[1] < f.r[3] && f.r[1] < q.r[3]);
            }
            if (keep) {
                gCull[5].fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            f.dead = true;
            for (uint32_t k = 0; k < f.nAt; k++) {
                const pm4::Header h = pm4::decode(stream_.words()[f.at[k]]);
                stream_.patch(f.at[k], pm4::type7(pm4::kNop, h.count));
            }
            const uint64_t px = uint64_t(f.r[2] - f.r[0]) * uint64_t(f.r[3] - f.r[1]);
            gCull[0].fetch_add(1, std::memory_order_relaxed);
            gCull[1].fetch_add(px, std::memory_order_relaxed);
            gCull[o.full ? 3 : 4].fetch_add(1, std::memory_order_relaxed);
            if (dd) {
                cullDd("dd: cull" + std::to_string(level) + ": " + f.name + " " + std::to_string(f.r[2] - f.r[0]) + "x" + std::to_string(f.r[3] - f.r[1]) + "@" +
                       std::to_string(f.r[0]) + "," + std::to_string(f.r[1]) + " under " + (o.full ? "full " : "part ") + o.name + " " +
                       std::to_string(o.c[2] - o.c[0]) + "x" + std::to_string(o.c[3] - o.c[1]) + "@" + std::to_string(o.c[0]) + "," + std::to_string(o.c[1]));
            }
        }
    }
    // (GPU-35) HM_CLEAR_DCE>=2: elide color0's initial LoadAction::kClear when an opaque full-target cover overwrites
    // color0 before any surviving draw reads or blends it.
    if (clearDceMode() >= 2 && open_->cullOk && open_->memlessClears[0].end > open_->memlessClears[0].start &&
        open_->memlessClears[0].end <= stream_.size()) {
        bool c0Overwritten = false;
        for (const PassCullNote& f : v) {
            if (f.dead) continue;
            if (f.blends || f.fetch || ((f.reads | f.readsFull) & 1u) != 0) break;
            if (f.cover && f.full && (f.over & 1u) != 0) {
                c0Overwritten = true;
                break;
            }
        }
        if (c0Overwritten) {
            const OpenPass::ClearSpan sp = open_->memlessClears[0];
            const std::vector<uint32_t>& sw = stream_.words();
            for (size_t wi = sp.start; wi < sp.end;) {
                const pm4::Header h = pm4::decode(sw[wi]);
                if (h.kind == pm4::Header::kBad) break;
                if (h.kind == pm4::Header::kCommand) stream_.patch(wi, pm4::type7(pm4::kNop, h.count));
                wi += 1 + h.count;
            }
            const Texture* c0 = open_->pass.color0;
            const uint64_t cpx = c0 != nullptr ? uint64_t(c0->width()) * uint64_t(c0->height()) : 0;
            counts_.clearsNoped++;
            gHoistDce[4].fetch_add(1, std::memory_order_relaxed);
            gHoistDce[5].fetch_add(cpx, std::memory_order_relaxed);
            if (dd) cullDd("dd: cleardce: nopped overwritten LoadAction::kClear on color0");
        }
    }
    // (GPU-33) HM_CLEAR_DCE: backward liveness over dead-at-close memoryless colour attachments (color1..N).
    // Shrinks unscissored attachment_clear / clip draws to the union of subsequent fbRead boxes, CP_NOPs unread
    // memoryless-only draws, and CP_NOPs unread initial LoadAction::kClear 2D blits on memoryless attachments.
    const auto [dceW, dceH] = render::windowOf(open_->pass);
    for (uint32_t att = 1; mlDead != 0 && att < kMaxColorOutputs; att++) {
        if (!((mlDead >> att) & 1)) continue;
        const uint8_t bit = uint8_t(1u << att);
        bool liveEmpty = true;
        int32_t lx0 = 0, ly0 = 0, lx1 = 0, ly1 = 0;
        for (size_t di = v.size(); di-- > 0;) {
            PassCullNote& f = v[di];
            if (f.dead) continue;
            if (f.writes == bit && f.victim && (f.readsFull & bit) == 0) {
                const int32_t ix0 = std::max(f.r[0], lx0), iy0 = std::max(f.r[1], ly0);
                const int32_t ix1 = std::min(f.r[2], lx1), iy1 = std::min(f.r[3], ly1);
                const uint64_t oldPx = (f.r[0] < f.r[2] && f.r[1] < f.r[3]) ? uint64_t(f.r[2] - f.r[0]) * uint64_t(f.r[3] - f.r[1]) : 0;
                if (liveEmpty || ix0 >= ix1 || iy0 >= iy1) {
                    f.dead = true;
                    for (uint32_t k = 0; k < f.nAt; k++) {
                        const pm4::Header h = pm4::decode(stream_.words()[f.at[k]]);
                        stream_.patch(f.at[k], pm4::type7(pm4::kNop, h.count));
                    }
                    counts_.clearsNoped++;
                    gHoistDce[4].fetch_add(1, std::memory_order_relaxed);
                    gHoistDce[5].fetch_add(oldPx, std::memory_order_relaxed);
                    if (dd) cullDd("dd: cleardce: nopped unread a" + std::to_string(att) + " draw " + f.name);
                    continue;
                }
                if (f.hasSc && f.scBr < stream_.size()) {
                    const uint32_t wTl = stream_.words()[f.scTl], wBr = stream_.words()[f.scBr];
                    const int32_t sx0 = int32_t(wTl & 0x7fffu), sy0 = int32_t((wTl >> 16) & 0x7fffu);
                    const int32_t sx1 = int32_t(wBr & 0x7fffu) + 1, sy1 = int32_t((wBr >> 16) & 0x7fffu) + 1;
                    const int32_t nx0 = std::max(sx0, ix0), ny0 = std::max(sy0, iy0);
                    const int32_t nx1 = std::min(sx1, ix1), ny1 = std::min(sy1, iy1);
                    if (nx0 < nx1 && ny0 < ny1) {
                        const uint64_t newPx = uint64_t(nx1 - nx0) * uint64_t(ny1 - ny0);
                        if (newPx < oldPx && (nx0 > sx0 || ny0 > sy0 || nx1 < sx1 || ny1 < sy1)) {
                            stream_.patch(f.scTl, a6xx::scissorXY(uint32_t(nx0), uint32_t(ny0)));
                            stream_.patch(f.scBr, a6xx::scissorXY(uint32_t(nx1 - 1), uint32_t(ny1 - 1)));
                            counts_.clearsShrunk++;
                            gHoistDce[3].fetch_add(1, std::memory_order_relaxed);
                            gHoistDce[5].fetch_add(oldPx - newPx, std::memory_order_relaxed);
                            if (dd) {
                                cullDd("dd: cleardce: shrunk a" + std::to_string(att) + " " + f.name + " " +
                                       std::to_string(f.r[2] - f.r[0]) + "x" + std::to_string(f.r[3] - f.r[1]) + " -> " +
                                       std::to_string(nx1 - nx0) + "x" + std::to_string(ny1 - ny0) + "@" +
                                       std::to_string(nx0) + "," + std::to_string(ny0));
                            }
                        }
                    }
                }
                if ((f.over & bit) != 0 && f.c[0] <= lx0 && f.c[1] <= ly0 && f.c[2] >= lx1 && f.c[3] >= ly1) {
                    liveEmpty = true;
                }
            } else {
                if ((f.over & bit) != 0 && !liveEmpty && f.c[0] <= lx0 && f.c[1] <= ly0 && f.c[2] >= lx1 && f.c[3] >= ly1) {
                    liveEmpty = true;
                }
                if ((f.readsFull & bit) != 0) {
                    lx0 = 0, ly0 = 0, lx1 = int32_t(dceW), ly1 = int32_t(dceH);
                    liveEmpty = false;
                } else if ((f.reads & bit) != 0 && f.r[0] < f.r[2] && f.r[1] < f.r[3]) {
                    if (liveEmpty) {
                        lx0 = f.r[0], ly0 = f.r[1], lx1 = f.r[2], ly1 = f.r[3];
                        liveEmpty = false;
                    } else {
                        lx0 = std::min(lx0, f.r[0]), ly0 = std::min(ly0, f.r[1]);
                        lx1 = std::max(lx1, f.r[2]), ly1 = std::max(ly1, f.r[3]);
                    }
                }
            }
        }
        const OpenPass::ClearSpan sp = open_->memlessClears[att];
        if (liveEmpty && sp.end > sp.start && sp.end <= stream_.size()) {
            const std::vector<uint32_t>& sw = stream_.words();
            for (size_t wi = sp.start; wi < sp.end;) {
                const pm4::Header h = pm4::decode(sw[wi]);
                if (h.kind == pm4::Header::kBad) break;
                if (h.kind == pm4::Header::kCommand) stream_.patch(wi, pm4::type7(pm4::kNop, h.count));
                wi += 1 + h.count;
            }
            const Texture* mt = open_->pass.more[att - 1].texture;
            const uint64_t cpx = mt != nullptr ? uint64_t(mt->width()) * uint64_t(mt->height()) : 0;
            counts_.clearsNoped++;
            gHoistDce[4].fetch_add(1, std::memory_order_relaxed);
            gHoistDce[5].fetch_add(cpx, std::memory_order_relaxed);
            if (dd) cullDd("dd: cleardce: nopped unread LoadAction::kClear on memoryless a" + std::to_string(att));
        }
    }
    if (fix == 1) {
        for (size_t di = 0; di < v.size(); di++) {
            const PassCullNote& q = v[di];
            if (q.dead) continue;
            for (int32_t l : {q.progLoader, q.texLoader}) {
                if (l < 0 || size_t(l) >= di || !v[size_t(l)].dead) continue;
                for (size_t m = size_t(l) + 1; m <= di; m++) {
                    if (v[m].hasInv && stream_.words()[v[m].inv] != 0) {
                        stream_.patch(v[m].inv, 0);
                        gSkipCullFixes.fetch_add(1, std::memory_order_relaxed);
                    }
                }
                if (dd) cullDd("dd: skipcull: " + q.name + " (draw " + std::to_string(di) + ") relies on culled draw " + std::to_string(l) + "'s " + (l == q.progLoader ? "program" : "texture") + " loads: invalidates " + std::to_string(l + 1) + ".." + std::to_string(di) + " zeroed");
            }
        }
    }
}

// (redfin memless) HM_MEMLESS_LOG: a line for each class of pass the first time one closes (its window, GMEM or sysmem,
// whether its encoder had ended or it was split, its draws as a class; each attachment's format, size, memoryless or
// not, compressed, load and store actions, written / read by the draws, loaded / stored by the tiles), and every 2000
// passes the classes seen most with their counts and draws
void CommandBuffer::encoderEnd() {
    if (open_ != nullptr) open_->encoderEnded = true;
}

void CommandBuffer::memlessLog(const OpenPass& p, uint32_t load, uint32_t store) {
    struct Stat { uint64_t passes = 0, draws = 0; };
    static std::mutex m;
    static std::map<std::string, Stat> seen;
    static uint64_t closes = 0;
    const auto [W, H] = render::windowOf(p.pass);
    const uint32_t ml = render::memlessAttachments(p.pass);
    if (ml == 0 && W * uint64_t(H) < 200000 && seen.size() > 64) return;   // (small passes of no memoryless attachment: a class at most 64)
    char b[160];
    std::snprintf(b, sizeof b, "%ux%u %s %s draws%s", W, H, p.gmem ? "gmem" : "sysmem", p.encoderEnded ? "end" : "split",
                  p.draws <= 1 ? "1" : p.draws < 16 ? "2-15" : p.draws < 64 ? "16-63" : "64+");
    std::string key = b;
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const render::Attachment a = render::attachmentOf(p.pass, i);
        if (a.texture == nullptr) continue;
        const Texture& t = *a.texture;
        std::snprintf(b, sizeof b, " | a%u %s %ux%u %s%s L%u S%u %s%s%s%s", i, t.info().name, t.width(), t.height(),
                      t.memoryless() ? "MEMORYLESS" : "mem", t.compressed() ? " ubwc" : "", unsigned(a.load), unsigned(a.store),
                      (p.written >> i) & 1 ? "w" : "-", (p.read >> i) & 1 ? "r" : "-", (load >> i) & 1 ? "l" : "-", (store >> i) & 1 ? "s" : "-");
        key += b;
    }
    if (p.pass.depth != nullptr) key += " | depth";
    std::lock_guard<std::mutex> g(m);
    auto [it, fresh] = seen.try_emplace(key);
    it->second.passes++;
    it->second.draws += p.draws;
    if (fresh && seen.size() <= 256) render::notify("memless: new class " + key);
    if (++closes % 2000 == 0) {
        std::vector<std::pair<uint64_t, const std::string*>> top;
        for (const auto& [k, s] : seen) top.emplace_back(s.passes, &k);
        std::sort(top.begin(), top.end(), [](const auto& x, const auto& y) { return x.first > y.first; });
        render::notify("memless: " + std::to_string(closes) + " passes closed, " + std::to_string(seen.size()) + " classes; the most seen:");
        for (size_t i = 0; i < top.size() && i < 12; i++) {
            const Stat& s = seen[*top[i].second];
            render::notify("memless:   " + std::to_string(s.passes) + "x (" + std::to_string(s.draws / std::max<uint64_t>(1, s.passes)) + " draws avg) " + *top[i].second);
        }
    }
}

void CommandBuffer::closePass(bool lazy) {
    if (open_ == nullptr) {
        if (!lazy) flushDirty();
        return;
    }
    cullResolve();   // (ws-hm-cull) HM_CULL
    lastClosed_ = open_->pass.color0;
    const uint32_t weight = gmemWeight(open_->draws, open_->fetches);
    if (open_->kind != 0) {
        queue_.noteDraws(open_->kind, open_->ordinal, weight);
    }
    if (open_->kind != 0 && open_->gmem) queue_.noteTouched(open_->kind, open_->ordinal, open_->written | open_->read | open_->clears | open_->missed);
    if (open_->memlessKey != 0) {   // (redfin memless)
        queue_.noteMemlessTouched(open_->memlessKey, (open_->written | open_->read) & render::memlessAttachments(open_->pass));
    }
    if (open_->dual) {
        // recorded both ways: tiles for a pass of enough draws (gmemWeight), else the sysmem words, head and all
        if (weight >= gmemMinDraws_) {
            appendStream(stream_, open_->headGmem);
        } else {
            appendStream(stream_, open_->sysStream);
            open_->gmem = false;
            if ((profile_ || tuning_) && !profiled_.empty()) {
                profiled_.back().sysmemWhy = std::to_string(open_->draws) + " draws" +
                                             (open_->fetches ? " (" + std::to_string(open_->fetches) + " fetching, weighing " + std::to_string(weight) + ")" : "") +
                                             ", fewer than metal_gmem_draws=" + std::to_string(gmemMinDraws_);
            }
        }
        open_->dual = false;
    }
    uint32_t logLoad = 0, logStore = 0;   // (redfin memless) HM_MEMLESS_LOG: what the tiles loaded and stored
    if (open_->gmem && open_->bodies.size() != 0) {
        Piece ib;
        std::string why;
        const std::vector<uint32_t>& w = open_->bodies.words();
        if (!piece(4 * w.size(), &ib, &why)) {
            // (the draws were encoded for tiles: they cannot run in sysmem instead)
            open_.reset();
            fail(std::string("no memory for a GMEM pass's draws: ") + why);
            return;
        }
        std::memcpy(ib.contents(), w.data(), 4 * w.size());
        // The tiles over the render area alone, and of the attachments only those the draws touch: one they neither
        // write nor read keeps its memory as it is. A touched one is loaded unless its load action is DontCare and the
        // area's granules stay above its last row (below it the store would put back what it never loaded into the
        // rows of the next layer or level; CoreAnimation's second screen, DontCare, is 2436 rows, a multiple of 4).
        render::GmemPlan plan = open_->plan;
        const auto [W, H] = render::windowOf(open_->pass);
        // (a Clear in the tiles clears what they cover: a pass that clears so is tiled over the whole window, as the
        // fill it stands in for covers it -- over the draws' area alone the rest kept its old pixels, probe "a Clear in
        // the tiles": 1224468 of them)
        const uint32_t touched = (gmemOff_ & kGmemEveryAttachment) ? ~0u : (open_->written | open_->read | open_->clears);
        const bool shared = !(gmemOff_ & kGmemNoShare) && render::gmemShare(&plan, touched);
        if (open_->area[0] <= open_->area[2] && open_->area[1] <= open_->area[3] && !(gmemOff_ & kGmemWholeArea) && open_->clears == 0) {
            render::gmemTiles(&plan, open_->area);
        } else if (shared) {
            const uint32_t whole[4] = {0, 0, W - 1, H - 1};
            render::gmemTiles(&plan, whole);
        }
        // (past the right edge the granules land in the row's own padding, which gmemPlan saw the pitch hold; only the
        // rows past the bottom may be another layer's or level's)
        (void)W;
        const bool inside = render::alignUp(plan.area[3] + 1, a6xx::chip().gmemAlignH) <= H;
        uint32_t load = 0, store = 0;
        // (redfin memless) HM_MEMLESS: a memoryless attachment lives in the tiles alone. Not loaded when the pass is its
        // encoder's start (its load action DontCare or Clear, as Metal requires of one; the plug-in makes the later
        // draws' Loads), not stored once its encoder has ended. A pass split inside an encoder (a draw the tiles cannot
        // replay, a copy between draws) stores it whatever its store action, and the part after loads it back.
        const uint32_t memless = render::memlessMode() != 0 ? render::memlessAttachments(open_->pass) : 0;
        for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
            const Texture* t = i == 0 ? open_->pass.color0 : open_->pass.more[i - 1].texture;
            const bool every = (gmemOff_ & kGmemEveryAttachment) != 0;
            const bool cleared = (open_->clears >> i) & 1;   // (cleared in the tiles: stored though no draw wrote it)
            if (t == nullptr || (!every && !cleared && (((open_->written | open_->read) >> i) & 1) == 0)) continue;
            if ((plan.skip >> i) & 1) continue;   // (redfin memless: no bin)
            const LoadAction la = i == 0 ? open_->pass.load : open_->pass.more[i - 1].load;
            const StoreAction sa = i == 0 ? open_->pass.store : open_->pass.more[i - 1].store;
            if ((memless >> i) & 1) {
                const bool undefined = la != LoadAction::kLoad ||
                                       std::find(memlessUndefined_.begin(), memlessUndefined_.end(), t) != memlessUndefined_.end();
                if (!cleared && !undefined) load |= 1u << i;
                if (!open_->encoderEnded && (cleared || ((open_->written >> i) & 1))) store |= 1u << i;
                continue;
            }
            if (!cleared && (every || !(la == LoadAction::kDontCare && inside))) load |= 1u << i;
            if ((every || cleared || ((open_->written >> i) & 1)) && (sa != StoreAction::kDontCare || open_->goesOn)) store |= 1u << i;
        }
        // (upstream 6d7ddb062) hardware binning grid starts at (0,0); partial-screen tiled passes must not use visibility streams
        logLoad = load, logStore = store;
        if (open_->pass.depth != nullptr && (open_->pass.depthStore == StoreAction::kStore || open_->goesOn)) store |= 1u << 8;
        if (open_->pass.stencil != nullptr && (open_->pass.stencilStore == StoreAction::kStore || open_->goesOn)) store |= 1u << 9;
        uint64_t vsc = 0;
        if ((open_->options.gmemBinning || gmemBinning_) && queue_.binningOk() && plan.x0 == 0 && plan.y0 == 0) {
            std::shared_ptr<Buffer> v = queue_.vscBuffer(&why);
            if (v == nullptr) {
                open_.reset();
                fail(std::string("no memory for the visibility streams: ") + why);
                return;
            }
            use(*v, true);
            keep(v);
            vsc = v->gpuAddress();
        }
        std::vector<std::pair<uint64_t, uint32_t>> bodies;
        for (const auto& [first, words] : pm4::ibRuns(w)) bodies.emplace_back(ib.gpuAddress() + 4ull * first, words);
        pm4::Stream tiles;
        render::encodeGmem(tiles, open_->pass, plan, bodies, open_->table, open_->options, load, store, open_->read != 0,
                           open_->clears, open_->clearWords, vsc, open_->lrz.base != 0 ? &open_->lrz : nullptr);
        appendStream(stream_, tiles);
        counts_.gmemPasses++;
        {   // (ws-hm-int6)
            bool ubwc = open_->pass.color0 != nullptr && open_->pass.color0->compressed();
            for (const ColorAttachment& a : open_->pass.more) ubwc = ubwc || (a.texture != nullptr && a.texture->compressed());
            if (ubwc) counts_.ubwcGmemPasses++;
        }
        if (vsc != 0) counts_.binnedPasses++;
        counts_.tiles += plan.tiles();
        perfTiles_ = plan.tiles();   // (ws-hm-perf) HM_PERF=2's bins
        if ((profile_ || tuning_) && !profiled_.empty()) {
            profiled_.back().tiles = plan.tiles();
            uint8_t attached = 0;
            for (uint32_t i = 0; i < kMaxColorOutputs; i++) attached |= (i == 0 ? open_->pass.color0 : open_->pass.more[i - 1].texture) != nullptr ? 1u << i : 0u;
            profiled_.back().attached = attached;
            profiled_.back().touched = uint8_t(open_->written | open_->read);
            // (redfin hmv2, HM_PROF) the tiles' loads and stores over the plan's area, per attachment loaded or stored
            const uint64_t areaPx = uint64_t(plan.area[2] - plan.area[0] + 1) * (plan.area[3] - plan.area[1] + 1);
            for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
                const Texture* t = i == 0 ? open_->pass.color0 : open_->pass.more[i - 1].texture;
                if (t == nullptr) continue;
                const uint64_t b = areaPx * t->info().bytesPerPixel;
                if ((load >> i) & 1) profiled_.back().loadBytes += b;
                if ((store >> i) & 1) profiled_.back().storeBytes += b;
            }
        }
    }
    if (render::memlessLogOn()) memlessLog(*open_, logLoad, logStore);   // (redfin memless)
    if (render::memlessMode() != 0) {
        // (redfin memless) what a memoryless attachment holds after this pass: dead once its encoder has ended; after a
        // split inside it, as undefined as before when nothing drew or cleared it (the next part loads nothing then)
        const uint32_t ml = render::memlessAttachments(open_->pass);
        for (uint32_t i = 0; ml != 0 && i < kMaxColorOutputs; i++) {
            if (!((ml >> i) & 1)) continue;
            const render::Attachment a = render::attachmentOf(open_->pass, i);
            auto at = std::find(memlessUndefined_.begin(), memlessUndefined_.end(), a.texture);
            const bool was = a.load != LoadAction::kLoad || at != memlessUndefined_.end();
            const bool wrote = ((open_->written >> i) & 1) || a.load == LoadAction::kClear;
            const bool keep = !open_->encoderEnded && was && !wrote;
            if (keep && at == memlessUndefined_.end()) memlessUndefined_.push_back(a.texture);
            if (!keep && at != memlessUndefined_.end()) memlessUndefined_.erase(at);
        }
    }
    // (ws-hm-perf2) HM_PASS_FLUSH=lazy: a sysmem pass a draw pass follows ends with its colour (and depth) left in the
    // CCU, as turnip ends one (tu6_sysmem_render_end: no flush; the barrier before whatever reads it does that). The next
    // pass draws through the same CCU; a read of this memory gets CommandBuffer::barrier first, and anything else
    // (a copy, a blit, a dispatch, a clear, the end of the buffer) the full tail first (closePass(false), flushDirty).
    // A profiled pass keeps its WFI, so that its end stamp is still its end.
    const bool skipTail = lazy && passFlushLazy() && !open_->gmem;
    if (skipTail) {
        if ((profile_ || tuning_) && !profiled_.empty()) stream_.waitForIdle();
        uint64_t lo, hi;
        for (const Texture* t : {open_->pass.color0}) {
            if (memoryOf(t, &lo, &hi)) dirty_.push_back(Range{lo, hi, false});
        }
        for (const ColorAttachment& a : open_->pass.more) {
            if (memoryOf(a.texture, &lo, &hi)) dirty_.push_back(Range{lo, hi, false});
        }
        for (const Texture* t : {open_->pass.depth, open_->pass.stencil}) {
            if (memoryOf(t, &lo, &hi)) dirty_.push_back(Range{lo, hi, true});
        }
        dirtyOptions_ = open_->options;
        counts_.tailsSkipped++;
    } else {
        bool depth = open_->pass.depth != nullptr;
        for (const Range& r : dirty_) depth = depth || r.depth;
        pm4::Stream tail;
        render::encodeTail(tail, open_->table, open_->options, depth);
        appendStream(stream_, tail);
        noteFlushed(open_->pass);
    }
    if ((profile_ || tuning_) && open_->tracePass < profiled_.size()) {
        stamp(uint32_t(2 * open_->tracePass + 1));
    }
    // (ws-hm-perf2) HM_PASS_STATIC: the next draw pass may go on from this one's registers (a sysmem pass's: a GMEM one
    // put the CCU in its own shape and back, and its tiles wrote registers past the shadow)
    carryOk_ = !open_->gmem;
    if (carryOk_) {
        carryRegs_ = std::move(open_->regs);
        carryEnd_ = stream_.size();
    }
    if (hangDumpOn()) {   // (redfin hmv6) HM_HANG_DUMP: the pass's end, GMEM or sysmem, its draws
        const Texture* t = open_->pass.color0;
        mark(Mark{uint32_t(stream_.words().size()), kMarkPassEnd, uint8_t(open_->gmem ? 1 : 0), t != nullptr ? t->width() : 0,
                  t != nullptr ? t->height() : 0, t != nullptr ? uint32_t(t->format()) : 0, open_->draws, 0, 0, t, nullptr});
    }
    perfClose();   // (ws-hm-perf) HM_PERF: the pass's HM_PASS, and the stamps that waited for its tiles
    retirePass();
}

std::unique_ptr<CommandBuffer::OpenPass> CommandBuffer::takePass() {
    if (sparePass_ != nullptr) return std::move(sparePass_);
    return std::make_unique<OpenPass>();
}

void CommandBuffer::retirePass() {
    if (open_ == nullptr) return;
    if (sparePass_ == nullptr) {
        std::unique_ptr<OpenPass> p = std::move(open_);
        p->pass = RenderPass{};
        p->options = render::Options{};
        p->table = 0;
        p->regs.unmark();
        p->regs.clear();
        p->staticKey.clear();
        p->gmem = false;
        p->plan = render::GmemPlan{};
        p->lrz = render::LrzState{};
        p->bodies.clear();
        p->bodyRegs.unmark();
        p->bodyRegs.clear();
        p->area[0] = p->area[1] = ~0u;
        p->area[2] = p->area[3] = 0;
        p->written = p->read = 0;
        p->goesOn = false;
        p->encoderEnded = false;
        p->memlessKey = 0;
        p->dual = false;
        p->sysStream.clear();
        p->headGmem.clear();
        p->clears = 0;
        memset(p->clearWords, 0, sizeof p->clearWords);
        p->perfEnc = 0xffff;
        p->kind = 0;
        p->ordinal = p->draws = p->fetches = p->missed = 0;
        p->df.armed = false;
        p->df.start = p->df.end = 0;
        p->df.staticKey.clear();
        p->df.cache = render::DrawCache{};
        p->df.groups = render::GroupKeys{};
        p->df.lastFetched = false;
        p->df.key.clear();
        p->groups = render::GroupKeys{};
        p->cache = render::DrawCache{};
        p->lastFetched = false;
        p->fetchDirtyFull = true;
        p->fetchDirtyCount = 0;
        p->dfWrites = 0;
        p->dfVictim = false;
        p->dfPx = 0;
        p->cullLevel = 0;
        p->cullOk = false;
        p->dceOk = false;
        p->cull.clear();
        for (auto& mc : p->memlessClears) mc = {};
        p->tracePass = 0xffffffffu;
        sparePass_ = std::move(p);
    } else {
        open_.reset();
    }
}

bool CommandBuffer::clear(const RenderPass& passGiven, const render::Options& options) {
    if (status_ > kEnqueued) {
        return fail("clear after commit");
    }
    closeCompute();
    closePass();
    std::string why;
    RenderPass xrPass;
    const RenderPass* passIn = &passGiven;
    if (!xrRedirect(passGiven, &xrPass, &passIn, &why)) return refuseWork(why);
    const RenderPass& pass = *passIn;
    if (pass.load == LoadAction::kClear && pass.color0 != nullptr && pass.color0->compressed()) {
        pass.color0->clearUbwcZero();
        if (ubwcRules().log) pass.color0->ubwcFirstUse();   // (ws-hm-ubwc2)
    }
    for (const ColorAttachment& a : pass.more) {
        if (a.load == LoadAction::kClear && a.texture != nullptr && a.texture->compressed()) a.texture->clearUbwcZero();
    }
    if (hangDumpOn() && pass.color0 != nullptr) {   // (redfin hmv6) HM_HANG_DUMP
        mark(Mark{uint32_t(stream_.words().size()), kMarkClear, 0, pass.color0->width(), pass.color0->height(), uint32_t(pass.color0->format()), 0, 0, 0,
                  pass.color0, nullptr});
    }
    Piece table;
    if (!piece(render::kTableBytes, &table, &why)) {
        return fail(std::string("no memory for the pass's table: ") + why);
    }
    pm4::Stream added;
    if (!render::encodeClear(added, pass, table.gpuAddress(), table.contents(), &why, options)) {
        return refuseWork(why);
    }
    counts_.clears++;
    {
        const Texture* first = pass.color0 != nullptr ? pass.color0 : pass.depth;
        stampStart(kPassClear, first ? first->width() : 0, first ? first->height() : 0);
    }
    appendStream(stream_, added);
    stampEnd();
    useAttachments(pass);
    return true;
}

}  // namespace hakios::metal
