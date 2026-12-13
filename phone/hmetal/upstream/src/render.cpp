// The render path (render.hpp): ONE draw of a Program into ONE colour target in SYSMEM mode, as compute.cpp encodes a
// dispatch -- the refusals first, by name, then the table, then the stream group by group under render::Options'
// switches. The register sequence is turnip's sysmem pass and r3d path with fd6 as the second witness (render.hpp's
// file comment names the functions); every value here cites the line it was read at. Nothing of this has run on the
// phone: the fake GPU (fake_gpu.cpp) holds the stream together, hakios-metal-probe stage 9 is what measures it.
//
// SPDX-License-Identifier: MIT
#include "hakios-metal/render.hpp"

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

namespace render {

namespace {

using namespace a6xx;

std::string n(uint64_t v) { return std::to_string(v); }

// what the RB, SP_FS_MRT and the 2D engine's destination are given: the colour column of fd6_format_table.c, which
// differs from the TP's FMT for RGB10A2 (10_10_10_2_UNORM_DEST)
a6xx_format colorFmt(const FormatInfo& f) { return f.rbFmt != FMT6_NONE ? f.rbFmt : f.fmt6; }

bool refuse(std::string* why, const std::string& text) {
    if (why != nullptr) *why = text;
    return false;
}

const char* stageName(const Stage& s) { return s.k.name != nullptr ? s.k.name : s.kind == kStageVertex ? "the vertex stage" : "the fragment stage"; }

void reg(pm4::Stream& st, uint32_t r, uint32_t v) { st.registers(r, &v, 1); }

void reg64(pm4::Stream& st, uint32_t r, uint64_t a) {
    uint32_t v[2] = {uint32_t(a), uint32_t(a >> 32)};
    st.registers(r, v, 2);
}

// consecutive registers from R on, one type-4 (turnip's pkt4 of several)
void regs(pm4::Stream& st, uint32_t r, std::initializer_list<uint32_t> values) {
    uint32_t v[16];
    uint32_t count = 0;
    for (uint32_t x : values) v[count++] = x;
    st.registers(r, v, count);
}

// a type-7 packet of one word
void command1(pm4::Stream& st, uint32_t opcode, uint32_t word) { st.packet(opcode, &word, 1); }

void event(pm4::Stream& st, vgt_event_type e) {
    uint32_t w = eventWrite0(e, false);
    st.packet(CP_EVENT_WRITE, &w, 1);
}

// the 4-word event: VALUE written to ADDRESS when it has completed. turnip's form (tu_emit_raw_event_write,
// tu_cmd_buffer.cc:48-70) has no TIMESTAMP bit; with it the GPU writes a timestamp instead and the wait below never
// ends (28 October, every compute dispatch). The bit is here for the fake GPU's test of that alone.
void eventTimestamp(pm4::Stream& st, vgt_event_type e, uint64_t address, uint32_t value, bool timestampBit) {
    uint32_t w[4] = {eventWrite0(e, timestampBit), uint32_t(address), uint32_t(address >> 32), value};
    st.packet(CP_EVENT_WRITE, w, 4);
}

void waitForWord(pm4::Stream& st, uint64_t address, uint32_t value) {
    uint32_t w[6] = {waitRegMem0(WRITE_EQ, POLL_MEMORY), uint32_t(address), uint32_t(address >> 32), value, ~0u, kDelayLoopCycles};
    st.packet(CP_WAIT_REG_MEM, w, 6);
}

void waitForWordNot(pm4::Stream& st, uint64_t address, uint32_t value) {
    uint32_t w[6] = {waitRegMem0(WRITE_NE, POLL_MEMORY), uint32_t(address), uint32_t(address >> 32), value, ~0u, kDelayLoopCycles};
    st.packet(CP_WAIT_REG_MEM, w, 6);
}

void waitForWordAtLeast(pm4::Stream& st, uint64_t address, uint32_t value) {
    uint32_t w[4] = {0, uint32_t(address), uint32_t(address >> 32), value};
    st.packet(CP_WAIT_MEM_GTE, w, 4);
}

// CP_LOAD_STATE6_GEOM for the vertex stage's loads, _FRAG for the fragment stage's (tu6_stage2opcode, tu_shader.cc:1349;
// fd6_stage2opcode, fd6_emit.h:331-334): the program from GPU memory (ST6_SHADER, 128-byte units) or constants in
// the packet (ST6_CONSTANTS, vec4 units, the two address words zero as Mesa writes them)
uint32_t loadOpcode(const Stage& s) { return s.kind == kStageVertex ? uint32_t(CP_LOAD_STATE6_GEOM) : uint32_t(CP_LOAD_STATE6_FRAG); }
a6xx_state_block shaderBlock(const Stage& s) { return s.kind == kStageVertex ? SB6_VS_SHADER : SB6_FS_SHADER; }

void loadIndirect(pm4::Stream& st, const Stage& s, a6xx_state_type type, uint32_t dstOff, uint32_t units, uint64_t from) {
    uint32_t w[3] = {loadState6_0(dstOff, type, SS6_INDIRECT, shaderBlock(s), units), CP_LOAD_STATE6_1_EXT_SRC_ADDR(uint32_t(from)),
                     CP_LOAD_STATE6_2_EXT_SRC_ADDR_HI(uint32_t(from >> 32))};
    st.packet(loadOpcode(s), w, 3);
}

void loadDirect(pm4::Stream& st, const Stage& s, a6xx_state_type type, uint32_t dstOff, uint32_t units, const uint32_t* data, uint32_t dwords) {
    std::vector<uint32_t> w;
    w.reserve(3 + dwords);
    w.push_back(loadState6_0(dstOff, type, SS6_DIRECT, shaderBlock(s), units));
    w.push_back(0);
    w.push_back(0);
    w.insert(w.end(), data, data + dwords);
    st.packet(loadOpcode(s), w.data(), uint32_t(w.size()));
}

// The colour target as RB_MRT[0], SP_FS_MRT_REG[0] and the sRGB registers name it, off the Texture's own fields: the
// format's .rb column is its .tex one for every served format (fd6_format_table.c's VTC rows: RGBA8 :163, BGRA8 :174,
// R32Uint :132, R32Float :136, RGBA16F :249, RGBA32F :284, so FormatInfo::fmt6 and swap are the colour ones too), the
// pitch is the layout's (texturePitch), the layer size the buffer's length (layerBytes2d, 4096-aligned, fdl6_view_init's
// layer_size at fd6_view.c:192), the base the buffer's address (64-aligned by the layout), BASE_GMEM 0 in sysmem
// (r3d_dst, tu_clear_blit.cc:1400). COLOR_UINT/SINT for the pure-integer formats (fd6_view.c:415-418). (texture.hpp
// declares no method for this; texture_test holds the same fields through the same encoders to the 64x64 literals.)
struct MrtWords {
    uint32_t bufInfo, pitch, arrayPitch, baseLo, baseHi, baseGmem, spFsMrtReg;
    bool srgb;
    uint32_t flagLo = 0, flagHi = 0, flagPitch = 0;   // a compressed target's flag buffer (RB_MRT_FLAG_BUFFER), 0 for a linear one
};

// the format RB_MRT_BUF_INFO names (GRAS_LRZ_MRT_BUF_INFO_0 repeats attachment 0's)
a6xx_format mrtFormatOf(uint32_t bufInfo) {
    return a6xx_format((bufInfo & A6XX_RB_MRT_BUF_INFO_COLOR_FORMAT__MASK) >> A6XX_RB_MRT_BUF_INFO_COLOR_FORMAT__SHIFT);
}

// (at mip level LEVEL: its address and its pitch -- fdl6_view_init's base_miplevel, the RB told the level alone)
MrtWords mrtWords(const Texture& t, uint32_t level, uint32_t slice = 0) {
    const FormatInfo& f = t.info();
    const TextureLevel L = t.level(level);
    MrtWords m{};
    // (a layer, a face or a depth plane: the slices are one 2D layout each, sliceBytes apart -- fd6_layout.c's layer_size)
    const uint64_t base = t.levelAddress(level) + (slice != 0 ? uint64_t(slice) * t.sliceBytes() : 0);
    // (redfin ws-hm-ubwc) a compressed target's swap is WZYX, as fd6_color_swap gives it for every tiled layout ("CCU
    // ignores swap and always uses WZYX when tiled", fd6_format_table.c): the order the TP's WZYX descriptor
    // (ubwcDescriptor), the 2D engine's UBWC source and destination, and the fill all take the layout in
    m.bufInfo = rbMrtBufInfo(colorFmt(f), t.compressed() ? TILE6_3 : TILE6_LINEAR, t.compressed() ? WZYX : f.swap);
    if (t.compressed()) {
        // its flag buffer, as tu6_emit_mrt / fd6 emit_mrt write it (fd6_view.c's FLAG_BUFFER_PITCH: the pitch, the layer
        // size over 4); RB_RENDER_CNTL.FLAG_MRTS turns its use on
        m.flagLo = uint32_t(t.flagAddress());
        m.flagHi = uint32_t(t.flagAddress() >> 32);
        m.flagPitch = A6XX_RB_MRT_FLAG_BUFFER_PITCH_PITCH(t.flagPitch()) | A6XX_RB_MRT_FLAG_BUFFER_PITCH_ARRAY_PITCH(t.flagLayerSize() >> 2);
    }
    m.pitch = rbMrtPitch(uint32_t(L.pitch));
    m.arrayPitch = rbMrtArrayPitch(uint32_t(t.buffer()->length()));
    m.baseLo = uint32_t(base);
    m.baseHi = uint32_t(base >> 32);
    m.baseGmem = 0;
    m.spFsMrtReg = spFsMrtReg(colorFmt(f), f.element == kElemInt, f.element == kElemUint);
    m.srgb = f.srgb;
    return m;
}

// what both stages share with a compute Kernel, refused as compute.cpp refuses it, plus what the first draw does not
// serve in either stage (render.hpp's list)
bool checkStage(const Stage& s, std::string* why, uint8_t rotation = 0) {
    const Kernel& k = s.k;
    auto name = [&s]() { return std::string(stageName(s)); };   // (built only for a refusal: a string a draw is an allocation a draw)
    if (k.instrlen == 0 || uint64_t(k.numWords) * 4 < uint64_t(k.instrlen) * 128) {
        return refuse(why, name() + ": " + n(k.numWords) + " words do not hold its instrlen of " + n(k.instrlen) + " units");
    }
    if (k.numSamp > 31) {
        return refuse(why, name() + ": numSamp " + n(k.numSamp) + " does not fit SP_xS_CONFIG.NSAMP's 5 bits (31 at most)");
    }
    // A `constant` buffer is a range ir3 pushes or an ldc through a UBO descriptor (uboDescriptors); a `device` one an
    // SSBO and a writable texture an image, both through the 3D pipeline's IBO table (gfxIbos, DSP-12).
    constexpr uint32_t kMaxGfxIbosCheck = (kTableFsAt - kTableVsAt) / 64;
    if (k.numIbos < k.numSsbos || k.numIbos > kMaxGfxIbosCheck) {
        return refuse(why, name() + " has " + n(k.numIbos) + " IBO slots for " + n(k.numSsbos) + " device buffer(s): 3D IBO table holds " + n(kMaxGfxIbosCheck));
    }
    if (k.numUbos > kMaxHwUbos) {
        return refuse(why, name() + " indexes " + n(k.numUbos) + " constant buffers: Adreno's UBO descriptor table holds " + n(kMaxHwUbos));
    }
    if (k.numTextureSlots > kMaxTextureSlots || (k.samplerMask >> kMaxTextureSlots) != 0) {
        return refuse(why, name() + " names texture or sampler indices past " + n(kMaxTextureSlots - 1) + ": the tables hold " + n(kMaxTextureSlots));
    }
    for (uint32_t i = k.numTextureSlots; i < kMaxTextureSlots; i++) {
        if (k.textures[i].kind == kTexSampled) {
            return refuse(why, name() + " samples texture " + n(i) + " past its numTextureSlots of " + n(k.numTextureSlots) + ": the stage's tables disagree");
        }
    }
    if (k.driverParamsOffsetVec4 >= 0 && s.kind != kStageVertex && !(s.kind == kStageFragment && rotation != 0)) {
        // an FS's driver params (subgroup size, the fragment density words) are not worked out here (except DSP-15 frag_size)
        return refuse(why, name() + " reads driver params at vec4 " + n(uint32_t(k.driverParamsOffsetVec4)) + ": only a vertex stage's are served");
    }
    const uint32_t dpUnits = (s.kind == kStageFragment && rotation != 0) ? 3u : 1u;
    if (k.driverParamsOffsetVec4 >= 0 && uint32_t(k.driverParamsOffsetVec4) + dpUnits > k.constlen) {
        return refuse(why, name() + ": its driver params at vec4 " + n(uint32_t(k.driverParamsOffsetVec4)) + " run past its constlen of " + n(k.constlen));
    }
    if (k.constantDataSize != 0 && (k.constantDataUbo == 0 || uint64_t(k.constantDataOffset) + k.constantDataSize > 4ull * k.numWords)) {
        return refuse(why, name() + " carries " + n(k.constantDataSize) + " bytes of constant data that no UBO of ir3's reads, or outside its words");
    }
    uint32_t immUnits = (k.numImmediates + 3) / 4;
    if (immUnits != 0 && k.immediatesOffsetVec4 + immUnits > k.constlen) {
        return refuse(why, name() + ": " + n(immUnits) + " vec4 of constants at " + n(k.immediatesOffsetVec4) + " run past its constlen of " + n(k.constlen));
    }
    return true;
}

// A pushed constant range of a stage as the GPU reads it: DST_OFF, units and the address in the bound buffer -- or, when
// that address is not a multiple of 16, the words themselves. CP_LOAD_STATE6 reads an indirect source from the address
// rounded down to 16 bytes (probe 9o4: bound at 4, 8 or 120 the consts held the 4, 8 or 8 bytes before the colour;
// at 16 the colour), while Metal binds a constant buffer at any multiple of 4 and CoreAnimation binds its uniforms at
// multiples of 8. Such a range is loaded direct from the bytes as they are when the draw is encoded: a snapshot, which
// is what -setFragmentBytes: gives anyway, and what a caller that writes its uniforms before encoding cannot tell apart.
struct PushedRange {
    uint32_t offsetVec4 = 0, units = 0;
    uint64_t from = 0;
    std::vector<uint32_t> words;   // non-empty: heap fallback for >16 direct dwords
    uint32_t inlineWords[16]{};    // (GPU-34) zero-alloc inline storage for <=16 direct dwords
    uint32_t inlineCount = 0;
    bool allZero = false;          // (GPU-34) zero-alloc direct zeros (zero-unbound UBO)
    // FROM not a multiple of 16: copied by the command processor to the draw's table at COPY_AT first and loaded from
    // there (placeCopies), or, past the table's room, read by this processor into WORDS. The buffers are write-combined
    // for this processor, and its reads of them go to memory one by one: CoreAnimation binds its uniforms at multiples
    // of 8, and copying them so took 50-160 us a draw on the phone, most of a draw's encoding
    bool copy = false;
    uint32_t copyAt = 0;
    const Buffer* buffer = nullptr;
    uint64_t bufferOffset = 0;
    // (redfin hmv2, HM_CB_PAD) a binding shorter than the range: only its first PAD_DWORDS are copied (by the command
    // processor into the table's slot, or by this processor into WORDS), the rest of the range zeros
    bool padded = false;
    uint32_t padDwords = 0;
};

// HM_CB_PAD: 1 (default) a constant buffer bound shorter than the range the stage pushes, past the pages mapped behind
// it, is padded with zeros (Apple's GPUs read only what the shader's loads reach; ir3 pushes whole groups of 64 bytes);
// 2 also one whose range runs past the bound length but not past the pages (loaded as is before: the bytes after the
// binding, whatever they are); 0 the refusal as before
int cbPad() {
    static const int mode = [] { const char* e = getenv("HM_CB_PAD"); return e == nullptr || e[0] == 0 ? 1 : atoi(e); }();
    return mode;
}
bool cbPadOn() { return cbPad() != 0; }
// (redfin GPU-14) HM_ZERO_UNBOUND (default 0 in core): tolerate unbound non-vertex constant/device buffer slots
// (e.g. SceneKit commonprofile_vert optional lights/fog buffer 1) by pushing zeros or emitting a null descriptor.
bool zeroUnboundOn() {
    const char* e = getenv("HM_ZERO_UNBOUND");
    return e != nullptr && e[0] != 0 && atoi(e) != 0;
}

// what a padding is told once per program, stage and buffer (render::setNotice; stderr without one)
void (*gNotice)(const char*) = nullptr;
std::mutex gPadSeenLock;
std::set<std::tuple<const void*, uint32_t, uint32_t>> gPadSeen;
template <typename Fn>
void noticeOnce(const void* key, uint32_t stage, uint32_t block, Fn&& makeText, ProgramMemo* memo = nullptr) {
    const uint32_t slot = stage == kStageVertex ? 0u : stage == kStageFragment ? 1u : stage == 0x100u ? 2u : 3u;
    if (memo != nullptr && slot < 3u && block < 64u) {
        if ((memo->padNoticed[slot].load(std::memory_order_relaxed) & (1ull << block)) != 0) return;
    }
    {
        std::lock_guard<std::mutex> g(gPadSeenLock);
        const bool inserted = gPadSeen.insert({key, stage, block}).second;
        if (memo != nullptr && slot < 3u && block < 64u) {
            memo->padNoticed[slot].fetch_or(1ull << block, std::memory_order_relaxed);
        }
        if (!inserted) return;
    }
    const std::string text = makeText();
    if (gNotice != nullptr) gNotice(text.c_str()); else std::fprintf(stderr, "hakios-metal: %s\n", text.c_str());
}

// The stage's pushed ranges against its own [[buffer(n)]] table, by compute's rules (compute.cpp: the range is ir3's,
// in whole vec4 and padded -- a 16-byte float4 is pushed as 64 bytes -- so the read must stay inside the bound object's
// pages, not inside the length bound; it must land inside the stage's constlen). False with *why naming the stage.
bool pushedRanges(const Stage& s, const Bindings& b, std::vector<PushedRange>* out, std::string* why, const uint32_t* readEnd = nullptr,
                  const void* key = nullptr, ProgramMemo* memo = nullptr) {
    const Kernel& k = s.k;
    auto name = [&s]() { return std::string(stageName(s)); };   // (built only for a refusal: a string a draw is an allocation a draw)
    for (uint32_t i = 0; i < k.numUboRanges; i++) {
        const KernelUboRange& r = k.uboRanges[i];
        // the constant data's range (a module's constant table, kernel.hpp: constantDataUbo): its words direct, from
        // the program's own, past their end zeros (ir3 pushes whole vec4, the table need not fill the last)
        if (k.constantDataUbo != 0 && r.block == k.constantDataUbo - 1) {
            if (r.offsetVec4 + r.sizeDwords / 4 > k.constlen) {
                return refuse(why, name() + ": its constant data's range at vec4 " + n(r.offsetVec4) + " runs past its constlen of " + n(k.constlen));
            }
            out->emplace_back();
            PushedRange& p = out->back();
            p.offsetVec4 = r.offsetVec4;
            p.units = r.sizeDwords / 4;
            uint32_t* dst = nullptr;
            if (r.sizeDwords <= 16) {
                p.inlineCount = r.sizeDwords;
                std::memset(p.inlineWords, 0, size_t(r.sizeDwords) * 4);
                dst = p.inlineWords;
            } else {
                p.words.assign(r.sizeDwords, 0u);
                dst = p.words.data();
            }
            for (uint32_t d = 0; d < r.sizeDwords; d++) {
                const uint64_t at = uint64_t(r.startDword + d) * 4;
                if (at + 4 <= k.constantDataSize) dst[d] = k.words[k.constantDataOffset / 4 + r.startDword + d];
            }
            continue;
        }
        const uint32_t bufIdx = (k.uboMapped && r.block < kMaxHwUbos) ? k.uboMap[r.block] : r.block;
        if (bufIdx >= b.buffers.size() || b.buffers[bufIdx].buffer == nullptr) {
            if (zeroUnboundOn() && r.sizeDwords != 0 && r.sizeDwords % 4 == 0 && r.offsetVec4 + r.sizeDwords / 4 <= k.constlen) {
                noticeOnce(key, s.kind, bufIdx,
                           [&]() { return std::string("zero-unbound: ") + name() + " pushes " + n(r.sizeDwords * 4) + " zero bytes for unbound constant buffer " + n(bufIdx); },
                           memo);
                out->emplace_back();
                PushedRange& p = out->back();
                p.offsetVec4 = r.offsetVec4;
                p.units = r.sizeDwords / 4;
                p.allZero = true;
                continue;
            }
            return refuse(why, name() + ": no buffer bound at index " + n(bufIdx) + " (its constant buffer)");
        }
        const Binding& x = b.buffers[bufIdx];
        if (x.offset % 4 != 0 || x.offset > x.buffer->length()) {
            return refuse(why, name() + ": buffer " + n(bufIdx) + ": offset " + n(x.offset) + " is not a multiple of 4 inside it");
        }
        uint64_t bytes = x.buffer->length() - x.offset, mapped = x.buffer->bo().size() - x.offset;
        if (r.sizeDwords == 0 || r.sizeDwords % 4 != 0) {
            return refuse(why, name() + ": a constant range of " + n(r.sizeDwords) + " dwords, not a whole number of vec4");
        }
        bool padded = false;
        uint32_t padDwords = 0;
        const uint64_t reach = uint64_t(r.startDword) * 4 + uint64_t(r.sizeDwords) * 4;
        if ((reach > mapped || (cbPad() == 2 && reach > bytes)) && cbPadOn() && r.offsetVec4 + r.sizeDwords / 4 <= k.constlen) {
            // (redfin hmv2) CoreAnimation binds 16 or 48 bytes where fixed_vert_lph_spc's 64-byte range is pushed: the
            // bound bytes, the rest zeros. Exact when the stage's loads end inside the binding (READ_END, the NIR's)
            const uint64_t from = uint64_t(r.startDword) * 4;
            const uint64_t have = bytes > from ? std::min<uint64_t>(bytes - from, uint64_t(r.sizeDwords) * 4) : 0;
            padded = true;
            padDwords = uint32_t(have / 4);
            noticeOnce(key, s.kind, bufIdx,
                       [&]() {
                           const uint32_t re = readEnd != nullptr && bufIdx < kMaxUboBuffers ? readEnd[bufIdx] : 0;
                           return std::string("padded: ") + name() + " pushes " + n(r.sizeDwords * 4) + " bytes at " + n(from) + " of constant buffer " + n(bufIdx) +
                               ", " + n(bytes) + " bound: the bound bytes and zeros past them; its loads reach " +
                               (re == 0 ? std::string("? (not known)") : re == ~0u ? std::string("an unbounded offset") : "byte " + n(re)) + ": " +
                               (re != 0 && re != ~0u && re <= bytes ? "exact (the zeros are never read)" : "NOT exact (a load reads past the binding)");
                       },
                       memo);
        } else if (uint64_t(r.startDword) * 4 + uint64_t(r.sizeDwords) * 4 > mapped) {
            return refuse(why, name() + " reads " + n(r.sizeDwords * 4) + " bytes at " + n(r.startDword * 4) + " of constant buffer " + n(bufIdx) + "; " +
                                   n(bytes) + " are bound and " + n(mapped) + " mapped behind the offset");
        }
        if (r.offsetVec4 + r.sizeDwords / 4 > k.constlen) {
            return refuse(why, name() + ": constant buffer " + n(bufIdx) + "'s range at vec4 " + n(r.offsetVec4) + " runs past its constlen of " + n(k.constlen));
        }
        out->emplace_back();
        PushedRange& p = out->back();
        p.offsetVec4 = r.offsetVec4;
        p.units = r.sizeDwords / 4;
        p.from = x.buffer->gpuAddress() + x.offset + 4ull * r.startDword;
        p.padded = padded;
        p.padDwords = padDwords;
        if (p.from % 16 != 0 || padded) {
            p.copy = true;
            p.buffer = x.buffer;
            p.bufferOffset = x.offset + 4ull * r.startDword;
        }
    }
    return true;
}

// gl_vert_attrib's VERT_ATTRIB_GENERIC0 (Mesa shader_enums.h): a VS input at this slot + n is [[attribute(n)]]
constexpr uint32_t kVertAttribGeneric0 = 15;

// The served MTLVertexFormats as the fetch reads them: fd6_format_table.c's vertex column (VTC/VT_ rows), the bytes one
// element takes, and whether the decoded value is a float (VFD_DECODE_INSTR.FLOAT: set unless the format is a pure
// integer one, tu_pipeline.cc:2356)
struct VertexFormatInfo {
    VertexFormat format;
    a6xx_format fmt6;
    a3xx_color_swap swap;
    uint32_t bytes;
    bool isFloat;
    const char* name;
};
const VertexFormatInfo kVertexFormats[] = {
    {VertexFormat::kUChar2, FMT6_8_8_UINT, WZYX, 2, false, "UChar2"},   // fd6_format_table.c:97
    {VertexFormat::kUChar3, FMT6_8_8_8_UINT, WZYX, 3, false, "UChar3"},   // fd6_format_table.c:124
    {VertexFormat::kUChar4, FMT6_8_8_8_8_UINT, WZYX, 4, false, "UChar4"},   // fd6_format_table.c:169
    {VertexFormat::kChar2, FMT6_8_8_SINT, WZYX, 2, false, "Char2"},   // fd6_format_table.c:98
    {VertexFormat::kChar3, FMT6_8_8_8_SINT, WZYX, 3, false, "Char3"},   // fd6_format_table.c:125
    {VertexFormat::kChar4, FMT6_8_8_8_8_SINT, WZYX, 4, false, "Char4"},   // fd6_format_table.c:170
    {VertexFormat::kUChar2Normalized, FMT6_8_8_UNORM, WZYX, 2, true, "UChar2Normalized"},   // fd6_format_table.c:95
    {VertexFormat::kUChar3Normalized, FMT6_8_8_8_UNORM, WZYX, 3, true, "UChar3Normalized"},   // fd6_format_table.c:122
    {VertexFormat::kUChar4Normalized, FMT6_8_8_8_8_UNORM, WZYX, 4, true, "UChar4Normalized"},   // fd6_format_table.c:163
    {VertexFormat::kChar2Normalized, FMT6_8_8_SNORM, WZYX, 2, true, "Char2Normalized"},   // fd6_format_table.c:96
    {VertexFormat::kChar3Normalized, FMT6_8_8_8_SNORM, WZYX, 3, true, "Char3Normalized"},   // fd6_format_table.c:123
    {VertexFormat::kChar4Normalized, FMT6_8_8_8_8_SNORM, WZYX, 4, true, "Char4Normalized"},   // fd6_format_table.c:167
    {VertexFormat::kUShort2, FMT6_16_16_UINT, WZYX, 4, false, "UShort2"},   // fd6_format_table.c:151
    {VertexFormat::kUShort3, FMT6_16_16_16_UINT, WZYX, 6, false, "UShort3"},   // fd6_format_table.c:232
    {VertexFormat::kUShort4, FMT6_16_16_16_16_UINT, WZYX, 8, false, "UShort4"},   // fd6_format_table.c:243
    {VertexFormat::kShort2, FMT6_16_16_SINT, WZYX, 4, false, "Short2"},   // fd6_format_table.c:152
    {VertexFormat::kShort3, FMT6_16_16_16_SINT, WZYX, 6, false, "Short3"},   // fd6_format_table.c:233
    {VertexFormat::kShort4, FMT6_16_16_16_16_SINT, WZYX, 8, false, "Short4"},   // fd6_format_table.c:245
    {VertexFormat::kUShort2Normalized, FMT6_16_16_UNORM, WZYX, 4, true, "UShort2Normalized"},   // fd6_format_table.c:149
    {VertexFormat::kUShort3Normalized, FMT6_16_16_16_UNORM, WZYX, 6, true, "UShort3Normalized"},   // fd6_format_table.c:230
    {VertexFormat::kUShort4Normalized, FMT6_16_16_16_16_UNORM, WZYX, 8, true, "UShort4Normalized"},   // fd6_format_table.c:239
    {VertexFormat::kShort2Normalized, FMT6_16_16_SNORM, WZYX, 4, true, "Short2Normalized"},   // fd6_format_table.c:150
    {VertexFormat::kShort3Normalized, FMT6_16_16_16_SNORM, WZYX, 6, true, "Short3Normalized"},   // fd6_format_table.c:231
    {VertexFormat::kShort4Normalized, FMT6_16_16_16_16_SNORM, WZYX, 8, true, "Short4Normalized"},   // fd6_format_table.c:241
    {VertexFormat::kHalf2, FMT6_16_16_FLOAT, WZYX, 4, true, "Half2"},   // fd6_format_table.c:155
    {VertexFormat::kHalf3, FMT6_16_16_16_FLOAT, WZYX, 6, true, "Half3"},   // fd6_format_table.c:236
    {VertexFormat::kHalf4, FMT6_16_16_16_16_FLOAT, WZYX, 8, true, "Half4"},   // fd6_format_table.c:249
    {VertexFormat::kFloat, FMT6_32_FLOAT, WZYX, 4, true, "Float"},   // fd6_format_table.c:136
    {VertexFormat::kFloat2, FMT6_32_32_FLOAT, WZYX, 8, true, "Float2"},   // fd6_format_table.c:258
    {VertexFormat::kFloat3, FMT6_32_32_32_FLOAT, WZYX, 12, true, "Float3"},   // fd6_format_table.c:272
    {VertexFormat::kFloat4, FMT6_32_32_32_32_FLOAT, WZYX, 16, true, "Float4"},   // fd6_format_table.c:284
    {VertexFormat::kInt, FMT6_32_SINT, WZYX, 4, false, "Int"},   // fd6_format_table.c:133
    {VertexFormat::kInt2, FMT6_32_32_SINT, WZYX, 8, false, "Int2"},   // fd6_format_table.c:255
    {VertexFormat::kInt3, FMT6_32_32_32_SINT, WZYX, 12, false, "Int3"},   // fd6_format_table.c:269
    {VertexFormat::kInt4, FMT6_32_32_32_32_SINT, WZYX, 16, false, "Int4"},   // fd6_format_table.c:280
    {VertexFormat::kUInt, FMT6_32_UINT, WZYX, 4, false, "UInt"},   // fd6_format_table.c:132
    {VertexFormat::kUInt2, FMT6_32_32_UINT, WZYX, 8, false, "UInt2"},   // fd6_format_table.c:254
    {VertexFormat::kUInt3, FMT6_32_32_32_UINT, WZYX, 12, false, "UInt3"},   // fd6_format_table.c:268
    {VertexFormat::kUInt4, FMT6_32_32_32_32_UINT, WZYX, 16, false, "UInt4"},   // fd6_format_table.c:278
    {VertexFormat::kUChar4Normalized_BGRA, FMT6_8_8_8_8_UNORM, WXYZ, 4, true, "UChar4Normalized_BGRA"},   // fd6_format_table.c:174
    {VertexFormat::kUChar, FMT6_8_UINT, WZYX, 1, false, "UChar"},   // fd6_format_table.c:46
    {VertexFormat::kChar, FMT6_8_SINT, WZYX, 1, false, "Char"},   // fd6_format_table.c:47
    {VertexFormat::kUCharNormalized, FMT6_8_UNORM, WZYX, 1, true, "UCharNormalized"},   // fd6_format_table.c:44
    {VertexFormat::kCharNormalized, FMT6_8_SNORM, WZYX, 1, true, "CharNormalized"},   // fd6_format_table.c:45
    {VertexFormat::kUShort, FMT6_16_UINT, WZYX, 2, false, "UShort"},   // fd6_format_table.c:72
    {VertexFormat::kShort, FMT6_16_SINT, WZYX, 2, false, "Short"},   // fd6_format_table.c:73
    {VertexFormat::kUShortNormalized, FMT6_16_UNORM, WZYX, 2, true, "UShortNormalized"},   // fd6_format_table.c:70
    {VertexFormat::kShortNormalized, FMT6_16_SNORM, WZYX, 2, true, "ShortNormalized"},   // fd6_format_table.c:71
    {VertexFormat::kHalf, FMT6_16_FLOAT, WZYX, 2, true, "Half"},   // fd6_format_table.c:76
};
const VertexFormatInfo* vertexFormatInfo(VertexFormat f) {
    // (GPU-34) O(1) lookup table replacing 49-entry linear scan per vertex attribute per draw
    static const auto kLut = [] {
        std::array<const VertexFormatInfo*, 64> t{};
        for (const VertexFormatInfo& i : kVertexFormats) {
            const uint32_t idx = uint32_t(i.format);
            if (idx < t.size()) t[idx] = &i;
        }
        return t;
    }();
    const uint32_t idx = uint32_t(f);
    if (idx < kLut.size() && kLut[idx] != nullptr) return kLut[idx];
    for (const VertexFormatInfo& i : kVertexFormats) {
        if (i.format == f) return &i;
    }
    return nullptr;
}

// What the vertex fetch registers get: decode entry n per [[attribute(n)]] up to the highest one the VS reads (holes
// zero, as turnip writes them), fetch entry b per Metal buffer index used.
struct VertexFetch {
    uint32_t count = 0;            // VFD_CONTROL_0.FETCH_CNT = DECODE_CNT (turnip writes both as the attribute count)
    uint32_t decode[kMaxVertexAttributes] = {};
    uint32_t stepRate[kMaxVertexAttributes] = {};
    uint32_t dest[kMaxVertexAttributes] = {};
    bool used[kMaxVertexBuffers] = {};
    uint64_t base[kMaxVertexBuffers] = {};
    uint32_t size[kMaxVertexBuffers] = {};
    uint32_t stride[kMaxVertexBuffers] = {};
};

// The VS's attributes against the descriptor and the VS's own [[buffer(n)]] table. Refused by name: an attribute the
// descriptor does not describe, a format not served, an offset or stride past the 12-bit fields (a6xx.xml:4620-4634),
// a step other than per vertex, a stride of 0, no buffer bound at the layout's index, and a fetch that reads past the
// bound length for the draw's last vertex (Metal requires the bytes to be there; the GPU would read whatever follows).
bool vertexFetch(const Stage& vs, const VertexDescriptor& vd, const Draw& draw, const Bindings& b, VertexFetch* f, std::string* why) {
    const std::string name = stageName(vs);
    for (uint32_t i = 0; i < vs.numInputs; i++) {
        const StageInput& in = vs.inputs[i];
        if (in.sysval || in.regid == kRegidNone) continue;
        if (in.slot < kVertAttribGeneric0 || in.slot - kVertAttribGeneric0 >= kMaxVertexAttributes) {
            return refuse(why, name + ": an input at slot " + n(in.slot) + " that is not a [[stage_in]] attribute");
        }
        const uint32_t loc = in.slot - kVertAttribGeneric0;
        const VertexAttribute& a = vd.attributes[loc];
        if (a.format == VertexFormat::kInvalid) {
            return refuse(why, name + " reads [[attribute(" + n(loc) + ")]], which the vertex descriptor does not describe");
        }
        const VertexFormatInfo* fi = vertexFormatInfo(a.format);
        if (fi == nullptr) {
            return refuse(why, name + ": [[attribute(" + n(loc) + ")]] is MTLVertexFormat " + n(uint32_t(a.format)) +
                                   ": the 1010102, RG11B10 and RGB9E5 formats are not served");
        }
        if (a.bufferIndex >= kMaxVertexBuffers) {
            return refuse(why, name + ": [[attribute(" + n(loc) + ")]] is fetched from buffer " + n(a.bufferIndex) + ": the layouts are 0 to 30");
        }
        if (a.offset > 0xfff) {
            return refuse(why, name + ": [[attribute(" + n(loc) + ")]] at offset " + n(a.offset) + ": VFD_DECODE_INSTR.OFFSET holds 12 bits");
        }
        const VertexLayout& l = vd.layouts[a.bufferIndex];
        const bool constant = l.step == VertexStep::kConstant;
        const bool perInstance = l.step == VertexStep::kPerInstance;
        if (l.step != VertexStep::kPerVertex && !perInstance && !constant) {
            return refuse(why, name + ": buffer " + n(a.bufferIndex) + " steps in an unknown way: constant, per-vertex and per-instance fetch are served");
        }
        if (perInstance && l.stepRate == 0) {
            return refuse(why, name + ": buffer " + n(a.bufferIndex) + " steps per instance at a rate of 0: Metal's step rate is 1 or more");
        }
        if ((!constant && l.stride == 0) || l.stride > 0xfff) {
            return refuse(why, name + ": buffer " + n(a.bufferIndex) + "'s stride of " + n(l.stride) + ": 1 to 4095 bytes (VFD_FETCH_STRIDE holds 12 bits)");
        }
        if (a.bufferIndex >= b.buffers.size() || b.buffers[a.bufferIndex].buffer == nullptr) {
            return refuse(why, name + ": no buffer bound at index " + n(a.bufferIndex) + " (the vertex buffer of [[attribute(" + n(loc) + ")]])");
        }
        const Binding& x = b.buffers[a.bufferIndex];
        if (x.offset > x.buffer->length()) {
            return refuse(why, name + ": buffer " + n(a.bufferIndex) + ": offset " + n(x.offset) + " lies past its end");
        }
        const uint64_t bytes = x.buffer->length() - x.offset;
        const uint32_t hwStride = constant ? 0 : l.stride;
        // the last element the draw fetches: for a constant attribute element 0 (VFD_FETCH_STRIDE 0); for a per-instance
        // attribute baseInstance + (instanceCount - 1) / stepRate (VFD_INSTANCE_START_OFFSET is added after the divisor,
        // as Vulkan's firstInstance is); for a per-vertex one the last vertex, which an indexed draw names only in its
        // index buffer -- there the check is the GPU's own (VFD_FETCH_SIZE bounds the fetch: an index past it reads zeros,
        // robust-buffer style, not what follows)
        // (an indirect draw's counts are the GPU's to read: every attribute is bounded by the fetch size alone, as above)
        if ((!perInstance && !constant && draw.indexBuffer != nullptr) || draw.indirect != nullptr) {
            f->decode[loc] = vfdDecodeInstr(a.bufferIndex, a.offset, perInstance, fi->fmt6, fi->swap, fi->isFloat);
            f->stepRate[loc] = perInstance ? l.stepRate : 0;
        } else {
            const uint64_t last = constant ? 0
                                           : perInstance ? uint64_t(draw.baseInstance) + uint64_t(draw.instanceCount == 0 ? 0 : draw.instanceCount - 1) / l.stepRate
                                                         : uint64_t(draw.vertexStart) + (draw.vertexCount == 0 ? 0 : draw.vertexCount - 1);
            const uint64_t need = last * hwStride + a.offset + fi->bytes;
            if (need > bytes) {
                return refuse(why, name + ": [[attribute(" + n(loc) + ")]] of " + (constant ? "constant step " : perInstance ? "instance step " : "vertex ") + n(uint32_t(last)) + " ends at byte " +
                                       n(need) + " of buffer " + n(a.bufferIndex) + "; " + n(bytes) + " are bound");
            }
            // per instance: INSTANCED and the divisor in VFD_DECODE_STEP_RATE (tu6_emit_vertex_input, tu_pipeline.cc:2345-2354);
            // per vertex / constant: turnip's divisor 0, unread when not INSTANCED (fd6 writes 1, fd6_context.cc:97-98)
            f->decode[loc] = vfdDecodeInstr(a.bufferIndex, a.offset, perInstance, fi->fmt6, fi->swap, fi->isFloat);
            f->stepRate[loc] = perInstance ? l.stepRate : 0;
        }
        f->dest[loc] = vfdDestCntlInstr(in.compmask, in.regid);
        f->count = std::max(f->count, loc + 1);
        f->used[a.bufferIndex] = true;
        f->base[a.bufferIndex] = x.buffer->gpuAddress() + x.offset;
        f->size[a.bufferIndex] = uint32_t(std::min<uint64_t>(bytes, 0xffffffffu));
        f->stride[a.bufferIndex] = hwStride;
    }
    // the unused decode entries below the count: VFD_DEST_CNTL_INSTR writes no register (turnip :1606-1610)
    for (uint32_t loc = 0; loc < f->count; loc++) {
        if (f->decode[loc] == 0) f->dest[loc] = vfdDestCntlInstr(0, kRegidNone);
    }
    return true;
}

bool finite(double v) { return std::isfinite(v); }

// float to IEEE half, rounding to nearest even as _mesa_float_to_half does (r2d_clear_value's R2D_FLOAT16 branch)
uint32_t halfOf(float f) {
    uint32_t x;
    memcpy(&x, &f, 4);
    const uint32_t sign = (x >> 16) & 0x8000u;
    const uint32_t absx = x & 0x7fffffffu;
    if (absx > 0x7f800000u) return sign | 0x7e00u;            // NaN: a quiet one
    if (absx >= 0x477ff000u) return sign | 0x7c00u;           // rounds to or past 65520: infinity
    if (absx < 0x38800000u) {                                 // below the smallest normal half: a subnormal or 0
        float a;
        memcpy(&a, &absx, 4);
        return sign | uint32_t(std::nearbyint(double(a) * 16777216.0));   // in units of 2^-24, round-half-even
    }
    const uint32_t mant = absx & 0x007fffffu;
    uint32_t h = ((absx >> 23) - 112u) << 10 | (mant >> 13);
    const uint32_t rest = mant & 0x1fffu;
    if (rest > 0x1000u || (rest == 0x1000u && (h & 1u))) h++;
    return sign | h;
}

// util_format_linear_to_srgb_float (u_format_srgb.h), in float as Mesa computes it
float linearToSrgb(float c) {
    if (!(c > 0.0f)) return 0.0f;
    if (c < 0.0031308f) return 12.92f * c;
    if (c < 1.0f) return 1.055f * std::pow(c, 0.41666f) - 0.055f;
    return 1.0f;
}

// (redfin ws-hm-perf) The float clear value times 255 in double, rounded to nearest: what the A620 writes for the same
// float when Turnip clears (SweetMetal2, TU_DEBUG=sysmem: 0.3 -> 77). The old packing (HM_CLEAR_ROUND=even) was
// tu_pack_float32_for_unorm(v, 8) = _mesa_lroundevenf(CLAMP(v, 0, 1) * 255) in float, where 0.3f * 255.0f rounds to
// exactly 76.5f and then to the even 76; the exact product 76.500003 is above the half.
bool clearRoundEven() {
    static const bool even = [] {
        const char* e = getenv("HM_CLEAR_ROUND");
        return e != nullptr && strcmp(e, "even") == 0;
    }();
    return even;
}
uint32_t unorm8Of(float v) {
    float c = v > 0.0f ? (v < 1.0f ? v : 1.0f) : 0.0f;
    if (clearRoundEven()) return uint32_t(std::nearbyint(c * 255.0f));
    return uint32_t(std::floor(double(c) * 255.0 + 0.5));
}

// What a Clear writes: the 2D engine's intermediate format and RB_2D_SRC_SOLID_C0..3, the clear colour packed per
// channel as r2d_clear_value packs it (tu_clear_blit.cc:166-231). The channels a format does not have stay 0 (the
// swizzle > W skip), RGBA order whatever the memory order: RB_2D_DST_INFO's swap places them. Metal hands the colour
// as doubles; an integer target takes it as integers, which must be whole and in range to mean anything.
struct ClearWords {
    uint32_t ifmt;
    uint32_t value[4];
};

uint32_t channelsOf(const FormatInfo& f) {
    switch (f.fmt6) {
    case FMT6_8_UNORM: case FMT6_8_SNORM: case FMT6_8_UINT: case FMT6_8_SINT: case FMT6_16_FLOAT: case FMT6_32_UINT: case FMT6_32_SINT:
    case FMT6_32_FLOAT: case FMT6_16_UNORM: case FMT6_16_UINT: case FMT6_16_SINT: return 1;
    case FMT6_8_8_UNORM: case FMT6_8_8_SNORM: case FMT6_8_8_UINT: case FMT6_8_8_SINT: case FMT6_16_16_FLOAT: case FMT6_16_16_UINT:
    case FMT6_16_16_SINT: case FMT6_32_32_FLOAT: case FMT6_32_32_UINT: case FMT6_32_32_SINT: return 2;
    case FMT6_5_6_5_UNORM: case FMT6_11_11_10_FLOAT: return 3;
    default: return 4;
    }
}

bool intClearChannel(const FormatInfo& f, uint32_t channel, double c, uint32_t* out, std::string* why) {
    if (f.element == kElemInt) {
        if (c < -2147483648.0 || c > 2147483647.0 || c != std::floor(c)) {
            if (why != nullptr) {
                refuse(why, "a clear colour of " + std::to_string(c) + " in channel " + n(channel) + " of " + f.name +
                                ": a signed integer target takes whole numbers -2147483648 to 2147483647");
            }
            return false;
        }
        *out = uint32_t(int32_t(c));
        return true;
    }
    if (c < 0.0 || c > 4294967295.0 || c != std::floor(c)) {
        if (why != nullptr) {
            refuse(why, "a clear colour of " + std::to_string(c) + " in channel " + n(channel) + " of " + f.name +
                            ": an integer target takes whole numbers 0 to 4294967295");
        }
        return false;
    }
    *out = uint32_t(c);
    return true;
}

bool clearWords(const FormatInfo& f, const double colour[4], ClearWords* out, std::string* why) {
    for (int i = 0; i < 4; i++) {
        if (!std::isfinite(colour[i])) {
            return refuse(why, std::string("a clear colour with a non-finite channel (") + "channel " + n(uint32_t(i)) + ") into " + f.name);
        }
    }
    *out = ClearWords{};
    const uint32_t channels = channelsOf(f);
    switch (f.fmt6) {
    case FMT6_A8_UNORM:
        // the one channel is alpha (A8's swizzle is 0, 0, 0, X: r2d_clear_value fills only the channels a swizzle names)
        out->ifmt = R2D_UNORM8;
        out->value[3] = unorm8Of(float(colour[3]));
        return true;
    // (5- and 6-bit channels go through the 2D engine's 8-bit unorm too: turnip's format_to_ifmt picks by the red
    // channel's size, 4, 5 and 8 alike, tu_clear_blit.cc:55-59)
    case FMT6_8_UNORM: case FMT6_8_8_UNORM: case FMT6_8_8_8_8_UNORM: case FMT6_5_6_5_UNORM: case FMT6_5_5_5_1_UNORM:
        out->ifmt = f.srgb ? R2D_UNORM8_SRGB : R2D_UNORM8;
        for (uint32_t i = 0; i < channels; i++) {
            const float linear = float(colour[i]);
            out->value[i] = unorm8Of(f.srgb && i < 3 ? linearToSrgb(linear) : linear);
        }
        return true;
    // (11- and 10-bit float channels through 16-bit float too: turnip's format_to_ifmt picks by the red channel's size)
    case FMT6_16_FLOAT: case FMT6_16_16_FLOAT: case FMT6_16_16_16_16_FLOAT: case FMT6_11_11_10_FLOAT: case FMT6_10_10_10_2_UNORM:
        out->ifmt = R2D_FLOAT16;
        for (uint32_t i = 0; i < channels; i++) out->value[i] = halfOf(float(colour[i]));
        return true;
    case FMT6_32_FLOAT: case FMT6_32_32_FLOAT: case FMT6_32_32_32_32_FLOAT:
        out->ifmt = R2D_FLOAT32;
        for (uint32_t i = 0; i < channels; i++) out->value[i] = fui(float(colour[i]));
        return true;
    case FMT6_32_UINT: case FMT6_32_SINT: case FMT6_32_32_UINT: case FMT6_32_32_SINT: case FMT6_32_32_32_32_UINT: case FMT6_32_32_32_32_SINT:
        out->ifmt = R2D_INT32;
        for (uint32_t i = 0; i < channels; i++) {
            if (!intClearChannel(f, i, colour[i], &out->value[i], why)) return false;
        }
        return true;
    case FMT6_16_16_UINT: case FMT6_16_16_SINT: case FMT6_16_16_16_16_UINT: case FMT6_16_16_16_16_SINT:
        out->ifmt = R2D_INT16;
        for (uint32_t i = 0; i < channels; i++) {
            if (!intClearChannel(f, i, colour[i], &out->value[i], why)) return false;
        }
        return true;
    case FMT6_8_8_8_8_UINT: case FMT6_8_8_8_8_SINT:
        out->ifmt = R2D_INT8;
        for (uint32_t i = 0; i < channels; i++) {
            if (!intClearChannel(f, i, colour[i], &out->value[i], why)) return false;
        }
        return true;
    default:
        return refuse(why, std::string("a Clear of ") + f.name + ": the 2D engine's intermediate format for it is not worked out here");
    }
}

// The FS's texture and sampler tables, Gallium's FS_TEX group (fd6_texture.cc:575-687 with SB6_FS_TEX, SP_FS_TEX_*):
// the descriptors of the sampled textures at their Metal indices (64 bytes each; a slot the FS does not sample a zero
// descriptor, Gallium's dummy_view), and at least one sampler descriptor whenever a texture is loaded (16 bytes each, a
// slot without a sampler zeros, dummy_sampler) -- compute's rule (compute.cpp), the table in the pass's kTableFsAt.
// Every prefetch's slots must name a loaded texture and a bound sampler: the prefetch reads them before the FS's
// first instruction, and a slot past the count would be a stale descriptor.
constexpr uint32_t kFsTexConstAt = kTableFsAt;                       // kMaxTextureSlots * 64 = 1024 bytes, 64-aligned
constexpr uint32_t kFsTexSampAt = kTableFsAt + kMaxTextureSlots * 64;  // kMaxTextureSlots * 16 = 256 bytes
// The VS's, the same group into SB6_VS_TEX by CP_LOAD_STATE6_GEOM with SP_VS_TEX_* (fd6_texture.cc's VS_TEX): past the
// FS's, as the VS's own part of the table is the 3D IBO table's (kGfxIboAt) and full with it.
constexpr uint32_t kVsTexConstAt = kFsTexSampAt + kMaxTextureSlots * 16;
constexpr uint32_t kVsTexSampAt = kVsTexConstAt + kMaxTextureSlots * 64;
static_assert(kVsTexConstAt % 64 == 0 && kVsTexSampAt + kMaxTextureSlots * 16 <= kTableFsAt + 4096, "the two stages' tables fit the FS's part of the pass's table");
// ...and past them the copies of the constant ranges bound where the command processor cannot load from (PushedRange::copy)
constexpr uint32_t kConstCopyAt = kVsTexSampAt + kMaxTextureSlots * 16;
constexpr uint32_t kConstCopyEnd = kTableFsAt + 4096;
static_assert(kConstCopyAt % 16 == 0 && kConstCopyAt < kConstCopyEnd, "room for the constant copies, 16-aligned");

// Each range to be copied a place in the table's copy room, in order; one that does not fit is read here instead (its
// buffer's pages are this processor's to read, slowly). False with *why when that buffer is mapped nowhere.
bool placeCopies(std::vector<PushedRange>* ranges, uint32_t* at, const Stage& stage, std::string* why) {
    for (PushedRange& r : *ranges) {
        if (!r.copy) continue;
        if (*at + r.units * 16 <= kConstCopyEnd) {
            r.copyAt = *at;
            *at += r.units * 16;
            continue;
        }
        if (r.buffer->contents() == nullptr) {
            return refuse(why, std::string(stageName(stage)) + ": a constant buffer is bound at an address the CP cannot load from (not a multiple of 16), the table has no room to copy it to, and it is mapped nowhere to copy from");
        }
        r.copy = false;
        r.words.assign(r.units * 4, 0u);
        // (ws-hm-int12) through cpuRead: the shadow, or (HM_NOUC=1) one copy straight into the words; counted
        const uint64_t nb = r.padded ? 4ull * r.padDwords : 16ull * r.units;
        const uint8_t* src = render::cpuRead(r.buffer, r.bufferOffset, nb, r.words.data());
        if (src == nullptr) {
            src = static_cast<const uint8_t*>(r.buffer->contents()) + r.bufferOffset;
            render::ucCount(render::kUcBulk, nb);
        }
        if (src != reinterpret_cast<const uint8_t*>(r.words.data())) memcpy(r.words.data(), src, nb);
    }
    return true;
}

struct StageTextures {
    uint32_t numTex = 0, numSamp = 0;
    uint32_t texWords[kMaxTextureSlots][16];
    uint32_t sampWords[kMaxTextureSlots][4];
};

const char* elementOf(uint8_t e) { return e == kElemFloat ? "float" : e == kElemUint ? "uint" : e == kElemInt ? "int" : "?"; }

// colour attachment I of a pass in one shape (attachment 0 is the pass's own fields, 1 to 7 its `more`)
struct Attachment {
    const Texture* texture;
    uint32_t level;
    LoadAction load;
    StoreAction store;
    const double* clearColor;
    uint32_t slice = 0;   // the layer, face or depth plane: its memory is that many slices on (Texture::sliceBytes)
};
Attachment attachmentOf(const RenderPass& p, uint32_t i);

// The pass's window: the smallest of its colour attachments at their levels, as Metal's render target size is when they
// differ -- QuartzCore's variable blur draws into a 576 x 80 target beside a 1152 x 160 one it does not write. Each
// attachment keeps its own pitch and base; the window scissor keeps every write inside the smallest.
std::pair<uint32_t, uint32_t> windowOf(const RenderPass& pass) {
    uint32_t w = ~0u, h = ~0u;
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const Attachment a = attachmentOf(pass, i);
        if (a.texture == nullptr || a.level >= a.texture->levels()) continue;
        const TextureLevel L = a.texture->level(a.level);
        w = std::min(w, L.width);
        h = std::min(h, L.height);
    }
    // a pass of depth alone (a shadow map's) is the depth attachment's size; beside colour it is the same size (checkTarget)
    if (pass.depth != nullptr) {
        w = std::min(w, pass.depth->level(pass.depthLevel).width);
        h = std::min(h, pass.depth->level(pass.depthLevel).height);
    }
    return {w, h};
}

// the first attachment the pass has, colour before depth: what a draw's defaults (viewport, the LRZ's format) take
const Texture* firstAttachment(const RenderPass& pass) {
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        if (attachmentOf(pass, i).texture != nullptr) return attachmentOf(pass, i).texture;
    }
    return pass.depth;
}

Attachment attachmentOf(const RenderPass& p, uint32_t i) {
    if (i == 0) return Attachment{p.color0, p.level, p.load, p.store, p.clearColor, p.slice};
    const ColorAttachment& c = p.more[i - 1];
    return Attachment{c.texture, c.level, c.load, c.store, c.clearColor, c.slice};
}

bool stageTextures(const Stage& fs, const Bindings& b, const RenderPass& pass, StageTextures* out, std::string* why, const GmemPlan* gmem = nullptr) {
    const Kernel& k = fs.k;
    out->numTex = k.numTextureSlots;
    if (out->numTex == 0) {
        if (fs.numSamplerPrefetch != 0) {
            return refuse(why, std::string(stageName(fs)) + " prefetches a texture and loads none: ir3's tables disagree");
        }
        return true;
    }
    auto name = [&fs]() { return std::string(stageName(fs)); };
    for (uint32_t t = 0; t < out->numTex; t++) {
        const KernelTexture& kt = k.textures[t];
        if (kt.kind != kTexSampled) {
            memset(out->texWords[t], 0, 64);
            continue;
        }
        if (kt.fbTarget != 0) {
            // a framebuffer fetch's slot (compiler.cpp: lowerFbRead): the attachment it reads, at the level the pass draws
            const Attachment a = attachmentOf(pass, kt.fbTarget - 1u);
            if (a.texture == nullptr) {
                return refuse(why, name() + " reads [[color(" + n(kt.fbTarget - 1u) + ")]] through framebuffer fetch and the pass has no colour attachment " +
                                       n(kt.fbTarget - 1u));
            }
            if (a.slice != 0) {
                return refuse(why, name() + " reads [[color(" + n(kt.fbTarget - 1u) + ")]] through framebuffer fetch from slice " + n(a.slice) +
                                       ": a fetch from a layer, face or plane past the first is not served");
            }
            TexConst d = a.texture->levelDescriptor(a.level);
            if (gmem != nullptr) {
                d.dword[0] &= ~(A6XX_TEX_CONST_0_TILE_MODE__MASK | A6XX_TEX_CONST_0_SWAP__MASK);
                d.dword[0] |= A6XX_TEX_CONST_0_TILE_MODE(TILE6_2);
                d.dword[2] = A6XX_TEX_CONST_2_TYPE(A6XX_TEX_2D) | A6XX_TEX_CONST_2_PITCH(gmem->binW * a.texture->info().bytesPerPixel);
                d.dword[3] = 0;
                d.dword[4] = gmem->base[kt.fbTarget - 1u];
                d.dword[5] &= A6XX_TEX_CONST_5_DEPTH__MASK;
                for (uint32_t w = 6; w < 16; w++) d.dword[w] = 0;
            }
            memcpy(out->texWords[t], d.dword, sizeof d.dword);
            continue;
        }
        if (kt.lutBuffer != 0) {
            if (((b.nullMask >> t) & 1) != 0 && t < b.textures.size() && b.textures[t] != nullptr) {
                const Texture* tex = b.textures[t];
                TexConst d = tex->sampledDescriptor();
                memcpy(out->texWords[t], d.dword, sizeof d.dword);
                continue;
            }
            const uint32_t bi = kt.lutBuffer - 1u;
            if (bi >= b.buffers.size() || b.buffers[bi].buffer == nullptr) {
                return refuse(why, name() + ": no buffer bound at index " + n(bi) + " (a 131072-byte LUT buffer it reads)");
            }
            const Binding& x = b.buffers[bi];
            const uint64_t iova = x.buffer->gpuAddress() + x.offset;
            if (x.offset > x.buffer->length() || x.buffer->length() - x.offset < 131072u || iova % 64u != 0u) {
                return refuse(why, name() + ": buffer " + n(bi) + " bound as 131072-byte LUT texture must hold >= 131072 bytes at a 64-byte-aligned offset");
            }
            TexConst d = a6xx::texture2d(iova, 256, 256, 512, 1, FMT6_16_UINT, WZYX, false, false);
            memcpy(out->texWords[t], d.dword, sizeof d.dword);
            continue;
        }
        if (t >= b.textures.size() || b.textures[t] == nullptr) {
            return refuse(why, name() + ": no texture bound at index " + n(t));
        }
        const Texture* tex = b.textures[t];
        if (kt.isNull || ((b.nullMask >> t) & 1) != 0) {
            TexConst d = tex->sampledDescriptor();
            memcpy(out->texWords[t], d.dword, sizeof d.dword);
            continue;
        }
        if (!tex->isShaped(kt)) {
            return refuse(why, name() + " samples texture " + n(t) + " as " +
                                   (kt.dim == kTexDim1D ? "1D" : kt.dim == kTexDim2D ? "2D" : kt.dim == kTexDim3D ? "3D" : kt.dim == kTexDimCube ? "a cube" : kt.dim == kTexDimMS ? "2D multisample" : "another kind") +
                                   (kt.isArray ? " array" : "") + " and texture " + n(t) + " is of type " + n(uint32_t(tex->type())) +
                                   ": 1D, 2D, 2D array, 2D multisample, cube and 3D, each as itself, are served in a draw");
        }
        if (kt.element != tex->info().element) {
            return refuse(why, "texture " + n(t) + " is " + tex->info().name + " (" + elementOf(tex->info().element) + "); " + name() + " reads it as texture2d<" +
                                   elementOf(kt.element) + ">");
        }
        TexConst d = tex->sampledDescriptor();
        memcpy(out->texWords[t], d.dword, sizeof d.dword);
    }
    out->numSamp = 1;
    if (k.samplerMask != 0) {
        for (uint32_t m = 0; m < kMaxTextureSlots; m++) {
            if ((k.samplerMask >> m) & 1) out->numSamp = m + 1;
        }
    }
    for (uint32_t m = 0; m < out->numSamp; m++) {
        if (((k.samplerMask >> m) & 1) == 0 || m >= b.samplers.size() || b.samplers[m] == nullptr) {
            memset(out->sampWords[m], 0, 16);
            continue;
        }
        memcpy(out->sampWords[m], b.samplers[m]->words, 16);
    }
    if (fs.numSamplerPrefetch > kMaxSamplerPrefetch) {
        return refuse(why, name() + " has " + n(fs.numSamplerPrefetch) + " texture prefetches: ir3 makes at most " + n(kMaxSamplerPrefetch));
    }
    for (uint32_t i = 0; i < fs.numSamplerPrefetch; i++) {
        const SamplerPrefetch& pf = fs.prefetch[i];
        if (pf.bindless != 0) {
            return refuse(why, name() + "'s prefetch " + n(i) + " is bindless: the textures here are SB6_FS_TEX tables");
        }
        if (pf.cmd != TEX_PREFETCH_SAM) {
            return refuse(why, name() + "'s prefetch " + n(i) + " is not a plain sample (TEX_PREFETCH_SAM): no other prefetch is written here");
        }
        if (pf.texId >= out->numTex || k.textures[pf.texId].kind != kTexSampled || ((k.samplerMask >> pf.sampId) & 1) == 0) {
            return refuse(why, name() + "'s prefetch " + n(i) + " samples texture " + n(pf.texId) + " with sampler " + n(pf.sampId) +
                                   ": not a texture and a sampler the FS declares");
        }
    }
    return true;
}

// The UBO descriptors a stage's ldc reads through: one per UBO ir3 counts (num_ubos, the highest constant buffer index
// it addresses plus one; the AIR front end numbers UBOs by Metal's [[buffer(n)]]), the bound buffer past its offset and
// its length in vec4, as fd6_emit_ubos writes them (fd6_const.cc:284-295). ir3 counts num_ubos as one past the highest
// block an ldc still reads (track_ubo_use, ir3_nir_analyze_ubo_ranges.c:252-263), so that one must be bound; an index
// below it may be one no ldc reads (QuartzCore's path_blit_vert_lph reads 1 and 2 and leaves 0 unbound), and an
// unbound one there gets a descriptor of size 0, which the ldc's bound check turns into zeros, rather than whatever
// the block held.
bool uboDescriptors(const Stage& s, const Bindings& b, uint64_t program, std::vector<uint32_t>* out, std::string* why) {
    auto name = [&s]() { return std::string(stageName(s)); };   // (built only for a refusal: a string a draw is an allocation a draw)
    out->clear();
    for (uint32_t u = 0; u < s.k.numUbos; u++) {
        if (s.k.constantDataUbo != 0 && u == s.k.constantDataUbo - 1) {
            // the constant data, where the program's words were uploaded (they carry it at constantDataOffset)
            uint32_t d[2];
            uboDescriptor(program + s.k.constantDataOffset, (s.k.constantDataSize + 15) / 16, d);
            out->push_back(d[0]);
            out->push_back(d[1]);
            continue;
        }
        const uint32_t bufIdx = (s.k.uboMapped && u < kMaxHwUbos) ? s.k.uboMap[u] : u;
        if (bufIdx >= b.buffers.size() || b.buffers[bufIdx].buffer == nullptr) {
            if (u + 1 == s.k.numUbos && !zeroUnboundOn()) {
                return refuse(why, name() + ": no buffer bound at index " + n(bufIdx) + " (a constant buffer it indexes)");
            }
            out->push_back(0);
            out->push_back(0);
            continue;
        }
        const Binding& x = b.buffers[bufIdx];
        // a multiple of 4, Metal's rule for a constant buffer's offset on iOS: probe 9o2 measured the ldc reading from
        // the descriptor's address as given at offsets 4, 8 and 120, not rounded to a vec4
        if (x.offset % 4 != 0 || x.offset > x.buffer->length()) {
            return refuse(why, name() + ": buffer " + n(bufIdx) + ": offset " + n(x.offset) + " is not a multiple of 4 inside it");
        }
        const uint64_t vec4s = (x.buffer->length() - x.offset + 15) / 16;
        uint32_t d[2];
        uboDescriptor(x.buffer->gpuAddress() + x.offset, uint32_t(std::min<uint64_t>(vec4s, kUboMaxVec4)), d);
        out->push_back(d[0]);
        out->push_back(d[1]);
    }
    return true;
}

// The 3D pipeline's IBO table: ONE for every graphics stage (SP_IBO, loaded into SB6_IBO; turnip loads "one packet for
// all graphics stages", tu_pipeline.cc:180-185), so a device buffer the VS and the FS both address at a Metal index must
// be the same binding in both. Each slot below the stages' SSBO counts is a buffer view over the bound buffer past its
// offset (compute's bufferIbo, 32-bit elements), every one of them bound; the table sits in the pass's kTableVsAt part.
constexpr uint32_t kGfxIboAt = kTableVsAt;
constexpr uint32_t kMaxGfxIbos = (kTableFsAt - kTableVsAt) / 64;
static_assert(kMaxGfxIbos >= kMaxVertexBuffers, "the table holds an IBO per Metal buffer index");

struct GfxIbos {
    uint32_t count = 0;
    uint64_t holeMask = 0;
    uint32_t words[kMaxGfxIbos][16];
};

bool gfxIbos(const Stage& vs, const Bindings& vsb, const Stage& fs, const Bindings& fsb, uint32_t fsBase, GfxIbos* out, std::string* why) {
    if (vs.k.numIbos == 0 && fs.k.numIbos == 0) return true;
    const Binding* chosen[kMaxGfxIbos] = {};
    bool filled[kMaxGfxIbos] = {};
    for (const auto& [s, b] : {std::pair<const Stage*, const Bindings*>{&vs, &vsb}, {&fs, &fsb}}) {
        // the FS was compiled with its [[buffer(n)]] at slot FS_BASE + n (Program::fsIboBase), and its storage images
        // at s->k.numSsbos + texIndex (ir3_image.c:50-52): the slots under FS_BASE belong to VS.
        const uint32_t base = s == &fs ? fsBase : 0;
        for (uint32_t tableSlot = base; tableSlot < s->k.numSsbos; tableSlot++) {
            const uint32_t slot = tableSlot - base;
            if (slot >= b->buffers.size() || b->buffers[slot].buffer == nullptr) {
                if (tableSlot + 1 == s->k.numSsbos && !zeroUnboundOn()) {
                    return refuse(why, std::string(stageName(*s)) + ": no buffer bound at index " + n(slot) + " (a device buffer it addresses)");
                }
                out->count = std::max(out->count, tableSlot + 1);
                continue;
            }
            const Binding& x = b->buffers[slot];
            if (x.offset % 4 != 0 || x.offset >= x.buffer->length()) {
                return refuse(why, std::string(stageName(*s)) + ": buffer " + n(slot) + ": offset " + n(x.offset) + " is not a multiple of 4 inside it");
            }
            if (chosen[tableSlot] != nullptr && (chosen[tableSlot]->buffer != x.buffer || chosen[tableSlot]->offset != x.offset)) {
                return refuse(why, "the vertex and fragment stages bind different device buffers at table slot " + n(tableSlot) +
                                       ": the 3D pipeline has one IBO table for both");
            }
            if (chosen[tableSlot] == nullptr) {
                chosen[tableSlot] = &x;
                filled[tableSlot] = true;
                out->holeMask &= ~(1ull << tableSlot);
                const uint64_t elements = (x.buffer->length() - x.offset) / 4;
                if (elements >= (1ull << 30)) {
                    return refuse(why, "buffer " + n(slot) + " is longer than a descriptor counts");
                }
                TexConst d = bufferIbo(x.buffer->gpuAddress() + x.offset, uint32_t(elements));
                memcpy(out->words[tableSlot], d.dword, sizeof d.dword);
            }
            out->count = std::max(out->count, tableSlot + 1);
        }
        // Storage images (DSP-12): Metal [[texture(i)]] declared write/read_write sits at IBO numSsbos + i.
        for (uint32_t tableSlot = s->k.numSsbos; tableSlot < s->k.numIbos; tableSlot++) {
            const uint32_t i = tableSlot - s->k.numSsbos;
            if (i < kMaxTextureSlots && s->k.textures[i].kind == kTexImage) {
                const KernelTexture& kt = s->k.textures[i];
                if (i >= b->textures.size() || b->textures[i] == nullptr) {
                    return refuse(why, std::string(stageName(*s)) + ": no texture bound at index " + n(i) + " (an image it addresses)");
                }
                const Texture* tex = b->textures[i];
                const bool storable = tex->type() == TextureType::k2D || tex->type() == TextureType::k2DArray ||
                                      tex->type() == TextureType::k3D || tex->type() == TextureType::k1DArray;
                if (!tex->isShaped(kt) || !storable) {
                    return refuse(why, std::string(stageName(*s)) + " addresses texture " + n(i) + " as an image of type " + n(uint32_t(tex->type())) +
                                           ": 2D, 2D-array, 3D and 1D-array images are served in a draw");
                }
                if (kt.element != tex->info().element) {
                    return refuse(why, "texture " + n(i) + " is " + tex->info().name + " (" + elementOf(tex->info().element) + "); " + stageName(*s) +
                                           " stores through it as texture<" + elementOf(kt.element) + ">");
                }
                if (tex->compressed()) {
                    return refuse(why, std::string(stageName(*s)) + " stores through texture " + n(i) + " which is UBWC-compressed: linear storage images only");
                }
                if (filled[tableSlot]) {
                    return refuse(why, "the vertex and fragment stages collide at 3D IBO table slot " + n(tableSlot));
                }
                TexConst d = tex->storageDescriptor();
                memcpy(out->words[tableSlot], d.dword, sizeof d.dword);
                filled[tableSlot] = true;
                out->holeMask &= ~(1ull << tableSlot);
            } else if (!filled[tableSlot]) {
                out->holeMask |= (1ull << tableSlot);
            }
            out->count = std::max(out->count, tableSlot + 1);
        }
    }
    for (uint32_t i = 0; i < out->count; i++) {
        if (!filled[i]) memset(out->words[i], 0, 64);
    }
    return true;
}

// Colour attachment 0's blend as RB_MRT_CONTROL[0] and RB_MRT_BLEND_CONTROL[0] hold it (tu6_emit_blend,
// tu_pipeline.cc:2975-3063): MTLBlendOperation's numbers are VkBlendOp's, which turnip passes through as the opcode
// (tu6_blend_op, tu_util.h:288-291); MTLBlendFactor goes through the table below onto adreno_rb_blend_factor, the
// way tu6_blend_factor maps Vulkan's (tu_util.h:246-271); MTLColorWriteMask's bits run Red 8 .. Alpha 1, the
// component enable's Red 1 .. Alpha 8.
// (redfin ws-hm-ubwc) HM_BLEND_OPT (default 0): replace-equivalent blends encoded as plain writes (blendWords)
std::atomic<int> gBlendOpt{-1};   // -1: not read yet
bool blendOptOn() {
    int v = gBlendOpt.load(std::memory_order_relaxed);
    if (v < 0) {
        const char* e = getenv("HM_BLEND_OPT");
        v = e != nullptr && atoi(e) != 0 ? 1 : 0;
        gBlendOpt.store(v, std::memory_order_relaxed);
    }
    return v != 0;
}
std::atomic<uint64_t> gBlendsMadeWrites{0};   // ...how many draws' targets it turned (HM_PROF: hakios_metal_ubwc_counts [0])

// (ws-hm-sbar) HM_FETCH_ORDER: how a framebuffer-fetching draw in a SYSMEM pass is ordered after what was drawn before it.
//   0 (default, as ws-hm-ubwc2) every fetching draw gets the full barrier (WFI, CCU colour flush waited for,
//     CACHE_INVALIDATE, WFI): the whole GPU drains before each one, mid full-screen pass included
//   1 a fetching draw right after another fetching draw of the same pass gets no barrier and runs with
//     GRAS_SC_CNTL.SINGLE_PRIM_MODE = FLUSH_PER_OVERLAP_AND_OVERWRITE (turnip's sysmem rule for a raster-order feedback loop,
//     tu_pipeline.cc); the first fetching draw after a non-fetching one keeps the barrier (GMEM's afterFetch rule)
//   2 as 1, and the barrier only for the first fetching draw of a pass (every later one: the hardware's overlap flush alone)
// Counted for HM_PROF (hakios_metal_fetch_counts): barriers encoded, fetching draws ordered without one.
std::atomic<int> gEnvFetchOrder{-999}, gEnvFetchLight{-999}, gEnvBarrierLight{-999}, gEnvFetchGranX{-999}, gEnvFetchGranY{-999};
int fetchOrderModeEnv() {
    int v = gEnvFetchOrder.load(std::memory_order_relaxed);
    if (v == -999) {
        const char* e = getenv("HM_FETCH_ORDER");
        v = e != nullptr && e[0] != 0 ? atoi(e) : 0;
        gEnvFetchOrder.store(v, std::memory_order_relaxed);
    }
    return v;
}
// (GPU-35) HM_FETCH_LIGHT=1: match Turnip tu6_emit_flushes<A6XX> for sysmem fbRead barriers
// (PC_CCU_FLUSH_COLOR_TS + CACHE_INVALIDATE + WFI; no leading WFI, no DRAM CP_WAIT_REG_MEM polling)
int fetchLightModeEnv() {
    int v = gEnvFetchLight.load(std::memory_order_relaxed);
    if (v == -999) {
        const char* e = getenv("HM_FETCH_LIGHT");
        v = e != nullptr && e[0] != 0 ? atoi(e) : 0;
        gEnvFetchLight.store(v, std::memory_order_relaxed);
    }
    return v;
}
// (GPU-35) HM_BARRIER_LIGHT=1: match Turnip tu6_emit_flushes<A6XX> for inter-pass encodeBarrier() and clearStream()
// (PC_CCU_FLUSH_*_TS + CACHE_INVALIDATE/CCU_INVALIDATE + WFI; no leading WFI, no DRAM CP_WAIT_REG_MEM polling)
bool barrierLightOn() {
    int v = gEnvBarrierLight.load(std::memory_order_relaxed);
    if (v == -999) {
        const char* e = getenv("HM_BARRIER_LIGHT");
        v = e != nullptr && e[0] != 0 && atoi(e) != 0 ? 1 : 0;
        gEnvBarrierLight.store(v, std::memory_order_relaxed);
    }
    return v != 0;
}
// (GPU-35) HM_FETCH_GRANULE=WxH (default 64x16): alignment granule for HM_FETCH_ORDER=3 disjoint-rect UBWC barrier elision
void fetchGranule(int32_t* gx, int32_t* gy) {
    int x = gEnvFetchGranX.load(std::memory_order_relaxed), y = gEnvFetchGranY.load(std::memory_order_relaxed);
    if (x == -999) {
        x = 64, y = 16;
        if (const char* e = getenv("HM_FETCH_GRANULE"); e != nullptr && e[0] != 0) {
            unsigned w = 0, h = 0;
            if (sscanf(e, "%ux%u", &w, &h) == 2 && w >= 16 && h >= 4) x = int32_t(w), y = int32_t(h);
        }
        gEnvFetchGranX.store(x, std::memory_order_relaxed);
        gEnvFetchGranY.store(y, std::memory_order_relaxed);
    }
    *gx = x, *gy = y;
}
std::atomic<uint64_t> gFetchBarriers{0}, gFetchOrdered{0};

struct BlendWords {
    bool enabled;
    uint32_t mrtControl, mrtBlendControl;
};

bool blendWords(const ColorBlend& b, const FormatInfo& f, BlendWords* out, std::string* why) {
    static const adreno_rb_blend_factor kFactor[] = {
        FACTOR_ZERO, FACTOR_ONE, FACTOR_SRC_COLOR, FACTOR_ONE_MINUS_SRC_COLOR, FACTOR_SRC_ALPHA, FACTOR_ONE_MINUS_SRC_ALPHA,
        FACTOR_DST_COLOR, FACTOR_ONE_MINUS_DST_COLOR, FACTOR_DST_ALPHA, FACTOR_ONE_MINUS_DST_ALPHA, FACTOR_SRC_ALPHA_SATURATE,
        FACTOR_CONSTANT_COLOR, FACTOR_ONE_MINUS_CONSTANT_COLOR, FACTOR_CONSTANT_ALPHA, FACTOR_ONE_MINUS_CONSTANT_ALPHA,
        // 15 to 18, the second source colour of dual-source blending ([[color(0), index(1)]]), as tu6_blend_factor maps them
        FACTOR_SRC1_COLOR, FACTOR_ONE_MINUS_SRC1_COLOR, FACTOR_SRC1_ALPHA, FACTOR_ONE_MINUS_SRC1_ALPHA,
    };
    if (b.writeMask > 0xf) {
        return refuse(why, "a colour write mask of " + n(b.writeMask) + ": MTLColorWriteMask has the four bits Red 8, Green 4, Blue 2, Alpha 1");
    }
    uint32_t components = 0;
    for (uint32_t c = 0; c < 4; c++) {
        if (b.writeMask & (8u >> c)) components |= 1u << c;
    }
    *out = BlendWords{};
    out->enabled = b.enabled;
    // (redfin ws-hm-ubwc) HM_BLEND_OPT=1: a blend that is a plain write -- One and Zero with Add, colour and alpha --
    // encoded as none: the RB reads the destination for every blended fragment whatever the factors (RB_MRT_CONTROL
    // BLEND), and src * 1 + dst * 0 is src. 0 (default): as Metal asked.
    if (b.enabled && blendOptOn() && b.srcRgb == 1 && b.dstRgb == 0 && b.srcAlpha == 1 && b.dstAlpha == 0 && b.rgbOp == 0 && b.alphaOp == 0) {
        out->enabled = false;
        gBlendsMadeWrites.fetch_add(1, std::memory_order_relaxed);
    }
    out->mrtControl = rbMrtControl(components);
    if (!out->enabled) {
        return true;   // RB_MRT_BLEND_CONTROL 0 as turnip writes it for an attachment that does not blend
    }
    if (f.element != kElemFloat) {
        return refuse(why, std::string("blending into ") + f.name + ": an integer format has no blend (Metal refuses the pipeline too)");
    }
    const uint32_t factors[4] = {b.srcRgb, b.dstRgb, b.srcAlpha, b.dstAlpha};
    static const char* const kWhich[4] = {"source RGB", "destination RGB", "source alpha", "destination alpha"};
    for (int i = 0; i < 4; i++) {
        if (factors[i] > 18) {
            return refuse(why, std::string("the ") + kWhich[i] + " blend factor " + n(factors[i]) + ": MTLBlendFactor runs 0 to 18");
        }
    }
    if (b.rgbOp > 4 || b.alphaOp > 4) {
        return refuse(why, "blend operation " + n(b.rgbOp > 4 ? b.rgbOp : b.alphaOp) + ": MTLBlendOperation runs Add 0 to Max 4");
    }
    out->mrtControl |= A6XX_RB_MRT_CONTROL_BLEND | A6XX_RB_MRT_CONTROL_BLEND2;
    out->mrtBlendControl = A6XX_RB_MRT_BLEND_CONTROL_RGB_SRC_FACTOR(kFactor[b.srcRgb]) |
                           A6XX_RB_MRT_BLEND_CONTROL_RGB_BLEND_OPCODE(a3xx_rb_blend_opcode(b.rgbOp)) |
                           A6XX_RB_MRT_BLEND_CONTROL_RGB_DEST_FACTOR(kFactor[b.dstRgb]) |
                           A6XX_RB_MRT_BLEND_CONTROL_ALPHA_SRC_FACTOR(kFactor[b.srcAlpha]) |
                           A6XX_RB_MRT_BLEND_CONTROL_ALPHA_BLEND_OPCODE(a3xx_rb_blend_opcode(b.alphaOp)) |
                           A6XX_RB_MRT_BLEND_CONTROL_ALPHA_DEST_FACTOR(kFactor[b.dstAlpha]);
    return true;
}

// The fill itself, between the pass begin and the draw state (clear_sysmem_attachment, tu_clear_blit.cc:4402-4444,
// with r2d_setup_common :455-521, r2d_coords :145-163, r2d_clear_value, r2d_dst :396-413, r2d_run :551-570): the
// render area is the whole target, as a Metal Clear covers the attachment whatever the scissor. Then what
// tu_clear_sysmem_attachment does after it (:4480-4489): the colour CCU cleaned (PC_CCU_FLUSH_COLOR_TS in the
// 4-word form, waited for, as the tail does it) and invalidated, a WFI -- so that the draw's colour writes, which go
// through the same CCU, start after the fill landed.
void fillStream(pm4::Stream& stream, const Texture& target, const ClearWords& c, a6xx_tile_mode tile, uint32_t level = 0, uint32_t slice = 0) {
    const FormatInfo& f = target.info();
    const TextureLevel L = target.level(level);
    // (a multisample target is filled as the wider texture its memory is: every sample of every pixel the colour. A tiled
    // one -- a multisample depth -- whole rows of its pitch and its rows to 16: the fill is one value, so covering every
    // byte of the layout is right however its tiles order the samples)
    const bool wholeLayout = tile != TILE6_LINEAR && target.samples() > 1;
    const uint32_t W = wholeLayout ? uint32_t(L.pitch / f.bytesPerPixel) : L.width * target.samples();
    const uint32_t H = wholeLayout ? (L.height + 15) / 16 * 16 : L.height;
    const uint64_t at = target.levelAddress(level) + (slice != 0 ? uint64_t(slice) * target.sliceBytes() : 0);
    const uint32_t blit = rb2dBlitCntlClear(colorFmt(f), c.ifmt);
    reg(stream, REG_A6XX_RB_2D_UNKNOWN_8C01, 0);
    reg(stream, REG_A6XX_RB_2D_BLIT_CNTL, blit);
    reg(stream, REG_A6XX_GRAS_2D_BLIT_CNTL, blit);
    reg(stream, REG_A6XX_SP_2D_DST_FORMAT, sp2dDstFormat(colorFmt(f), f.element == kElemInt, f.element == kElemUint, f.srgb));
    regs(stream, REG_A6XX_GRAS_2D_DST_TL, {regXY(0, 0), regXY(W - 1, H - 1)});
    regs(stream, REG_A6XX_RB_2D_SRC_SOLID_C0, {c.value[0], c.value[1], c.value[2], c.value[3]});
    if (target.compressed()) {
        // (redfin hmv2) a Clear of a UBWC target (HM_UBWC_RT): r2d_dst over a UBWC view as the copy into one does it --
        // TILE6_3, WZYX (the CCU ignores the swap of a tiled layout: fd6_pipe2swap), FLAGS and the flag buffer; the
        // colour's channels go in component order, so the bytes land as the RB's own writes and the TP's WZYX read them
        regs(stream, REG_A6XX_RB_2D_DST_INFO, {rb2dDstInfo(colorFmt(f), TILE6_3, WZYX, f.srgb) | A6XX_RB_2D_DST_INFO_FLAGS, uint32_t(at), uint32_t(at >> 32),
                                                A6XX_RB_2D_DST_PITCH(uint32_t(L.pitch))});
        regs(stream, REG_A6XX_RB_2D_DST_FLAGS, {uint32_t(target.flagAddress()), uint32_t(target.flagAddress() >> 32), A6XX_RB_2D_DST_FLAGS_PITCH(target.flagPitch())});
    } else {
        regs(stream, REG_A6XX_RB_2D_DST_INFO, {rb2dDstInfo(colorFmt(f), tile, f.swap, f.srgb), uint32_t(at), uint32_t(at >> 32), A6XX_RB_2D_DST_PITCH(uint32_t(L.pitch))});
        regs(stream, REG_A6XX_RB_2D_DST_FLAGS, {0, 0, 0});
    }
    command1(stream, CP_BLIT, cpBlit0(BLIT_OP_SCALE));
}

void clearStream(pm4::Stream& stream, const Texture& target, const ClearWords& c, uint64_t ts, uint32_t level = 0, uint32_t slice = 0) {
    fillStream(stream, target, c, TILE6_LINEAR, level, slice);
    eventTimestamp(stream, PC_CCU_FLUSH_COLOR_TS, ts, kClearFlushValue, false);
    if (!barrierLightOn()) waitForWord(stream, ts, kClearFlushValue);
    event(stream, PC_CCU_INVALIDATE_COLOR);
    stream.waitForIdle();
}

// A depth Clear: the same fill into the depth texture as Z32_FLOAT is cleared (r2d_clear_value's R2D_FLOAT32 branch:
// the depth's float bits in SOLID_C0; the 2D engine sees FMT6_32_FLOAT, TILE6_3 as the image is laid out), then what
// tu_clear_sysmem_attachment does after a depth clear (tu_clear_blit.cc:4480-4483): the colour CCU cleaned -- the 2D
// engine writes through it -- and the depth CCU cleaned and invalidated, so the draw's depth test reads the fill
void depthClearStream(pm4::Stream& stream, const Texture& depth, double clearDepth, uint64_t table, uint32_t level = 0, uint32_t slice = 0) {
    ClearWords c{};
    c.ifmt = R2D_FLOAT32;
    c.value[0] = fui(float(clearDepth));
    fillStream(stream, depth, c, TILE6_3, level, slice);
    eventTimestamp(stream, PC_CCU_FLUSH_COLOR_TS, table + kTableDepthClearFlushAt, kDepthClearFlushValue, false);
    waitForWord(stream, table + kTableDepthClearFlushAt, kDepthClearFlushValue);
    eventTimestamp(stream, PC_CCU_FLUSH_DEPTH_TS, table + kTableDepthClearDepthFlushAt, kDepthClearDepthFlushValue, false);
    waitForWord(stream, table + kTableDepthClearDepthFlushAt, kDepthClearDepthFlushValue);
    event(stream, PC_CCU_INVALIDATE_DEPTH);
    stream.waitForIdle();
}

// A stencil Clear: the S8 plane filled as an 8-bit integer image (r2d_clear_value's S8_UINT branch: the value in
// SOLID_C0, FMT6_8_UINT through R2D_INT8, TILE6_3 as the plane is laid out), then the colour CCU and the depth CCU
// cleaned -- the depth CCU holds stencil -- and the depth one invalidated, as depthClearStream does
void stencilClearStream(pm4::Stream& stream, const Texture& t, uint32_t value, uint64_t table) {
    const uint32_t W = t.width(), H = t.height();
    const uint32_t blit = rb2dBlitCntlClear(FMT6_8_UINT, R2D_INT8);
    const uint64_t at = t.gpuAddress() + t.stencilOffset();
    reg(stream, REG_A6XX_RB_2D_UNKNOWN_8C01, 0);
    reg(stream, REG_A6XX_RB_2D_BLIT_CNTL, blit);
    reg(stream, REG_A6XX_GRAS_2D_BLIT_CNTL, blit);
    reg(stream, REG_A6XX_SP_2D_DST_FORMAT, sp2dDstFormat(FMT6_8_UINT, false, true, false));
    regs(stream, REG_A6XX_GRAS_2D_DST_TL, {regXY(0, 0), regXY(W - 1, H - 1)});
    regs(stream, REG_A6XX_RB_2D_SRC_SOLID_C0, {value & 0xffu, 0, 0, 0});
    regs(stream, REG_A6XX_RB_2D_DST_INFO, {rb2dDstInfo(FMT6_8_UINT, TILE6_3, WZYX, false), uint32_t(at), uint32_t(at >> 32), A6XX_RB_2D_DST_PITCH(uint32_t(t.stencilPitch()))});
    regs(stream, REG_A6XX_RB_2D_DST_FLAGS, {0, 0, 0});
    command1(stream, CP_BLIT, cpBlit0(BLIT_OP_SCALE));
    eventTimestamp(stream, PC_CCU_FLUSH_COLOR_TS, table + kTableStencilClearFlushAt, kStencilClearFlushValue, false);
    waitForWord(stream, table + kTableStencilClearFlushAt, kStencilClearFlushValue);
    eventTimestamp(stream, PC_CCU_FLUSH_DEPTH_TS, table + kTableStencilClearDepthFlushAt, kStencilClearDepthFlushValue, false);
    waitForWord(stream, table + kTableStencilClearDepthFlushAt, kStencilClearDepthFlushValue);
    event(stream, PC_CCU_INVALIDATE_DEPTH);
    stream.waitForIdle();
}

// the depth attachment's Clear and the stencil attachment's, each when asked for (tu_clear_sysmem_attachment, each aspect in turn)
void zsClears(pm4::Stream& stream, const RenderPass& pass, uint64_t table, uint32_t skip = 0) {
    if (pass.depth != nullptr && pass.depthLoad == LoadAction::kClear && !((skip >> 8) & 1)) {
        depthClearStream(stream, *pass.depth, pass.clearDepth, table, pass.depthLevel, pass.depthSlice);
    }
    if (pass.stencil != nullptr && pass.stencilLoad == LoadAction::kClear && !((skip >> 9) & 1)) {
        stencilClearStream(stream, *pass.stencil, pass.clearStencil, table);
    }
}

// gl_frag_result / gl_varying_slot numbers the Stage tables carry (Mesa shader_enums.h:987): FRAG_RESULT_DATA0 is 4
constexpr uint8_t kFragResultData0 = 4;


// the table word attachment I's Clear waits on (render.hpp: kTableMoreClearFlushAt says why each has its own)
uint64_t clearFlushAt(uint64_t table, uint32_t i) { return table + (i == 0 ? kTableClearFlushAt : kTableMoreClearFlushAt + 4 * (i - 1)); }

// The colour targets and the pass's actions, for a draw and for a pass with no draw alike; the colour of a Clear is
// packed apart (clearWords), since only a Clear has one. Every attachment set is held to the same rules, and those past
// 0 to attachment 0's size: the window is one rectangle for all of them.
bool checkTarget(const RenderPass& pass, std::string* why) {
    if (firstAttachment(pass) == nullptr) {
        return refuse(why, "a render pass with no attachment at all: nothing to draw into");
    }
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const Attachment a = attachmentOf(pass, i);
        if (a.texture == nullptr) continue;
        const Texture& t = *a.texture;
        const FormatInfo& f = t.info();
        // (attachment 0's sentences are the ones a single target always had; a later one's name its index)
        const std::string which = "colour attachment " + n(i), of = i == 0 ? std::string() : " of " + which, at = i == 0 ? std::string() : which + ": ";
        if (f.xr != 0) {
            return refuse(why, at + "a " + f.name + " texture as a colour attachment: the extended-range formats are sampled alone (no A6xx format writes them)");
        }
        if ((t.usage() & kTextureUsageRenderTarget) == 0) {
            return refuse(why, "the " + n(t.width()) + " x " + n(t.height()) + " " + f.name + " texture" + of +
                                   " was made without render-target usage (MTLTextureUsageRenderTarget, 4); a draw needs it");
        }
        if (t.type() != TextureType::k2D && t.type() != TextureType::k2DMultisample && t.type() != TextureType::k2DArray && t.type() != TextureType::kCube &&
            t.type() != TextureType::k3D && t.type() != TextureType::kCubeArray) {
            return refuse(why, at + "a colour attachment of texture type " + n(uint32_t(t.type())) +
                                   ": 2D (2), 2D multisample (4), a 2D array's layer (3), a cube's or cube array's face (5, 6) and a 3D texture's plane (7) are served");
        }
        // a slice of a 2D array, a cube (array) or a 3D texture (Texture::depth() counts them all: layers, faces, planes)
        const uint32_t slices = (t.type() == TextureType::k2DArray || t.type() == TextureType::kCube || t.type() == TextureType::kCubeArray ||
                                 t.type() == TextureType::k3D) ? t.depth() : 1;
        if (a.slice >= slices) {
            return refuse(why, at + "slice " + n(a.slice) + " of a texture of " + n(slices));
        }
        if (!rbMrtPitchValid(uint32_t(t.bytesPerRow())) || t.buffer()->length() >= (1ull << 32)) {
            return refuse(why, at + "the target's pitch of " + n(t.bytesPerRow()) + " bytes or its " + n(t.buffer()->length()) +
                                   " bytes do not fit RB_MRT_PITCH / RB_MRT_ARRAY_PITCH");
        }
        if (a.load != LoadAction::kLoad && a.load != LoadAction::kDontCare && a.load != LoadAction::kClear) {
            return refuse(why, at + "load action " + n(uint32_t(a.load)) + ": MTLLoadAction is DontCare (0), Load (1) or Clear (2)");
        }
        // DontCare is served as a Store: in sysmem the RB writes the target's memory as it draws, and what DontCare
        // allows -- the contents undefined after the pass -- includes keeping them
        if (a.store != StoreAction::kStore && a.store != StoreAction::kDontCare) {
            return refuse(why, at + "store action " + n(uint32_t(a.store)) + ": Store (1) and DontCare (0) are served");
        }
        if (f.depth) {
            return refuse(why, std::string("a ") + f.name + " texture as " + which + ": a depth format is the depth attachment's");
        }
        if (a.level >= t.levels()) {
            return refuse(why, which + " names mip level " + n(a.level) + " of a texture of " + n(t.levels()));
        }
        if (t.samples() != firstAttachment(pass)->samples()) {
            return refuse(why, which + " has " + n(t.samples()) + " sample(s) beside another attachment's " + n(firstAttachment(pass)->samples()) +
                                   ": a pass's attachments share one sample count");
        }
        // (attachments of different sizes are Metal's to allow: the window is the smallest of them, windowOf below)
    }
    if (pass.depth != nullptr) {
        const Texture& d = *pass.depth;
        if (!d.info().depth) {
            return refuse(why, std::string("a ") + d.info().name + " texture as the depth attachment: Depth32Float (252) and Depth16Unorm (250) are served");
        }
        if (d.samples() != firstAttachment(pass)->samples()) {
            return refuse(why, "a depth attachment of " + n(d.samples()) + " sample(s) beside colour of " + n(firstAttachment(pass)->samples()) +
                                   ": a pass's attachments share one sample count");
        }
        if ((d.usage() & kTextureUsageRenderTarget) == 0) {
            return refuse(why, "the depth texture was made without render-target usage (MTLTextureUsageRenderTarget, 4)");
        }
        const Attachment c = attachmentOf(pass, 0).texture != nullptr ? attachmentOf(pass, 0) : Attachment{nullptr, 0, LoadAction::kLoad, StoreAction::kStore, nullptr, 0};
        if (pass.depthLevel >= d.levels()) {
            return refuse(why, "the depth attachment names mip level " + n(pass.depthLevel) + " of a texture of " + n(d.levels()));
        }
        const TextureLevel DL = d.level(pass.depthLevel);
        // a depth larger than the colour is drawn in the colour's window (windowOf: the smallest attachment): Metal's
        // validation asks for one size, and sokol hands Apple's Metal a level-0 depth beside a smaller colour level
        // (its depth attachment never names a level), which Apple's GPUs draw. A smaller depth would leave pixels of
        // the window without one.
        if (c.texture != nullptr && (DL.width < c.texture->level(c.level).width || DL.height < c.texture->level(c.level).height)) {
            return refuse(why, "a " + n(DL.width) + " x " + n(DL.height) + " depth attachment (level " + n(pass.depthLevel) + ") beside a " +
                                   n(c.texture->level(c.level).width) + " x " + n(c.texture->level(c.level).height) + " colour attachment (level " + n(c.level) +
                                   "): a depth attachment smaller than the colour leaves pixels without one");
        }
        if ((d.bytesPerRow() >> A6XX_RB_DEPTH_BUFFER_PITCH__SCALE) > A6XX_RB_DEPTH_BUFFER_PITCH__MASK || d.buffer()->length() >= (1ull << 32)) {
            return refuse(why, "the depth texture's pitch of " + n(d.bytesPerRow()) + " bytes or its " + n(d.buffer()->length()) +
                                   " bytes do not fit RB_DEPTH_BUFFER_PITCH / ARRAY_PITCH");
        }
        // (a depth array's layer, one of its own; anything else has the one)
        const uint32_t depthLayers = d.type() == TextureType::k2DArray ? d.depth() : 1;
        if (pass.depthSlice >= depthLayers) {
            return refuse(why, "depth slice " + n(pass.depthSlice) + " of a depth texture of " + n(depthLayers) + " layer(s)");
        }
        if (pass.depthLoad != LoadAction::kLoad && pass.depthLoad != LoadAction::kDontCare && pass.depthLoad != LoadAction::kClear) {
            return refuse(why, "depth load action " + n(uint32_t(pass.depthLoad)) + ": MTLLoadAction is DontCare (0), Load (1) or Clear (2)");
        }
        if (pass.depthStore != StoreAction::kStore && pass.depthStore != StoreAction::kDontCare) {
            return refuse(why, "depth store action " + n(uint32_t(pass.depthStore)) + ": DontCare (0) and Store (1) are served");
        }
        if (pass.depthLoad == LoadAction::kClear && !(pass.clearDepth >= 0.0 && pass.clearDepth <= 1.0)) {
            return refuse(why, "a clear depth of " + std::to_string(pass.clearDepth) + ": Metal's clearDepth is 0 to 1");
        }
    }
    if (pass.stencil != nullptr) {
        if (pass.stencil != pass.depth || !pass.stencil->info().stencil) {
            return refuse(why, "a stencil attachment that is not the depth attachment's own Depth32Float_Stencil8 texture: the S8 plane of that one texture is what is served");
        }
        if (pass.stencilLoad != LoadAction::kLoad && pass.stencilLoad != LoadAction::kDontCare && pass.stencilLoad != LoadAction::kClear) {
            return refuse(why, "stencil load action " + n(uint32_t(pass.stencilLoad)) + ": MTLLoadAction is DontCare (0), Load (1) or Clear (2)");
        }
        if (pass.stencilStore != StoreAction::kStore && pass.stencilStore != StoreAction::kDontCare) {
            return refuse(why, "stencil store action " + n(uint32_t(pass.stencilStore)) + ": DontCare (0) and Store (1) are served");
        }
    }
    return true;
}

// the Clear words of every set attachment that asks for a Clear (the rest left zero)
bool clearsOf(const RenderPass& pass, ClearWords out[kMaxColorOutputs], std::string* why) {
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const Attachment a = attachmentOf(pass, i);
        out[i] = ClearWords{};
        if (a.texture != nullptr && a.load == LoadAction::kClear && !clearWords(a.texture->info(), a.clearColor, &out[i], why)) {
            return i == 0 ? false : refuse(why, "colour attachment " + n(i) + ": " + *why);
        }
    }
    return true;
}

bool anyColorClear(const RenderPass& pass) {
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const Attachment a = attachmentOf(pass, i);
        if (a.texture != nullptr && a.load == LoadAction::kClear) return true;
    }
    return false;
}

// the fills, attachment by attachment as turnip clears them (tu_clear_sysmem_attachment per attachment), each waited for
// on its own word
void clearAll(pm4::Stream& stream, const RenderPass& pass, const ClearWords c[kMaxColorOutputs], uint64_t table, uint32_t skip = 0) {
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const Attachment a = attachmentOf(pass, i);
        if (a.texture != nullptr && a.load == LoadAction::kClear && !((skip >> i) & 1)) clearStream(stream, *a.texture, c[i], clearFlushAt(table, i), a.level, a.slice);
    }
}

// the table's words the stream addresses, zeroed before the GPU sees them
void tableStart(uint8_t* tableCpu) {
    memset(tableCpu + kTableTimestampsAt, 0, kTableZeroedBytes);   // the tail's and the clears' values: 0 until the events write them
    writeBorderColors(tableCpu + kTableBorderColorAt);     // the entries a sampler's BCOLOR names (the batch start points the TP here)
    memset(tableCpu + kTableHoleAt, 0, 64);
}

// steps 1 to 3 of a pass: the batch start, the CCU set to sysmem, the pass begin -- what a draw and a Clear without a
// draw both need before the 2D engine or the 3D pipe writes the target
void passStart(pm4::Stream& stream, uint32_t W, uint32_t H, uint64_t table, const Options& o) {
    // 1. batch start: fd6_emit_restore (fd6_emit.cc:1090-1160) with turnip's tu6_init_hw as the second witness
    // (tu_cmd_buffer.cc:1584-1660): CP_SET_MODE 0; the three invalidates (fd6_cache_inv, fd6_emit.h:271-276; turnip's A6XX
    // path has CACHE_INVALIDATE alone, the kernel already emits both CCU invalidates per submit); HLSQ_INVALIDATE_CMD;
    // a WFI; the static tables a6xx.hpp documents, in Gallium's order; CP_SET_DRAW_STATE disable-all (no state
    // group is left pending by a previous owner of the GPU, and r3d needs none active: tu_clear_blit.cc:3960-3967); the
    // 32 VFD_FETCH sizes zeroed so a stale BASE is never fetched; the two border colour bases at the table's zero entry.
    // Where the two witnesses' tables differ the table keeps fd6's (SP_FLOAT_CNTL F16_NO_INF, GRAS_UNKNOWN_8110 2);
    // both are --bisect items the lead must run.
    if (o.batchStart) {
        command1(stream, CP_SET_MODE, 0);
        event(stream, PC_CCU_INVALIDATE_COLOR);
        event(stream, PC_CCU_INVALIDATE_DEPTH);
        event(stream, CACHE_INVALIDATE);
        reg(stream, REG_A6XX_HLSQ_INVALIDATE_CMD, hlsqInvalidateCmdAll());
        stream.waitForIdle();
        for (const RegWrite& w : kStaticState) reg(stream, w.reg, staticValue(w, chip()));   // (redfin) the chip's magic values
        {
            uint32_t w[3] = {setDrawState0(0, CP_SET_DRAW_STATE__0_DISABLE_ALL_GROUPS, 0), 0, 0};
            stream.packet(CP_SET_DRAW_STATE, w, 3);
        }
        for (const RegWrite& w : kStaticStateAfterDrawState) reg(stream, w.reg, w.value);
        for (uint32_t i = 0; i < kVfdFetchCount; i++) reg(stream, vfdFetchSize(i), 0);
        reg64(stream, REG_A6XX_SP_TP_BORDER_COLOR_BASE_ADDR, table + kTableBorderColorAt);
        reg64(stream, REG_A6XX_SP_PS_TP_BORDER_COLOR_BASE_ADDR, table + kTableBorderColorAt);
        for (const RegWrite& w : kStaticStateTail) reg(stream, w.reg, w.value);
    }
    // 2. RB_CCU_CNTL for sysmem after a WFI ("isn't pipelined", tu_cmd_buffer.cc:373-377; fd6_emit.cc:828 "early a6xx
    // needed this"): 0x10000000 in both witnesses (rbCcuCntlSysmem); bit 2, CONCURRENT_RESOLVE, is what hakios's kernel
    // wrote at boot (hakios.adreno.c:2904) and Mesa never sets for this chip -- the switch is the bisect's
    if (o.ccuCntl) {
        stream.waitForIdle();
        reg(stream, REG_A6XX_RB_CCU_CNTL, rbCcuCntlSysmem(chip()) | (o.ccuConcurrentResolve ? A6XX_RB_CCU_CNTL_CONCURRENT_RESOLVE : 0u));
    }
    // fd6's LRZ_FLUSH at the start of a sysmem pass (fd6_gmem.cc:2001); turnip has none here. Under lrzOff with the LRZ
    // registers below, since it is the LRZ it flushes
    if (o.lrzOff) {
        event(stream, LRZ_FLUSH);
    }
    // 3. pass begin (tu6_sysmem_render_begin, tu_cmd_buffer.cc:2093-2142; fd6_emit_sysmem_prep, fd6_gmem.cc:2020-2056):
    // the window scissor is the whole target (BR inclusive: tu6_emit_window_scissor :736-747), GRAS_2D_RESOLVE_CNTL_1/2
    // beside it (:745-746), the four A6XX window offsets 0 (set_window_offset, fd6_gmem.cc:1223-1235; turnip's
    // A7XX_SP_PS_2D_WINDOW_OFFSET is not copied), GRAS/RB_BIN_CONTROL with BUFFERS_IN_SYSMEM and no bins (0x00c00000 as
    // fd6 and r3d; 0x03c00000 with turnip's LRZ feedback mask under binControlLrzFeedback), RB_BIN_CONTROL2 0, the
    // RM6_DIRECT_RENDER marker, CP_SKIP_IB2_ENABLE_GLOBAL 0, CP_SET_VISIBILITY_OVERRIDE 1 (what makes a draw without a
    // visibility stream legal), CP_SET_MODE 0. VPC_SO_DISABLE stays at the static table's 1 (turnip's; fd6 writes 0
    // here, fd6_gmem.cc:2053): not switchable in render::Options, named for the lead.
    if (o.passBegin) {
        regs(stream, REG_A6XX_GRAS_SC_WINDOW_SCISSOR_TL, {regXY(0, 0), regXY(W - 1, H - 1)});
        regs(stream, REG_A6XX_GRAS_2D_RESOLVE_CNTL_1, {regXY(0, 0), regXY(W - 1, H - 1)});
        reg(stream, REG_A6XX_RB_WINDOW_OFFSET, regXY(0, 0));
        reg(stream, REG_A6XX_RB_WINDOW_OFFSET2, regXY(0, 0));
        reg(stream, REG_A6XX_SP_WINDOW_OFFSET, regXY(0, 0));
        reg(stream, REG_A6XX_SP_TP_WINDOW_OFFSET, regXY(0, 0));
        // (redfin) the LRZ feedback mask only where the chip has lrz feedback: NONE on an A620
        const bool lrzFeedback = o.binControlLrzFeedback && chip().hasLrzFeedback;
        reg(stream, REG_A6XX_GRAS_BIN_CONTROL, binControlSysmem(lrzFeedback));
        reg(stream, REG_A6XX_RB_BIN_CONTROL, binControlSysmem(lrzFeedback));
        reg(stream, REG_A6XX_RB_BIN_CONTROL2, 0);
    }
    if (o.marker) {
        command1(stream, CP_SET_MARKER, setMarker0(RM6_DIRECT_RENDER));
    }
    if (o.passBegin) {
        command1(stream, CP_SKIP_IB2_ENABLE_GLOBAL, 0);
        command1(stream, CP_SET_VISIBILITY_OVERRIDE, 1);
        command1(stream, CP_SET_MODE, 0);
    }
}

void passTail(pm4::Stream& stream, uint64_t table, const Options& o, bool depth = false) {
    // 19. the tail: a WFI (as compute's), then what puts the colour in memory -- PC_CCU_FLUSH_COLOR_TS as a 4-word event
    // writing 1 (turnip's form, tu_cmd_buffer.cc:48-70, with a value where turnip writes a dummy) and a wait for it
    // (neither witness waits: both let the kernel's fence follow; the kernel's own fence here has no CCU flush,
    // hakios.adreno.c:3496-3516, so the wait is cheap insurance); LRZ_FLUSH as both witnesses end a pass (tu_lrz.cc:465,
    // fd6_gmem.cc:2114); RB_DONE_TS only under tailRbDone (in neither witness's render end); CACHE_FLUSH_TS writing 2 and
    // CP_WAIT_MEM_GTE for it, compute's measured tail
    stream.waitForIdle();
    {
        const uint64_t ts = table + kTableTimestampsAt;
        if (o.tailCcuFlush) {
            eventTimestamp(stream, PC_CCU_FLUSH_COLOR_TS, ts, 1, o.tailTimestampBit);
            waitForWord(stream, ts, 1);
        }
        // with a depth attachment its CCU too (tu6_emit_flushes' FD_CCU_CLEAN_DEPTH, the 4-word PC_CCU_FLUSH_DEPTH_TS on
        // A6XX): every draw is a pass of its own here, so the next draw's depth test must find this one's depth in memory
        if (depth && o.tailDepthFlush) {
            eventTimestamp(stream, PC_CCU_FLUSH_DEPTH_TS, table + kTableDepthFlushAt, kDepthFlushValue, false);
            waitForWord(stream, table + kTableDepthFlushAt, kDepthFlushValue);
        }
        if (o.tailLrzFlush) {
            event(stream, LRZ_FLUSH);
        }
        if (o.tailRbDone) {
            eventTimestamp(stream, RB_DONE_TS, ts + 8, 3, o.tailTimestampBit);
            waitForWord(stream, ts + 8, 3);
        }
        if (o.tailCacheFlush) {
            eventTimestamp(stream, CACHE_FLUSH_TS, ts + 4, 2, o.tailTimestampBit);
            waitForWordAtLeast(stream, ts + 4, 2);
        }
    }
}

}  // namespace

namespace {
// A draw, either WHOLE (its own pass: the batch start, the pass begin, the clears, the draw, the tail) or inside a pass
// encodeBegin opened (the draw's state and the draw alone: TABLE is then the draw's own, holding only its descriptors;
// the pass's table, which the batch start pointed the border colours at and the tail writes, is the pass's)
// (ws-hm-ubwc2) whether a fetching draw in sysmem (SYSMEM_FETCH) into PASS runs FLUSH_PER_OVERLAP_AND_OVERWRITE
// (HM_UBWC_FETCH: 0 never, 1 with a compressed colour target, 2 always)
bool sysmemFetchFlush(bool sysmemFetch, const RenderPass& pass) {
    if (!sysmemFetch) return false;
    const int mode = ubwcRules().fetch;
    if (mode <= 0) return false;
    if (mode >= 2) return true;
    if (pass.color0 != nullptr && pass.color0->compressed()) return true;
    for (const ColorAttachment& a : pass.more) {
        if (a.texture != nullptr && a.texture->compressed()) return true;
    }
    return false;
}

// (redfin ui90) HM_STATE_BLOCK (default 1; 0: rebuild VPC/FS state per draw)
// (redfin ui90) HM_TEX_CACHE (default 0; 1: cache FS texture descriptors across draws)
bool texCacheOn() {
    static const int v = [] {
        const char* e = getenv("HM_TEX_CACHE");
        return e == nullptr || e[0] == 0 ? 0 : (atoi(e) != 0 ? 1 : 0);
    }();
    return v != 0;
}
bool stateBlockOn() {
    static const int v = [] {
        const char* e = getenv("HM_STATE_BLOCK");
        return e == nullptr || e[0] == 0 ? 1 : (atoi(e) != 0 ? 1 : 0);
    }();
    return v != 0;
}
void replayStateBlock(pm4::Stream& dst, const std::vector<uint32_t>& w) {
    for (size_t i = 0; i < w.size();) {
        pm4::Header h = pm4::decode(w[i]);
        if (h.kind == pm4::Header::kRegisters) {
            dst.registers(h.reg, &w[i + 1], h.count);
        } else {
            dst.packet(h.opcode, h.count ? &w[i + 1] : nullptr, h.count);
        }
        i += 1 + h.count;
    }
}
bool encodeDraw(pm4::Stream& stream, const Program& program, const RenderPass& pass, const Draw& draw, const Bindings& vsBindings,
                const Bindings& fsBindings, uint64_t vsProgram, uint64_t fsProgram, uint64_t table, uint8_t* tableCpu, std::string* why,
                const Options& o, bool whole, const GmemPlan* gmem = nullptr, bool afterFetch = false, DrawCache* cache = nullptr,
                const TableTaker* taker = nullptr, GroupKeys* groups = nullptr, bool skipFbBarrier = false) {
    const Stage& vs = program.vs;
    // A [[color(n)]] the pass has no attachment n for is written nowhere: Metal leaves that pipeline slot's format Invalid
    // and discards the output (CoreAnimation's fixed_frag_lph_cpf writes three into passes of one). The stage is drawn
    // as if it did not write it -- no register for the slot, RB_MRT_CONTROL 0 -- which is the slot nothing writes.
    // (a dual-source stage's second colour is the blend's second source, not attachment 1's: it is kept)
    uint32_t dropMask = 0;
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        if (i == 1 && program.fs.dualSrcBlend) continue;
        if (program.fs.colorRegid[i] != kRegidNone && attachmentOf(pass, i).texture == nullptr) dropMask |= 1u << i;
    }
    auto drop = [dropMask](Stage& s) {
        for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
            if ((dropMask >> i) & 1) s.colorRegid[i] = kRegidNone;
        }
    };
    // (redfin hm-perf) HM_LINK_MEMO: the program's memo (made at its first draw), the stage as drawn from it
    ProgramMemo* memo = nullptr;
    if (linkMemoOn()) {
        memo = program.memo.get();
        if (memo == nullptr) {
            ProgramMemo* m = new ProgramMemo;
            m->linked = render::link(program.vs, program.fs, &m->link, &m->why);
            memo = program.memo.publish(m);
        }
    }
    std::optional<Stage> fsCopy;
    const Stage* fsDrawn = &program.fs;
    if (dropMask != 0 && memo != nullptr) {
        if (memo->fastDropMask.load(std::memory_order_acquire) == dropMask) {
            fsDrawn = memo->fastDropFs.load(std::memory_order_relaxed);
        } else {
            std::lock_guard<std::mutex> g(memo->m);
            for (const ProgramMemo::Drawn& dw : memo->drawn) {
                if (dw.mask == dropMask) fsDrawn = dw.fs.get();
            }
            if (fsDrawn == &program.fs) {
                std::unique_ptr<Stage> s = std::make_unique<Stage>(program.fs);
                drop(*s);
                fsDrawn = s.get();
                memo->drawn.push_back(ProgramMemo::Drawn{dropMask, std::move(s)});
            }
            if (memo->fastDropMask.load(std::memory_order_relaxed) == 0) {
                memo->fastDropFs.store(fsDrawn, std::memory_order_relaxed);
                memo->fastDropMask.store(dropMask, std::memory_order_release);
            }
        }
    } else if (memo == nullptr) {
        fsCopy.emplace(program.fs);   // (HM_LINK_MEMO=0: a copy every draw, as before)
        drop(*fsCopy);
        fsDrawn = &*fsCopy;
    }
    const Stage& fs = *fsDrawn;
    // --- the two stages ---
    if (vs.kind != kStageVertex) {
        return refuse(why, std::string(stageName(vs)) + " is not a vertex stage");
    }
    if (fs.kind != kStageFragment) {
        return refuse(why, std::string(stageName(fs)) + " is not a fragment stage");
    }
    if (pass.rotation > 3) {
        return refuse(why, "pass rotation " + n(pass.rotation) + ": only 0..3 are served");
    }
    if (!checkStage(vs, why, pass.rotation) || !checkStage(fs, why, pass.rotation)) {
        return false;
    }
    // each stage's pushed constant ranges out of its own [[buffer(n)]] table (Metal's setVertexBuffer / setFragmentBuffer)
    // (ws-hm-int13) the four per-draw vectors below reused, this thread's (were four new ones a draw)
    static thread_local std::vector<PushedRange> tlsVsRanges, tlsFsRanges;
    std::vector<PushedRange>& vsRanges = tlsVsRanges;
    std::vector<PushedRange>& fsRanges = tlsFsRanges;
    vsRanges.clear(), fsRanges.clear();
    if (!pushedRanges(vs, vsBindings, &vsRanges, why, program.cbReadEnd[0], &program, memo) || !pushedRanges(fs, fsBindings, &fsRanges, why, program.cbReadEnd[1], &program, memo)) {
        return false;
    }
    {
        uint32_t copyAt = kConstCopyAt;
        if (!placeCopies(&vsRanges, &copyAt, vs, why) || !placeCopies(&fsRanges, &copyAt, fs, why)) return false;
    }
    if (vs.k.constlen + fs.k.constlen > kMaxConstPipeline) {
        // ir3_compiler.c:185-188 max_const_pipeline = 512 vec4 for gen 6; ir3_trim_constlen (tu_pipeline.cc:2207) trims
        // a pipeline over it, here the sum is refused instead
        return refuse(why, "the two stages need " + n(vs.k.constlen + fs.k.constlen) + " vec4 of constants together (" + n(vs.k.constlen) + " + " +
                               n(fs.k.constlen) + "): the pipeline has " + n(kMaxConstPipeline) + " (ir3_compiler.c max_const_pipeline)");
    }
    // the VS's [[stage_in]] attributes through the pipeline's vertex descriptor and the VS's own [[buffer(n)]] table
    VertexFetch fetch;
    if (!vertexFetch(vs, program.vertexDescriptor, draw, vsBindings, &fetch, why)) {
        return false;
    }

    if (vs.clipMask != 0 || vs.cullMask != 0) {
        return refuse(why, std::string(stageName(vs)) + " writes clip or cull distances: not served");
    }
    if (vs.writesLayer || vs.writesViewport) {
        return refuse(why, std::string(stageName(vs)) + " writes a layer or viewport index: not served");
    }
    // Up to eight colour outputs, with gaps: CoreAnimation's fixed_frag_lph_cph writes [[color(fc_dest_index)]] alone --
    // [[color(1)]] beside an attachment 0 it reads through framebuffer fetch. A slot below the highest that the FS does
    // not write is an RB_MRT entry with nothing to write (no register, no components, no write mask), as turnip leaves
    // an attachment a subpass does not write; each slot it writes goes into an attachment of its own.
    // A stage that writes no colour at all is CoreAnimation's path_edges_fragment, run for the stencil it leaves: it is
    // drawn as one slot nothing is written to, the same entry a gap gets, so attachment 0 keeps what it holds.
    if (fs.numColorOutputs > kMaxColorOutputs) {
        return refuse(why, std::string(stageName(fs)) + " writes " + n(fs.numColorOutputs) + " colour output(s): 8 at most are served");
    }
    // (a stage that writes depth, [[depth(any)]]: its register is the depth the test and the attachment take -- LATE_Z,
    // as the depth is known only after the stage has run -- and with no depth attachment it is written nowhere, as
    // Metal drops it; Resident Evil 4's CopyDepthPS and its shadow passes write it)
    if (fs.stencilRefRegid != kRegidNone || fs.writesStencilref) {
        return refuse(why, std::string(stageName(fs)) + " writes a stencil reference: no stencil attachment is served");
    }
    if (fs.sampleMaskRegid != kRegidNone || fs.writesSmask) {
        return refuse(why, std::string(stageName(fs)) + " writes a sample mask: no multisampling is served");
    }
    if (fs.sampleIdRegid != kRegidNone || fs.sampleMaskInRegid != kRegidNone) {
        return refuse(why, std::string(stageName(fs)) + " reads the sample id or the sample mask: no multisampling is served");
    }
    if (validReg(fs.ijRegid[IJ_PERSP_SAMPLE]) || validReg(fs.ijRegid[IJ_PERSP_CENTROID]) || validReg(fs.ijRegid[IJ_LINEAR_SAMPLE]) ||
        validReg(fs.ijRegid[IJ_LINEAR_CENTROID])) {
        return refuse(why, std::string(stageName(fs)) + " reads centroid or per-sample barycentrics: no multisampling is served");
    }
    if (fs.perSamp) {
        return refuse(why, std::string(stageName(fs)) + " runs per sample: no multisampling is served");
    }
    // (a dual-source stage, [[color(0), index(1)]]: ir3 gives its second colour FRAG_RESULT_DATA1, which is not an
    // attachment but the blend's second source -- one target, two output registers, DUAL_COLOR_IN_ENABLE in the four
    // places tu6_emit_fs_outputs and tu6_emit_blend set it)
    if (fs.readsPrimid) {
        return refuse(why, std::string(stageName(fs)) + " reads the primitive id: not served");
    }
    // private memory: a stage that wants it gets the queue's, laid out at least as large and in the same layout
    for (const auto& [s, b] : {std::pair<const Stage*, const Bindings*>{&vs, &vsBindings}, {&fs, &fsBindings}}) {
        if (s->k.pvtmemSize == 0) continue;
        const PrivateMemory& pm = b->privateMemory;
        if (pm.address == 0) {
            return refuse(why, std::string(stageName(*s)) + " wants " + n(s->k.pvtmemSize) + " bytes of private memory a fiber and none is bound");
        }
        if (pm.perFiber < s->k.pvtmemSize || pm.perWave != s->k.pvtmemPerWave || pm.address % 32 != 0) {
            return refuse(why, std::string(stageName(*s)) + " wants " + n(s->k.pvtmemSize) + " bytes a fiber" + (s->k.pvtmemPerWave ? " laid out a wave" : "") +
                                   ": the private memory bound has " + n(pm.perFiber) + (pm.perWave ? " laid out a wave" : "") + " at " + n(pm.address));
        }
    }
    // --- the target --- (GPU-34: skip redundant checkTarget on draws joining an already-validated pass)
    if ((whole || cache == nullptr || !cache->valid) && !checkTarget(pass, why)) {
        return false;
    }
    // a pipeline's rasterSampleCount other than the attachments' is drawn at the attachments' count: Metal's API
    // validation names the mismatch, but validation is off in a shipping app, and an Apple GPU then draws -- SiriUICore
    // builds its orb's pipelines at 1 sample and draws them into a 4-sample target. Nothing a stage was compiled into
    // depends on the count (the MSAA state is the attachments', below), so the attachments' is the one taken.
    const uint32_t samples = firstAttachment(pass)->samples();
    const bool dual = fs.dualSrcBlend != 0;
    const uint32_t numRt = dual ? 1u : std::max<uint32_t>(fs.numColorOutputs, 1);   // the attachments drawn into
    const uint32_t numOut = dual ? 2u : numRt;                                      // the registers the stage hands the RB
    for (uint32_t i = 0; i < numRt; i++) {
        const Texture* t = attachmentOf(pass, i).texture;
        if (fs.colorRegid[i] == kRegidNone) continue;   // (a slot nothing is written to: no attachment needed)
        if (t == nullptr) {
            return refuse(why, std::string(stageName(fs)) + " writes [[color(" + n(i) + ")]] and the pass has no colour attachment " + n(i));
        }
        // the FS's colour class against the format's: floats into a unorm/float format, integers into a Uint one (the
        // hardware converts the raw register as the format says, so a mismatch is garbage on the phone, not an error).
        // The class rides in StageOutput::pad of each FRAG_RESULT_DATA0 + i entry, as compiler.cpp's fillStage and the
        // fixture writer put it there (linkProgram reads attachment 0's the same way)
        uint8_t fsClass = kElemFloat;
        for (uint32_t k = 0; k < fs.numOutputs && k < kMaxStageOutputs; k++) {
            if (fs.outputs[k].slot == kFragResultData0 + i) fsClass = fs.outputs[k].pad;
        }
        const FormatInfo& f = t->info();
        uint8_t formatClass = f.element == kElemFloat ? kElemFloat : kElemUint;
        if ((fsClass == kElemFloat) != (formatClass == kElemFloat)) {
            return refuse(why, std::string(stageName(fs)) + " returns " + (fsClass == kElemFloat ? "floats" : "integers") + " into " + f.name +
                                   (i != 0 ? " (colour attachment " + n(i) + ")" : std::string()) + ", which holds " +
                                   (formatClass == kElemFloat ? "floats" : "integers"));
        }
    }
    ClearWords clears[kMaxColorOutputs];
    if (whole && !clearsOf(pass, clears, why)) {
        return false;
    }
    BlendWords blends[kMaxColorOutputs] = {};
    uint32_t blendMask = 0;
    for (uint32_t i = 0; i < numRt; i++) {
        if (fs.colorRegid[i] == kRegidNone) continue;   // RB_MRT_CONTROL 0: no components written, no blend
        const ColorBlend& cb = i == 0 ? program.blend : program.moreBlend[i - 1];
        if (cb.enabled && !dual) {
            // a second source colour asked of a stage that writes none: nothing for the factor to read
            const uint32_t factors[4] = {cb.srcRgb, cb.dstRgb, cb.srcAlpha, cb.dstAlpha};
            static const char* const kWhich[4] = {"source RGB", "destination RGB", "source alpha", "destination alpha"};
            for (int f = 0; f < 4; f++) {
                if (factors[f] >= 15 && factors[f] <= 18) {
                    return refuse(why, std::string("the ") + kWhich[f] + " blend factor " + n(factors[f]) + " reads a second source colour, and " +
                                           stageName(fs) + " writes none ([[color(0), index(1)]])");
                }
            }
        }
        if (!blendWords(cb, attachmentOf(pass, i).texture->info(), &blends[i], why)) {
            return i == 0 ? false : refuse(why, "colour attachment " + n(i) + ": " + *why);
        }
        if (blends[i].enabled) blendMask |= 1u << i;
    }
    StageTextures vsTex, fsTex;
    if (vs.k.numTextureSlots != 0 || vs.numSamplerPrefetch != 0) {
        if (!stageTextures(vs, vsBindings, pass, &vsTex, why, gmem)) {
            return false;
        }
    }
    bool fsTexCached = false;
    uint64_t tcKey = 0;
    if (memo != nullptr && texCacheOn() && gmem == nullptr && fs.k.numTextureSlots != 0 && fs.numSamplerPrefetch == 0) {
        tcKey = 14695981039346656037ull;
        auto mix = [&](uint64_t v) { tcKey ^= v; tcKey *= 1099511628211ull; };
        mix(fs.k.numTextureSlots);
        mix(fsBindings.nullMask);
        bool ok = true;
        for (uint32_t t = 0; t < fs.k.numTextureSlots; t++) {
            const KernelTexture& kt = fs.k.textures[t];
            if (kt.kind != kTexSampled) continue;
            if (kt.fbTarget != 0) {
                const Attachment a = attachmentOf(pass, kt.fbTarget - 1u);
                if (a.texture == nullptr || a.slice != 0) { ok = false; break; }
                mix(0x100000000ull | kt.fbTarget);
                mix(a.texture->gpuAddress());
                mix(a.level);
                mix((uint64_t(a.texture->width()) << 32) | (uint64_t(a.texture->height()) << 16) |
                    (uint64_t(a.texture->info().fmt6) << 2) | (a.texture->compressed() ? 2ull : 0ull));
                mix(a.texture->bytesPerRow());
                mix(a.texture->levels());
            } else if (kt.lutBuffer != 0) {
                if (((fsBindings.nullMask >> t) & 1) != 0 && t < fsBindings.textures.size() && fsBindings.textures[t] != nullptr) {
                    mix(0x300000000ull | kt.lutBuffer);
                    mix(fsBindings.textures[t]->gpuAddress());
                    mix(1ull);
                } else {
                    const uint32_t bi = kt.lutBuffer - 1u;
                    if (bi >= fsBindings.buffers.size() || fsBindings.buffers[bi].buffer == nullptr) { ok = false; break; }
                    const Binding& x = fsBindings.buffers[bi];
                    const uint64_t iova = x.buffer->gpuAddress() + x.offset;
                    if (x.offset > x.buffer->length() || x.buffer->length() - x.offset < 131072u || iova % 64u != 0u) { ok = false; break; }
                    mix(0x300000000ull | kt.lutBuffer);
                    mix(iova);
                }
            } else {
                if (t >= fsBindings.textures.size() || fsBindings.textures[t] == nullptr) { ok = false; break; }
                const Texture* tex = fsBindings.textures[t];
                const bool isNull = kt.isNull || ((fsBindings.nullMask >> t) & 1) != 0;
                mix(tex->gpuAddress());
                mix((uint64_t(tex->width()) << 32) | (uint64_t(tex->height()) << 16) | (uint64_t(tex->info().fmt6) << 2) |
                    (tex->compressed() ? 2ull : 0ull) | (isNull ? 1ull : 0ull));
                mix(tex->bytesPerRow());
                mix(tex->levels());
                if (!tex->isShaped(kt) || kt.element != tex->info().element || (tex->usage() & kTextureUsageRead) == 0) { ok = false; break; }
            }
        }
        if (ok) {
            for (uint32_t m = 0; m < kMaxTextureSlots; m++) {
                if (((fs.k.samplerMask >> m) & 1) == 0) continue;
                if (m >= fsBindings.samplers.size() || fsBindings.samplers[m] == nullptr) {
                    mix(0x200000000ull | m);
                } else {
                    const Sampler* sp = fsBindings.samplers[m];
                    mix(uint64_t(sp->words[0]) | (uint64_t(sp->words[1]) << 32));
                    mix(uint64_t(sp->words[2]) | (uint64_t(sp->words[3]) << 32));
                }
            }
            std::lock_guard<std::mutex> g(memo->m);
            for (const ProgramMemo::TexCacheEntry& e : memo->texCache) {
                if (e.key == tcKey) {
                    fsTex.numTex = e.numTex;
                    fsTex.numSamp = e.numSamp;
                    if (e.numTex != 0) memcpy(fsTex.texWords, e.texWords, 64ull * e.numTex);
                    if (e.numSamp != 0) memcpy(fsTex.sampWords, e.sampWords, 16ull * e.numSamp);
                    fsTexCached = true;
                    break;
                }
            }
        } else {
            tcKey = 0;
        }
    }
    if (!fsTexCached) {
        if (!stageTextures(fs, fsBindings, pass, &fsTex, why, gmem)) {
            return false;
        }
        if (tcKey != 0 && fsTex.numTex <= kMaxTextureSlots && fsTex.numSamp <= kMaxTextureSlots) {
            std::lock_guard<std::mutex> g(memo->m);
            bool dup = false;
            for (const ProgramMemo::TexCacheEntry& e : memo->texCache) {
                if (e.key == tcKey) { dup = true; break; }
            }
            if (!dup) {
                if (memo->texCache.size() >= 16) memo->texCache.pop_front();
                ProgramMemo::TexCacheEntry e;
                e.key = tcKey;
                e.numTex = fsTex.numTex;
                e.numSamp = fsTex.numSamp;
                if (e.numTex != 0) memcpy(e.texWords, fsTex.texWords, 64ull * e.numTex);
                if (e.numSamp != 0) memcpy(e.sampWords, fsTex.sampWords, 16ull * e.numSamp);
                memo->texCache.push_back(e);
            }
        }
    }
    static thread_local std::vector<uint32_t> tlsVsUbos, tlsFsUbos;
    std::vector<uint32_t>& vsUbos = tlsVsUbos;
    std::vector<uint32_t>& fsUbos = tlsFsUbos;
    vsUbos.clear(), fsUbos.clear();
    if (!uboDescriptors(vs, vsBindings, vsProgram, &vsUbos, why) || !uboDescriptors(fs, fsBindings, fsProgram, &fsUbos, why)) {
        return false;
    }
    GfxIbos ibos;
    if (!gfxIbos(vs, vsBindings, fs, fsBindings, program.fsIboBase, &ibos, why)) {
        return false;
    }
    for (int i = 0; i < 4; i++) {
        if (!std::isfinite(draw.blendColor[i])) {
            return refuse(why, "a blend colour with a non-finite channel (channel " + n(uint32_t(i)) + ")");
        }
    }
    // the depth test is on when it can change anything: a compare other than Always, or a write (turnip's test_enable)
    if (draw.depth.compare > 7) {
        return refuse(why, "depth compare function " + n(draw.depth.compare) + ": MTLCompareFunction runs Never 0 to Always 7");
    }
    const bool depthTest = draw.depth.compare != 7 || draw.depth.write;
    const StencilState& st = draw.stencil;
    for (const StencilFace* f : {&st.front, &st.back}) {
        if (st.enabled && (f->compare > 7 || f->stencilFail > 7 || f->depthFail > 7 || f->pass > 7)) {
            return refuse(why, "a stencil face of compare " + n(f->compare) + " and operations " + n(f->stencilFail) + " / " + n(f->depthFail) + " / " + n(f->pass) +
                                   ": MTLCompareFunction and MTLStencilOperation run 0 to 7");
        }
    }
    // (GPU-27) Per Metal spec, stencil/depth tests without a corresponding attachment have no effect: run the draw
    // with the missing test disabled and notice once per pipeline instead of refusing (e.g. Maps VectorKit).
    const bool stencilOn = st.enabled && pass.stencil != nullptr;
    if (st.enabled && !stencilOn) {
        noticeOnce(&program, 0x100u, 0u,
                   [&]() { return std::string(stageName(vs)) + "+" + stageName(fs) +
                                  ": stencil test enabled with no stencil attachment; running with stencil test disabled"; },
                   memo);
    }
    const bool depthOn = depthTest && pass.depth != nullptr;
    if (depthTest && !depthOn) {
        noticeOnce(&program, 0x100u, 1u,
                   [&]() { return std::string(stageName(vs)) + "+" + stageName(fs) +
                                  ": depth test enabled with no depth attachment; running with depth test disabled"; },
                   memo);
    }
    // --- the draw ---
    pc_di_primtype prim = DI_PT_TRILIST;
    switch (draw.primitive) {
    case Primitive::kTriangle: prim = DI_PT_TRILIST; break;
    case Primitive::kTriangleStrip: prim = DI_PT_TRISTRIP; break;
    // lines are one pixel wide in Metal: GRAS_SU_CNTL's LINEHALFWIDTH is already 2 quarters (a6xx.hpp: grasSuCntl) and
    // its LINE_MODE RECTANGULAR, turnip's for Vulkan's default lines (tu6_emit_rast)
    case Primitive::kLine: prim = DI_PT_LINELIST; break;
    case Primitive::kLineStrip: prim = DI_PT_LINESTRIP; break;
    // a point is as large as the VS's [[point_size]] (linked after the position, PC_VS_OUT_CNTL.PSIZE), else the
    // GRAS_SU_POINT_SIZE of 1 the rasterizer state writes; Metal leaves a point with no size undefined
    case Primitive::kPoint: prim = DI_PT_POINTLIST; break;
    default:
        return refuse(why, "primitive " + n(uint32_t(draw.primitive)) + ": MTLPrimitiveType is Point (0), Line (1), LineStrip (2), Triangle (3) or TriangleStrip (4)");
    }
    const bool indirect = draw.indirect != nullptr;
    if (indirect) {
        const uint64_t words = draw.indexBuffer != nullptr ? 5 : 4;
        if (draw.indirectOffset % 4 != 0 || draw.indirectOffset > draw.indirect->length() ||
            4 * words > draw.indirect->length() - draw.indirectOffset) {
            return refuse(why, "an indirect draw's arguments at " + n(draw.indirectOffset) + " of a " + n(draw.indirect->length()) + "-byte buffer: " + n(words) +
                                   " words inside it, at a multiple of 4");
        }
        // CP_DRAW_INDIRECT_MULTI writes the draw's own params (draw id, vertex offset, first instance) at DST_OFF, and a
        // DST_OFF of 0 is its "none" (tu_cmd_buffer.cc:6119): a VS reading them from vec4 0 cannot be given them
        if (vs.k.driverParamsOffsetVec4 == 0) {
            return refuse(why, std::string(stageName(vs)) + " reads its base vertex and instance from c0, which an indirect draw cannot write (DST_OFF 0 is none)");
        }
    } else if (draw.vertexCount == 0) {
        return refuse(why, "a draw of 0 vertices");
    } else if (draw.instanceCount == 0) {
        return refuse(why, "a draw of 0 instances");
    }
    if (draw.visibilityMode > 2) {
        return refuse(why, "visibility result mode " + n(draw.visibilityMode) + ": MTLVisibilityResultMode is Disabled (0), Boolean (1) or Counting (2)");
    }
    if (draw.visibilityMode != 0) {
        if (draw.visibility == nullptr) {
            return refuse(why, "a visibility result mode and no visibility result buffer in the pass");
        }
        if (draw.visibilityOffset % 8 != 0 || draw.visibilityOffset > draw.visibility->length() ||
            8 > draw.visibility->length() - draw.visibilityOffset) {
            return refuse(why, "a visibility result at offset " + n(draw.visibilityOffset) + ": a multiple of 8 with its 8 bytes inside the " +
                                   n(draw.visibility->length()) + "-byte buffer");
        }
    }
    uint32_t indexSize = 0;
    uint64_t maxIndices = 0;
    if (draw.indexBuffer != nullptr) {
        if (draw.indexType > 1) {
            return refuse(why, "index type " + n(draw.indexType) + ": MTLIndexType is UInt16 (0) or UInt32 (1)");
        }
        indexSize = draw.indexType == 0 ? 2 : 4;
        if (draw.indexOffset % indexSize != 0 || draw.indexOffset > draw.indexBuffer->length()) {
            return refuse(why, "an index buffer offset of " + n(draw.indexOffset) + ": a multiple of the index size (" + n(indexSize) + ") inside the buffer");
        }
        maxIndices = (draw.indexBuffer->length() - draw.indexOffset) / indexSize;
        if (!indirect && draw.vertexCount > maxIndices) {
            return refuse(why, "a draw of " + n(draw.vertexCount) + " indices from an index buffer holding " + n(maxIndices) + " past its offset");
        }
        if (draw.baseVertex < 0) {
            return refuse(why, "a base vertex of " + std::to_string(draw.baseVertex) + ": a negative one is not served (VFD_INDEX_OFFSET is added unsigned)");
        }
        if (maxIndices > 0xffffffffull) maxIndices = 0xffffffffull;
    }
    if (draw.cullMode > 2 || draw.winding > 1) {
        return refuse(why, "cull mode " + n(draw.cullMode) + ", winding " + n(draw.winding) + ": MTLCullMode is 0 to 2, MTLWinding 0 or 1");
    }
    const auto [W, H] = windowOf(pass);
    const uint8_t rot = pass.rotation;
    const uint32_t LW = (rot == 1 || rot == 3) ? H : W;
    const uint32_t LH = (rot == 1 || rot == 3) ? W : H;
    const Viewport& lvp = draw.viewport;
    if (!finite(lvp.x) || !finite(lvp.y) || !finite(lvp.width) || !finite(lvp.height) || !finite(lvp.znear) || !finite(lvp.zfar)) {
        return refuse(why, "a viewport with a non-finite value");
    }
    if (!(lvp.width > 0.0) || !(lvp.height > 0.0)) {
        return refuse(why, "a viewport of " + n(uint64_t(std::max(lvp.width, 0.0))) + " x " + n(uint64_t(std::max(lvp.height, 0.0))) + " pixels: both sides must be positive");
    }
    // A viewport may reach past the target, as Metal's may (sokol's sgl sample draws through a 406 x 406 one into a 375 x
    // 812 drawable): what falls outside is clipped by the viewport scissor, which step 16 clamps to the window. One that
    // covers no pixel of the window at all would need an empty scissor, which inclusive corners cannot say: refused.
    if (lvp.x >= double(LW) || lvp.y >= double(LH) || lvp.x + lvp.width <= 0.0 || lvp.y + lvp.height <= 0.0) {
        return refuse(why, "viewport (" + std::to_string(lvp.x) + ", " + std::to_string(lvp.y) + ", " + std::to_string(lvp.width) + ", " + std::to_string(lvp.height) +
                               ") covers no pixel of the " + n(LW) + " x " + n(LH) + " target");
    }
    Scissor lsc = draw.scissor;
    if (lsc.width == 0) {
        lsc = Scissor{0, 0, LW, LH};   // render.hpp: width 0 is the whole target
    } else if (lsc.height == 0) {
        return refuse(why, "a scissor of " + n(lsc.width) + " x 0 pixels: an empty scissor draws nothing (width 0 means the whole target)");
    } else if (uint64_t(lsc.x) + lsc.width > LW || uint64_t(lsc.y) + lsc.height > LH) {
        return refuse(why, "scissor (" + n(lsc.x) + ", " + n(lsc.y) + ", " + n(lsc.width) + ", " + n(lsc.height) + ") lies outside the " + n(LW) + " x " + n(LH) + " target");
    }
    // (DSP-15) Map logical viewport and scissor into upright surface space (W x H).
    // Hardware a6xx_rotation (probe 2D rotation): 1 = 90 CW (x_s=W-y_l, y_s=x_l), 2 = 180, 3 = 90 CCW (x_s=y_l, y_s=H-x_l).
    const Viewport vp = rot == 1   ? Viewport{double(W) - (lvp.y + lvp.height), lvp.x, lvp.height, lvp.width, lvp.znear, lvp.zfar}
                        : rot == 2 ? Viewport{double(W) - (lvp.x + lvp.width), double(H) - (lvp.y + lvp.height), lvp.width, lvp.height, lvp.znear, lvp.zfar}
                        : rot == 3 ? Viewport{lvp.y, double(H) - (lvp.x + lvp.width), lvp.height, lvp.width, lvp.znear, lvp.zfar}
                                   : lvp;
    const Scissor sc = rot == 1   ? Scissor{W - lsc.y - lsc.height, lsc.x, lsc.height, lsc.width}
                       : rot == 2 ? Scissor{W - lsc.x - lsc.width, H - lsc.y - lsc.height, lsc.width, lsc.height}
                       : rot == 3 ? Scissor{lsc.y, H - lsc.x - lsc.width, lsc.height, lsc.width}
                                  : lsc;
    // --- the link: ir3_link_shaders over the two stages' tables (src/link.cpp), recomputed here so that a hand-built
    // Program needs none and the one linkProgram stored cannot disagree with the registers
    Linkage linkHere;
    const Linkage* linkOf = nullptr;
    if (memo != nullptr) {
        if (!memo->linked) return refuse(why, memo->why);
        linkOf = &memo->link;
    } else {
        linkHere = Linkage{};
        if (!render::link(vs, fs, &linkHere, why)) return false;
        linkOf = &linkHere;
    }
    const Linkage& link = *linkOf;
    if (link.cnt == 0 || link.cnt > kMaxStageOutputs || link.positionLoc == kLocNone || link.maxLoc == 0) {
        return refuse(why, "the link of " + std::string(stageName(vs)) + " and " + stageName(fs) + " has no position entry");
    }

    // --- nothing is refused from here on: the table, then the stream ---
    if (whole) {
        tableStart(tableCpu);
    }
    // (ws-hm-drawcpu) HM_DRAW_SKIP=prog,tex: what the last draw of this pass loaded and this one would load the same
    const bool skipProg = cache != nullptr && cache->valid && o.programVs && o.programFs && cache->vsProgram == vsProgram &&
                          cache->fsProgram == fsProgram && vsProgram != 0 && fsProgram != 0;
    const bool skipFsTex = cache != nullptr && cache->valid && cache->fsTexKnown && o.fsTextures && fsTex.numTex == cache->fsNumTex &&
                           fsTex.numSamp == cache->fsNumSamp && fsTex.numTex <= DrawCache::kSlots && fsTex.numSamp <= DrawCache::kSlots &&
                           std::memcmp(fsTex.texWords, cache->fsTexWords, 64ull * fsTex.numTex) == 0 &&
                           std::memcmp(fsTex.sampWords, cache->fsSampWords, 16ull * fsTex.numSamp) == 0;
    if (taker != nullptr && !whole && gmem == nullptr) {
        // (ws-hm-drawcpu) HM_DRAW_SKIP=table: the parts of the table this draw reads, and a piece for them alone, the
        // table's address being the piece's less LO (nothing below LO or from HI on is addressed)
        uint32_t lo = ~0u, hi = 0;
        auto need = [&](uint32_t a, uint32_t b) {
            if (b <= a) return;
            lo = std::min(lo, a);
            hi = std::max(hi, b);
        };
        if (fs.fbRead) need(kTableFbReadFlushAt, kTableFbReadFlushAt + 4);
        if (draw.visibilityMode != 0) need(0, 256);
        if (ibos.holeMask != 0) need(kTableHoleAt, kTableHoleAt + 64);
        need(kGfxIboAt, kGfxIboAt + 64 * ibos.count);
        const bool fsLoads = o.fsTextures && fsTex.numTex != 0 && !skipFsTex;
        const bool vsLoads = o.vsTextures && vsTex.numTex != 0;
        if (fsLoads) need(kFsTexConstAt, kFsTexConstAt + 64 * fsTex.numTex);
        if (fsLoads) need(kFsTexSampAt, kFsTexSampAt + 16 * fsTex.numSamp);
        if (vsLoads) need(kVsTexConstAt, kVsTexConstAt + 64 * vsTex.numTex);
        if (vsLoads) need(kVsTexSampAt, kVsTexSampAt + 16 * vsTex.numSamp);
        for (const std::vector<PushedRange>* rs : {&vsRanges, &fsRanges}) {
            for (const PushedRange& r : *rs) {
                if (r.copy) need(r.copyAt, r.copyAt + 16 * r.units);
            }
        }
        if (hi == 0) {
            table = 0;
            tableCpu = nullptr;
        } else {
            lo &= ~255u;
            uint64_t gpu = 0;
            uint8_t* cpu = nullptr;
            if (!taker->take(taker->context, lo, hi, &gpu, &cpu, why)) return false;
            table = gpu - lo;
            tableCpu = reinterpret_cast<uint8_t*>(reinterpret_cast<uintptr_t>(cpu) - lo);
            if (fs.fbRead) memset(tableCpu + kTableFbReadFlushAt, 0, 4);
            if (ibos.holeMask != 0) memset(tableCpu + kTableHoleAt, 0, 64);
            memcpy(tableCpu + kGfxIboAt, ibos.words, size_t(ibos.count) * 64);
            for (uint32_t slot = 0; slot < ibos.count; slot++) {
                if ((ibos.holeMask >> slot) & 1ull) {
                    TexConst h = bufferIbo(table + kTableHoleAt, 1);
                    memcpy(tableCpu + kGfxIboAt + 64 * slot, h.dword, sizeof h.dword);
                }
            }
            if (fsLoads) memcpy(tableCpu + kFsTexConstAt, fsTex.texWords, 64ull * fsTex.numTex);
            if (fsLoads) memcpy(tableCpu + kFsTexSampAt, fsTex.sampWords, 16ull * fsTex.numSamp);
            if (vsLoads) memcpy(tableCpu + kVsTexConstAt, vsTex.texWords, 64ull * vsTex.numTex);
            if (vsLoads) memcpy(tableCpu + kVsTexSampAt, vsTex.sampWords, 16ull * vsTex.numSamp);
        }
    } else {
        memset(tableCpu + kTableFbReadFlushAt, 0, 4);   // (the draw's own table: zero before the flush below writes it)
        if (ibos.holeMask != 0) memset(tableCpu + kTableHoleAt, 0, 64);
        memcpy(tableCpu + kGfxIboAt, ibos.words, size_t(ibos.count) * 64);
        for (uint32_t slot = 0; slot < ibos.count; slot++) {
            if ((ibos.holeMask >> slot) & 1ull) {
                TexConst h = bufferIbo(table + kTableHoleAt, 1);
                memcpy(tableCpu + kGfxIboAt + 64 * slot, h.dword, sizeof h.dword);
            }
        }
        memset(tableCpu + kFsTexConstAt, 0, kMaxTextureSlots * 64);
        memset(tableCpu + kFsTexSampAt, 0, kMaxTextureSlots * 16);
        memcpy(tableCpu + kFsTexConstAt, fsTex.texWords, sizeof fsTex.texWords);
        memcpy(tableCpu + kFsTexSampAt, fsTex.sampWords, sizeof fsTex.sampWords);
        memcpy(tableCpu + kVsTexConstAt, vsTex.texWords, sizeof vsTex.texWords);
        memcpy(tableCpu + kVsTexSampAt, vsTex.sampWords, sizeof vsTex.sampWords);
    }
    MrtWords mrts[kMaxColorOutputs] = {};
    uint32_t srgbMask = 0;
    for (uint32_t i = 0; i < numRt; i++) {
        // (an unwritten slot with no attachment of its own names another attachment's memory: valid, and never written.
        // In a pass of depth alone it names the depth texture's, as RGBA8 -- 4 bytes a pixel as Depth32Float's plane is,
        // so its rows are the depth's rows -- which RB_MRT_CONTROL 0 never lets it write; memory the pass owns rather
        // than address 0, which nothing maps)
        const Attachment a = attachmentOf(pass, i);
        const Texture* named = a.texture != nullptr ? a.texture : firstAttachment(pass) != pass.depth ? firstAttachment(pass) : nullptr;
        if (named == nullptr) {
            const FormatInfo& rgba = *formatInfo(PixelFormat::kRGBA8Unorm);
            const Texture& d = *pass.depth;
            mrts[i] = MrtWords{rbMrtBufInfo(rgba.fmt6, TILE6_LINEAR, rgba.swap), rbMrtPitch(uint32_t(d.bytesPerRow())), rbMrtArrayPitch(uint32_t(d.buffer()->length())),
                               uint32_t(d.gpuAddress()), uint32_t(d.gpuAddress() >> 32), 0, spFsMrtReg(rgba.fmt6, false, false), false};
            continue;
        }
        mrts[i] = a.texture != nullptr ? mrtWords(*named, a.level, a.slice)
                                       : mrtWords(*named, named == attachmentOf(pass, 0).texture ? attachmentOf(pass, 0).level : 0,
                                                  named == attachmentOf(pass, 0).texture ? attachmentOf(pass, 0).slice : 0);
        if (mrts[i].srgb && fs.colorRegid[i] != kRegidNone) srgbMask |= 1u << i;
    }
    // each attachment's bin in a pass drawn in tiles
    for (uint32_t i = 0; gmem != nullptr && i < numRt; i++) {
        if (attachmentOf(pass, i).texture != nullptr) mrts[i].baseGmem = gmem->base[i];
    }
    const a6xx_threadsize fsThreads = fs.k.doubleThreadsize ? THREAD128 : THREAD64;
    const uint32_t* ij = fs.ijRegid;

    if (whole) {
        passStart(stream, W, H, table, o);
        // a Clear: the 2D engine fills the target before any draw state is written, as turnip's subpass begin does it;
        // the depth attachment's Clear after it (tu_clear_sysmem_attachment, each attachment in turn)
        clearAll(stream, pass, clears, table);
        zsClears(stream, pass, table);
    }
    // A framebuffer fetch reads the target through the texture unit while the RB writes it through the colour CCU: what
    // the draws before this one (or the pass's Clear) wrote is put in memory and the texture caches dropped before it
    // runs -- turnip's barrier for a sysmem feedback loop (FD_CCU_CLEAN_COLOR | FD_CACHE_INVALIDATE), the CCU flush
    // waited for as the tail waits for its own. Within ONE draw nothing orders a pixel's read after an earlier
    // primitive's write of it: Metal's raster order is not kept between overlapping primitives of one draw.
    // In a tile the draws before it wrote GMEM, not memory, so there is nothing to flush; but the texture unit keeps
    // what it read of the bin before (a second fetch in a pass read the tile as it was loaded, probe 9u: 4096 of 4096),
    // so they are waited for and its caches dropped.
    // In raster order the rasterizer orders a fetch after what the fetching draws before it wrote, but knows nothing of
    // the draws before those (fd6_draw.cc: CoreAnimation's label shadow over icons, the first triangle of each quad read
    // another tile): the first fetching draw after one that did not still gets the barrier. SpringBoard with the
    // ordering alone showed a widget's text cut by a band and the App Library's blur in blocks.
    // (in GMEM only: in sysmem the ordering bought nothing measurable over the barrier -- SpringBoard's heaviest passes
    // took some 50 ms either way -- and the barrier is what SpringBoard was looked at with)
    // (ws-hm-sbar) HM_FETCH_ORDER=1/2: sysmem too (FLUSH_PER_OVERLAP_AND_OVERWRITE below; the call site widens afterFetch for 2)
    // (redfin ubwcfetch) A620 FLUSH_PER_OVERLAP_AND_OVERWRITE does not keep UBWC flag/CCU lines coherent across
    // consecutive framebuffer-fetching draws in sysmem (caused CC slider striping and dock flicker under both
    // HM_UBWC_RT=1 and HM_UBWC_DISPLAY=1 with HM_FETCH_ORDER=1): keep the full CCU flush + invalidate barrier
    // whenever any colour attachment of the pass is UBWC-compressed.
    bool ubwcTarget = pass.color0 != nullptr && pass.color0->compressed();
    for (const ColorAttachment& a : pass.more) ubwcTarget = ubwcTarget || (a.texture != nullptr && a.texture->compressed());
    const bool sysOrdered = fs.fbRead && o.fbReadOrdered && gmem == nullptr && fetchOrderModeEnv() > 0 && !ubwcTarget;
    const bool ordered = (fs.fbRead && o.fbReadOrdered && gmem != nullptr) || sysOrdered;
    const bool barrier = fs.fbRead && o.fbReadBarrier && !skipFbBarrier && (!ordered || !afterFetch);
    if (fs.fbRead && gmem == nullptr) (barrier ? gFetchBarriers : gFetchOrdered).fetch_add(1, std::memory_order_relaxed);
    if (barrier && gmem != nullptr) {
        // (upstream 974c82ec1) CACHE_INVALIDATE pipelines behind prior draws (tu6_emit_flushes): no leading WFI needed
        event(stream, CACHE_INVALIDATE);
        stream.waitForIdle();
    }
    if (barrier && gmem == nullptr) {
        if (fetchLightModeEnv() != 0) {
            // (GPU-35) Turnip tu6_emit_flushes<A6XX>: PC_CCU_FLUSH_COLOR_TS pipelines behind RB draws;
            // no leading WFI and no DRAM waitForWord poll; single trailing WFI waits for flush + invalidate.
            eventTimestamp(stream, PC_CCU_FLUSH_COLOR_TS, table + kTableFbReadFlushAt, kFbReadFlushValue, false);
            event(stream, CACHE_INVALIDATE);
            stream.waitForIdle();
        } else {
            stream.waitForIdle();
            eventTimestamp(stream, PC_CCU_FLUSH_COLOR_TS, table + kTableFbReadFlushAt, kFbReadFlushValue, false);
            waitForWord(stream, table + kTableFbReadFlushAt, kFbReadFlushValue);
            event(stream, CACHE_INVALIDATE);
            stream.waitForIdle();
        }
    }
    // 4. no depth attachment (tu6_emit_zs :415-433; fd6 emit_zs(NULL), fd6_gmem.cc:231-247): RB_DEPTH_BUFFER_INFO
    // DEPTH6_NONE with its pitches and bases 0, GRAS_SU_DEPTH_BUFFER_INFO 0, RB_STENCIL_INFO 0
    // With one (tu6_emit_zs :437-475; fd6 emit_zs, fd6_gmem.cc:180-229): DEPTH6_32, the texture's pitch and layer size,
    // its base, BASE_GMEM 0 in sysmem, the same format in GRAS_SU_DEPTH_BUFFER_INFO, the flag buffer 0 (no UBWC), no
    // stencil. A6XX's RB_DEPTH_BUFFER_INFO has no tile field: the RB reads and writes depth TILE6_3, the only layout the
    // hardware has for it (fd6_layout.c:157-164), which is how texture.cpp lays a Depth32Float texture out.
    if (o.zsNone && pass.depth == nullptr) {
        regs(stream, REG_A6XX_RB_DEPTH_BUFFER_INFO, {A6XX_RB_DEPTH_BUFFER_INFO_DEPTH_FORMAT(DEPTH6_NONE), 0, 0, 0, 0, 0});
        reg(stream, REG_A6XX_GRAS_SU_DEPTH_BUFFER_INFO, A6XX_GRAS_SU_DEPTH_BUFFER_INFO_DEPTH_FORMAT(DEPTH6_NONE));
        reg(stream, REG_A6XX_RB_STENCIL_INFO, 0);
    }
    if (pass.depth != nullptr) {
        const Texture& d = *pass.depth;
        // (a depth array's layer: that many tiled planes on, sliceBytes apart)
        const uint64_t depthAt = d.levelAddress(pass.depthLevel) + uint64_t(pass.depthSlice) * d.sliceBytes();
        // (redfin hm-int4) Depth16Unorm: DEPTH6_16 (2 bytes a pixel); the rest DEPTH6_32
        const a6xx_depth_format depthFmt = d.format() == PixelFormat::kDepth16Unorm ? DEPTH6_16 : DEPTH6_32;
        regs(stream, REG_A6XX_RB_DEPTH_BUFFER_INFO,
             {A6XX_RB_DEPTH_BUFFER_INFO_DEPTH_FORMAT(depthFmt), A6XX_RB_DEPTH_BUFFER_PITCH(uint32_t(d.level(pass.depthLevel).pitch)),
              A6XX_RB_DEPTH_BUFFER_ARRAY_PITCH(uint32_t(d.depthPlaneBytes())), uint32_t(depthAt), uint32_t(depthAt >> 32),
              gmem != nullptr ? gmem->depthBase : 0u});
        reg(stream, REG_A6XX_GRAS_SU_DEPTH_BUFFER_INFO, A6XX_GRAS_SU_DEPTH_BUFFER_INFO_DEPTH_FORMAT(depthFmt));
        regs(stream, REG_A6XX_RB_DEPTH_FLAG_BUFFER_BASE, {0, 0, 0});
        if (pass.stencil != nullptr) {
            // the S8 plane as a separate stencil buffer (tu6_emit_zs's D32_SFLOAT_S8_UINT branch): SEPARATE_STENCIL, its
            // pitch and layer, its base, BASE_GMEM; A6XX's RB_STENCIL_INFO has no tile field -- stencil is TILE6_3, as laid out
            const uint64_t sb = d.gpuAddress() + d.stencilOffset();
            regs(stream, REG_A6XX_RB_STENCIL_INFO, {A6XX_RB_STENCIL_INFO_SEPARATE_STENCIL, uint32_t(d.stencilPitch() >> 6), uint32_t(d.stencilPlaneBytes() >> 6),
                                                    uint32_t(sb), uint32_t(sb >> 32), gmem != nullptr ? gmem->stencilBase : 0u});
        } else {
            reg(stream, REG_A6XX_RB_STENCIL_INFO, 0);
        }
    }
    // 5. the colour target (tu6_emit_mrt, tu_cmd_buffer.cc:482-576; r3d_dst, tu_clear_blit.cc:1380-1408; fd6 emit_mrt,
    // fd6_gmem.cc:60-147): RB_MRT[0]'s six registers as one pkt4 (BUF_INFO, PITCH, ARRAY_PITCH, BASE lo/hi, BASE_GMEM;
    // a seventh would land in RB_MRT_CONTROL[1]), SP_FS_MRT_REG[0], the flag buffer's three words 0 (no UBWC; inert
    // while RB_RENDER_CNTL.FLAG_MRTS is clear), GRAS_LRZ_MRT_BUF_INFO_0 the format, dither off, the sRGB bit in both
    // copies, GRAS_MAX_LAYER_INDEX 0
    // ...and RB_MRT[i] / SP_FS_MRT_REG[i] / the flag buffer for each further target the FS writes, the sRGB bit of each
    // in both copies (SRGB_MRTn is bit n in both registers)
    if (o.mrt) {
        for (uint32_t i = 0; i < numRt; i++) {
            const MrtWords& m = mrts[i];
            regs(stream, regRbMrt(REG_A6XX_RB_MRT_BUF_INFO, i), {m.bufInfo, m.pitch, m.arrayPitch, m.baseLo, m.baseHi, m.baseGmem});
            reg(stream, regSpFsMrtReg(i), m.spFsMrtReg);
            regs(stream, regRbMrtFlagBuffer(REG_A6XX_RB_MRT_FLAG_BUFFER_ADDR, i), {m.flagLo, m.flagHi, m.flagPitch});
        }
        reg(stream, REG_A6XX_GRAS_LRZ_MRT_BUF_INFO_0, A6XX_GRAS_LRZ_MRT_BUF_INFO_0_COLOR_FORMAT(mrtFormatOf(mrts[0].bufInfo)));
        reg(stream, REG_A6XX_RB_DITHER_CNTL, 0);
        reg(stream, REG_A6XX_RB_SRGB_CNTL, srgbMask);
        reg(stream, REG_A6XX_SP_SRGB_CNTL, srgbMask);
        reg(stream, REG_A6XX_GRAS_MAX_LAYER_INDEX, 0);
    }
    // 6. one sample (tu6_emit_msaa, tu_cmd_buffer.cc:892-910; fd6 emit_msaa, fd6_gmem.cc:1037-1061): RAS_MSAA_CNTL 0 and
    // DEST_MSAA_CNTL MSAA_DISABLE in the three blocks, the sample-location configs 0 (fd6_context.cc:300-306),
    // RB_BLIT_GMEM_MSAA_CNTL 0 (fd6's)
    // ...or a multisample pass's count in all three blocks without MSAA_DISABLE, as tu6_emit_msaa writes it: the GRAS
    // covers samples, the RB writes each covered one, the FS still runs once a pixel (no sample shading). The sample
    // configs stay 0, the standard locations (tu6_emit_sample_locations without custom ones).
    if (o.msaaOff) {
        const a3xx_msaa_samples m = samples == 4 ? MSAA_FOUR : samples == 2 ? MSAA_TWO : MSAA_ONE;
        regs(stream, REG_A6XX_SP_TP_RAS_MSAA_CNTL, {A6XX_SP_TP_RAS_MSAA_CNTL_SAMPLES(m),
                                                    m == MSAA_ONE ? A6XX_SP_TP_DEST_MSAA_CNTL_MSAA_DISABLE : A6XX_SP_TP_DEST_MSAA_CNTL_SAMPLES(m)});
        reg(stream, REG_A6XX_SP_TP_SAMPLE_CONFIG, 0);
        regs(stream, REG_A6XX_GRAS_RAS_MSAA_CNTL, {A6XX_GRAS_RAS_MSAA_CNTL_SAMPLES(m),
                                                   m == MSAA_ONE ? A6XX_GRAS_DEST_MSAA_CNTL_MSAA_DISABLE : A6XX_GRAS_DEST_MSAA_CNTL_SAMPLES(m), 0});   // ..., GRAS_SAMPLE_CONFIG
        regs(stream, REG_A6XX_RB_RAS_MSAA_CNTL, {A6XX_RB_RAS_MSAA_CNTL_SAMPLES(m),
                                                 m == MSAA_ONE ? A6XX_RB_DEST_MSAA_CNTL_MSAA_DISABLE : A6XX_RB_DEST_MSAA_CNTL_SAMPLES(m), 0});       // ..., RB_SAMPLE_CONFIG
        reg(stream, REG_A6XX_RB_BLIT_GMEM_MSAA_CNTL, 0);
    }
    // 7. RB_RENDER_CNTL: CCUSINGLECACHELINESIZE 2 in both pipelines (tu_cmd_buffer.cc:633-693; fd6_gmem.cc:531-552), 0 in
    // r3d_dst (tu_clear_blit.cc:1408) -- renderCntlZero for the bisect. A plain type-4: has_cp_reg_write is false here.
    if (o.renderCntl) {
        uint32_t flagMrts = 0;
        for (uint32_t i = 0; i < numRt; i++) flagMrts |= mrts[i].flagPitch != 0 ? 1u << i : 0u;
        reg(stream, REG_A6XX_RB_RENDER_CNTL, o.renderCntlZero ? 0u : rbRenderCntlSysmem() | A6XX_RB_RENDER_CNTL_FLAG_MRTS(flagMrts));
    }
    // 8. LRZ off (tu_lrz.cc:936-944 via a zero state; r3d :1622-1623; fd6 build_lrz with no zsbuf, fd6_emit.cc:262-270)
    // and fd6's zeroed LRZ buffer registers (emit_lrz, fd6_gmem.cc:250-260): BASE (2), PITCH, FAST_CLEAR_BUFFER_BASE (2)
    if (o.lrzOff) {
        reg(stream, REG_A6XX_GRAS_LRZ_CNTL, 0);
        reg(stream, REG_A6XX_RB_LRZ_CNTL, 0);
        regs(stream, REG_A6XX_GRAS_LRZ_BUFFER_BASE, {0, 0, 0, 0, 0});
    }
    // 9. program config (tu6_emit_program_config, tu_pipeline.cc:1272-1300; fd6 setup_config_stateobj, fd6_program.cc:
    // 400-458): HLSQ_INVALIDATE_CMD for the five graphics stages and the 3D IBOs, then SP_xS_CONFIG / HLSQ_xS_CNTL per
    // stage with HS, DS and GS off (NTEX = NSAMP = num_samp = 0; CONSTLEN in the field's units of 4 vec4, the FS's 0 is
    // ENABLED alone), SP_IBO_COUNT 0 (fd6's nibo(fs))
    const uint32_t skipMode = skipProg ? drawSkip() : 0;   // (ws-hm-int13b) HM_SKIP_PROG
    // (redfin hm-perf) HM_GROUP_SKIP: whether group BIT's key K (N words) is what the last draw wrote; KEY is kept for the next
    auto groupSame = [groups](uint32_t bit, uint32_t* key, const uint32_t* k, size_t n) {
        if (groups == nullptr) return false;
        const bool same = (groups->known & bit) != 0 && std::memcmp(key, k, n * 4) == 0;
        if (!same) std::memcpy(key, k, n * 4);
        groups->known |= bit;
        return same;
    };
    auto groupForget = [groups](uint32_t bit) {
        if (groups != nullptr) groups->known &= ~bit;
    };
    if (o.programConfig) {
        if (!(skipMode & kSkipProgInv)) reg(stream, REG_A6XX_HLSQ_INVALIDATE_CMD,
            A6XX_HLSQ_INVALIDATE_CMD_VS_STATE | A6XX_HLSQ_INVALIDATE_CMD_HS_STATE | A6XX_HLSQ_INVALIDATE_CMD_DS_STATE |
                A6XX_HLSQ_INVALIDATE_CMD_GS_STATE | A6XX_HLSQ_INVALIDATE_CMD_FS_STATE | A6XX_HLSQ_INVALIDATE_CMD_GFX_IBO);
        else if (ibos.count != 0) reg(stream, REG_A6XX_HLSQ_INVALIDATE_CMD, A6XX_HLSQ_INVALIDATE_CMD_GFX_IBO);
        const uint32_t pc[5] = {spXsConfig(vs.k.numSamp, vs.k.numSamp, vs.k.numIbos), hlsqVsCntl(vs.k.constlen),
                                spXsConfig(fs.k.numSamp, fs.k.numSamp, fs.k.numIbos), hlsqFsCntl(fs.k.constlen), ibos.count};
        if (!groupSame(GroupKeys::kProgramConfig, groups != nullptr ? groups->pc : nullptr, pc, 5)) {
        reg(stream, REG_A6XX_SP_VS_CONFIG, pc[0]);
        reg(stream, REG_A6XX_HLSQ_VS_CNTL, pc[1]);
        reg(stream, REG_A6XX_SP_HS_CONFIG, 0);
        reg(stream, REG_A6XX_HLSQ_HS_CNTL, 0);
        reg(stream, REG_A6XX_SP_DS_CONFIG, 0);
        reg(stream, REG_A6XX_HLSQ_DS_CNTL, 0);
        reg(stream, REG_A6XX_SP_GS_CONFIG, 0);
        reg(stream, REG_A6XX_HLSQ_GS_CNTL, 0);
        reg(stream, REG_A6XX_SP_FS_CONFIG, pc[2]);
        reg(stream, REG_A6XX_HLSQ_FS_CNTL, pc[3]);
        // the 3D IBO table's count (fd6's nibo(fs); here the larger of the two stages', the table being one), and the table
        // itself: CP_LOAD_STATE6 (the plain opcode) of ST6_SHADER into SB6_IBO, as both witnesses load it (tu_pipeline.cc:
        // 183, fd6_image.cc:308-335 -- bindless there, from the table here, the SP_CS_IBO way), then SP_IBO at it
        reg(stream, REG_A6XX_SP_IBO_COUNT, ibos.count);
        }
        if (ibos.count != 0) {
            uint32_t w[3] = {loadState6_0(0, ST6_SHADER, SS6_INDIRECT, SB6_IBO, ibos.count), CP_LOAD_STATE6_1_EXT_SRC_ADDR(uint32_t(table + kGfxIboAt)),
                             CP_LOAD_STATE6_2_EXT_SRC_ADDR_HI(uint32_t((table + kGfxIboAt) >> 32))};
            stream.packet(CP_LOAD_STATE6, w, 3);
            reg64(stream, REG_A6XX_SP_IBO, table + kGfxIboAt);
        }
    } else {
        groupForget(GroupKeys::kProgramConfig);
    }
    // 10. the two programs (tu6_emit_xs, tu_shader.cc:1238-1356; fd6_emit_shader, fd6_program.cc:100-245): CTRL_REG0 (the
    // VS's MERGEDREGS is bit 20 and it has no THREADSIZE; the FS's has THREADSIZE, VARYING, UNK24 always, MERGEDREGS bit
    // 31), INSTRLEN, the 7-register OBJ_START block with the private memory's address and layout (zeros for a stage with
    // none), HW_STACK_OFFSET the per-SP size as turnip writes it (tu_shader.cc:1328-1338), the ST6_SHADER
    // preload of min(instrlen, 127) units from the 128-byte aligned program, the immediates as compute uploads them
    // (ST6_CONSTANTS, direct, at immediatesOffsetVec4)
    // ... then the pushed constant ranges, indirect, as compute uploads them (fd6_emit_user_consts / tu6_emit_xs's ranges,
    // tu_shader.cc:1397-1421) into the stage's own block
    auto programOf = [&](const Stage& s, const Bindings& b, const std::vector<PushedRange>& ranges, const std::vector<uint32_t>& ubos, uint64_t address,
                         uint32_t ctrlReg0, uint32_t regCtrl0, uint32_t regInstrlen, uint32_t regObjFirstExec, uint32_t regHwStackOffset) {
        reg(stream, regCtrl0, ctrlReg0);
        reg(stream, regInstrlen, s.k.instrlen);
        // (the CS's field helpers: the VS's and the FS's registers lay their fields out the same, and tu6_emit_xs writes
        // every stage's through the VS's)
        const PrivateMemory pm = s.k.pvtmemSize != 0 ? b.privateMemory : PrivateMemory{};
        regs(stream, regObjFirstExec,
             {0, uint32_t(address), uint32_t(address >> 32), A6XX_SP_CS_PVT_MEM_PARAM_MEMSIZEPERITEM(pm.perFiber), uint32_t(pm.address),
              uint32_t(pm.address >> 32), A6XX_SP_CS_PVT_MEM_SIZE_TOTALPVTMEMSIZE(pm.perSp) | (pm.perWave ? A6XX_SP_CS_PVT_MEM_SIZE_PERWAVEMEMLAYOUT : 0u)});
        reg(stream, regHwStackOffset, A6XX_SP_CS_PVT_MEM_HW_STACK_OFFSET_OFFSET(pm.perSp));
        if (!skipProg) loadIndirect(stream, s, ST6_SHADER, 0, std::min(s.k.instrlen, chip().instrCacheSize), address);
        if (s.k.numImmediates != 0 && !(skipProg && (skipMode & kSkipProgImm))) {   // (ws-hm-int13b) loaded every draw unless HM_SKIP_PROG=old/noinv
            // (ws-hm-int13) on the stack when it fits (was a vector a draw), the same words
            const size_t nImm = (size_t(s.k.numImmediates) + 3) & ~size_t(3);
            uint32_t immLocal[256];
            std::vector<uint32_t> immHeap;
            uint32_t* imm = immLocal;
            if (nImm > 256) immHeap.resize(nImm), imm = immHeap.data();
            memcpy(imm, s.k.immediates, size_t(s.k.numImmediates) * 4);
            for (size_t z = s.k.numImmediates; z < nImm; z++) imm[z] = 0;
            loadDirect(stream, s, ST6_CONSTANTS, s.k.immediatesOffsetVec4, uint32_t(nImm / 4), imm, uint32_t(nImm));
        }
        for (const PushedRange& r : ranges) {
            if (r.copy) {
                // (the copy landed before the load reads it: CP_WAIT_MEM_WRITES, then the micro engine caught up, as
                // turnip waits after its own CP_MEM_TO_MEM)
                if (r.padded) {
                    // the slot's zeros now (this processor writes the table), the bound bytes over them by the CP
                    memset(tableCpu + r.copyAt, 0, 16ull * r.units);
                    if (r.padDwords != 0) stream.memcpy(table + r.copyAt, r.from, r.padDwords);
                } else {
                    stream.memcpy(table + r.copyAt, r.from, r.units * 4);
                }
                stream.packet(pm4::kWaitMemWrites, nullptr, 0);
                stream.waitForMe();
                loadIndirect(stream, s, ST6_CONSTANTS, r.offsetVec4, r.units, table + r.copyAt);
            } else if (r.allZero) {
                static const uint32_t kZeroWords[64]{};
                if (r.units * 4 <= 64) {
                    loadDirect(stream, s, ST6_CONSTANTS, r.offsetVec4, r.units, kZeroWords, r.units * 4);
                } else {
                    std::vector<uint32_t> z(r.units * 4, 0u);
                    loadDirect(stream, s, ST6_CONSTANTS, r.offsetVec4, r.units, z.data(), uint32_t(z.size()));
                }
            } else if (r.inlineCount != 0) {
                loadDirect(stream, s, ST6_CONSTANTS, r.offsetVec4, r.units, r.inlineWords, r.inlineCount);
            } else if (!r.words.empty()) {
                loadDirect(stream, s, ST6_CONSTANTS, r.offsetVec4, r.units, r.words.data(), uint32_t(r.words.size()));
            } else {
                loadIndirect(stream, s, ST6_CONSTANTS, r.offsetVec4, r.units, r.from);
            }
        }
        // the UBO descriptors from the packet, before the constants in Gallium's order (fd6_emit_user_consts :332-337;
        // the two loads do not overlap, so the order is the witness's and nothing more)
        if (!ubos.empty()) {
            loadDirect(stream, s, ST6_UBO, 0, uint32_t(ubos.size() / 2), ubos.data(), uint32_t(ubos.size()));
        }
    };
    if (o.programVs) {
        programOf(vs, vsBindings, vsRanges, vsUbos, vsProgram, spVsCtrlReg0(uint32_t(vs.k.maxReg + 1), uint32_t(vs.k.maxHalfReg + 1), vs.k.branchstackHw, vs.k.mergedRegs, vs.k.earlyPreamble && chip().hasEarlyPreamble),
                  REG_A6XX_SP_VS_CTRL_REG0, REG_A6XX_SP_VS_INSTRLEN, REG_A6XX_SP_VS_OBJ_FIRST_EXEC_OFFSET, REG_A6XX_SP_VS_PVT_MEM_HW_STACK_OFFSET);
    }
    // 10a. the VS's driver params, every draw since they are the draw's own (tu6_emit_vs_params, tu_cmd_buffer.cc:
    // 6135-6205: one vec4 of draw id, vertex offset, first instance, 0). The AIR front end reads Metal's [[base_vertex]]
    // as first_vertex and makes [[instance_id]] the hardware's zero-based id plus base_instance, so a VS with either
    // reads these; the vertex offset is the one VFD_INDEX_OFFSET adds, the base vertex of an indexed draw or the
    // vertex start of the other kind, as Vulkan's firstVertex is.
    if (vs.k.driverParamsOffsetVec4 >= 0) {
        const uint32_t params[4] = {0, draw.indexBuffer != nullptr ? uint32_t(draw.baseVertex) : draw.vertexStart, draw.baseInstance, 0};
        loadDirect(stream, vs, ST6_CONSTANTS, uint32_t(vs.k.driverParamsOffsetVec4), 1, params, 4);
    }
    if (o.programFs) {
        programOf(fs, fsBindings, fsRanges, fsUbos, fsProgram,
                  spFsCtrlReg0(uint32_t(fs.k.maxReg + 1), uint32_t(fs.k.maxHalfReg + 1), fs.k.branchstackHw, fsThreads, fs.totalIn != 0, fs.needFullQuad != 0,
                               fs.needPixlod != 0, fs.k.earlyPreamble && chip().hasEarlyPreamble, fs.k.mergedRegs),
                  REG_A6XX_SP_FS_CTRL_REG0, REG_A6XX_SP_FS_INSTRLEN, REG_A6XX_SP_FS_OBJ_FIRST_EXEC_OFFSET, REG_A6XX_SP_FS_PVT_MEM_HW_STACK_OFFSET);
    }
    // (DSP-15) FS driver params: IR3_DP_FS(frag_size) sits at dword 8 (vec4 offset +2), carrying upright surface (W, H) as floats
    if (fs.k.driverParamsOffsetVec4 >= 0 && pass.rotation != 0) {
        const uint32_t params[4] = {fui(float(W)), fui(float(H)), 0, 0};
        loadDirect(stream, fs, ST6_CONSTANTS, uint32_t(fs.k.driverParamsOffsetVec4) + 2, 1, params, 4);
    }
    // 10b. the FS's textures and samplers, Gallium's FS_TEX group in its order (fd6_texture.cc:593-687): the samplers into
    // SB6_FS_TEX as ST6_SHADER (16 bytes a unit), their pointer, the textures as ST6_CONSTANTS (64), their pointer, the
    // count; SP_FS_TEX_COUNT 0 without textures, so that no earlier owner's count is left (the register is context state).
    // SP_FS_CONFIG's NTEX and NSAMP (step 9) stay ir3's num_samp, as compute leaves SP_CS_CONFIG's.
    if (o.fsTextures && !skipFsTex) {
        if (fsTex.numTex != 0) {
            uint32_t w[3] = {loadState6_0(0, ST6_SHADER, SS6_INDIRECT, SB6_FS_TEX, fsTex.numSamp), CP_LOAD_STATE6_1_EXT_SRC_ADDR(uint32_t(table + kFsTexSampAt)),
                             CP_LOAD_STATE6_2_EXT_SRC_ADDR_HI(uint32_t((table + kFsTexSampAt) >> 32))};
            stream.packet(CP_LOAD_STATE6_FRAG, w, 3);
            reg64(stream, REG_A6XX_SP_FS_TEX_SAMP, table + kFsTexSampAt);
            uint32_t t[3] = {loadState6_0(0, ST6_CONSTANTS, SS6_INDIRECT, SB6_FS_TEX, fsTex.numTex), CP_LOAD_STATE6_1_EXT_SRC_ADDR(uint32_t(table + kFsTexConstAt)),
                             CP_LOAD_STATE6_2_EXT_SRC_ADDR_HI(uint32_t((table + kFsTexConstAt) >> 32))};
            stream.packet(CP_LOAD_STATE6_FRAG, t, 3);
            reg64(stream, REG_A6XX_SP_FS_TEX_CONST, table + kFsTexConstAt);
        }
        reg(stream, REG_A6XX_SP_FS_TEX_COUNT, fsTex.numTex);
    }
    // 10c. the VS's, the same group by CP_LOAD_STATE6_GEOM into SB6_VS_TEX (fd6_texture.cc's VS_TEX); its count as well
    // written 0 without textures, so that no earlier owner's stays
    if (o.vsTextures) {
        if (vsTex.numTex != 0) {
            uint32_t w[3] = {loadState6_0(0, ST6_SHADER, SS6_INDIRECT, SB6_VS_TEX, vsTex.numSamp), CP_LOAD_STATE6_1_EXT_SRC_ADDR(uint32_t(table + kVsTexSampAt)),
                             CP_LOAD_STATE6_2_EXT_SRC_ADDR_HI(uint32_t((table + kVsTexSampAt) >> 32))};
            stream.packet(CP_LOAD_STATE6_GEOM, w, 3);
            reg64(stream, REG_A6XX_SP_VS_TEX_SAMP, table + kVsTexSampAt);
            uint32_t t[3] = {loadState6_0(0, ST6_CONSTANTS, SS6_INDIRECT, SB6_VS_TEX, vsTex.numTex), CP_LOAD_STATE6_1_EXT_SRC_ADDR(uint32_t(table + kVsTexConstAt)),
                             CP_LOAD_STATE6_2_EXT_SRC_ADDR_HI(uint32_t((table + kVsTexConstAt) >> 32))};
            stream.packet(CP_LOAD_STATE6_GEOM, t, 3);
            reg64(stream, REG_A6XX_SP_VS_TEX_CONST, table + kVsTexConstAt);
        }
        reg(stream, REG_A6XX_SP_VS_TEX_COUNT, vsTex.numTex);
    }
    // 11. the vertex fetch with no attributes (tu6_emit_vs, tu_shader.cc:1902-1967; fd6 emit_vs_system_values,
    // fd6_program.cc:510-556): PC/VFD_MULTIVIEW_CNTL 0, VFD_CONTROL_0 0 (no fetches, no decodes), VFD_CONTROL_1 with the
    // VS's vertex and instance id registers (kRegidNone for the rest), the HS/DS/GS id registers all kRegidNone
    // (VFD_CONTROL_2..5 for NULL stages, :1972-2036), VFD_CONTROL_6 0 (no primitive id), VFD_INDEX_OFFSET = vertexStart
    // (added to the vertex id through the static VFD_ADD_OFFSET.VERTEX: Metal's [[vertex_id]] includes it), the instance
    // start 0, PC_RESTART_INDEX all ones (fd6_draw.cc:416-422)
    // With [[stage_in]] attributes: VFD_CONTROL_0 counts them, the decode and destination tables follow by attribute,
    // each used fetch by Metal buffer index (BASE, SIZE to the bound end, STRIDE); the 32 fetch sizes were zeroed at the
    // batch start, so an unused fetch reads nothing (fd6_emit.cc:1056-1059).
    if (o.vfd) {
        // (redfin hm-perf) HM_GROUP_SKIP: the part decided by the program and its vertex descriptor (the multiview, control,
        // decode and destination registers); the fetches' bases and the offsets, the draw's own, are written every draw
        const uint32_t nf = std::min<uint32_t>(fetch.count, kMaxVertexAttributes);
        const uint32_t ctrl1 = vfdControl1(vs.vertexIdRegid, vs.instanceIdRegid, kRegidNone, kRegidNone);
        bool vfdSame = false;
        if (groups != nullptr) {
            uint32_t k[2 + 3 * kMaxVertexAttributes];
            k[0] = fetch.count, k[1] = ctrl1;
            for (uint32_t loc = 0; loc < nf; loc++) k[2 + 3 * loc] = fetch.decode[loc], k[3 + 3 * loc] = fetch.stepRate[loc], k[4 + 3 * loc] = fetch.dest[loc];
            const uint32_t n = 2 + 3 * nf;
            vfdSame = (groups->known & GroupKeys::kVfd) && groups->vfdN == n && std::memcmp(groups->vfd, k, 4ull * n) == 0;
            if (!vfdSame) std::memcpy(groups->vfd, k, 4ull * n), groups->vfdN = n;
            groups->known |= GroupKeys::kVfd;
        }
        if (!vfdSame) {
        reg(stream, REG_A6XX_PC_MULTIVIEW_CNTL, 0);
        reg(stream, REG_A6XX_VFD_MULTIVIEW_CNTL, 0);
        regs(stream, REG_A6XX_VFD_CONTROL_0,
             {A6XX_VFD_CONTROL_0_FETCH_CNT(fetch.count) | A6XX_VFD_CONTROL_0_DECODE_CNT(fetch.count),
              ctrl1, vfdControl2None(), vfdControl3None(), vfdControl4None(),
              vfdControl5None(), 0});
        }
        if (fetch.count != 0) {
            if (!vfdSame) {
            uint32_t dec[2 * kMaxVertexAttributes], dst[kMaxVertexAttributes];   // (ws-hm-int13: were two vectors grown a word at a time)
            for (uint32_t loc = 0; loc < nf; loc++) {
                dec[2 * loc] = fetch.decode[loc];
                dec[2 * loc + 1] = fetch.stepRate[loc];
                dst[loc] = fetch.dest[loc];
            }
            stream.registers(REG_A6XX_VFD_DECODE_INSTR, dec, 2 * nf);
            stream.registers(REG_A6XX_VFD_DEST_CNTL_INSTR, dst, nf);
            }
            for (uint32_t bi = 0; bi < kMaxVertexBuffers; bi++) {
                if (!fetch.used[bi]) continue;
                regs(stream, regVfdFetchBase(bi), {uint32_t(fetch.base[bi]), uint32_t(fetch.base[bi] >> 32), fetch.size[bi], fetch.stride[bi]});
            }
        }
        // the vertex id's offset (an indexed draw's base vertex) and the first instance, as tu6_emit_vs_params writes
        // them (tu_cmd_buffer.cc:6178-6180): the fetch of per-instance attributes starts there, while the instance id
        // the VS reads stays zero based and Metal's base is added from the driver params below; the restart index the
        // index type's all-ones (vk_index_to_restart: 0xffff for 16-bit indices, tu_cmd_buffer.cc:2840-2862)
        regs(stream, REG_A6XX_VFD_INDEX_OFFSET, {draw.indexBuffer != nullptr ? uint32_t(draw.baseVertex) : draw.vertexStart, draw.baseInstance});
        reg(stream, REG_A6XX_PC_RESTART_INDEX, draw.indexBuffer != nullptr && draw.indexType == 0 ? 0xffffu : 0xffffffffu);
    } else {
        groupForget(GroupKeys::kVfd);
    }
    // 12. the VPC link (tu6_emit_vpc, tu_pipeline.cc:890-1070; fd6 emit_vpc, fd6_program.cc:558-908) from render::link's
    // result: SP_VS_OUT_REG two entries a register, SP_VS_VPC_DST_REG four locations a register, VPC_VS_PACK (stride,
    // position location, no point size), the clip and layer registers with every location 0xff and both _V2 copies,
    // GRAS_VS_CL_CNTL and GRAS_VS_LAYER_CNTL 0, PC_VS_OUT_CNTL's stride, SP_VS_PRIMITIVE_CNTL.OUT, the eight interp and
    // eight replace-mode registers all written (fd6's form, emit_interp_state :1365-1370; turnip writes none without
    // varyings and a stale PS_REPL from the window server's RECTLIST blit would corrupt the first varying draw),
    // PC_PS_CNTL 0, and stream-out off as tu6_setup_streamout writes it (tu_pipeline.cc:496-512; type-4 here, not
    // CP_CONTEXT_REG_BUNCH)
    const bool useSb = memo != nullptr && stateBlockOn() && (o.vpc || o.fsInputs || o.fsOutputs);
    if (useSb) {
        const bool fragDepthSb = fs.depthRegid != kRegidNone && pass.depth != nullptr;
        const uint64_t sbKey = uint64_t(dropMask) | (uint64_t(numRt) << 8) | (uint64_t(numOut) << 12) |
                               (uint64_t(fsThreads) << 16) | (uint64_t(fragDepthSb ? 1 : 0) << 24) |
                               (uint64_t(dual ? 1 : 0) << 25) | (uint64_t(o.vpc ? 1 : 0) << 26) |
                               (uint64_t(o.fsInputs ? 1 : 0) << 27) | (uint64_t(o.fsOutputs ? 1 : 0) << 28);
        const std::vector<uint32_t>* cached = nullptr;
        {
            std::lock_guard<std::mutex> g(memo->m);
            for (const ProgramMemo::StateBlock& b : memo->stateBlocks) {
                if (b.key == sbKey) {
                    cached = &b.words;
                    break;
                }
            }
        }
        if (cached == nullptr) {
            pm4::Stream sbStream;
    if (o.vpc) {
        for (uint32_t i = 0; i < (link.cnt + 1) / 2; i++) {
            const Linkage::Var& a = link.var[2 * i];
            const bool hasB = 2 * i + 1 < link.cnt;
            const Linkage::Var& b = link.var[hasB ? 2 * i + 1 : 2 * i];
            reg(sbStream, regSpVsOutReg(i), spVsOutReg(a.regid, a.compmask, hasB ? b.regid : 0u, hasB ? b.compmask : 0u));
        }
        for (uint32_t i = 0; i < (link.cnt + 3) / 4; i++) {
            uint32_t loc[4] = {0, 0, 0, 0};
            for (uint32_t j = 0; j < 4 && 4 * i + j < link.cnt; j++) loc[j] = link.var[4 * i + j].loc;
            reg(sbStream, regSpVsVpcDstReg(i), spVsVpcDstReg(loc[0], loc[1], loc[2], loc[3]));
        }
        reg(sbStream, REG_A6XX_VPC_VS_PACK, vpcVsPack(link.maxLoc, link.positionLoc, link.psizeLoc));
        reg(sbStream, REG_A6XX_VPC_VS_CLIP_CNTL, vpcVsClipCntl(0));
        reg(sbStream, REG_A6XX_VPC_VS_CLIP_CNTL_V2, vpcVsClipCntl(0));
        reg(sbStream, REG_A6XX_GRAS_VS_CL_CNTL, grasVsClCntl(0, 0));
        reg(sbStream, REG_A6XX_PC_VS_OUT_CNTL, pcVsOutCntl(link.maxLoc, link.psizeLoc != kLocNone));
        reg(sbStream, REG_A6XX_SP_VS_PRIMITIVE_CNTL, spVsPrimitiveCntl(link.cnt));
        reg(sbStream, REG_A6XX_VPC_VS_LAYER_CNTL, vpcVsLayerCntl());
        reg(sbStream, REG_A6XX_VPC_VS_LAYER_CNTL_V2, vpcVsLayerCntl());
        reg(sbStream, REG_A6XX_GRAS_VS_LAYER_CNTL, 0);
        sbStream.registers(regVpcVaryingInterpMode(0), link.interpMode, kVpcVaryingRegs);
        sbStream.registers(regVpcVaryingPsReplMode(0), link.psReplMode, kVpcVaryingRegs);
        reg(sbStream, REG_A6XX_PC_PS_CNTL, 0);
        reg(sbStream, REG_A6XX_VPC_SO_CNTL, 0);
        reg(sbStream, REG_A6XX_VPC_SO_STREAM_CNTL, 0);
        reg(sbStream, REG_A6XX_PC_SO_STREAM_CNTL, 0);
    }
    // 13. the FS's inputs (tu6_emit_fs_inputs, tu_shader.cc:1627-1812; fd6 emit_fs_inputs, fd6_program.cc:921-1112):
    // SP_FS_PREFETCH_CNTL with no prefetch commands and IJ_WRITE_DISABLE when no perspective pixel barycentric is read;
    // the five HLSQ_CONTROL registers (PRIMALLOCTHRESHOLD 7 for this chip; the regids, kRegidNone where unread; the ij
    // registers in ir3_bary order into the register fields' order); HLSQ_FS_CNTL_0; GRAS_CNTL and RB_RENDER_CONTROL0
    // with the same IJ bits and COORD_MASK (IJ_LINEAR_PIXEL also when the FS reads its face or its coordinate: need_size,
    // :1747-1756), RB_RENDER_CONTROL0's UNK10 with varyings, RB_RENDER_CONTROL1 from the face/sample regids; the
    // sample registers 0; VPC_VAR_DISABLE[0..3] = ~varmask; VPC_CNTL_0 with NUMNONPOSVAR = total_in
    const bool needSize = validReg(fs.faceRegid) || fs.fragcoordCompmask != 0;
    const uint32_t ijbits = ijBits(ij, needSize, false);
    if (o.fsInputs) {
        {
            // with the prefetch commands after it in the same pkt4 (fd6 emit_fs_inputs, fd6_program.cc:947-971; A6XX keeps the
            // slots in the command, no SP_FS_BINDLESS_PREFETCH_CMD)
            uint32_t w[1 + kMaxSamplerPrefetch];
            w[0] = spFsPrefetchCntl(fs.numSamplerPrefetch, !validReg(ij[IJ_PERSP_PIXEL]), fs.prefetchEndOfQuad != 0);
            for (uint32_t i = 0; i < fs.numSamplerPrefetch; i++) {
                const SamplerPrefetch& pf = fs.prefetch[i];
                w[1 + i] = spFsPrefetchCmd(pf.src, pf.sampId, pf.texId, pf.dst, pf.wrmask, pf.half != 0, pf.cmd);
            }
            sbStream.registers(REG_A6XX_SP_FS_PREFETCH_CNTL, w, 1 + fs.numSamplerPrefetch);
        }
        regs(sbStream, REG_A6XX_HLSQ_CONTROL_1_REG,
             {hlsqControl1Reg(), hlsqControl2Reg(fs.faceRegid, fs.sampleIdRegid, fs.sampleMaskInRegid, ij[IJ_PERSP_CENTER_RHW]),
              hlsqControl3Reg(ij[IJ_PERSP_PIXEL], ij[IJ_LINEAR_PIXEL], ij[IJ_PERSP_CENTROID], ij[IJ_LINEAR_CENTROID]),
              hlsqControl4Reg(ij[IJ_PERSP_SAMPLE], ij[IJ_LINEAR_SAMPLE], fs.fragCoordRegid, validReg(fs.fragCoordRegid) ? fs.fragCoordRegid + 2 : kRegidNone),
              hlsqControl5Reg()});
        reg(sbStream, REG_A6XX_HLSQ_FS_CNTL_0, hlsqFsCntl0(fsThreads, fs.totalIn != 0));
        reg(sbStream, REG_A6XX_GRAS_CNTL, grasCntl(ijbits, fs.fragcoordCompmask));
        regs(sbStream, REG_A6XX_RB_RENDER_CONTROL0,
             {rbRenderControl0(ijbits, fs.fragcoordCompmask, fs.totalIn != 0),
              rbRenderControl1(validReg(fs.faceRegid), validReg(fs.sampleIdRegid), validReg(fs.sampleMaskInRegid), validReg(ij[IJ_PERSP_CENTER_RHW]))});
        reg(sbStream, REG_A6XX_RB_SAMPLE_CNTL, 0);
        reg(sbStream, REG_A6XX_GRAS_LRZ_PS_INPUT_CNTL, 0);
        reg(sbStream, REG_A6XX_GRAS_SAMPLE_CNTL, 0);
        uint32_t disable[kVpcVarDisableRegs];
        for (uint32_t i = 0; i < kVpcVarDisableRegs; i++) disable[i] = vpcVarDisable(link.varmask[i]);
        sbStream.registers(regVpcVarDisable(0), disable, kVpcVarDisableRegs);
        reg(sbStream, REG_A6XX_VPC_CNTL_0, vpcCntl0(fs.totalIn, kLocNone, fs.totalIn != 0, kLocNone));
    }
    // 14. the FS's outputs (tu6_emit_fs_outputs, tu_shader.cc:1816-1898; fd6 emit_fs_outputs :1114-1184 and
    // build_prog_fb_rast, fd6_emit.cc:302-350): SP_FS_OUTPUT_CNTL0 with no depth/sample-mask/stencil register, MRT 1 in
    // both CNTL1 copies, SP_FS_OUTPUT_REG[0] the colour register, RENDER_COMPONENTS 0xf for the one target in both
    // copies, RB_FS_OUTPUT_CNTL0 0 (nothing but colour is written)
    // (with MRT n and SP_FS_OUTPUT_REG[0 .. n-1] for an FS that writes n targets: the registers run on from CNTL1)
    if (o.fsOutputs) {
        // (the components of a slot drawn as unwritten -- no attachment for it in this pass -- taken out of the link's)
        uint32_t components = link.mrtComponents;
        for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
            if (fs.colorRegid[i] == kRegidNone) components &= ~(0xfu << (4 * i));
        }
        // (a depth written by the stage, into a pass with a depth attachment: its register, and FRAG_WRITES_Z, as
        // tu6_emit_fs_outputs sets them for a stage writing FRAG_RESULT_DEPTH)
        const bool fragDepth = fs.depthRegid != kRegidNone && pass.depth != nullptr;
        uint32_t out[3 + kMaxColorOutputs] = {components, spFsOutputCntl0(fragDepth ? fs.depthRegid : kRegidNone, kRegidNone, kRegidNone, dual),
                                              A6XX_SP_FS_OUTPUT_CNTL1_MRT(numRt)};   // (ws-hm-int13: was a vector)
        uint32_t nOut = 3;
        for (uint32_t i = 0; i < numOut && i < kMaxColorOutputs; i++) out[nOut++] = spFsOutputReg(fs.colorRegid[i], fs.colorHalf[i] != 0);
        sbStream.registers(REG_A6XX_SP_FS_RENDER_COMPONENTS, out, nOut);
        regs(sbStream, REG_A6XX_RB_FS_OUTPUT_CNTL0, {(fragDepth ? A6XX_RB_FS_OUTPUT_CNTL0_FRAG_WRITES_Z : 0u) | (dual ? A6XX_RB_FS_OUTPUT_CNTL0_DUAL_COLOR_IN_ENABLE : 0u),
                                                   A6XX_RB_FS_OUTPUT_CNTL1_MRT(numRt), components});
    }
            std::lock_guard<std::mutex> g(memo->m);
            for (const ProgramMemo::StateBlock& b : memo->stateBlocks) {
                if (b.key == sbKey) { cached = &b.words; break; }
            }
            if (cached == nullptr) {
                memo->stateBlocks.push_back(ProgramMemo::StateBlock{sbKey, sbStream.words()});
                cached = &memo->stateBlocks.back().words;
            }
        }
        replayStateBlock(stream, *cached);
    } else {
    if (o.vpc) {
        for (uint32_t i = 0; i < (link.cnt + 1) / 2; i++) {
            const Linkage::Var& a = link.var[2 * i];
            const bool hasB = 2 * i + 1 < link.cnt;
            const Linkage::Var& b = link.var[hasB ? 2 * i + 1 : 2 * i];
            reg(stream, regSpVsOutReg(i), spVsOutReg(a.regid, a.compmask, hasB ? b.regid : 0u, hasB ? b.compmask : 0u));
        }
        for (uint32_t i = 0; i < (link.cnt + 3) / 4; i++) {
            uint32_t loc[4] = {0, 0, 0, 0};
            for (uint32_t j = 0; j < 4 && 4 * i + j < link.cnt; j++) loc[j] = link.var[4 * i + j].loc;
            reg(stream, regSpVsVpcDstReg(i), spVsVpcDstReg(loc[0], loc[1], loc[2], loc[3]));
        }
        reg(stream, REG_A6XX_VPC_VS_PACK, vpcVsPack(link.maxLoc, link.positionLoc, link.psizeLoc));
        reg(stream, REG_A6XX_VPC_VS_CLIP_CNTL, vpcVsClipCntl(0));
        reg(stream, REG_A6XX_VPC_VS_CLIP_CNTL_V2, vpcVsClipCntl(0));
        reg(stream, REG_A6XX_GRAS_VS_CL_CNTL, grasVsClCntl(0, 0));
        reg(stream, REG_A6XX_PC_VS_OUT_CNTL, pcVsOutCntl(link.maxLoc, link.psizeLoc != kLocNone));
        reg(stream, REG_A6XX_SP_VS_PRIMITIVE_CNTL, spVsPrimitiveCntl(link.cnt));
        reg(stream, REG_A6XX_VPC_VS_LAYER_CNTL, vpcVsLayerCntl());
        reg(stream, REG_A6XX_VPC_VS_LAYER_CNTL_V2, vpcVsLayerCntl());
        reg(stream, REG_A6XX_GRAS_VS_LAYER_CNTL, 0);
        stream.registers(regVpcVaryingInterpMode(0), link.interpMode, kVpcVaryingRegs);
        stream.registers(regVpcVaryingPsReplMode(0), link.psReplMode, kVpcVaryingRegs);
        reg(stream, REG_A6XX_PC_PS_CNTL, 0);
        reg(stream, REG_A6XX_VPC_SO_CNTL, 0);
        reg(stream, REG_A6XX_VPC_SO_STREAM_CNTL, 0);
        reg(stream, REG_A6XX_PC_SO_STREAM_CNTL, 0);
    }
    // 13. the FS's inputs (tu6_emit_fs_inputs, tu_shader.cc:1627-1812; fd6 emit_fs_inputs, fd6_program.cc:921-1112):
    // SP_FS_PREFETCH_CNTL with no prefetch commands and IJ_WRITE_DISABLE when no perspective pixel barycentric is read;
    // the five HLSQ_CONTROL registers (PRIMALLOCTHRESHOLD 7 for this chip; the regids, kRegidNone where unread; the ij
    // registers in ir3_bary order into the register fields' order); HLSQ_FS_CNTL_0; GRAS_CNTL and RB_RENDER_CONTROL0
    // with the same IJ bits and COORD_MASK (IJ_LINEAR_PIXEL also when the FS reads its face or its coordinate: need_size,
    // :1747-1756), RB_RENDER_CONTROL0's UNK10 with varyings, RB_RENDER_CONTROL1 from the face/sample regids; the
    // sample registers 0; VPC_VAR_DISABLE[0..3] = ~varmask; VPC_CNTL_0 with NUMNONPOSVAR = total_in
    const bool needSize = validReg(fs.faceRegid) || fs.fragcoordCompmask != 0;
    const uint32_t ijbits = ijBits(ij, needSize, false);
    if (o.fsInputs) {
        {
            // with the prefetch commands after it in the same pkt4 (fd6 emit_fs_inputs, fd6_program.cc:947-971; A6XX keeps the
            // slots in the command, no SP_FS_BINDLESS_PREFETCH_CMD)
            uint32_t w[1 + kMaxSamplerPrefetch];
            w[0] = spFsPrefetchCntl(fs.numSamplerPrefetch, !validReg(ij[IJ_PERSP_PIXEL]), fs.prefetchEndOfQuad != 0);
            for (uint32_t i = 0; i < fs.numSamplerPrefetch; i++) {
                const SamplerPrefetch& pf = fs.prefetch[i];
                w[1 + i] = spFsPrefetchCmd(pf.src, pf.sampId, pf.texId, pf.dst, pf.wrmask, pf.half != 0, pf.cmd);
            }
            stream.registers(REG_A6XX_SP_FS_PREFETCH_CNTL, w, 1 + fs.numSamplerPrefetch);
        }
        regs(stream, REG_A6XX_HLSQ_CONTROL_1_REG,
             {hlsqControl1Reg(), hlsqControl2Reg(fs.faceRegid, fs.sampleIdRegid, fs.sampleMaskInRegid, ij[IJ_PERSP_CENTER_RHW]),
              hlsqControl3Reg(ij[IJ_PERSP_PIXEL], ij[IJ_LINEAR_PIXEL], ij[IJ_PERSP_CENTROID], ij[IJ_LINEAR_CENTROID]),
              hlsqControl4Reg(ij[IJ_PERSP_SAMPLE], ij[IJ_LINEAR_SAMPLE], fs.fragCoordRegid, validReg(fs.fragCoordRegid) ? fs.fragCoordRegid + 2 : kRegidNone),
              hlsqControl5Reg()});
        reg(stream, REG_A6XX_HLSQ_FS_CNTL_0, hlsqFsCntl0(fsThreads, fs.totalIn != 0));
        reg(stream, REG_A6XX_GRAS_CNTL, grasCntl(ijbits, fs.fragcoordCompmask));
        regs(stream, REG_A6XX_RB_RENDER_CONTROL0,
             {rbRenderControl0(ijbits, fs.fragcoordCompmask, fs.totalIn != 0),
              rbRenderControl1(validReg(fs.faceRegid), validReg(fs.sampleIdRegid), validReg(fs.sampleMaskInRegid), validReg(ij[IJ_PERSP_CENTER_RHW]))});
        reg(stream, REG_A6XX_RB_SAMPLE_CNTL, 0);
        reg(stream, REG_A6XX_GRAS_LRZ_PS_INPUT_CNTL, 0);
        reg(stream, REG_A6XX_GRAS_SAMPLE_CNTL, 0);
        uint32_t disable[kVpcVarDisableRegs];
        for (uint32_t i = 0; i < kVpcVarDisableRegs; i++) disable[i] = vpcVarDisable(link.varmask[i]);
        stream.registers(regVpcVarDisable(0), disable, kVpcVarDisableRegs);
        reg(stream, REG_A6XX_VPC_CNTL_0, vpcCntl0(fs.totalIn, kLocNone, fs.totalIn != 0, kLocNone));
    }
    // 14. the FS's outputs (tu6_emit_fs_outputs, tu_shader.cc:1816-1898; fd6 emit_fs_outputs :1114-1184 and
    // build_prog_fb_rast, fd6_emit.cc:302-350): SP_FS_OUTPUT_CNTL0 with no depth/sample-mask/stencil register, MRT 1 in
    // both CNTL1 copies, SP_FS_OUTPUT_REG[0] the colour register, RENDER_COMPONENTS 0xf for the one target in both
    // copies, RB_FS_OUTPUT_CNTL0 0 (nothing but colour is written)
    // (with MRT n and SP_FS_OUTPUT_REG[0 .. n-1] for an FS that writes n targets: the registers run on from CNTL1)
    if (o.fsOutputs) {
        // (the components of a slot drawn as unwritten -- no attachment for it in this pass -- taken out of the link's)
        uint32_t components = link.mrtComponents;
        for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
            if (fs.colorRegid[i] == kRegidNone) components &= ~(0xfu << (4 * i));
        }
        // (a depth written by the stage, into a pass with a depth attachment: its register, and FRAG_WRITES_Z, as
        // tu6_emit_fs_outputs sets them for a stage writing FRAG_RESULT_DEPTH)
        const bool fragDepth = fs.depthRegid != kRegidNone && pass.depth != nullptr;
        uint32_t out[3 + kMaxColorOutputs] = {components, spFsOutputCntl0(fragDepth ? fs.depthRegid : kRegidNone, kRegidNone, kRegidNone, dual),
                                              A6XX_SP_FS_OUTPUT_CNTL1_MRT(numRt)};   // (ws-hm-int13: was a vector)
        uint32_t nOut = 3;
        for (uint32_t i = 0; i < numOut && i < kMaxColorOutputs; i++) out[nOut++] = spFsOutputReg(fs.colorRegid[i], fs.colorHalf[i] != 0);
        stream.registers(REG_A6XX_SP_FS_RENDER_COMPONENTS, out, nOut);
        regs(stream, REG_A6XX_RB_FS_OUTPUT_CNTL0, {(fragDepth ? A6XX_RB_FS_OUTPUT_CNTL0_FRAG_WRITES_Z : 0u) | (dual ? A6XX_RB_FS_OUTPUT_CNTL0_DUAL_COLOR_IN_ENABLE : 0u),
                                                   A6XX_RB_FS_OUTPUT_CNTL1_MRT(numRt), components});
    }
    }
    // 15. the rasterizer (tu6_emit_rast, tu_pipeline.cc:3120-3218; fd6_rasterizer.cc:22-140): GRAS_CL_CNTL with Metal's
    // [0, 1] depth (ZERO_GB_SCALE_Z) and VP_CLIP_CODE_IGNORE (0xc0, turnip's for Vulkan); GRAS_SU_CNTL the draw's cull
    // (MTLCullMode Front/Back as CULL_FRONT/CULL_BACK) and its front face: FRONT_CW for Metal's Clockwise. Measured, not
    // reasoned: the negative y scale did suggest the opposite, and probe 9cu found every case inverted that way -- T1,
    // counter-clockwise in Metal's NDC, is removed by a back cull only with FRONT_CW set. The facing is judged before the
    // y flip; half-pixel rectangular lines (0x2010); filled polygons in VPC and PC;
    // PC_RASTER_CNTL and VPC_UNKNOWN_9107 0; point size 1 with turnip's limits; polygon offsets 0; the four shading-rate
    // registers 0 (has_legacy_pipeline_shading_rate); GRAS_SC_CNTL for sysmem (:3351-3380); PC_PRIMITIVE_CNTL_0 0 (the
    // first vertex provokes, no restart)
    if (o.rast) {
        // (redfin hm-int5) the draw's depth bias (DepthBias), with a depth attachment and HM_DEPTH_BIAS (default 1)
        static const bool biasOn = [] { const char* e = getenv("HM_DEPTH_BIAS"); return e == nullptr || e[0] == 0 || atoi(e) != 0; }();
        const bool bias = biasOn && pass.depth != nullptr && draw.depthBias.any();
        const uint32_t rk[6] = {
            grasSuCntl(draw.cullMode == 1, draw.cullMode == 2, draw.winding == 0, 2, RECTANGULAR, bias),
            bias ? fui(draw.depthBias.slope) : 0u, bias ? fui(draw.depthBias.constant) : 0u, bias ? fui(draw.depthBias.clamp) : 0u,
            ordered && gmem == nullptr   // (ws-hm-sbar) HM_FETCH_ORDER in sysmem
                ? A6XX_GRAS_SC_CNTL_CCUSINGLECACHELINESIZE(2) | A6XX_GRAS_SC_CNTL_SINGLE_PRIM_MODE(FLUSH_PER_OVERLAP_AND_OVERWRITE)
            : ordered ? A6XX_GRAS_SC_CNTL_CCUSINGLECACHELINESIZE(2) | A6XX_GRAS_SC_CNTL_SINGLE_PRIM_MODE(FLUSH_PER_OVERLAP)
            : sysmemFetchFlush(fs.fbRead != 0 && gmem == nullptr, pass)
                ? A6XX_GRAS_SC_CNTL_CCUSINGLECACHELINESIZE(2) | A6XX_GRAS_SC_CNTL_SINGLE_PRIM_MODE(FLUSH_PER_OVERLAP_AND_OVERWRITE)
                : grasScCntlSysmem(),
            draw.indexBuffer != nullptr ? A6XX_PC_PRIMITIVE_CNTL_0_PRIMITIVE_RESTART : 0u};
        if (!groupSame(GroupKeys::kRast, groups != nullptr ? groups->rast : nullptr, rk, 6)) {
        reg(stream, REG_A6XX_GRAS_CL_CNTL, grasClCntl());
        reg(stream, REG_A6XX_GRAS_SU_CNTL, rk[0]);
        reg(stream, REG_A6XX_VPC_POLYGON_MODE, A6XX_VPC_POLYGON_MODE_MODE(POLYMODE6_TRIANGLES));
        reg(stream, REG_A6XX_PC_POLYGON_MODE, A6XX_PC_POLYGON_MODE_MODE(POLYMODE6_TRIANGLES));
        reg(stream, REG_A6XX_PC_RASTER_CNTL, 0);
        reg(stream, REG_A6XX_VPC_UNKNOWN_9107, 0);
        regs(stream, REG_A6XX_GRAS_SU_POINT_MINMAX, {grasSuPointMinmax(1, 0xffc0), grasSuPointSize(16)});
        regs(stream, REG_A6XX_GRAS_SU_POLY_OFFSET_SCALE, {rk[1], rk[2], rk[3]});
        reg(stream, REG_A6XX_RB_UNKNOWN_8A00, 0);
        reg(stream, REG_A6XX_RB_UNKNOWN_8A10, 0);
        reg(stream, REG_A6XX_RB_UNKNOWN_8A20, 0);
        reg(stream, REG_A6XX_RB_UNKNOWN_8A30, 0);
        // a framebuffer fetch in raster order, as Metal's programmable blending reads: the rasterizer holds back a
        // fragment over one not yet written and flushes between them (turnip's rasterization_order_attachment_access,
        // tu_pipeline.cc:3351-3380 and 3955-3983: FLUSH_PER_OVERLAP_AND_OVERWRITE in sysmem, FLUSH_PER_OVERLAP in GMEM)
        // (ws-hm-ubwc2) a fetching draw in sysmem into a compressed target (HM_UBWC_FETCH 1, the default; 2 any target):
        // FLUSH_PER_OVERLAP_AND_OVERWRITE, as turnip sets for every sysmem feedback loop (tu6_emit_prim_mode_sysmem):
        // the barrier above orders this draw after the ones before it, but within the draw the RB's writes of a 16x4
        // UBWC block and of its flag byte leave the colour CCU apart, and a fragment of a later primitive fetching
        // another pixel of that block through the TP can read new flags over old data or the reverse -- a few texels
        // decoded as garbage (hm-ubwc's folder backdrop: white texels in a low-resolution blur intermediate). A linear
        // target has no such pairing (its pixels are independent), so int6's NO_FLUSH stays there
        reg(stream, REG_A6XX_GRAS_SC_CNTL, rk[4]);
        // primitive restart on for an indexed draw (Metal restarts at the all-ones index; tu6_draw_common's primitive_restart,
        // :5851-5862, which is off for a draw without indices, where the index register would be stale)
        reg(stream, REG_A6XX_PC_PRIMITIVE_CNTL_0, rk[5]);
        }
    } else {
        groupForget(GroupKeys::kRast);
    }
    // 16. the viewport and the scissors (tu6_emit_viewport, tu_pipeline.cc:2432-2540; tu6_emit_scissor :2657-2688):
    // GRAS_CL_VPORT[0]'s six floats with Metal's NEGATIVE y scale (viewportWords: NDC y up, row 0 at the top -- reasoning
    // from the convention, which the probe's orientation line measures), the viewport scissor as the viewport's integer
    // rectangle with BR inclusive, the Z clamps znear..zfar in both GRAS and RB, the guardband from the offsets and scales
    // (fd_calc_guardband; MAX_GB for a 64x64 viewport), the screen scissor as Metal's scissor rectangle (the whole target
    // when none), BR inclusive (both witnesses: the fd6 'off by one' in a6xx-draw.md was spurious)
    bool vpSame = false;
    if (o.viewportScissor && groups != nullptr) {
        // (redfin hm-perf) HM_GROUP_SKIP: by what decides the words (the viewport, the scissor, the window)
        GroupKeys::Vp k{};
        k.v[0] = vp.x, k.v[1] = vp.y, k.v[2] = vp.width, k.v[3] = vp.height, k.v[4] = vp.znear, k.v[5] = vp.zfar;
        k.s[0] = sc.x, k.s[1] = sc.y, k.s[2] = sc.width, k.s[3] = sc.height, k.w = W, k.h = H;
        vpSame = (groups->known & GroupKeys::kViewport) && std::memcmp(&groups->vp, &k, sizeof k) == 0;
        if (!vpSame) groups->vp = k;
        groups->known |= GroupKeys::kViewport;
    } else if (!o.viewportScissor) {
        groupForget(GroupKeys::kViewport);
    }
    if (o.viewportScissor && !vpSame) {
        const ViewportWords v = viewportWords(vp.x, vp.y, vp.width, vp.height, vp.znear, vp.zfar);
        regs(stream, regGrasClVport(REG_A6XX_GRAS_CL_VPORT_XOFFSET, 0), {v.xoffset, v.xscale, v.yoffset, v.yscale, v.zoffset, v.zscale});
        const uint32_t vx0 = uint32_t(std::max(0.0, std::floor(vp.x))), vy0 = uint32_t(std::max(0.0, std::floor(vp.y)));   // (clamped to the window)
        const uint32_t vx1 = std::min(W, uint32_t(std::ceil(vp.x + vp.width))) - 1, vy1 = std::min(H, uint32_t(std::ceil(vp.y + vp.height))) - 1;
        regs(stream, regGrasScViewportScissor(REG_A6XX_GRAS_SC_VIEWPORT_SCISSOR_TL, 0), {scissorXY(vx0, vy0), scissorXY(vx1, vy1)});
        const float zmin = float(std::min(vp.znear, vp.zfar)), zmax = float(std::max(vp.znear, vp.zfar));
        regs(stream, regGrasClZClamp(REG_A6XX_GRAS_CL_Z_CLAMP_MIN, 0), {fui(zmin), fui(zmax)});
        reg(stream, REG_A6XX_GRAS_CL_GUARDBAND_CLIP_ADJ, guardbandClipAdj(vp.x + vp.width / 2, vp.width / 2, vp.y + vp.height / 2, -vp.height / 2));
        regs(stream, REG_A6XX_RB_Z_CLAMP_MIN, {fui(zmin), fui(zmax)});
        regs(stream, regGrasScScreenScissor(REG_A6XX_GRAS_SC_SCREEN_SCISSOR_TL, 0), {scissorXY(sc.x, sc.y), scissorXY(sc.x + sc.width - 1, sc.y + sc.height - 1)});
    }
    // 17. blending off, depth and stencil off (tu_pipeline.cc:2980-3062, 3240-3331; fd6_blend.cc:45-150; fd6_zsa.cc):
    // SP_BLEND_CNTL UNK8 (both pipelines; r3d 0), RB_BLEND_CNTL with every sample and turnip's INDEPENDENT_BLEND,
    // RB_MRT_CONTROL[0] the four-component write mask alone (0x780: turnip's ROP_CLEAR in the inert ROP_CODE field, not
    // fd6's ROP_COPY), RB_MRT_BLEND_CONTROL[0] 0, the blend constant 0, the alpha test off, the depth and stencil
    // registers 0 (EARLY_Z depth plane as r3d; pipelines with depth off write LATE_Z), Z bounds 0..1
    if (o.blendZsa) {
        // (redfin hm-perf) HM_GROUP_SKIP: by the words themselves (cheap to make; writing them through the deduplication is not)
        const StencilFace &stf = st.front, &stb = st.back;
        const bool stencilWrites = stencilOn && (stf.writeMask != 0 || stb.writeMask != 0);
        const a6xx_ztest_mode zmode = pass.depth == nullptr ? A6XX_EARLY_Z
                                      : (!depthOn && !stencilOn) || (fs.hasKill && (draw.depth.write || stencilWrites)) || fs.depthRegid != kRegidNone
                                          ? A6XX_LATE_Z
                                          : A6XX_EARLY_Z;
        const uint32_t depthCntl = pass.depth == nullptr ? 0u
                                   : (depthOn ? A6XX_RB_DEPTH_CNTL_Z_TEST_ENABLE | A6XX_RB_DEPTH_CNTL_Z_READ_ENABLE : 0u) |
                                         (depthOn && draw.depth.write ? A6XX_RB_DEPTH_CNTL_Z_WRITE_ENABLE : 0u) |
                                         A6XX_RB_DEPTH_CNTL_ZFUNC(adreno_compare_func(draw.depth.compare));
        uint32_t bz[48];
        uint32_t nbz = 0;
        bz[nbz++] = A6XX_SP_BLEND_CNTL_ENABLE_BLEND(blendMask) | A6XX_SP_BLEND_CNTL_UNK8 | (dual ? A6XX_SP_BLEND_CNTL_DUAL_COLOR_IN_ENABLE : 0u);
        bz[nbz++] = rbBlendCntl(true) | A6XX_RB_BLEND_CNTL_ENABLE_BLEND(blendMask) | (dual ? A6XX_RB_BLEND_CNTL_DUAL_COLOR_IN_ENABLE : 0u);
        bz[nbz++] = numRt;
        for (uint32_t i = 0; i < numRt && i < kMaxColorOutputs; i++) bz[nbz++] = blends[i].mrtControl, bz[nbz++] = blends[i].mrtBlendControl;
        for (int i = 0; i < 4; i++) bz[nbz++] = fui(draw.blendColor[i]);
        bz[nbz++] = uint32_t(zmode);
        bz[nbz++] = depthCntl;
        bz[nbz++] = depthOn ? 1u : 0u;
        bz[nbz++] = stencilOn ? 1u : 0u;
        if (stencilOn) {
            const uint32_t sf[11] = {stf.compare, stf.stencilFail, stf.pass, stf.depthFail, stb.compare, stb.stencilFail, stb.pass, stb.depthFail,
                                     (st.frontReference & 0xffu) | (st.backReference & 0xffu) << 8, (stf.readMask & 0xffu) | (stb.readMask & 0xffu) << 8,
                                     (stf.writeMask & 0xffu) | (stb.writeMask & 0xffu) << 8};
            for (uint32_t w : sf) bz[nbz++] = w;
        }
        bool bzSame = false;
        if (groups != nullptr) {
            bzSame = (groups->known & GroupKeys::kBlendZsa) && groups->bzN == nbz && std::memcmp(groups->bz, bz, 4ull * nbz) == 0;
            if (!bzSame) std::memcpy(groups->bz, bz, 4ull * nbz), groups->bzN = nbz;
            groups->known |= GroupKeys::kBlendZsa;
        }
        if (!bzSame) {
        // (ENABLE_BLEND is a mask of the targets that blend, one bit each; RB_MRT_CONTROL / BLEND_CONTROL per target)
        reg(stream, REG_A6XX_SP_BLEND_CNTL,
            A6XX_SP_BLEND_CNTL_ENABLE_BLEND(blendMask) | A6XX_SP_BLEND_CNTL_UNK8 | (dual ? A6XX_SP_BLEND_CNTL_DUAL_COLOR_IN_ENABLE : 0u));
        reg(stream, REG_A6XX_RB_BLEND_CNTL,
            rbBlendCntl(true) | A6XX_RB_BLEND_CNTL_ENABLE_BLEND(blendMask) | (dual ? A6XX_RB_BLEND_CNTL_DUAL_COLOR_IN_ENABLE : 0u));
        for (uint32_t i = 0; i < numRt; i++) {
            regs(stream, regRbMrt(REG_A6XX_RB_MRT_CONTROL, i), {blends[i].mrtControl, blends[i].mrtBlendControl});
        }
        // the blend constants as floats (tu6_emit_blend_constants), RB_ALPHA_CONTROL 0 after them
        regs(stream, REG_A6XX_RB_BLEND_RED_F32, {fui(draw.blendColor[0]), fui(draw.blendColor[1]), fui(draw.blendColor[2]), fui(draw.blendColor[3]), 0});
        // the depth test (tu6_emit_depth_stencil, tu_pipeline.cc:3300-3332: Z_READ with the test, Z_WRITE only with it)
        // and the Z mode (tu6_build_depth_plane_z_mode, tu_cmd_buffer.cc:5538-5583: LATE_Z with the test off or a kill
        // that writes depth, EARLY_Z otherwise); with no depth attachment r3d's zeros and EARLY_Z, as measured
        regs(stream, REG_A6XX_RB_DEPTH_PLANE_CNTL, {A6XX_RB_DEPTH_PLANE_CNTL_Z_MODE(zmode), depthCntl});   // ..., RB_DEPTH_CNTL
        regs(stream, REG_A6XX_GRAS_SU_DEPTH_CNTL, {depthOn ? A6XX_GRAS_SU_DEPTH_CNTL_Z_TEST_ENABLE : 0u,
                                                  stencilOn ? A6XX_GRAS_SU_STENCIL_CNTL_STENCIL_ENABLE : 0u});   // ..., GRAS_SU_STENCIL_CNTL
        reg(stream, REG_A6XX_GRAS_SU_DEPTH_PLANE_CNTL, A6XX_GRAS_SU_DEPTH_PLANE_CNTL_Z_MODE(zmode));
        // the stencil test (tu6_emit_stencil_*, tu_pipeline.cc: both faces enabled and read, each face's function and
        // three operations; the references, read masks and write masks front | back << 8)
        if (stencilOn) {
            const StencilFace &f = st.front, &bk = st.back;
            reg(stream, REG_A6XX_RB_STENCIL_CONTROL,
                A6XX_RB_STENCIL_CONTROL_STENCIL_ENABLE | A6XX_RB_STENCIL_CONTROL_STENCIL_ENABLE_BF | A6XX_RB_STENCIL_CONTROL_STENCIL_READ |
                    A6XX_RB_STENCIL_CONTROL_FUNC(adreno_compare_func(f.compare)) | A6XX_RB_STENCIL_CONTROL_FAIL(adreno_stencil_op(f.stencilFail)) |
                    A6XX_RB_STENCIL_CONTROL_ZPASS(adreno_stencil_op(f.pass)) | A6XX_RB_STENCIL_CONTROL_ZFAIL(adreno_stencil_op(f.depthFail)) |
                    A6XX_RB_STENCIL_CONTROL_FUNC_BF(adreno_compare_func(bk.compare)) | A6XX_RB_STENCIL_CONTROL_FAIL_BF(adreno_stencil_op(bk.stencilFail)) |
                    A6XX_RB_STENCIL_CONTROL_ZPASS_BF(adreno_stencil_op(bk.pass)) | A6XX_RB_STENCIL_CONTROL_ZFAIL_BF(adreno_stencil_op(bk.depthFail)));
            regs(stream, REG_A6XX_RB_STENCILREF, {(st.frontReference & 0xffu) | (st.backReference & 0xffu) << 8, (f.readMask & 0xffu) | (bk.readMask & 0xffu) << 8,
                                                  (f.writeMask & 0xffu) | (bk.writeMask & 0xffu) << 8});
        } else {
            reg(stream, REG_A6XX_RB_STENCIL_CONTROL, 0);
            regs(stream, REG_A6XX_RB_STENCILREF, {0, 0, 0});   // ..., RB_STENCILMASK, RB_STENCILWRMASK
        }
        regs(stream, REG_A6XX_RB_Z_BOUNDS_MIN, {fui(0.0f), fui(1.0f)});
        }
    } else {
        groupForget(GroupKeys::kBlendZsa);
    }
    // 18. the draw (r3d_run, tu_clear_blit.cc:1661-1670; tu_CmdDraw :6209-6227; fd6 draw_emit, fd6_draw.cc:170-180):
    // CP_DRAW_INDX_OFFSET's 3-word form, the indices generated (AUTO_INDEX), IGNORE_VISIBILITY as r3d (the pipelines'
    // USE_VISIBILITY under visCullUse: with CP_SET_VISIBILITY_OVERRIDE 1 either should draw; unmeasured), one instance
    // An indexed draw is the 7-word form (tu_CmdDrawIndexed, :6291-6297): DI_SRC_SEL_DMA with the index size, the
    // instances, the index count, FIRST_INDX 0 (the offset is in the base), the index buffer's address past the offset,
    // and MAX_INDICES, how many indices it holds from there (the CP reads none past it)
    // an occlusion query (turnip's emit_begin_occlusion_query, A6XX path): the word zeroed when the encoder first counts
    // into it, then the running sample count's snapshot before the draw; after it the second snapshot, a wait for both
    // to land, and the word += end - begin
    const bool counting = draw.visibilityMode != 0;
    const uint64_t snapshots = table + kTableVisibilityAt;
    uint64_t result = 0;
    if (counting) {
        result = draw.visibility->gpuAddress() + draw.visibilityOffset;
        if (draw.visibilityReset) {
            uint32_t w[4] = {uint32_t(result), uint32_t(result >> 32), 0, 0};
            stream.packet(pm4::kMemWrite, w, 4);
        }
        reg(stream, REG_A6XX_RB_SAMPLE_COUNT_CONTROL, A6XX_RB_SAMPLE_COUNT_CONTROL_COPY);
        reg64(stream, REG_A6XX_RB_SAMPLE_COUNT_ADDR, snapshots);
        event(stream, ZPASS_DONE);
    }
    if (indirect) {
        // tu_CmdDrawIndirect / tu_CmdDrawIndexedIndirect (tu_cmd_buffer.cc:6385-6423): one draw, the CP reading its
        // words, setting VFD_INDEX_OFFSET and VFD_INSTANCE_START_OFFSET, and writing the VS's params at DST_OFF
        const uint64_t args = draw.indirect->gpuAddress() + draw.indirectOffset;
        const uint32_t dstOff = vs.k.driverParamsOffsetVec4 > 0 ? uint32_t(vs.k.driverParamsOffsetVec4) : 0;
        if (draw.indexBuffer != nullptr) {
            const uint64_t base = draw.indexBuffer->gpuAddress() + draw.indexOffset;
            uint32_t w[9] = {drawIndxOffset0(prim, DI_SRC_SEL_DMA, o.visCullUse ? USE_VISIBILITY : IGNORE_VISIBILITY) |
                                 CP_DRAW_INDX_OFFSET_0_INDEX_SIZE(draw.indexType == 0 ? INDEX4_SIZE_16_BIT : INDEX4_SIZE_32_BIT),
                             drawIndirectMulti1(INDIRECT_OP_INDEXED, dstOff), 1, uint32_t(base), uint32_t(base >> 32), uint32_t(maxIndices),
                             uint32_t(args), uint32_t(args >> 32), 20};
            if (chip().indirectDrawWfmQuirk) stream.waitForMe();   // (redfin) gen1's indirect_draw_wfm_quirk (turnip draw_wfm)
            stream.packet(CP_DRAW_INDIRECT_MULTI, w, 9);
        } else {
            uint32_t w[6] = {drawIndxOffset0(prim, DI_SRC_SEL_AUTO_INDEX, o.visCullUse ? USE_VISIBILITY : IGNORE_VISIBILITY),
                             drawIndirectMulti1(INDIRECT_OP_NORMAL, dstOff), 1, uint32_t(args), uint32_t(args >> 32), 16};
            if (chip().indirectDrawWfmQuirk) stream.waitForMe();
            stream.packet(CP_DRAW_INDIRECT_MULTI, w, 6);
        }
    } else if (draw.indexBuffer != nullptr) {
        const uint64_t base = draw.indexBuffer->gpuAddress() + draw.indexOffset;
        uint32_t w[7] = {drawIndxOffset0(prim, DI_SRC_SEL_DMA, o.visCullUse ? USE_VISIBILITY : IGNORE_VISIBILITY) |
                             CP_DRAW_INDX_OFFSET_0_INDEX_SIZE(draw.indexType == 0 ? INDEX4_SIZE_16_BIT : INDEX4_SIZE_32_BIT),
                         draw.instanceCount, draw.vertexCount, 0, uint32_t(base), uint32_t(base >> 32), uint32_t(maxIndices)};
        stream.packet(CP_DRAW_INDX_OFFSET, w, 7);
    } else {
        uint32_t w[3] = {drawIndxOffset0(prim, DI_SRC_SEL_AUTO_INDEX, o.visCullUse ? USE_VISIBILITY : IGNORE_VISIBILITY), draw.instanceCount, draw.vertexCount};
        stream.packet(CP_DRAW_INDX_OFFSET, w, 3);
    }
    if (counting) {
        // ZPASS_DONE's copy lands when the RB has it, not when the CP moves on: the end word is set to all ones first and
        // waited on until it is something else, as turnip does, before the CP reads it (on the phone, without that wait
        // every result came out as the count plus one and the same 0x204cc00e78bf7385)
        const uint64_t end = snapshots + kVisibilityEndAt;
        uint32_t ones[4] = {uint32_t(end), uint32_t(end >> 32), ~0u, ~0u};
        stream.packet(pm4::kMemWrite, ones, 4);
        stream.packet(pm4::kWaitMemWrites, nullptr, 0);
        reg(stream, REG_A6XX_RB_SAMPLE_COUNT_CONTROL, A6XX_RB_SAMPLE_COUNT_CONTROL_COPY);
        reg64(stream, REG_A6XX_RB_SAMPLE_COUNT_ADDR, end);
        event(stream, ZPASS_DONE);
        waitForWordNot(stream, end, ~0u);
        uint32_t w[9] = {CP_MEM_TO_MEM_0_DOUBLE | CP_MEM_TO_MEM_0_NEG_C, uint32_t(result), uint32_t(result >> 32), uint32_t(result), uint32_t(result >> 32),
                         uint32_t(end), uint32_t(end >> 32), uint32_t(snapshots), uint32_t(snapshots >> 32)};
        stream.packet(CP_MEM_TO_MEM, w, 9);
        stream.packet(pm4::kWaitMemWrites, nullptr, 0);
    }
    if (whole) {
        passTail(stream, table, o, pass.depth != nullptr);
    }
    if (cache != nullptr) {
        // (ws-hm-drawcpu) what this draw leaves loaded, for the next
        const bool progIn = o.programVs && o.programFs && vsProgram != 0 && fsProgram != 0;
        cache->vsProgram = progIn ? vsProgram : 0;
        cache->fsProgram = progIn ? fsProgram : 0;
        cache->fsTexKnown = o.fsTextures && fsTex.numTex <= DrawCache::kSlots && fsTex.numSamp <= DrawCache::kSlots;
        if (cache->fsTexKnown && !skipFsTex) {
            cache->fsNumTex = fsTex.numTex;
            cache->fsNumSamp = fsTex.numSamp;
            memcpy(cache->fsTexWords, fsTex.texWords, 64ull * fsTex.numTex);
            memcpy(cache->fsSampWords, fsTex.sampWords, 16ull * fsTex.numSamp);
        }
        cache->valid = true;
        cache->skippedProg = skipProg;   // (ws-hm-int11)
        cache->skippedTex = skipFsTex;
    }
    return true;
}
}  // namespace

bool encode(pm4::Stream& stream, const Program& program, const RenderPass& pass, const Draw& draw, const Bindings& vsBindings,
            const Bindings& fsBindings, uint64_t vsProgram, uint64_t fsProgram, uint64_t table, uint8_t* tableCpu, std::string* why,
            const Options& o) {
    return encodeDraw(stream, program, pass, draw, vsBindings, fsBindings, vsProgram, fsProgram, table, tableCpu, why, o, true);
}

bool encodeInPass(pm4::Stream& stream, const Program& program, const RenderPass& pass, const Draw& draw, const Bindings& vsBindings,
                  const Bindings& fsBindings, uint64_t vsProgram, uint64_t fsProgram, uint64_t table, uint8_t* tableCpu, std::string* why,
                  const Options& o, const GmemPlan* gmem, bool afterFetch, DrawCache* cache, const TableTaker* taker, GroupKeys* groups,
                  bool skipFbBarrier) {
    return encodeDraw(stream, program, pass, draw, vsBindings, fsBindings, vsProgram, fsProgram, table, tableCpu, why, o, false, gmem, afterFetch, cache,
                      taker, gmem == nullptr ? groups : nullptr, skipFbBarrier);
}

bool encodeBegin(pm4::Stream& stream, const RenderPass& pass, uint64_t table, uint8_t* tableCpu, std::string* why, const Options& o, uint32_t skipClears) {
    if (!checkTarget(pass, why)) {
        return false;
    }
    ClearWords clears[kMaxColorOutputs];
    if (!clearsOf(pass, clears, why)) {
        return false;
    }
    tableStart(tableCpu);
    passStart(stream, windowOf(pass).first, windowOf(pass).second, table, o);
    clearAll(stream, pass, clears, table, skipClears);
    zsClears(stream, pass, table, skipClears);
    return true;
}

void encodeEnd(pm4::Stream& stream, const RenderPass& pass, uint64_t table, const Options& o) { passTail(stream, table, o, pass.depth != nullptr); }

void encodeTail(pm4::Stream& stream, uint64_t table, const Options& o, bool depth) { passTail(stream, table, o, depth); }

void encodeBarrier(pm4::Stream& stream, uint64_t words, bool color, bool depth) {
    const bool light = barrierLightOn();
    if (!light) stream.waitForIdle();
    if (color || depth) {
        // (the colour CCU even for depth alone: a 2D fill or a clear may have gone through it -- tu_clear_sysmem_attachment
        // cleans both for a depth attachment)
        eventTimestamp(stream, PC_CCU_FLUSH_COLOR_TS, words, 1, false);
        if (!light) waitForWord(stream, words, 1);
        if (depth) {
            eventTimestamp(stream, PC_CCU_FLUSH_DEPTH_TS, words + 4, 1, false);
            if (!light) waitForWord(stream, words + 4, 1);
        }
    }
    event(stream, CACHE_INVALIDATE);
    stream.waitForIdle();
}

void census(const std::vector<uint32_t>& w, SyncCensus* out) {
    SyncCensus c;
    c.words = uint32_t(w.size());
    for (size_t i = 0; i < w.size();) {
        const pm4::Header h = pm4::decode(w[i]);
        if (h.kind == pm4::Header::kRegisters) {
            c.registerWords += 1 + h.count;
        } else {
            switch (h.opcode) {
            case pm4::kWaitForIdle: c.wfis++; break;
            case CP_WAIT_REG_MEM: case CP_WAIT_MEM_GTE: c.waits++; break;
            case pm4::kMemcpy: if (h.count >= 1 && i + 1 < w.size()) c.memcpyWords += w[i + 1]; break;
            case CP_SET_MARKER: c.markers++; break;
            case CP_BLIT: c.blits++; break;
            case CP_EVENT_WRITE:
                if (h.count >= 1 && i + 1 < w.size()) {
                    const uint32_t ev = (w[i + 1] & CP_EVENT_WRITE_0_EVENT__MASK) >> CP_EVENT_WRITE_0_EVENT__SHIFT;
                    if (ev == PC_CCU_FLUSH_COLOR_TS) c.ccuColorFlushes++;
                    else if (ev == PC_CCU_FLUSH_DEPTH_TS) c.ccuDepthFlushes++;
                    else if (ev == CACHE_FLUSH_TS) c.cacheFlushes++;
                    else if (ev == CACHE_INVALIDATE) c.cacheInvalidates++;
                    else if (ev == PC_CCU_INVALIDATE_COLOR || ev == PC_CCU_INVALIDATE_DEPTH) c.ccuInvalidates++;
                }
                break;
            default: break;
            }
        }
        i += 1 + h.count;
    }
    *out = c;
}

namespace {
uint32_t alignUp(uint32_t v, uint32_t a) { return (v + a - 1) / a * a; }
uint32_t divUp(uint32_t v, uint32_t d) { return (v + d - 1) / d; }
}  // namespace

static std::atomic<int> gGmemUbwcTest{-1};
void setGmemUbwcForTesting(int on) { gGmemUbwcTest = on; }
// (GPU-03) HM_GMEM_COVERED=1 (default 0 until verified): a pass whose first draw is an opaque cover of its whole target
// (cullNote: CoreAnimation's full-screen fill or the wallpaper's first layer) is drawn in GMEM whatever HM_GMEM says, and
// the attachments that draw overwrites are not loaded into the tiles (their old pixels can not show). In sysmem every
// layer above it is a read-modify-write of DRAM (~1.7 ms a full-screen textured layer on the A620); in tiles ~0.6 ms,
// and the target is stored once (hmbench W7, GPU-03). Untextured colour fills are no cheaper in tiles (W5/W6): the
// pass's draws are not judged by kind, only by the cover. UBWC targets need HM_GMEM_UBWC=1 as well (gmemPlan).
// (gmemCoveredOn is defined with the other draw switches: cachedEnv, below)
static bool gmemUbwcOn() {
    const int t = gGmemUbwcTest.load();
    if (t >= 0) return t != 0;
    static const bool on = [] { const char* e = getenv("HM_GMEM_UBWC"); return e != nullptr && atoi(e) != 0; }();
    return on;
}

static bool gmemDepthOn() {
    static const bool on = [] { const char* e = getenv("HM_GMEM_DEPTH"); return e != nullptr && atoi(e) != 0; }();
    return on;
}
// (GPU-08) HM_GMEM_FBREAD=1 (default 0 for A/B): allow <=5-draw fbRead passes on small linear targets (<=8 tiles) into GMEM auto-tuner
bool gmemFbreadOn() {
    static const bool on = [] { const char* e = getenv("HM_GMEM_FBREAD"); return e != nullptr && atoi(e) != 0; }();
    return on;
}

bool gmemPlan(const RenderPass& pass, GmemPlan* plan, std::string* why, uint32_t likely, uint32_t skip) {
    const bool hasZs = pass.depth != nullptr || pass.stencil != nullptr;
    if (pass.color0 == nullptr || (hasZs && !gmemDepthOn())) {
        return refuse(why, "a pass without colour attachment 0, or with depth or stencil: sysmem");
    }
    if (pass.stencil != nullptr && (pass.depth == nullptr || pass.stencil != pass.depth || !pass.depth->info().stencil)) {
        return refuse(why, "stencil without paired Depth32Float_Stencil8 depth attachment: sysmem");
    }
    const auto [W, H] = windowOf(pass);
    if (W == 0 || H == 0 || W > 0x3fff || H > 0x3fff) return refuse(why, "an empty or oversized window");
    uint32_t bytes = 0;   // a pixel's, every attachment's together
    skip &= memlessAttachments(pass) & ~1u;   // (redfin memless: memoryless ones past 0 alone)
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const Attachment a = attachmentOf(pass, i);
        if (a.texture == nullptr || ((skip >> i) & 1)) continue;
        const Texture& t = *a.texture;
        const FormatInfo& f = t.info();
        const std::string which = "colour attachment " + n(i) + " (" + f.name + " " + n(t.width()) + "x" + n(t.height()) + ")";
        // (the formats the phone's GMEM test draws; another size is left in sysmem until one does)
        if (t.samples() != 1 || f.depth || f.twoPlane || f.blockW != 1 || f.blockH != 1 || f.pvrtcBpp != 0 ||
            (f.bytesPerPixel != 4 && f.bytesPerPixel != 8) ||
            (f.element != kElemFloat && f.element != kElemUint && f.element != kElemInt)) {
            return refuse(why, which + ": GMEM takes single-sampled 4- and 8-byte float or integer formats");
        }
        if (a.level >= t.levels()) return refuse(why, which + ": no such level");
        if (t.compressed() && !gmemUbwcOn()) return refuse(why, which + ": compressed (HM_GMEM_UBWC=1: its tiles loaded and stored through its flags)");
        const TextureLevel L = t.level(a.level);
        if (L.width != W || L.height != H) return refuse(why, which + ": not the window's size, " + n(W) + "x" + n(H));
        // The event blit moves whole 16 x 4 granules: past the right edge it reads and writes the row's padding, past
        // the bottom the rows after the last (turnip: tu_attachment_store_unaligned, "x2/y2 can be unaligned if equal
        // to the size of the image, since it will write into padding space"). What it stores there is what it
        // loaded, but both must lie inside the texture's buffer.
        const uint64_t base = t.levelAddress(a.level) + (a.slice != 0 ? uint64_t(a.slice) * t.sliceBytes() : 0);
        const uint64_t start = base - t.buffer()->gpuAddress();
        if (L.pitch < uint64_t(alignUp(W, chip().gmemAlignW)) * f.bytesPerPixel || L.pitch % 64 != 0 ||
            start + uint64_t(alignUp(H, chip().gmemAlignH)) * L.pitch > t.buffer()->length()) {
            return refuse(why, which + ": rows without room for the event blit's granules past the edge");
        }
        if (((likely >> i) & 1) == 0) continue;
        bytes += f.bytesPerPixel;
    }
    uint32_t depthBpp = 0, stencilBpp = 0;
    if (pass.depth != nullptr) {
        const Texture& d = *pass.depth;
        if (d.samples() != 1 || pass.depthLevel != 0 || pass.depthSlice != 0 || d.width() != W || d.height() != H ||
            (d.format() != PixelFormat::kDepth32Float && d.format() != PixelFormat::kDepth32FloatStencil8 && d.format() != PixelFormat::kDepth16Unorm)) {
            return refuse(why, "depth attachment shape/format unsupported in GMEM");
        }
        depthBpp = d.format() == PixelFormat::kDepth16Unorm ? 2u : 4u;
        bytes += depthBpp;
        if (pass.stencil != nullptr) {
            stencilBpp = 1u;
            bytes += stencilBpp;
        }
    }
    if (bytes == 0) return refuse(why, "no planned GMEM attachments");
    // GMEM below the colour cache in shares by bytes a pixel, each 16 KiB aligned (bins of whole 32 x 16 granules fit
    // their share whatever the bins' shape)
    GmemPlan p;
    p.skip = skip;
    uint32_t before = 0;
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const Attachment a = attachmentOf(pass, i);
        if (a.texture == nullptr || ((skip >> i) & 1)) continue;
        if (((likely >> i) & 1) == 0) {
            p.unplanned |= 1u << i;
            continue;
        }
        p.bpp[i] = a.texture->info().bytesPerPixel;
        p.base[i] = uint32_t(uint64_t(gmemCcuColorOffset(chip())) * before / bytes) & ~0x3fffu;
        before += p.bpp[i];
        p.room[i] = (uint32_t(uint64_t(gmemCcuColorOffset(chip())) * before / bytes) & ~0x3fffu) - p.base[i];
    }
    if (depthBpp != 0) {
        p.depthBpp = depthBpp;
        p.depthBase = uint32_t(uint64_t(gmemCcuColorOffset(chip())) * before / bytes) & ~0x3fffu;
        before += depthBpp;
        p.depthRoom = (uint32_t(uint64_t(gmemCcuColorOffset(chip())) * before / bytes) & ~0x3fffu) - p.depthBase;
    }
    if (stencilBpp != 0) {
        p.stencilBpp = stencilBpp;
        p.stencilBase = uint32_t(uint64_t(gmemCcuColorOffset(chip())) * before / bytes) & ~0x3fffu;
        before += stencilBpp;
        p.stencilRoom = (uint32_t(uint64_t(gmemCcuColorOffset(chip())) * before / bytes) & ~0x3fffu) - p.stencilBase;
    }
    const uint32_t whole[4] = {0, 0, W - 1, H - 1};
    if (!gmemTiles(&p, whole)) return refuse(why, "a bin too wide for GMEM");
    *plan = p;
    return true;
}

bool gmemTiles(GmemPlan* plan, const uint32_t area[4]) {
    GmemPlan p = *plan;
    p.x0 = area[0] & ~(chip().tileAlignW - 1);
    p.y0 = area[1] & ~(chip().tileAlignH - 1);
    const uint32_t w = area[2] + 1 - p.x0, h = area[3] + 1 - p.y0;
    // The bin width is fixed once a plan has one: a framebuffer fetch's descriptor holds it as its pitch (encodeInPass,
    // written before the area was known), and a tile laid out narrower read through it as sheared rows (the screen in
    // stripes over two tile columns). Only the grid's corner, the columns, the rows and the bin height follow the area.
    if (p.binW == 0) {
        p.cols = divUp(alignUp(w, chip().tileAlignW), chip().tileMaxW);
        p.binW = alignUp(divUp(w, p.cols), chip().tileAlignW);
    } else {
        p.cols = divUp(w, p.binW);
    }
    uint32_t fit = chip().tileMaxH;
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        if (p.bpp[i] != 0) fit = std::min(fit, p.room[i] / (p.binW * p.bpp[i]) / chip().tileAlignH * chip().tileAlignH);
    }
    if (p.depthBpp != 0) fit = std::min(fit, p.depthRoom / (p.binW * p.depthBpp) / chip().tileAlignH * chip().tileAlignH);
    if (p.stencilBpp != 0) fit = std::min(fit, p.stencilRoom / (p.binW * p.stencilBpp) / chip().tileAlignH * chip().tileAlignH);
    if (fit < chip().tileAlignH) return false;
    p.rows = divUp(h, fit);
    p.binH = alignUp(divUp(h, p.rows), chip().tileAlignH);
    for (uint32_t k = 0; k < 4; k++) p.area[k] = area[k];
    *plan = p;
    return true;
}

bool gmemShare(GmemPlan* plan, uint32_t touched) {
    const uint32_t top = (plan->depthBpp != 0 ? plan->depthBase : plan->stencilBpp != 0 ? plan->stencilBase : gmemCcuColorOffset(chip())) & ~0x3fffu;
    bool changed = false;
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        if (plan->bpp[i] == 0) continue;
        if (((touched >> i) & 1) == 0 || ((plan->unplanned >> i) & 1) != 0) {
            plan->bpp[i] = 0;
            plan->room[i] = 0;
            changed = true;
            continue;
        }
        uint32_t end = top;
        for (uint32_t j = i + 1; j < kMaxColorOutputs; j++) {
            if (plan->bpp[j] != 0 && ((touched >> j) & 1) != 0 && ((plan->unplanned >> j) & 1) == 0) {
                end = plan->base[j];
                break;
            }
        }
        if (end - plan->base[i] != plan->room[i]) changed = true;
        plan->room[i] = end - plan->base[i];
    }
    return changed;
}

uint64_t tuneKeyOf(const RenderPass& pass) {
    uint64_t k = 0xcbf29ce484222325ull;   // FNV-1a over the window and each attachment's format
    auto mix = [&](uint64_t v) {
        for (int i = 0; i < 8; i++) k = (k ^ ((v >> (8 * i)) & 0xff)) * 0x100000001b3ull;
    };
    const auto [W, H] = windowOf(pass);
    mix(uint64_t(W) << 32 | H);
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const Attachment a = attachmentOf(pass, i);
        mix(a.texture != nullptr ? uint64_t(a.texture->format()) + 1 : 0);
    }
    mix(pass.depth != nullptr ? uint64_t(pass.depth->format()) + 1 : 0);
    mix(pass.stencil != nullptr ? 1 : 0);
    return k | 1;   // (never 0, which says "not tuned")
}

bool gmemClearWords(const FormatInfo& f, const double rgba[4], uint32_t out[4]) {
    out[0] = out[1] = out[2] = out[3] = 0;
    for (int c = 0; c < 4; c++) {
        if (!finite(rgba[c])) return false;
    }
    if (f.fmt6 == FMT6_8_8_8_8_UNORM && f.bytesPerPixel == 4 && f.element == kElemFloat) {
        for (int c = 0; c < 4; c++) {
            const double v = f.srgb && c < 3 ? linearToSrgb(float(rgba[c])) : rgba[c];
            out[0] |= unorm8Of(float(v)) << (8 * c);
        }
        return true;
    }
    if (f.fmt6 == FMT6_16_16_16_16_FLOAT && f.bytesPerPixel == 8) {
        out[0] = halfOf(float(rgba[0])) | halfOf(float(rgba[1])) << 16;
        out[1] = halfOf(float(rgba[2])) | halfOf(float(rgba[3])) << 16;
        return true;
    }
    if (f.element == kElemUint || f.element == kElemInt) {
        const uint32_t channels = channelsOf(f);
        uint32_t u[4] = {};
        for (uint32_t c = 0; c < channels; c++) {
            if (!intClearChannel(f, c, rgba[c], &u[c], nullptr)) return false;
        }
        switch (f.fmt6) {
        case FMT6_32_UINT: case FMT6_32_SINT: case FMT6_32_32_UINT: case FMT6_32_32_SINT:
            for (uint32_t c = 0; c < channels; c++) out[c] = u[c];
            return true;
        case FMT6_16_16_UINT: case FMT6_16_16_SINT: case FMT6_16_16_16_16_UINT: case FMT6_16_16_16_16_SINT:
            out[0] = (u[0] & 0xffffu) | ((u[1] & 0xffffu) << 16);
            out[1] = (u[2] & 0xffffu) | ((u[3] & 0xffffu) << 16);
            return true;
        case FMT6_8_8_8_8_UINT: case FMT6_8_8_8_8_SINT:
            out[0] = (u[0] & 0xffu) | ((u[1] & 0xffu) << 8) | ((u[2] & 0xffu) << 16) | ((u[3] & 0xffu) << 24);
            return true;
        default:
            return false;
        }
    }
    return false;
}

bool drawArea(const RenderPass& pass, const Draw& draw, uint32_t area[4]) {
    const auto [W, H] = windowOf(pass);
    const uint8_t rot = pass.rotation;
    if (rot > 3) return false;
    const uint32_t LW = (rot == 1 || rot == 3) ? H : W;
    const uint32_t LH = (rot == 1 || rot == 3) ? W : H;
    const Viewport& lvp = draw.viewport;
    if (!finite(lvp.x) || !finite(lvp.y) || !finite(lvp.width) || !finite(lvp.height) || !(lvp.width > 0.0) || !(lvp.height > 0.0) || lvp.x >= double(LW) ||
        lvp.y >= double(LH) || lvp.x + lvp.width <= 0.0 || lvp.y + lvp.height <= 0.0) {
        return false;
    }
    const Viewport vp = rot == 1   ? Viewport{double(W) - (lvp.y + lvp.height), lvp.x, lvp.height, lvp.width, lvp.znear, lvp.zfar}
                        : rot == 2 ? Viewport{double(W) - (lvp.x + lvp.width), double(H) - (lvp.y + lvp.height), lvp.width, lvp.height, lvp.znear, lvp.zfar}
                        : rot == 3 ? Viewport{lvp.y, double(H) - (lvp.x + lvp.width), lvp.height, lvp.width, lvp.znear, lvp.zfar}
                                   : lvp;
    uint32_t x0 = uint32_t(std::max(0.0, std::floor(vp.x))), y0 = uint32_t(std::max(0.0, std::floor(vp.y)));
    uint32_t x1 = std::min(W, uint32_t(std::ceil(vp.x + vp.width))) - 1, y1 = std::min(H, uint32_t(std::ceil(vp.y + vp.height))) - 1;
    const Scissor& lsc = draw.scissor;
    if (lsc.width != 0) {
        if (lsc.height == 0 || uint64_t(lsc.x) + lsc.width > LW || uint64_t(lsc.y) + lsc.height > LH) return false;
        const Scissor sc = rot == 1   ? Scissor{W - lsc.y - lsc.height, lsc.x, lsc.height, lsc.width}
                           : rot == 2 ? Scissor{W - lsc.x - lsc.width, H - lsc.y - lsc.height, lsc.width, lsc.height}
                           : rot == 3 ? Scissor{lsc.y, H - lsc.x - lsc.width, lsc.height, lsc.width}
                                      : lsc;
        x0 = std::max(x0, sc.x);
        y0 = std::max(y0, sc.y);
        x1 = std::min(x1, sc.x + sc.width - 1);
        y1 = std::min(y1, sc.y + sc.height - 1);
    }
    if (x0 > x1 || y0 > y1) return false;
    area[0] = x0, area[1] = y0, area[2] = x1, area[3] = y1;
    return true;
}

uint32_t gmemNeeds(const Program& program, const RenderPass& pass) {
    uint32_t mask = drawnAttachments(program, pass);
    for (uint32_t i = 0; i < kMaxTextureSlots && i < program.fs.k.numTextureSlots; i++) {
        if (program.fs.k.textures[i].fbTarget != 0) mask |= 1u << (program.fs.k.textures[i].fbTarget - 1u);
    }
    return mask;
}

uint32_t drawnAttachments(const Program& program, const RenderPass& pass) {
    uint32_t mask = 0;
    for (uint32_t i = 0; i < kMaxColorOutputs && i < program.fs.numColorOutputs; i++) {
        if (i == 1 && program.fs.dualSrcBlend) continue;   // (the blend's second source, not attachment 1)
        const ColorBlend& cb = i == 0 ? program.blend : program.moreBlend[i - 1];
        if (program.fs.colorRegid[i] != kRegidNone && attachmentOf(pass, i).texture != nullptr && (cb.writeMask & 0xf) != 0) mask |= 1u << i;
    }
    return mask;
}

bool gmemDrawOk(const Program& program, const RenderPass& pass, const Draw& draw, const Bindings& vsBindings, const Bindings& fsBindings, std::string* why) {
    if ((program.vs.k.numSsbos != 0 && (program.ssboWrites & 1)) || (program.fs.k.numSsbos != 0 && (program.ssboWrites & 2))) {
        return refuse(why, "a stage that writes its device buffers: replayed per tile it would write them per tile");
    }
    for (const Stage* s : {&program.vs, &program.fs}) {
        for (uint32_t i = 0; i < kMaxTextureSlots; i++) {
            if (s->k.textures[i].kind == kTexImage) return refuse(why, "a stage that writes a texture");
        }
    }
    if (draw.visibilityMode != 0) return refuse(why, "a visibility result: the tiles would count each sample once a tile");
    for (const Bindings* b : {&vsBindings, &fsBindings}) {
        for (const Texture* t : b->textures) {
            // (a draw sampling what the pass draws into reads memory, which in GMEM holds the target as it was before the pass)
            for (uint32_t i = 0; t != nullptr && i < kMaxColorOutputs; i++) {
                if (attachmentOf(pass, i).texture != nullptr && t->buffer() == attachmentOf(pass, i).texture->buffer()) {
                    return refuse(why, "a texture over colour attachment " + n(i) + "'s memory");
                }
            }
            if (t != nullptr && pass.depth != nullptr && t->buffer() == pass.depth->buffer()) {
                return refuse(why, "a texture over depth attachment's memory");
            }
        }
    }
    return true;
}

void encodeGmem(pm4::Stream& stream, const RenderPass& pass, const GmemPlan& plan, const std::vector<std::pair<uint64_t, uint32_t>>& bodies,
                uint64_t table, const Options& o, uint32_t load, uint32_t store, bool fetch, uint32_t clear,
                const uint32_t (*clearWords)[4], uint64_t vsc) {
    const auto [W, H] = windowOf(pass);
    // the colour cache out of the tiles' way (it is not pipelined: after a WFI, as the sysmem value is written)
    stream.waitForIdle();
    reg(stream, REG_A6XX_RB_CCU_CNTL, rbCcuCntlGmem(chip()));
    // the event blit's state common to every load and store (event_blit_setup): over the render area in granules
    // (tu6_emit_blit_scissor with align), single-sampled
    const uint32_t bx1 = std::min(alignUp(plan.area[2] + 1, chip().gmemAlignW), alignUp(W, chip().gmemAlignW)) - 1;
    const uint32_t by1 = std::min(alignUp(plan.area[3] + 1, chip().gmemAlignH), alignUp(H, chip().gmemAlignH)) - 1;
    regs(stream, REG_A6XX_RB_BLIT_SCISSOR_TL, {regXY(plan.area[0] & ~(chip().gmemAlignW - 1), plan.area[1] & ~(chip().gmemAlignH - 1)), regXY(bx1, by1)});
    reg(stream, REG_A6XX_RB_BLIT_GMEM_MSAA_CNTL, 0);
    reg(stream, REG_A6XX_RB_UNKNOWN_88D0, 0);
    // one attachment's load or store (event_blit_run): its memory as the destination, its bin where RB_MRT's BASE_GMEM
    // puts it (plan.base, which the draws were given)
    auto blit = [&](uint32_t i, a6xx_blit_event_type type) {
        const Attachment a = attachmentOf(pass, i);
        const Texture& t = *a.texture;
        const FormatInfo& f = t.info();
        const uint64_t base = t.levelAddress(a.level) + (a.slice != 0 ? uint64_t(a.slice) * t.sliceBytes() : 0);
        if (t.compressed()) {
            // (ui90 ubwc-gmem) a UBWC image: its tiled layout (TILE6_3, WZYX: the CCU ignores a tiled layout's swap,
            // fd6_pipe2swap), FLAGS, and its flag buffer as RB_MRT_FLAG_BUFFER has it (tu_clear_blit.cc event_blit_run)
            regs(stream, REG_A6XX_RB_BLIT_DST_INFO,
                 {rbBlitDstInfo(colorFmt(f), TILE6_3, WZYX) | A6XX_RB_BLIT_DST_INFO_FLAGS, uint32_t(base), uint32_t(base >> 32),
                  uint32_t(t.level(a.level).pitch) >> 6});
            regs(stream, REG_A6XX_RB_BLIT_FLAG_DST,
                 {uint32_t(t.flagAddress()), uint32_t(t.flagAddress() >> 32),
                  A6XX_RB_MRT_FLAG_BUFFER_PITCH_PITCH(t.flagPitch()) | A6XX_RB_MRT_FLAG_BUFFER_PITCH_ARRAY_PITCH(t.flagLayerSize() >> 2)});
        } else {
            regs(stream, REG_A6XX_RB_BLIT_DST_INFO,
                 {rbBlitDstInfo(colorFmt(f), TILE6_LINEAR, f.swap), uint32_t(base), uint32_t(base >> 32), uint32_t(t.level(a.level).pitch) >> 6});
            regs(stream, REG_A6XX_RB_BLIT_FLAG_DST, {0, 0, 0});
        }
        reg(stream, REG_A6XX_RB_BLIT_BASE_GMEM, plan.base[i]);
        reg(stream, REG_A6XX_RB_BLIT_INFO, rbBlitInfo(type, f.element != kElemFloat));
        event(stream, BLIT);
    };
    auto blitDepth = [&](a6xx_blit_event_type type) {
        const Texture& d = *pass.depth;
        const a6xx_format dfmt = d.format() == PixelFormat::kDepth16Unorm ? FMT6_16_UNORM : FMT6_32_FLOAT;
        const uint64_t base = d.levelAddress(pass.depthLevel) + uint64_t(pass.depthSlice) * d.sliceBytes();
        regs(stream, REG_A6XX_RB_BLIT_DST_INFO,
             {rbBlitDstInfo(dfmt, TILE6_3, WZYX), uint32_t(base), uint32_t(base >> 32), uint32_t(d.level(pass.depthLevel).pitch) >> 6});
        regs(stream, REG_A6XX_RB_BLIT_FLAG_DST, {0, 0, 0});
        reg(stream, REG_A6XX_RB_BLIT_BASE_GMEM, plan.depthBase);
        reg(stream, REG_A6XX_RB_BLIT_INFO, rbBlitInfo(type, true, 0, true));
        event(stream, BLIT);
    };
    auto blitStencil = [&](a6xx_blit_event_type type) {
        const Texture& d = *pass.depth;
        const uint64_t base = d.gpuAddress() + d.stencilOffset();
        regs(stream, REG_A6XX_RB_BLIT_DST_INFO,
             {rbBlitDstInfo(FMT6_8_UINT, TILE6_3, WZYX), uint32_t(base), uint32_t(base >> 32), uint32_t(d.stencilPitch()) >> 6});
        regs(stream, REG_A6XX_RB_BLIT_FLAG_DST, {0, 0, 0});
        reg(stream, REG_A6XX_RB_BLIT_BASE_GMEM, plan.stencilBase);
        reg(stream, REG_A6XX_RB_BLIT_INFO, rbBlitInfo(type, true, 0, true));
        event(stream, BLIT);
    };
    const bool lrzFeedback = o.binControlLrzFeedback && chip().hasLrzFeedback;   // (redfin) NONE without lrz feedback
    const uint32_t bin = binControlGmem(lrzFeedback, plan.binW, plan.binH);
    // The pipes: as fd's gmem layout groups bins (freedreno_gmem.c: tpp_y up by 2 until the rows fit the pipes, then
    // tpp_x up by 1), and each tile's place in its pipe the order the tiles are drawn in
    uint32_t tppX = 1, tppY = 1;
    while (divUp(plan.rows, tppY) > kNumVscPipes) tppY += 2;
    while (divUp(plan.rows, tppY) * divUp(plan.cols, tppX) > kNumVscPipes) tppX++;
    const uint32_t pipesX = divUp(plan.cols, tppX);
    const uint64_t drawStrm = vsc, drawSizes = vsc + uint64_t(kNumVscPipes) * kVscDrawPitch, primStrm = drawSizes + kVscSizesBytes;
    auto crumb = [&](uint32_t v) {
        if (o.gmemBinningTrace && vsc != 0) stream.memWrite(drawSizes + kVscTraceAt, &v, 1);
    };
    crumb(0xa);
    if (vsc != 0) {
        // the binning pass (emit_binning_pass): the whole window, RM6_BIN_VISIBILITY, the bins' layout, every draw once
        regs(stream, REG_A6XX_GRAS_SC_WINDOW_SCISSOR_TL, {regXY(plan.x0, plan.y0), regXY(plan.x0 + plan.cols * plan.binW - 1, plan.y0 + plan.rows * plan.binH - 1)});
        command1(stream, CP_SET_MARKER, setMarker0(RM6_BIN_VISIBILITY));
        command1(stream, CP_SET_VISIBILITY_OVERRIDE, 1);
        command1(stream, CP_SET_MODE, 1);
        stream.waitForIdle();
        reg(stream, REG_A6XX_VFD_MODE_CNTL, A6XX_VFD_MODE_CNTL_RENDER_MODE(BINNING_PASS));
        const uint32_t binning = binControl(BINNING_PASS, BUFFERS_IN_GMEM, lrzFeedback ? LRZ_FEEDBACK_EARLY_LRZ_LATE_Z : LRZ_FEEDBACK_NONE,
                                            plan.binW, plan.binH) | (lrzFeedback ? 0u : A6XX_GRAS_BIN_CONTROL_FORCE_LRZ_WRITE_DIS);
        reg(stream, REG_A6XX_GRAS_BIN_CONTROL, binning);
        reg(stream, REG_A6XX_RB_BIN_CONTROL, binning);
        reg(stream, REG_A6XX_RB_BIN_CONTROL2, A6XX_RB_BIN_CONTROL2_BINW(plan.binW) | A6XX_RB_BIN_CONTROL2_BINH(plan.binH));
        reg(stream, REG_A6XX_VSC_BIN_SIZE, vscBinSize(plan.binW, plan.binH));
        reg64(stream, REG_A6XX_VSC_DRAW_STRM_SIZE_ADDRESS, drawSizes);
        reg(stream, REG_A6XX_VSC_BIN_COUNT, vscBinCount(plan.cols, plan.rows));
        {
            uint32_t pipes[kNumVscPipes] = {};
            uint32_t p = 0;
            for (uint32_t y = 0; y < plan.rows; y += tppY) {
                for (uint32_t x = 0; x < plan.cols; x += tppX) {
                    pipes[p++] = vscPipeConfig(x, y, std::min(tppX, plan.cols - x), std::min(tppY, plan.rows - y));
                }
            }
            stream.registers(REG_A6XX_VSC_PIPE_CONFIG_REG, pipes, kNumVscPipes);
        }
        regs(stream, REG_A6XX_VSC_PRIM_STRM_ADDRESS, {uint32_t(primStrm), uint32_t(primStrm >> 32), kVscPrimPitch, kVscPrimPitch - 64});
        regs(stream, REG_A6XX_VSC_DRAW_STRM_ADDRESS, {uint32_t(drawStrm), uint32_t(drawStrm >> 32), kVscDrawPitch, kVscDrawPitch - 64});
        reg(stream, REG_A6XX_PC_POWER_CNTL, chip().magic.pcPowerCntl);
        reg(stream, REG_A6XX_VFD_POWER_CNTL, chip().magic.pcPowerCntl);
        event(stream, UNK_2C);
        reg(stream, REG_A6XX_RB_WINDOW_OFFSET, regXY(0, 0));
        reg(stream, REG_A6XX_SP_TP_WINDOW_OFFSET, regXY(0, 0));
        if (o.gmemBinningStage != 1) {
            for (const auto& [at, words] : bodies) stream.indirect(at, words);
        }
        event(stream, UNK_2D);
        // the VSC wrote through the UCHE and the command processor reads the streams uncached: flushed and waited for
        stream.waitForIdle();
        eventTimestamp(stream, CACHE_FLUSH_TS, table + kTableBinFlushAt, kBinFlushValue, false);
        waitForWord(stream, table + kTableBinFlushAt, kBinFlushValue);
        stream.waitForMe();
        crumb(1);
        // A stream past its pipe's limit is cut short and its tiles would miss draws: the command processor compares each
        // used pipe's sizes with the limits (turnip's emit_vsc_overflow_test) and marks the queue's word, which turns the
        // binning off from then on (CommandBuffer::finish) -- this frame is what it is, the next ones draw every draw
        {
            uint32_t used = 0;
            for (uint32_t y = 0; y < plan.rows; y += tppY) used += divUp(plan.cols, tppX);
            const uint64_t flag = drawSizes + kVscOverflowAt;
            for (uint32_t p = 0; p < used; p++) {
                for (uint32_t k = 0; k < 2; k++) {
                    const uint32_t limit = k == 0 ? kVscDrawPitch - 64 : kVscPrimPitch - 64;
                    const uint32_t w[8] = {uint32_t(WRITE_GE) | 1u << 8, (k == 0 ? 0x0c78u : 0x0c58u) + p, 0, limit, ~0u, uint32_t(flag), uint32_t(flag >> 32), 1u + k};
                    stream.packet(CP_COND_WRITE5, w, 8);
                }
            }
            stream.packet(CP_WAIT_MEM_WRITES, nullptr, 0);
        }
        // (and what the VSC says it wrote: VSC_STATE, VSC_PRIM_STRM_SIZE and VSC_DRAW_STRM_SIZE, 32 pipes each, after the word)
        for (uint32_t k = 0; o.gmemBinningTrace && k < 3; k++) {
            const uint64_t at = drawSizes + kVscTraceAt + 0x80 * (k + 1);
            const uint32_t w[3] = {(0x0c38u + 0x20u * k) | 32u << CP_REG_TO_MEM_0_CNT__SHIFT, uint32_t(at), uint32_t(at >> 32)};
            stream.packet(CP_REG_TO_MEM, w, 3);
        }
    }
    for (uint32_t ry = 0; ry < plan.rows; ry++) {
        for (uint32_t rx = 0; rx < plan.cols; rx++) {
            const bool reverse = o.gmemBinningStage == 8;   // (the bisect's: the tiles last to first)
            const uint32_t ty = reverse ? plan.rows - 1 - ry : ry, tx = reverse ? plan.cols - 1 - rx : rx;
            const uint32_t x1 = plan.x0 + tx * plan.binW, y1 = plan.y0 + ty * plan.binH;
            const uint32_t x2 = x1 + plan.binW - 1, y2 = y1 + plan.binH - 1;
            // tu6_emit_tile_select without a binning pass: every draw visits every tile, the window scissor keeping
            // what it writes inside this one; the window offset makes the tile's corner GMEM's origin. The window is
            // the whole bin even past the target's edge, as turnip's is: the draws' own scissors stop at the edge, and
            // the event blit's granules there are in the bin
            command1(stream, CP_SET_MARKER, setMarker0(RM6_BIN_RENDER_START) | A6XX_CP_SET_MARKER_0_USES_GMEM);
            reg(stream, REG_A6XX_GRAS_BIN_CONTROL, bin);
            reg(stream, REG_A6XX_RB_BIN_CONTROL, bin);
            reg(stream, REG_A6XX_RB_BIN_CONTROL2, A6XX_RB_BIN_CONTROL2_BINW(plan.binW) | A6XX_RB_BIN_CONTROL2_BINH(plan.binH));
            reg(stream, REG_A6XX_VFD_MODE_CNTL, A6XX_VFD_MODE_CNTL_RENDER_MODE(RENDERING_PASS));
            regs(stream, REG_A6XX_GRAS_SC_WINDOW_SCISSOR_TL, {regXY(x1, y1), regXY(x2, y2)});
            regs(stream, REG_A6XX_GRAS_2D_RESOLVE_CNTL_1, {regXY(x1, y1), regXY(x2, y2)});
            reg(stream, REG_A6XX_RB_WINDOW_OFFSET, regXY(x1, y1));
            reg(stream, REG_A6XX_RB_WINDOW_OFFSET2, regXY(x1, y1));
            reg(stream, REG_A6XX_SP_WINDOW_OFFSET, regXY(x1, y1));
            reg(stream, REG_A6XX_SP_TP_WINDOW_OFFSET, regXY(x1, y1));
            const bool streams = vsc != 0 && (o.gmemBinningStage == 0 || o.gmemBinningStage >= 3);
            if (streams) {
                // this tile's streams: its pipe's, and its place in the pipe (fd6_emit_tile_prep)
                const uint32_t pipe = (ty / tppY) * pipesX + tx / tppX;
                const uint32_t px = (tx / tppX) * tppX, py = (ty / tppY) * tppY;
                const uint32_t pw = std::min(tppX, plan.cols - px), ph = std::min(tppY, plan.rows - py);
                const uint32_t n = (ty - py) * pw + (tx - px);
                crumb(0x100 + ty * plan.cols + tx);
                stream.waitForMe();
                command1(stream, CP_SET_MODE, 0);
                // (by offsets from the VSC registers the binning pass set, as turnip on A6XX; fd6's CP_SET_BIN_DATA5 with the
                // addresses works as well, stage 7, once RM6_BIN_END_OF_DRAWS lets each tile's streams go)
                const uint32_t w[4] = {cpSetBinData5_0(pw * ph, n), pipe * kVscDrawPitch, pipe * 4, pipe * kVscPrimPitch};
                if (o.gmemBinningStage == 7) {
                    const uint64_t d = drawStrm + uint64_t(pipe) * kVscDrawPitch, z = drawSizes + pipe * 4ull, q = primStrm + uint64_t(pipe) * kVscPrimPitch;
                    const uint32_t a[7] = {w[0], uint32_t(d), uint32_t(d >> 32), uint32_t(z), uint32_t(z >> 32), uint32_t(q), uint32_t(q >> 32)};
                    stream.packet(CP_SET_BIN_DATA5, a, 7);
                } else if (o.gmemBinningStage != 6) {
                    stream.packet(CP_SET_BIN_DATA5_OFFSET, w, 4);
                }
                command1(stream, CP_SET_VISIBILITY_OVERRIDE, o.gmemBinningStage == 5 ? 1 : 0);
                if (o.gmemBinningStage != 4) command1(stream, CP_SKIP_IB2_ENABLE_GLOBAL, 1);   // (fd6_emit_tile_prep's, with a binning pass)
                crumb(0x200 + ty * plan.cols + tx);
            } else {
                command1(stream, CP_SET_VISIBILITY_OVERRIDE, 1);
                command1(stream, CP_SET_MODE, 0);
            }
            for (uint32_t i = 0; o.gmemLoad && i < kMaxColorOutputs; i++) {
                if ((load >> i) & 1) blit(i, BLIT_EVENT_LOAD);
            }
            // a Clear in the tile (clear_gmem_attachment): the base format, the colour, all four components
            for (uint32_t i = 0; clearWords != nullptr && i < kMaxColorOutputs; i++) {
                if (!((clear >> i) & 1)) continue;
                const FormatInfo& cf = attachmentOf(pass, i).texture->info();
                reg(stream, REG_A6XX_RB_BLIT_DST_INFO, rbBlitDstInfo(colorFmt(cf), TILE6_LINEAR, WZYX));
                reg(stream, REG_A6XX_RB_BLIT_INFO, rbBlitInfo(BLIT_EVENT_CLEAR, cf.element != kElemFloat, 0xf));
                reg(stream, REG_A6XX_RB_BLIT_BASE_GMEM, plan.base[i]);
                reg(stream, REG_A6XX_RB_UNKNOWN_88D0, 0);
                regs(stream, REG_A6XX_RB_BLIT_CLEAR_COLOR_DW0, {clearWords[i][0], clearWords[i][1], clearWords[i][2], clearWords[i][3]});
                event(stream, BLIT);
            }
            if (pass.depth != nullptr) {
                if (o.gmemLoad && !((clear >> 8) & 1) && pass.depthLoad == LoadAction::kLoad) blitDepth(BLIT_EVENT_LOAD);
                if ((clear >> 8) & 1) {
                    const a6xx_format dfmt = pass.depth->format() == PixelFormat::kDepth16Unorm ? FMT6_16_UNORM : FMT6_32_FLOAT;
                    const uint32_t dw = pass.depth->format() == PixelFormat::kDepth16Unorm
                                            ? uint32_t(std::lround(std::clamp(pass.clearDepth, 0.0, 1.0) * 65535.0))
                                            : fui(float(pass.clearDepth));
                    reg(stream, REG_A6XX_RB_BLIT_DST_INFO, rbBlitDstInfo(dfmt, TILE6_3, WZYX));
                    reg(stream, REG_A6XX_RB_BLIT_INFO, rbBlitInfo(BLIT_EVENT_CLEAR, true, 0xf, true));
                    reg(stream, REG_A6XX_RB_BLIT_BASE_GMEM, plan.depthBase);
                    reg(stream, REG_A6XX_RB_UNKNOWN_88D0, 0);
                    regs(stream, REG_A6XX_RB_BLIT_CLEAR_COLOR_DW0, {dw, 0, 0, 0});
                    event(stream, BLIT);
                }
            }
            if (pass.stencil != nullptr) {
                if (o.gmemLoad && !((clear >> 9) & 1) && pass.stencilLoad == LoadAction::kLoad) blitStencil(BLIT_EVENT_LOAD);
                if ((clear >> 9) & 1) {
                    reg(stream, REG_A6XX_RB_BLIT_DST_INFO, rbBlitDstInfo(FMT6_8_UINT, TILE6_3, WZYX));
                    reg(stream, REG_A6XX_RB_BLIT_INFO, rbBlitInfo(BLIT_EVENT_CLEAR, true, 0xf, true));
                    reg(stream, REG_A6XX_RB_BLIT_BASE_GMEM, plan.stencilBase);
                    reg(stream, REG_A6XX_RB_UNKNOWN_88D0, 0);
                    regs(stream, REG_A6XX_RB_BLIT_CLEAR_COLOR_DW0, {pass.clearStencil & 0xffu, 0, 0, 0});
                    event(stream, BLIT);
                }
            }
            // A framebuffer fetch reads GMEM through the texture caches, which still hold what the last tile's fetches
            // read at the same GMEM addresses (probe "GMEM: framebuffer fetch": 9221 pixels of 24 tiles from the tile
            // before): dropped once a tile, the loads waited for first
            if (fetch) {
                stream.waitForIdle();
                event(stream, CACHE_INVALIDATE);
            }
            for (const auto& [at, words] : bodies) stream.indirect(at, words);   // (an IB2: the draws' words once in memory, not once a tile in the stream)
            crumb(0x300 + ty * plan.cols + tx);
            // The command processor queues each tile's streams and lets one go only at this marker (tu6_render_tile's,
            // under hw binning): without it the third tile's CP_SET_BIN_DATA5 found the queue full and its draws hung
            // in PC, in whichever order the tiles ran (probe --bin-trace)
            if (streams && o.gmemBinningStage != 9) command1(stream, CP_SET_MARKER, setMarker0(RM6_BIN_END_OF_DRAWS) | A6XX_CP_SET_MARKER_0_USES_GMEM);
            command1(stream, CP_SKIP_IB2_ENABLE_GLOBAL, 0);
            command1(stream, CP_SET_MARKER, setMarker0(RM6_BIN_RESOLVE) | A6XX_CP_SET_MARKER_0_USES_GMEM);
            for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
                if ((store >> i) & 1) blit(i, BLIT_EVENT_STORE);
            }
            if (pass.depth != nullptr && (pass.depthStore == StoreAction::kStore || ((store >> 8) & 1))) blitDepth(BLIT_EVENT_STORE);
            if (pass.stencil != nullptr && (pass.stencilStore == StoreAction::kStore || ((store >> 9) & 1))) blitStencil(BLIT_EVENT_STORE);
            if (o.gmemTileWfi) stream.waitForIdle();
            command1(stream, CP_SET_MARKER, setMarker0(RM6_BIN_RENDER_END));
            crumb(0x400 + ty * plan.cols + tx);
        }
    }
    // the stores out of the blit cache (tu6_tile_render_end's FD_CCU_CLEAN_BLIT_CACHE: PC_CCU_RESOLVE_TS on A6XX), waited
    // for as the tail waits for its flushes; then the CCU back where every other pass here expects it
    eventTimestamp(stream, PC_CCU_RESOLVE_TS, table + kTableBlitFlushAt, kBlitFlushValue, false);
    waitForWord(stream, table + kTableBlitFlushAt, kBlitFlushValue);
    stream.waitForIdle();
    reg(stream, REG_A6XX_RB_CCU_CNTL, rbCcuCntlSysmem(chip()) | (o.ccuConcurrentResolve ? A6XX_RB_CCU_CNTL_CONCURRENT_RESOLVE : 0u));
    crumb(0x999);
}

bool encodeClear(pm4::Stream& stream, const RenderPass& pass, uint64_t table, uint8_t* tableCpu, std::string* why, const Options& o) {
    if (!checkTarget(pass, why)) {
        return false;
    }
    const bool depthClear = (pass.depth != nullptr && pass.depthLoad == LoadAction::kClear) || (pass.stencil != nullptr && pass.stencilLoad == LoadAction::kClear);
    if (!anyColorClear(pass) && !depthClear) {
        return refuse(why, "a pass without a draw and with load action " + n(uint32_t(pass.load)) + ": only a Clear writes anything then");
    }
    ClearWords clears[kMaxColorOutputs];
    if (!clearsOf(pass, clears, why)) {
        return false;
    }
    tableStart(tableCpu);
    passStart(stream, windowOf(pass).first, windowOf(pass).second, table, o);
    clearAll(stream, pass, clears, table);
    zsClears(stream, pass, table);
    passTail(stream, table, o, pass.depth != nullptr);
    return true;
}

uint32_t halfBitsOf(float f) { return halfOf(f); }

void setBlendOpt(bool on) { gBlendOpt.store(on ? 1 : 0, std::memory_order_relaxed); }   // (redfin ws-hm-ubwc) tests
uint64_t blendsMadeWrites() { return gBlendsMadeWrites.load(std::memory_order_relaxed); }
void fetchCounts(uint64_t out[3]) {   // (ws-hm-sbar)
    out[0] = gFetchBarriers.load(std::memory_order_relaxed);
    out[1] = gFetchOrdered.load(std::memory_order_relaxed);
    out[2] = uint64_t(fetchOrderModeEnv());
}
int fetchOrderMode() { return fetchOrderModeEnv(); }
void fetchGranuleOut(int32_t* gx, int32_t* gy) { fetchGranule(gx, gy); }
void reloadFetchEnv() {
    for (std::atomic<int>* s : {&gEnvFetchOrder, &gEnvFetchLight, &gEnvBarrierLight, &gEnvFetchGranX, &gEnvFetchGranY}) s->store(-999);
}

bool encodeBlit(pm4::Stream& stream, const Texture& src, uint32_t srcLevel, BlitRect s, const Texture& dst, uint32_t dstLevel, BlitRect d, bool linear,
                uint64_t table, uint8_t* tableCpu, std::string* why, const Options& o) {
    const FormatInfo &sf = src.info(), &df = dst.info();
    if (sf.depth || df.depth) {
        return refuse(why, std::string("a copy of a ") + (sf.depth ? sf.name : df.name) + " texture: a depth texture is tiled, the 2D copy is written for linear ones");
    }
    if (src.compressed() && (srcLevel != 0 || src.samples() != 1)) {
        // (redfin hmv2: a compressed render target, HM_UBWC_RT, is read by the 2D engine through its flags, r2d_src)
        // (redfin ws-hm-ubwc: into a compressed one too, flags at both ends, as turnip's r2d copies UBWC to UBWC --
        // CoreAnimation's backdrop capture copies one of its targets into another)
        return refuse(why, "a copy from a compressed texture: its level 0, single-sampled, is what is served");
    }
    if (dst.compressed() && (sf.fmt6 != df.fmt6 || dstLevel != 0 || linear)) {
        return refuse(why, "a copy into a compressed texture: from its own format, pixel for pixel, into level 0 is what is served");
    }
    if (sf.fmt6 != df.fmt6 || (sf.swap != df.swap && !dst.compressed() && !src.compressed())) {
        return refuse(why, std::string("a copy from ") + sf.name + " to " + df.name + ": the two must be one pixel format (an sRGB pair is one)");
    }
    if (srcLevel >= src.levels() || dstLevel >= dst.levels()) {
        return refuse(why, "a copy from mip level " + n(srcLevel) + " of " + n(src.levels()) + " into level " + n(dstLevel) + " of " + n(dst.levels()));
    }
    const TextureLevel SL = src.level(srcLevel), DL = dst.level(dstLevel);
    auto inside = [](const BlitRect& r, const TextureLevel& l) { return r.w != 0 && r.h != 0 && uint64_t(r.x) + r.w <= l.width && uint64_t(r.y) + r.h <= l.height; };
    if (!inside(s, SL) || !inside(d, DL)) {
        return refuse(why, "a copy of " + n(s.w) + " x " + n(s.h) + " at (" + n(s.x) + ", " + n(s.y) + ") of a " + n(SL.width) + " x " + n(SL.height) + " level into " +
                               n(d.w) + " x " + n(d.h) + " at (" + n(d.x) + ", " + n(d.y) + ") of a " + n(DL.width) + " x " + n(DL.height) + " one: a rectangle outside its level or empty");
    }
    // a quarter turn (ROTATE_90, ROTATE_270) lays a W x H rectangle down as H x W: that is the copy's own size, not a
    // scale, and the engine is asked for nothing it has not been measured doing (the probe's rotations), so it is copied
    // pixel for pixel or refused
    if (o.rotate2d > 5) {
        return refuse(why, "a copy turned by rotation " + n(o.rotate2d) + ": a6xx_rotation has 0 to 5");
    }
    const bool quarter = o.rotate2d == 1 || o.rotate2d == 3;
    const bool scaled = quarter ? (s.w != d.h || s.h != d.w) : (s.w != d.w || s.h != d.h);
    if (o.rotate2d != 0 && (scaled || linear || src.samples() != 1)) {
        return refuse(why, "a turned copy that scales, filters or resolves: " + n(s.w) + " x " + n(s.h) + " into " + n(d.w) + " x " + n(d.h) +
                               " by rotation " + n(o.rotate2d) + " is copied pixel for pixel or not at all");
    }
    // A multisample source is a resolve (turnip's resolve_sysmem through r2d): the engine reads its SAMPLES samples a
    // pixel and, for a float or unorm format, averages them (fdl6_view_init's samples_average); an integer one takes
    // sample 0, as Metal's resolve of an integer attachment does. Nothing is written into a multisample texture here.
    if (dst.samples() != 1) {
        return refuse(why, "a copy into a multisample texture: its samples are drawn, cleared or resolved from, not copied into");
    }
    if (src.samples() != 1 && (scaled || linear)) {
        return refuse(why, "a resolve that scales or filters: a multisample source is resolved pixel for pixel");
    }
    if (linear && scaled && sf.element != kElemFloat) {
        return refuse(why, std::string("a linear scale of ") + sf.name + ": an integer format is not filtered");
    }
    if (&src == &dst && srcLevel == dstLevel && s.x < d.x + d.w && d.x < s.x + s.w && s.y < d.y + d.h && d.y < s.y + s.h) {
        return refuse(why, "a copy within one level whose two rectangles overlap: the engine reads and writes the same memory in no order");
    }
    // The formats the engine is given: the texture's own, or -- for a copy of a format whose intermediate is not worked
    // out below, pixel for pixel and unscaled -- a format of the same size that moves the bits as they are: 8-bit unorm
    // for 1, 2 and 4 bytes (a unorm8 copy is exact), 32-bit uint pairs and quads for 8 and 16. RGBA8Snorm and
    // RGBA16Unorm, which Resident Evil 4 uploads, go that way; nothing about them is converted, so nothing can be wrong.
    a6xx_format srcFmt = sf.fmt6, dstFmt = colorFmt(df);
    // (a compressed source is in WZYX order whatever its format's swap: the CCU ignores the swap of a tiled layout)
    a3xx_color_swap srcSwap = src.compressed() ? WZYX : sf.swap, dstSwap = df.swap;
    bool dstInt = df.element == kElemInt, dstUint = df.element == kElemUint;
    uint32_t ifmt;
    switch (df.fmt6) {
    case FMT6_A8_UNORM: case FMT6_8_UNORM: case FMT6_8_8_UNORM: case FMT6_8_8_8_8_UNORM: case FMT6_5_6_5_UNORM: case FMT6_5_5_5_1_UNORM:
        ifmt = R2D_UNORM8;
        break;
    case FMT6_16_FLOAT: case FMT6_16_16_FLOAT: case FMT6_16_16_16_16_FLOAT: case FMT6_11_11_10_FLOAT: case FMT6_10_10_10_2_UNORM: ifmt = R2D_FLOAT16; break;
    case FMT6_32_FLOAT: case FMT6_32_32_FLOAT: case FMT6_32_32_32_32_FLOAT: ifmt = R2D_FLOAT32; break;
    case FMT6_32_UINT: case FMT6_32_32_32_32_UINT: ifmt = R2D_INT32; break;
    default: {
        const uint32_t bpp = df.bytesPerPixel;
        if (scaled || linear || src.samples() != 1 || sf.bytesPerPixel != bpp || df.blockW != 1 || sf.blockW != 1 ||
            (bpp != 1 && bpp != 2 && bpp != 4 && bpp != 8 && bpp != 16)) {
            return refuse(why, std::string("a copy of ") + df.name + ": the 2D engine's intermediate format for it is not worked out here, and the copy " +
                                   "is not one of the same size pixel for pixel that could move the bits as they are");
        }
        srcFmt = dstFmt = bpp == 1 ? FMT6_8_UNORM : bpp == 2 ? FMT6_8_8_UNORM : bpp == 4 ? FMT6_8_8_8_8_UNORM : bpp == 8 ? FMT6_32_32_UINT : FMT6_32_32_32_32_UINT;
        srcSwap = dstSwap = WZYX;
        dstInt = false;
        dstUint = bpp >= 8;
        ifmt = bpp >= 8 ? R2D_INT32 : R2D_UNORM8;
        break;
    }
    }
    // an sRGB format filtered in linear space reads and writes through the sRGB conversion (and the UNORM8_SRGB
    // intermediate, r2d_setup_common); a copy, scaled or not, otherwise moves the stored bytes as they are
    const bool srgb = linear && scaled && sf.srgb;
    if (srgb) ifmt = R2D_UNORM8_SRGB;
    tableStart(tableCpu);
    passStart(stream, DL.width, DL.height, table, o);
    const uint32_t blit = rb2dBlitCntlCopy(dstFmt, ifmt) | (o.rotate2d & A6XX_RB_2D_BLIT_CNTL_ROTATE__MASK);
    reg(stream, REG_A6XX_RB_2D_UNKNOWN_8C01, 0);
    reg(stream, REG_A6XX_RB_2D_BLIT_CNTL, blit);
    reg(stream, REG_A6XX_GRAS_2D_BLIT_CNTL, blit);
    reg(stream, REG_A6XX_SP_2D_DST_FORMAT, sp2dDstFormat(dstFmt, dstInt, dstUint, srgb));
    // the source rectangle then the destination one: six consecutive registers (BR inclusive in both)
    regs(stream, REG_A6XX_GRAS_2D_SRC_TL_X, {gras2dSrc(s.x), gras2dSrc(s.x + s.w - 1), gras2dSrc(s.y), gras2dSrc(s.y + s.h - 1), regXY(d.x, d.y),
                                            regXY(d.x + d.w - 1, d.y + d.h - 1)});
    const uint64_t from = src.levelAddress(srcLevel), to = dst.levelAddress(dstLevel);
    const a3xx_msaa_samples srcSamples = src.samples() == 4 ? MSAA_FOUR : src.samples() == 2 ? MSAA_TWO : MSAA_ONE;
    const uint32_t srcInfo = sp2dSrcInfo(srcFmt, srcSwap, srgb, linear && scaled) | A6XX_SP_PS_2D_SRC_INFO_SAMPLES(srcSamples) |
                             (srcSamples != MSAA_ONE && sf.element == kElemFloat ? A6XX_SP_PS_2D_SRC_INFO_SAMPLES_AVERAGE : 0u);
    if (src.compressed()) {
        // (redfin hmv2) from a UBWC layout (r2d_src over a UBWC view; fdl6_view_init's TPL1_A2D_SRC_TEXTURE_INFO): TILE6_3,
        // FLAGS (bit 12), and the flag buffer's address and pitch (tu_cs_image_flag_ref)
        const uint32_t tiled = (srcInfo & ~A6XX_SP_PS_2D_SRC_INFO_TILE_MODE__MASK) | (uint32_t(TILE6_3) << A6XX_SP_PS_2D_SRC_INFO_TILE_MODE__SHIFT) | 0x1000u;
        regs(stream, REG_A6XX_SP_PS_2D_SRC_INFO, {tiled, sp2dSrcSize(SL.width, SL.height), uint32_t(from), uint32_t(from >> 32), sp2dSrcPitch(uint32_t(SL.pitch))});
        regs(stream, REG_A6XX_SP_PS_2D_SRC_FLAGS, {uint32_t(src.flagAddress()), uint32_t(src.flagAddress() >> 32),
                                                   A6XX_RB_2D_DST_FLAGS_PITCH(src.flagPitch())});   // (TPL1_A2D_SRC_TEXTURE_FLAG_PITCH: bits 0-7, shr 6)
    } else {
        regs(stream, REG_A6XX_SP_PS_2D_SRC_INFO, {srcInfo, sp2dSrcSize(SL.width, SL.height), uint32_t(from),
                                                  uint32_t(from >> 32), sp2dSrcPitch(uint32_t(SL.pitch))});
        regs(stream, REG_A6XX_SP_PS_2D_SRC_FLAGS, {0, 0, 0});
    }
    if (dst.compressed()) {
        // into a UBWC layout (r2d_dst over a UBWC view, tu_clear_blit.cc; fdl6_view_init's RB_2D_DST_INFO): TILE6_3, WZYX
        // (the layout's order, the source's swap reordering a BGRA texture's bytes into it), FLAGS, and its flag buffer
        regs(stream, REG_A6XX_RB_2D_DST_INFO, {rb2dDstInfo(dstFmt, TILE6_3, WZYX, srgb) | A6XX_RB_2D_DST_INFO_FLAGS, uint32_t(to), uint32_t(to >> 32),
                                                A6XX_RB_2D_DST_PITCH(uint32_t(DL.pitch))});
        regs(stream, REG_A6XX_RB_2D_DST_FLAGS, {uint32_t(dst.flagAddress()), uint32_t(dst.flagAddress() >> 32), A6XX_RB_2D_DST_FLAGS_PITCH(dst.flagPitch())});
    } else {
        regs(stream, REG_A6XX_RB_2D_DST_INFO, {rb2dDstInfo(dstFmt, TILE6_LINEAR, dstSwap, srgb), uint32_t(to), uint32_t(to >> 32), A6XX_RB_2D_DST_PITCH(uint32_t(DL.pitch))});
        regs(stream, REG_A6XX_RB_2D_DST_FLAGS, {0, 0, 0});
    }
    command1(stream, CP_BLIT, cpBlit0(BLIT_OP_SCALE));
    // what a Clear's fill does after it, and then the pass's tail: the copy is in memory when the next thing reads it
    eventTimestamp(stream, PC_CCU_FLUSH_COLOR_TS, table + kTableClearFlushAt, kClearFlushValue, false);
    waitForWord(stream, table + kTableClearFlushAt, kClearFlushValue);
    event(stream, PC_CCU_INVALIDATE_COLOR);
    stream.waitForIdle();
    passTail(stream, table, o, false);
    return true;
}

void encodeBytes(pm4::Stream& stream, uint64_t from, uint64_t to, uint64_t length, uint64_t table, uint8_t* tableCpu, const Options& o) {
    constexpr uint32_t kRow = 0x4000;   // the widest row: GRAS_2D_*'s 14-bit x, and the size turnip keeps x + width under
    tableStart(tableCpu);
    passStart(stream, kRow, 1, table, o);
    const uint32_t blit = rb2dBlitCntlCopy(FMT6_8_UNORM, R2D_UNORM8);
    reg(stream, REG_A6XX_RB_2D_UNKNOWN_8C01, 0);
    reg(stream, REG_A6XX_RB_2D_BLIT_CNTL, blit);
    reg(stream, REG_A6XX_GRAS_2D_BLIT_CNTL, blit);
    reg(stream, REG_A6XX_SP_2D_DST_FORMAT, sp2dDstFormat(FMT6_8_UNORM, false, false, false));
    while (length != 0) {
        const uint32_t sx = uint32_t(from & 63), dx = uint32_t(to & 63);
        const uint32_t w = uint32_t(std::min<uint64_t>(length, kRow - std::max(sx, dx)));
        const uint64_t sbase = from & ~uint64_t(63), dbase = to & ~uint64_t(63);
        // one row each, its pitch the row rounded up to 64 bytes (a row of one is never stepped past, but the pitch
        // still says how wide a row is)
        const uint32_t spitch = (sx + w + 63) & ~63u, dpitch = (dx + w + 63) & ~63u;
        regs(stream, REG_A6XX_GRAS_2D_SRC_TL_X, {gras2dSrc(sx), gras2dSrc(sx + w - 1), gras2dSrc(0), gras2dSrc(0), regXY(dx, 0), regXY(dx + w - 1, 0)});
        regs(stream, REG_A6XX_SP_PS_2D_SRC_INFO, {sp2dSrcInfo(FMT6_8_UNORM, WZYX, false, false), sp2dSrcSize(sx + w, 1), uint32_t(sbase),
                                                  uint32_t(sbase >> 32), sp2dSrcPitch(spitch)});
        regs(stream, REG_A6XX_SP_PS_2D_SRC_FLAGS, {0, 0, 0});
        regs(stream, REG_A6XX_RB_2D_DST_INFO, {rb2dDstInfo(FMT6_8_UNORM, TILE6_LINEAR, WZYX, false), uint32_t(dbase), uint32_t(dbase >> 32), A6XX_RB_2D_DST_PITCH(dpitch)});
        regs(stream, REG_A6XX_RB_2D_DST_FLAGS, {0, 0, 0});
        command1(stream, CP_BLIT, cpBlit0(BLIT_OP_SCALE));
        from += w;
        to += w;
        length -= w;
    }
    eventTimestamp(stream, PC_CCU_FLUSH_COLOR_TS, table + kTableClearFlushAt, kClearFlushValue, false);
    waitForWord(stream, table + kTableClearFlushAt, kClearFlushValue);
    event(stream, PC_CCU_INVALIDATE_COLOR);
    stream.waitForIdle();
    passTail(stream, table, o, false);
}

void setNotice(void (*fn)(const char*)) {
    gNotice = fn;
    prof::sink().store(fn, std::memory_order_release);
}
void notice(const std::string& text) {
    if (gNotice != nullptr) gNotice(text.c_str()); else std::fprintf(stderr, "hakios-metal: %s\n", text.c_str());
}
// (redfin hmv6) a line for the plug-in's log (hang reports, reset recovery): the notice's sink, or stderr
void notify(const std::string& text) {
    if (gNotice != nullptr) gNotice(text.c_str()); else std::fprintf(stderr, "hakios-metal: %s\n", text.c_str());
}

}  // namespace render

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
// (redfin ws-hm-perf) switches, read once: HM_DUAL=upstream (a pass recorded both ways while its like had half the
// GMEM bar or more), HM_SCRATCH=0 (four new streams a draw)
// (ui90 ubwc-gmem) HM_GMEM_ATEND=1 (with HM_GMEM=N): every pass recorded both ways and put in GMEM or sysmem at its end by
// its own draws, never by its like's history (backboardd's full-screen composite of 34 draws shares its like with that
// target's passes of 4 and was judged by them: sysmem, 8.7 ms); the cost is each draw encoded twice
static bool gmemAtEnd() {
    static const bool v = [] { const char* e = getenv("HM_GMEM_ATEND"); return e != nullptr && atoi(e) != 0; }();
    return v;
}
static bool dualUpstream() {
    static const bool v = [] {
        const char* e = getenv("HM_DUAL");
        return e != nullptr && strcmp(e, "upstream") == 0;
    }();
    return v;
}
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
    if (e == nullptr || e[0] == 0 || strcmp(e, "0") == 0) return 0;
    if (strcmp(e, "all") == 0 || strcmp(e, "1") == 0) return kSkipAll;
    uint32_t m = 0;
    if (strstr(e, "prog") != nullptr) m |= kSkipProgram;
    if (strstr(e, "tex") != nullptr) m |= kSkipTextures;
    if (strstr(e, "table") != nullptr) m |= kSkipTable;
    const char* q = getenv("HM_SKIP_PROG");   // (ws-hm-int13b)
    if (q != nullptr && strcmp(q, "old") == 0) m |= kSkipProgImm;
    if (q != nullptr && strcmp(q, "noinv") == 0) m |= kSkipProgImm | kSkipProgInv;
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
    return e != nullptr && e[0] != 0 && atoi(e) != 0;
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
std::atomic<int> gPassHoistForce{-1}, gClearDceForce{-1};   // (GPU-33) HM_PASS_HOIST / HM_CLEAR_DCE test overrides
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
std::atomic<int> gEnvGmemCovered{kEnvUnread};   // (GPU-03) HM_GMEM_COVERED
std::atomic<int> gEnvPassHoist{kEnvUnread}, gEnvClearDce{kEnvUnread};   // (GPU-33) HM_PASS_HOIST / HM_CLEAR_DCE
bool envCacheOn() {
    static const bool on = [] {
        const char* e = getenv("HM_ENV_CACHE");
        return e == nullptr || e[0] == 0 || atoi(e) != 0;
    }();
    return on;
}
int parseDeadFill() {
    const char* e = getenv("HM_DEADFILL");
    return e == nullptr || e[0] == 0 ? 1 : atoi(e);
}
int parseCull() {
    const char* e = getenv("HM_CULL");
    const int v = e != nullptr && e[0] != 0 ? atoi(e) : 0;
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
int parseGmemCovered() { const char* e = getenv("HM_GMEM_COVERED"); return e != nullptr && atoi(e) != 0 ? 1 : 0; }
int parsePassHoist() {
    const char* e = getenv("HM_PASS_HOIST");
    const int v = e != nullptr && e[0] != 0 ? atoi(e) : 0;
    return v < 0 ? 0 : v;
}
int parseClearDce() {
    const char* e = getenv("HM_CLEAR_DCE");
    const int v = e != nullptr && e[0] != 0 ? atoi(e) : 1;   // (GPU-33) default ON (0 disables)
    return v <= 0 ? 0 : v;
}
}  // namespace
namespace render {
void reloadDrawEnvForTesting() {
    for (std::atomic<int>* s : {&gEnvDeadFill, &gEnvCull, &gEnvDd, &gEnvSkipCull, &gEnvGmemCovered, &gEnvPassHoist, &gEnvClearDce}) {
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
    return e != nullptr && e[0] != 0 ? atoi(e) : 0;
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
std::atomic<uint64_t> gCoveredPasses{0};   // (GPU-03) HM_GMEM_COVERED: passes drawn in tiles for their first draw's cover
uint64_t coveredPasses() { return gCoveredPasses.load(std::memory_order_relaxed); }
std::atomic<uint64_t> gSkipCullFixes{0};   // (ws-hm-int11) HLSQ_INVALIDATE_CMD writes zeroed by HM_SKIP_CULL=inv
int cullLevelEnv() { return cachedEnv(gEnvCull, parseCull); }
bool gmemCoveredOn() { return cachedEnv(gEnvGmemCovered, parseGmemCovered) != 0; }   // (GPU-03) HM_GMEM_COVERED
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

// (GPU-04) HM_FILL2D=1 (default 0, a prototype): CoreAnimation's plain colour fill drawn over a whole target as the
// first draw of a pass becomes that pass's Clear -- the 2D engine's solid fill, ~1 ms a 1125x2436 target, where the
// draw costs ~2.1 ms (hmbench W5: the fragment stage interpolates a float4 per pixel). When: an opaque cover of the
// whole target writing colour 0 alone (cullNote), a single-sample target without depth or stencil, a fragment stage
// that samples nothing, kills nothing and reads one varying (VAR0, four components), a vertex stage named
// fixed_vert_lph_spc that outputs VAR0 from the very register an attribute arrived in (passed through: the colour is
// the attribute's), and that attribute (Half4, Float4 or UChar4Normalized) the same at every vertex the draw names.
std::atomic<uint64_t> gFills2d{0};
bool fill2dOn() {
    static const bool on = [] { const char* e = getenv("HM_FILL2D"); return e != nullptr && atoi(e) != 0; }();
    return on;
}
static float halfToFloat(uint16_t h) {
    const uint32_t s = (h >> 15) & 1, e = (h >> 10) & 0x1f, m = h & 0x3ff;
    float v = e == 0 ? std::ldexp(float(m), -24) : e == 31 ? (m ? NAN : INFINITY) : std::ldexp(float(m | 0x400), int(e) - 25);
    return s ? -v : v;
}
bool fillAsClear(const Program& program, const RenderPass& pass, const Draw& d, const Bindings& vs, const Bindings& fs, double rgba[4],
                 const char** why) {
    auto no = [&](const char* w) { *why = w; return false; };

    if (pass.rotation != 0 || pass.color0 == nullptr || pass.depth != nullptr || pass.stencil != nullptr || pass.color0->samples() != 1) return no("pass");
    if (d.indirect != nullptr || d.instanceCount != 1) return no("indirect/instances");
    const Stage& F = program.fs;
    if (F.k.numTextureSlots != 0 || F.hasKill || F.fbRead) return no("fs samples/kills/fetches");
    uint32_t bary = 0;
    for (uint32_t i = 0; i < F.numInputs; i++) {
        const StageInput& in = F.inputs[i];
        if (in.sysval) continue;
        if (!in.bary || in.slot != 32 || in.compmask != 0xf) return no("fs input not VAR0 xyzw");
        bary++;
    }
    if (bary != 1) return no("fs varyings != 1");
    const Stage& V = program.vs;
    if (V.k.name == nullptr || strcmp(V.k.name, "fixed_vert_lph_spc") != 0) return no("vs not fixed_vert_lph_spc");
    uint8_t outReg = 0xff;
    for (uint32_t i = 0; i < V.numOutputs; i++) if (V.outputs[i].slot == 32) outReg = V.outputs[i].regid;
    if (outReg == 0xff) return no("vs writes no VAR0");
    int attr = -1;
    for (uint32_t i = 0; i < V.numInputs; i++) {
        const StageInput& in = V.inputs[i];
        if (!in.sysval && in.regid == outReg && in.compmask == 0xf && in.slot >= 15) attr = int(in.slot) - 15;   // VERT_ATTRIB_GENERIC0
    }
    if (attr < 0 || attr >= int(kMaxVertexAttributes)) return no("VAR0 not an attribute passed through");
    const PassCullNote cn = cullNote(program, pass, d, vs, fs, 0, false);
    if (!(cn.cover && cn.full && cn.writes == 1 && cn.over == 1)) return no("not an opaque whole-target cover of colour 0");
    const VertexAttribute& at = program.vertexDescriptor.attributes[attr];
    const uint32_t sz = at.format == VertexFormat::kHalf4 ? 8 : at.format == VertexFormat::kFloat4 ? 16 : at.format == VertexFormat::kUChar4Normalized ? 4 : 0;
    if (sz == 0 || at.bufferIndex >= vs.buffers.size() || vs.buffers[at.bufferIndex].buffer == nullptr) return no("attribute format");
    const Binding& b = vs.buffers[at.bufferIndex];
    const VertexLayout& L = program.vertexDescriptor.layouts[at.bufferIndex];
    if (L.step != VertexStep::kPerVertex || L.stride == 0) return no("attribute not per-vertex");
    uint8_t first[16];
    for (uint32_t v = 0; v < d.vertexCount; v++) {
        uint64_t id = d.vertexStart + v;
        if (d.indexBuffer != nullptr) {
            const uint64_t isz = d.indexType == 0 ? 2 : 4;
            bool c = false;
            const uint8_t* ip = render::cpuView(d.indexBuffer, d.indexOffset + v * isz, isz, &c);
            if (ip == nullptr) return no("index read");
            uint32_t x = 0;
            memcpy(&x, ip, isz);
            if (int64_t(x) + d.baseVertex < 0) return no("negative base vertex");
            id = uint64_t(int64_t(x) + d.baseVertex);
        }
        const uint64_t off = b.offset + id * L.stride + at.offset;
        if (off + sz > b.buffer->length()) return no("vertex past the buffer");
        bool c = false;
        const uint8_t* q = render::cpuView(b.buffer, off, sz, &c);
        if (q == nullptr) return no("vertex read");
        if (v == 0) memcpy(first, q, sz);
        else if (memcmp(first, q, sz) != 0) return no("colour differs across vertices");
    }
    for (int i = 0; i < 4; i++) {
        if (at.format == VertexFormat::kHalf4) { uint16_t h; memcpy(&h, first + 2 * i, 2); rgba[i] = halfToFloat(h); }
        else if (at.format == VertexFormat::kFloat4) { float f; memcpy(&f, first + 4 * i, 4); rgba[i] = f; }
        else rgba[i] = first[i] / 255.0;
        if (!std::isfinite(rgba[i])) return no("colour not finite");
        rgba[i] = std::min(1.0, std::max(0.0, rgba[i]));   // (a UNORM target clamps what the fragment stage writes)
    }
    return true;
}

// (GPU-03 Step 1) HM_PREFIX_DUMP=<path>: log per-draw hashes, geometry, blend, and textures of full-screen passes
// to a file (never truncated by klog). Zero cost when unset.
namespace {
const char* prefixDumpPath() {
    static const char* p = [] {
        const char* e = getenv("HM_PREFIX_DUMP");
        return (e != nullptr && e[0] != 0) ? e : nullptr;
    }();
    return p;
}
uint64_t fnv1a64(uint64_t h, const void* data, size_t n) {
    const auto* b = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < n; i++) {
        h ^= b[i];
        h *= 0x100000001b3ULL;
    }
    return h;
}
uint64_t hashBindingsBufs(const Bindings& bs, const Draw* dForIdx) {
    uint64_t h = 0xcbf29ce484222325ULL;
    for (size_t i = 0; i < bs.buffers.size(); i++) {
        const Binding& b = bs.buffers[i];
        if (b.buffer == nullptr) continue;
        const uint32_t slot = uint32_t(i);
        h = fnv1a64(h, &slot, sizeof slot);
        const uint64_t len = b.buffer->length() > b.offset ? b.buffer->length() - b.offset : 0;
        const uint64_t n = std::min<uint64_t>(len, 4096);
        h = fnv1a64(h, &n, sizeof n);
        if (n != 0 && b.buffer->contents() != nullptr) {
            bool cached = false;
            const uint8_t* p = render::cpuView(b.buffer, b.offset, n, &cached);
            if (p != nullptr) h = fnv1a64(h, p, size_t(n));
        } else {
            const uint64_t ga = b.buffer->gpuAddress() + b.offset;
            h = fnv1a64(h, &ga, sizeof ga);
        }
    }
    if (dForIdx != nullptr && dForIdx->indexBuffer != nullptr) {
        const uint64_t isz = dForIdx->indexType == 0 ? 2 : 4;
        const uint64_t need = uint64_t(dForIdx->vertexCount) * isz;
        const uint64_t avail = dForIdx->indexBuffer->length() > dForIdx->indexOffset ? dForIdx->indexBuffer->length() - dForIdx->indexOffset : 0;
        const uint64_t n = std::min<uint64_t>({need, avail, 4096});
        if (n != 0 && dForIdx->indexBuffer->contents() != nullptr) {
            bool cached = false;
            const uint8_t* p = render::cpuView(dForIdx->indexBuffer, dForIdx->indexOffset, n, &cached);
            if (p != nullptr) h = fnv1a64(h, p, size_t(n));
        }
    }
    return h;
}
void prefixDumpDraw(const Program& program, const RenderPass& pass, const Draw& d, const Bindings& vs, const Bindings& fs,
                    uint32_t drawIdx, bool newPass, bool gmem, bool dual, bool cullOk) {
    const char* path = prefixDumpPath();
    if (path == nullptr || pass.color0 == nullptr) return;
    const auto [W, H] = render::windowOf(pass);
    if (W < 1000 || H < 2000) return;
#ifdef __APPLE__
    const char* proc = getprogname();
    if (proc == nullptr || strcmp(proc, "backboardd") != 0) return;
#else
    const char* proc = "host";
#endif
    static std::mutex mu;
    static FILE* fp = nullptr;
    static uint32_t passSeq = 0;
    static bool passActive = false;
    std::lock_guard<std::mutex> g(mu);
    if (newPass) {
        passActive = (access("/var/local/hmetal/trace/prefix-go", F_OK) == 0);
        if (passActive) passSeq++;
    }
    if (!passActive || passSeq > 200 || drawIdx >= 50) return;
    if (fp == nullptr) {
        fp = fopen(path, "a");
        if (fp == nullptr) return;
    }
    if (newPass) {
        uint32_t moreN = 0;
        for (const ColorAttachment& a : pass.more) if (a.texture != nullptr) moreN++;
        fprintf(fp, "PASS %u pid=%d proc=%s %ux%u fmt=%s ubwc=%d load=%u store=%u depth=%d sten=%d more=%u tex=%llu surf=%u gmem=%d dual=%d cullOk=%d\n",
                passSeq, int(getpid()), proc, W, H, pass.color0->info().name, pass.color0->compressed() ? 1 : 0, unsigned(pass.load), unsigned(pass.store),
                pass.depth != nullptr ? 1 : 0, pass.stencil != nullptr ? 1 : 0, moreN,
                (unsigned long long)pass.color0->resourceId(), pass.color0->surface(), gmem ? 1 : 0, dual ? 1 : 0, cullOk ? 1 : 0);
    }
    double box[4] = {};
    bool rect = false;
    const char* why = nullptr;
    const bool geo = caGeometry(program, d, vs, box, &rect, &why);
    const PassCullNote cn = cullNote(program, pass, d, vs, fs, 0, false);
    const uint64_t vsh = hashBindingsBufs(vs, &d);
    const uint64_t fsh = hashBindingsBufs(fs, nullptr);
    fprintf(fp, "  D %2u prog=%s vs=%s fs=%s fsw=%u prim=%u v=%u+%u idx=%d cull=%u blend=%d:%u,%u,%u/%u,%u,%u mask=0x%x kill=%d fbr=%d "
                "vp=%.0f,%.0f,%.0f,%.0f sc=%u,%u,%u,%u geo=%d rect=%d box=%.1f,%.1f,%.1f,%.1f why=%s "
                "cn[v=%d cov=%d full=%d w=0x%x ov=0x%x r=%d,%d,%d,%d c=%d,%d,%d,%d] vsh=%016llx fsh=%016llx texs=",
            drawIdx, program.name ? program.name : "?", program.vs.k.name ? program.vs.k.name : "?",
            program.fs.k.name ? program.fs.k.name : "?", program.fs.k.numWords, unsigned(d.primitive),
            d.vertexStart, d.vertexCount, d.indexBuffer != nullptr ? 1 : 0, d.cullMode,
            program.blend.enabled ? 1 : 0, program.blend.srcRgb, program.blend.dstRgb, program.blend.rgbOp,
            program.blend.srcAlpha, program.blend.dstAlpha, program.blend.alphaOp, program.blend.writeMask,
            program.fs.hasKill ? 1 : 0, program.fs.fbRead ? 1 : 0,
            d.viewport.x, d.viewport.y, d.viewport.width, d.viewport.height,
            d.scissor.x, d.scissor.y, d.scissor.width, d.scissor.height,
            geo ? 1 : 0, rect ? 1 : 0, box[0], box[1], box[2], box[3], why ? why : "-",
            cn.victim ? 1 : 0, cn.cover ? 1 : 0, cn.full ? 1 : 0, cn.writes, cn.over,
            cn.r[0], cn.r[1], cn.r[2], cn.r[3], cn.c[0], cn.c[1], cn.c[2], cn.c[3],
            (unsigned long long)vsh, (unsigned long long)fsh);
    for (size_t i = 0; i < fs.textures.size(); i++) {
        const Texture* t = fs.textures[i];
        if (t == nullptr || ((fs.nullMask >> i) & 1)) continue;
        const uint64_t wg = t->buffer() != nullptr ? t->buffer()->writeGen() : 0;
        const uint32_t sw0 = (i < fs.samplers.size() && fs.samplers[i] != nullptr) ? fs.samplers[i]->words[0] : 0;
        fprintf(fp, "%zu:%llu(%ux%u/%s/s%u/u%d/g%llu/sm%x),", i, (unsigned long long)t->resourceId(),
                t->width(), t->height(), t->info().name, t->surface(), t->compressed() ? 1 : 0,
                (unsigned long long)wg, sw0);
    }
    // (GPU-04) an untextured draw: each described vertex attribute's bytes at each of its first 6 vertices (whether the
    // colour CoreAnimation interpolates is the same at every vertex: a 2D solid fill could stand in for the draw)
    bool untextured = true;
    for (size_t i = 0; i < fs.textures.size(); i++) {
        if (fs.textures[i] != nullptr && !((fs.nullMask >> i) & 1)) untextured = false;
    }
    if (!untextured && program.fs.k.numWords <= 32) {
        // (GPU-04) a small textured fragment stage (CA's image layers: samb with a bias from a constant): its words, and
        // the constant file's first 8 vec4 as the UBO ranges push them, to read the bias a draw runs with
        fprintf(fp, " fsw_hex=");
        for (uint32_t i = 0; i < program.fs.k.numWords && program.fs.k.words != nullptr; i++) fprintf(fp, "%08x", program.fs.k.words[i]);
        fprintf(fp, " consts=");
        for (uint32_t r = 0; r < program.fs.k.numUboRanges && r < kMaxUboRanges; r++) {
            const KernelUboRange& u = program.fs.k.uboRanges[r];
            if (u.block >= fs.buffers.size() || fs.buffers[u.block].buffer == nullptr) continue;
            const Binding& b = fs.buffers[u.block];
            for (uint32_t i = 0; i < u.sizeDwords && u.offsetVec4 * 4 + i < 32; i++) {
                const uint64_t off = b.offset + 4ull * (u.startDword + i);
                if (off + 4 > b.buffer->length()) break;
                bool c = false;
                const uint8_t* q = render::cpuView(b.buffer, off, 4, &c);
                if (q == nullptr) break;
                float f;
                memcpy(&f, q, 4);
                fprintf(fp, "c%u.%c=%g,", u.offsetVec4 + i / 4, "xyzw"[i % 4], f);
            }
        }
    }
    if (untextured && d.indirect == nullptr) {
        uint32_t ids[6];
        const uint32_t nv = std::min<uint32_t>(d.vertexCount, 6);
        bool idsOk = true;
        for (uint32_t v = 0; v < nv; v++) {
            if (d.indexBuffer != nullptr) {
                const uint64_t isz = d.indexType == 0 ? 2 : 4;
                bool c = false;
                const uint8_t* ip = render::cpuView(d.indexBuffer, d.indexOffset + v * isz, isz, &c);
                if (ip == nullptr) { idsOk = false; break; }
                uint32_t x = 0;
                memcpy(&x, ip, isz);
                ids[v] = x + d.baseVertex;
            } else {
                ids[v] = d.vertexStart + v;
            }
        }
        fprintf(fp, " attrs=");
        for (uint32_t a = 0; idsOk && a < kMaxVertexAttributes; a++) {
            const VertexAttribute& at = program.vertexDescriptor.attributes[a];
            if (at.format == VertexFormat::kInvalid || at.bufferIndex >= vs.buffers.size()) continue;
            const Binding& b = vs.buffers[at.bufferIndex];
            const VertexLayout& L = program.vertexDescriptor.layouts[at.bufferIndex];
            if (b.buffer == nullptr) continue;
            fprintf(fp, "a%u(f%u,b%u,o%u,s%u):", a, unsigned(at.format), at.bufferIndex, at.offset, L.stride);
            for (uint32_t v = 0; v < nv; v++) {
                const uint64_t off = b.offset + uint64_t(L.step == VertexStep::kPerVertex ? ids[v] : 0) * L.stride + at.offset;
                bool c = false;
                const uint8_t* q = off + 16 <= b.buffer->length() ? render::cpuView(b.buffer, off, 16, &c) : nullptr;
                if (q == nullptr) { fprintf(fp, "?|"); continue; }
                for (int k = 0; k < 16; k++) fprintf(fp, "%02x", q[k]);
                fprintf(fp, "|");
            }
            fprintf(fp, ";");
        }
    }
    fprintf(fp, "\n");
    if (drawIdx == 0 || drawIdx == 15 || drawIdx == 29) fflush(fp);
}
}  // namespace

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

bool CommandBuffer::draw(const Program& program, const RenderPass& passGiven, const Draw& d, const Bindings& vsGiven, const Bindings& fsGiven,
                         const render::Options& options) {
    const uint64_t pT0 = prof::on() ? prof::now() : 0;
    if (status_ > kEnqueued) {
        return fail("draw after commit");
    }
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
    auto addRange = [](std::vector<Range>& vec, uint64_t lo, uint64_t hi, bool depth = false) {
        for (Range& r : vec) {
            if (r.depth == depth && r.lo == lo && r.hi == hi) return;
        }
        vec.push_back(Range{lo, hi, depth});
    };
    auto rangesMeet = [](const std::vector<Range>& a, const std::vector<Range>& b) {
        for (const Range& x : a) {
            for (const Range& y : b) {
                if (x.lo < y.hi && y.lo < x.hi) return true;
            }
        }
        return false;
    };
    auto drawReadConflict = [&](const std::vector<Range>& writes) {
        uint64_t lo, hi;
        auto hit = [&](uint64_t a, uint64_t b) {
            for (const Range& r : writes) {
                if (a < r.hi && r.lo < b) return true;
            }
            return false;
        };
        for (const Bindings* b : {vsb, fsb}) {
            for (const Texture* t : b->textures) {
                if (memoryOf(t, &lo, &hi) && hit(lo, hi)) return true;
            }
            for (const Binding& x : b->buffers) {
                if (memoryOf(x.buffer, &lo, &hi) && hit(lo, hi)) return true;
            }
        }
        if (memoryOf(d.indexBuffer, &lo, &hi) && hit(lo, hi)) return true;
        if (memoryOf(d.indirect, &lo, &hi) && hit(lo, hi)) return true;
        return false;
    };
    auto passArea = [](const RenderPass& rp) -> uint64_t {
        const auto [w, h] = render::windowOf(rp);
        return uint64_t(w) * uint64_t(h);
    };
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
    // (GPU-33) HM_PASS_HOIST: if an offscreen pass P_off is open over a suspended sysmem pass P_main, rotate P_off ahead
    // of P_main only when the next pass either resumes P_main (fusing the split) or chains another independent offscreen pass;
    // otherwise close P_main in place without a wasted rotation.
    if (suspended_ != nullptr) {
        if (!canJoinPass(open_.get())) {
            bool worthHoist = canJoinPass(suspended_.get());
            if (!worthHoist && !sideEffects(program, d) && suspended_->pass.color0 != pass.color0 &&
                passArea(pass) < passArea(suspended_->pass)) {
                std::vector<Range> nextWrites;
                uint64_t lo, hi;
                if (memoryOf(pass.color0, &lo, &hi)) addRange(nextWrites, lo, hi, false);
                for (const ColorAttachment& a : pass.more) {
                    if (memoryOf(a.texture, &lo, &hi)) addRange(nextWrites, lo, hi, false);
                }
                if (memoryOf(pass.depth, &lo, &hi)) addRange(nextWrites, lo, hi, true);
                if (memoryOf(pass.stencil, &lo, &hi)) addRange(nextWrites, lo, hi, true);
                if (!nextWrites.empty() && !rangesMeet(nextWrites, suspended_->writeRanges) &&
                    !rangesMeet(nextWrites, suspended_->readRanges) && !drawReadConflict(suspended_->writeRanges)) {
                    worthHoist = true;
                }
            }
            if (worthHoist) completeHoist();
            else abortHoist(false);
        } else {
            const bool fx = sideEffects(program, d);
            if (fx || drawReadConflict(suspended_->writeRanges)) {
                abortHoist(true);
            }
        }
    }
    const bool merge = passMerge() && open_ != nullptr && !open_->gmem && !open_->dual;
    bool joins = canJoinPass(open_.get());
    // (GPU-04) HM_FILL2D: a pass that would open with CoreAnimation's whole-target plain fill opens with a Clear instead
    if (!joins && fill2dOn() && !gmemCoveredOn()) {   // (a Clear pass is right whatever the next part picks: GMEM loads what it filled)
        double rgba[4];
        const char* why = nullptr;
        const bool ok = fillAsClear(program, pass, d, *vsb, *fsb, rgba, &why);
        {   // (prototype) the first conversions and refusals said, for the phone check
            static std::atomic<int> said{0};
            const auto [W, H] = render::windowOf(pass);
            if (W >= 1000 && H >= 2000 && said.fetch_add(1, std::memory_order_relaxed) < 60) {
                char line[200];
                snprintf(line, sizeof line, "fill2d: %ux%u %s %s rgba %.4f %.4f %.4f %.4f", W, H, program.name ? program.name : "?",
                         ok ? "-> clear" : why, ok ? rgba[0] : 0.0, ok ? rgba[1] : 0.0, ok ? rgba[2] : 0.0, ok ? rgba[3] : 0.0);
                render::notify(line);
            }
        }
        if (ok) {
            RenderPass cleared = pass;
            cleared.load = LoadAction::kClear;
            for (int i = 0; i < 4; i++) cleared.clearColor[i] = rgba[i];
            for (ColorAttachment& m : cleared.more) m.texture = nullptr;
            gFills2d.fetch_add(1, std::memory_order_relaxed);
            return clear(cleared, options);
        }
    }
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
    // (GPU-03) HM_GMEM_COVERED: GMEM for covered passes even with HM_GMEM=0 (every draw of such a pass judged as usual)
    const bool gmemAllowed = gmem_ || (gmemCoveredOn() && (!joins || (open_ != nullptr && open_->coverLoad != 0)));
    const bool tileable = options.gmem && gmemAllowed && render::gmemDrawOk(program, pass, d, *vsb, *fsb, &gmemWhy);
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
        // (GPU-33) HM_PASS_HOIST: suspend an ended sysmem pass P_main when an independent offscreen pass P_off opens
        bool suspendedNow = false;
        if (suspended_ == nullptr && open_ != nullptr && passHoistMode() >= 1 && passFlushLazy() && open_->hoistable &&
            !open_->gmem && !open_->dual && open_->encoderEnded && !open_->hasSideEffects && !sideEffects(program, d) &&
            open_->pass.color0 != pass.color0 && passArea(pass) < passArea(open_->pass)) {
            std::string chkWhy;
            if (render::checkTarget(pass, &chkWhy)) {
                std::vector<Range> offWrites;
                uint64_t lo, hi;
                if (memoryOf(pass.color0, &lo, &hi)) addRange(offWrites, lo, hi, false);
                for (const ColorAttachment& a : pass.more) {
                    if (memoryOf(a.texture, &lo, &hi)) addRange(offWrites, lo, hi, false);
                }
                if (memoryOf(pass.depth, &lo, &hi)) addRange(offWrites, lo, hi, true);
                if (memoryOf(pass.stencil, &lo, &hi)) addRange(offWrites, lo, hi, true);
                if (!offWrites.empty() && !rangesMeet(offWrites, open_->writeRanges) &&
                    !rangesMeet(offWrites, open_->readRanges) && !drawReadConflict(open_->writeRanges)) {
                    open_->df.armed = false;
                    open_->regs.unmark();
                    offStart_ = (perfCur_ < perfEncs_.size() && perfBeginEnc_ == perfCur_ &&
                                 perfBeginStreamAt_ >= open_->insertAt && perfBeginStreamAt_ <= stream_.size())
                                    ? perfBeginStreamAt_
                                    : stream_.size();
                    open_->suspendedEnd = offStart_;
                    open_->tracePass = tracePass_;
                    open_->ubwcClass = lastPassUbwc_;
                    open_->postDirty = std::move(dirty_);
                    open_->postFlushed = std::move(flushed_);
                    dirty_ = open_->preDirty;
                    flushed_ = open_->preFlushed;
                    carryOk_ = false;
                    suspended_ = std::move(open_);
                    suspendedNow = true;
                }
            }
        }
        if (!suspendedNow) {
            // (redfin hmv4) why a pass on the same target as the last did not go on (CommandBuffer::passSplits)
            const Texture* before = open_ != nullptr ? open_->pass.color0 : lastClosed_;
            if (pass.color0 != nullptr && before == pass.color0) {
                const int why = open_ == nullptr ? 3 : pass.load == LoadAction::kClear ? 0 : (open_->gmem && (!tileable || missed || lean)) ? 2 : 1;
                gPassSplits[why].fetch_add(1, std::memory_order_relaxed);
            }
            closePass(true);   // (ws-hm-perf2) another draw pass follows: HM_PASS_FLUSH=lazy may leave the tail out
        }
    }
    render::GmemPlan plan;
    bool gmem = false, dual = false;
    uint64_t tuneKey = 0, kind = 0, memlessKey = 0;
    uint32_t ordinal = 0;
    uint8_t coverLoad = 0;   // (GPU-03) HM_GMEM_COVERED
    if (!joins && suspended_ == nullptr && tileable && gmemCoveredOn() && pass.depth == nullptr && pass.stencil == nullptr) {
        const PassCullNote cn = cullNote(program, pass, d, *vsb, *fsb, 0, false);
        if (cn.cover && cn.full && cn.writes != 0 && (cn.writes & ~cn.over) == 0) coverLoad = cn.over;
    }
    if (joins) {
        gmem = open_->gmem;
        dual = open_->dual;
        plan = open_->plan;
    } else if (suspended_ != nullptr) {
        // (GPU-33) hoisted candidate P_off stays in sysmem so it leaves no GMEM/CCU mode switch before P_main
        gmem = false;
        dual = false;
        gmemWhy_ = "hoisted offscreen candidate (sysmem)";
    } else if (coverLoad != 0) {
        // (GPU-03) HM_GMEM_COVERED: in tiles, every tile's load of COVER_LOAD skipped (the first draw writes every pixel)
        gmem = render::gmemPlan(pass, &plan, &gmemWhy_);
        if (!gmem) coverLoad = 0;
        else gCoveredPasses.fetch_add(1, std::memory_order_relaxed);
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
        const bool memlessLift = memless != 0 && (render::memlessMode() >= 2 || (memless & ~plan.skip) != 0);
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
            if (gmemAtEnd()) {
                dual = true;
            } else if (peak != 0 && peak < gmemMinDraws_ / 2) {
                gmem = false;
                gmemWhy_ = "its like weighed " + std::to_string(peak) + " at most lately (draws, fetching ones weighted)";
            } else if (!dualUpstream() && queue_.stableDraws(kind, ordinal, &steady)) {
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
            const bool fbReadSmall = render::gmemFbreadOn() && program.fs.fbRead != 0 &&
                                     pass.color0 != nullptr && !pass.color0->compressed() && plan.tiles() <= 8;
            if (gmemAuto_ && last <= 5 && !fbReadSmall && !intFbSmall) {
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
    const bool wasCarried = !joins && !gmem && !dual && passStatic() && carryOk_ && stream_.size() == carryEnd_;
    const bool mainHoistable = !joins && suspended_ == nullptr && !gmem && !dual && passHoistMode() >= 1 && passFlushLazy() &&
                               !profileDraws_ && traceDrawMode_ < 2 && !sideEffects(program, d) && pass.color0 != nullptr;
    const bool carried = wasCarried && !mainHoistable;
    const bool hoistInvalCheck = carried || joins || (!joins && suspended_ != nullptr) || (mainHoistable && wasCarried);
    Piece passTable;
    bool passTableReady = false;
    const size_t beforePreMain = stream_.size();
    size_t mainInsertAt = 0;
    std::vector<Range> mainPreDirty, mainPreFlushed;
    bool mainPreBarrierFullColor = false;
    auto rollbackNewPass = [&]() {
        stream_.truncate(beforePreMain);
        if (!joins && suspended_ != nullptr) {
            open_ = std::move(suspended_);
            dirty_ = std::move(open_->postDirty);
            flushed_ = std::move(open_->postFlushed);
            tracePass_ = open_->tracePass;
            lastPassUbwc_ = open_->ubwcClass;
        }
    };
    if (mainHoistable) {
        if (!piece(render::kTableBytes, &passTable, &why)) {
            return fail(std::string("no memory for the pass's table: ") + why);
        }
        passTableReady = true;
        render::tableStart(passTable.contents());
        if (!wasCarried && (options.batchStart || options.ccuCntl)) {
            render::Options preOpts = options;
            preOpts.lrzOff = preOpts.passBegin = preOpts.marker = false;
            const auto [w0, h0] = render::windowOf(pass);
            render::passStart(stream_, w0 != 0 ? w0 : 1, h0 != 0 ? h0 : 1, passTable.gpuAddress(), preOpts);
            if (options.batchStart) flushed_.clear();
            mainInsertAt = stream_.size();
        } else {
            mainInsertAt = (perfCur_ < perfEncs_.size() && perfBeginEnc_ == perfCur_ && perfBeginStreamAt_ <= stream_.size())
                               ? perfBeginStreamAt_
                               : stream_.size();
        }
        mainPreDirty = dirty_;
        mainPreFlushed = flushed_;
    }
    if (!dirty_.empty() || (!flushed_.empty() && hoistInvalCheck)) {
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
            mainPreBarrierFullColor = true;
        } else if (inval && hoistInvalCheck) {
            if (!barrier(false)) return false;
        }
    }
    // (redfin ws-hm-perf) the command buffer's scratch streams, emptied, not four new vectors a draw: each grew from
    // nothing by doubling, a dozen allocations and copies a draw (HM_SCRATCH=0: new ones)
    pm4::Stream localStreams[4];
    pm4::Stream* streams = scratchOn() ? scratch_ : localStreams;
    for (int i = 0; i < 4; i++) streams[i].clear();
    pm4::Stream &head = streams[0], &body = streams[1], &headSys = streams[2], &bodySys = streams[3];
    if (!joins) {
        if (!passTableReady && !piece(render::kTableBytes, &passTable, &why)) {
            rollbackNewPass();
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
        if (carried || mainHoistable || suspended_ != nullptr) headOptions.batchStart = headOptions.ccuCntl = false;
        if (!carried && !mainHoistable && suspended_ == nullptr && options.batchStart) flushed_.clear();   // (the batch start's CACHE_INVALIDATE)
        if (!render::encodeBegin(head, pass, passTable.gpuAddress(), passTable.contents(), &why, headOptions, gmemClears_) ||
            (dual && !render::encodeBegin(headSys, pass, passTable.gpuAddress(), passTable.contents(), &why, options))) {
            gmemClears_ = 0;
            rollbackNewPass();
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
    bool encoded = false;
    {
        prof::Scope tEncode(prof::kDeferEncode);
        encoded = render::encodeInPass(direct ? stream_ : body, program, pass, d, *vsb, *fsb, vsProgram, fsProgram, compact ? 0 : table.gpuAddress(),
                                       compact ? nullptr : table.contents(), &why, encodeOptions, gmem ? &plan : nullptr,
                                       joins && (open_->lastFetched || render::fetchOrderMode() == 2), cache, compact ? &taker : nullptr, groups,
                                       skipFbBarrier);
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
        if (!joins) rollbackNewPass();
        return refuseWork(why);
    }
    if (dual) {
        // the same draw for sysmem: its table the same words but for a fetch's descriptor, which reads memory there
        Piece sysTable = table;
        if (program.fs.fbRead && !piece(render::kTableBytes, &sysTable, &why)) {
            gmemClears_ = 0;
            if (!joins) rollbackNewPass();
            return fail(std::string("no memory for the draw's table: ") + why);
        }
        render::Options sysOptions = encodeOptions;
        sysOptions.visCullUse = options.visCullUse;
        if (!render::encodeInPass(bodySys, program, pass, d, *vsb, *fsb, vsProgram, fsProgram, sysTable.gpuAddress(), sysTable.contents(), &why,
                                  sysOptions, nullptr, joins && (open_->lastFetched || render::fetchOrderMode() == 2))) {
            gmemClears_ = 0;
            if (!joins) rollbackNewPass();
            return refuseWork(why);
        }
    }
    if (joins && open_->hoistedOver) {
        counts_.passesFused++;
        gHoistDce[1].fetch_add(1, std::memory_order_relaxed);
        open_->hoistedOver = false;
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
        } else if ((mainHoistable && wasCarried) || suspended_ != nullptr) {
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
        open_->coverLoad = gmem ? coverLoad : 0;   // (GPU-03) HM_GMEM_COVERED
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
        if (mainHoistable) {
            open_->hoistable = true;
            open_->insertAt = mainInsertAt;
            open_->preDirty = std::move(mainPreDirty);
            open_->preFlushed = std::move(mainPreFlushed);
            open_->hadFullColorBarrier = mainPreBarrierFullColor;
            uint64_t lo, hi;
            if (memoryOf(pass.color0, &lo, &hi)) addRange(open_->writeRanges, lo, hi, false);
            for (const ColorAttachment& a : pass.more) {
                if (memoryOf(a.texture, &lo, &hi)) addRange(open_->writeRanges, lo, hi, false);
            }
            if (memoryOf(pass.depth, &lo, &hi)) addRange(open_->writeRanges, lo, hi, true);
            if (memoryOf(pass.stencil, &lo, &hi)) addRange(open_->writeRanges, lo, hi, true);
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
            open_->ubwcClass = lastPassUbwc_;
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
    if (__builtin_expect(prefixDumpPath() != nullptr, 0)) {
        prefixDumpDraw(program, pass, d, *vsb, *fsb, open_->draws - 1, !joins, open_->gmem, open_->dual, open_->cullOk);
    }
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
    if (open_->hoistable) {
        if (sideEffects(program, d)) open_->hasSideEffects = true;
        uint64_t lo, hi;
        for (const Bindings* b : {vsb, fsb}) {
            for (const Texture* t : b->textures) {
                if (memoryOf(t, &lo, &hi)) addRange(open_->readRanges, lo, hi, false);
            }
            for (const Binding& x : b->buffers) {
                if (memoryOf(x.buffer, &lo, &hi)) addRange(open_->readRanges, lo, hi, false);
            }
        }
        if (memoryOf(d.indexBuffer, &lo, &hi)) addRange(open_->readRanges, lo, hi, false);
        if (memoryOf(d.indirect, &lo, &hi)) addRange(open_->readRanges, lo, hi, false);
    }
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
// (ui90 xr-row) HM_XR_ROW (default 1): xr_decode/xr_encode dispatched in 64 x 1 groups, a wave reading one contiguous run
// of a row (8 x 8 groups: 8 pixels -- 64 bytes of the companion -- from each of 8 rows); 0: the 8 x 8 groups as before
bool xrRowGroups() {
    static const bool on = [] { const char* e = getenv("HM_XR_ROW"); return e == nullptr || strcmp(e, "0") != 0; }();
    return on;
}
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
        const bool rows = xrRowGroups();
        const uint32_t local[3] = {rows ? 64u : 8u, rows ? 1u : 8u, 1};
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
            const bool rows = xrRowGroups();
            const uint32_t local[3] = {rows ? 64u : 8u, rows ? 1u : 8u, 1};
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
int CommandBuffer::passHoistMode() {
    const int f = gPassHoistForce.load(std::memory_order_relaxed);
    return f < 0 ? cachedEnv(gEnvPassHoist, parsePassHoist) : f;
}
int CommandBuffer::clearDceMode() {
    const int f = gClearDceForce.load(std::memory_order_relaxed);
    return f < 0 ? cachedEnv(gEnvClearDce, parseClearDce) : f;
}
void CommandBuffer::setPassHoistForTesting(int mode) { gPassHoistForce.store(mode, std::memory_order_relaxed); }
void CommandBuffer::setClearDceForTesting(int mode) { gClearDceForce.store(mode, std::memory_order_relaxed); }

// (ws-hm-perf2) what a tail just flushed: the memory dirty_ named and the pass's attachments, in memory now, the texture
// caches perhaps still holding what they read of it before (a CACHE_INVALIDATE drops that: the batch start's, a barrier's)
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
        if (open_ != nullptr && open_->hoistable && suspended_ == nullptr) open_->hadFullColorBarrier = true;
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

void CommandBuffer::completeHoist() {
    if (suspended_ == nullptr) return;
    if (open_ == nullptr) {
        open_ = std::move(suspended_);
        dirty_ = std::move(open_->postDirty);
        flushed_ = std::move(open_->postFlushed);
        tracePass_ = open_->tracePass;
        lastPassUbwc_ = open_->ubwcClass;
        return;
    }
    std::unique_ptr<OpenPass> mainPass = std::move(suspended_);
    closePass(true);
    const size_t offEnd = (perfCur_ < perfEncs_.size() && perfBeginEnc_ == perfCur_ &&
                           perfBeginStreamAt_ > offStart_ && perfBeginStreamAt_ <= stream_.size())
                              ? perfBeginStreamAt_
                              : stream_.size();
    const size_t ins = mainPass->insertAt;
    if (ins < offStart_ && offStart_ < offEnd) {
        const size_t delta = offEnd - offStart_;
        const size_t mainLen = offStart_ - ins;
        stream_.rotate(ins, offStart_, offEnd);
        mainPass->insertAt += delta;
        for (PassCullNote& cn : mainPass->cull) {
            cn.start += delta;
            for (uint32_t k = 0; k < cn.nAt; k++) cn.at[k] += uint32_t(delta);
            if (cn.hasInv) cn.inv += uint32_t(delta);
            if (cn.hasSc) {
                cn.scTl += uint32_t(delta);
                cn.scBr += uint32_t(delta);
            }
        }
        for (OpenPass::ClearSpan& sp : mainPass->memlessClears) {
            if (sp.end > sp.start) {
                sp.start += uint32_t(delta);
                sp.end += uint32_t(delta);
            }
        }
        if (mainPass->df.armed) {
            mainPass->df.start += delta;
            mainPass->df.end += delta;
        }
        for (Mark& m : marks_) {
            if (m.word >= ins && m.word < offStart_) m.word += uint32_t(delta);
            else if (m.word >= offStart_ && m.word < offEnd) m.word -= uint32_t(mainLen);
        }
        counts_.passesHoisted++;
        gHoistDce[0].fetch_add(1, std::memory_order_relaxed);
        mainPass->hoistedOver = true;
        if (cullDdOn()) {
            const auto [wM, hM] = render::windowOf(mainPass->pass);
            cullDd("dd: hoist: rotated offscreen pass (" + std::to_string(delta) + " words) ahead of " +
                   std::to_string(wM) + "x" + std::to_string(hM));
        }
    }
    for (const Range& r : dirty_) {
        if (r.depth || !mainPass->hadFullColorBarrier) mainPass->postDirty.push_back(r);
    }
    for (const Range& r : flushed_) {
        if (!mainPass->hadFullColorBarrier) mainPass->postFlushed.push_back(r);
    }
    mainPass->preDirty = std::move(dirty_);
    mainPass->preFlushed = std::move(flushed_);
    open_ = std::move(mainPass);
    dirty_ = std::move(open_->postDirty);
    flushed_ = std::move(open_->postFlushed);
    tracePass_ = open_->tracePass;
    lastPassUbwc_ = open_->ubwcClass;
    carryOk_ = false;
}

void CommandBuffer::abortHoist(bool countAbort) {
    if (suspended_ == nullptr) return;
    std::unique_ptr<OpenPass> offPass = std::move(open_);
    std::vector<Range> offDirty = std::move(dirty_);
    std::vector<Range> offFlushed = std::move(flushed_);
    open_ = std::move(suspended_);
    cullResolve();
    const uint32_t weight = gmemWeight(open_->draws, open_->fetches);
    if (open_->kind != 0) {
        queue_.noteDraws(open_->kind, open_->ordinal, weight);
    }
    if (open_->memlessKey != 0) {
        queue_.noteMemlessTouched(open_->memlessKey, (open_->written | open_->read) & render::memlessAttachments(open_->pass));
    }
    dirty_ = std::move(open_->postDirty);
    flushed_ = std::move(open_->postFlushed);
    for (const Range& r : offDirty) dirty_.push_back(r);
    for (const Range& r : offFlushed) flushed_.push_back(r);
    uint64_t lo, hi;
    if (memoryOf(open_->pass.color0, &lo, &hi)) dirty_.push_back(Range{lo, hi, false});
    for (const ColorAttachment& a : open_->pass.more) {
        if (memoryOf(a.texture, &lo, &hi)) dirty_.push_back(Range{lo, hi, false});
    }
    for (const Texture* t : {open_->pass.depth, open_->pass.stencil}) {
        if (memoryOf(t, &lo, &hi)) dirty_.push_back(Range{lo, hi, true});
    }
    dirtyOptions_ = open_->options;
    counts_.tailsSkipped++;
    perfClose();
    retirePass();
    open_ = std::move(offPass);
    tracePass_ = (profile_ || tuning_) && !profiled_.empty() ? uint32_t(profiled_.size() - 1) : 0xffffffffu;
    carryOk_ = false;
    if (countAbort) gHoistDce[2].fetch_add(1, std::memory_order_relaxed);
}

void CommandBuffer::closePass(bool lazy) {
    if (!lazy && suspended_ != nullptr) abortHoist(false);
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
            // (GPU-03) HM_GMEM_COVERED: an attachment the first draw overwrote whole is not loaded
            const LoadAction la = ((open_->coverLoad >> i) & 1) ? LoadAction::kDontCare
                                  : i == 0 ? open_->pass.load : open_->pass.more[i - 1].load;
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
                           open_->clears, open_->clearWords, vsc);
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
        p->coverLoad = 0;
        p->plan = render::GmemPlan{};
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
        p->ubwcClass = -1;
        p->hoistable = p->hasSideEffects = p->hadFullColorBarrier = p->hoistedOver = false;
        p->insertAt = p->suspendedEnd = 0;
        p->preDirty.clear();
        p->preFlushed.clear();
        p->postDirty.clear();
        p->postFlushed.clear();
        p->readRanges.clear();
        p->writeRanges.clear();
        sparePass_ = std::move(p);
    } else {
        open_.reset();
    }
}

bool CommandBuffer::clear(const RenderPass& passGiven, const render::Options& options) {
    if (status_ > kEnqueued) {
        return fail("clear after commit");
    }
    closePass();
    std::string why;
    RenderPass xrPass;
    const RenderPass* passIn = &passGiven;
    if (!xrRedirect(passGiven, &xrPass, &passIn, &why)) return refuseWork(why);
    const RenderPass& pass = *passIn;
    if (ubwcRules().log && pass.load == LoadAction::kClear && pass.color0 != nullptr && pass.color0->compressed()) pass.color0->ubwcFirstUse();   // (ws-hm-ubwc2)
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
