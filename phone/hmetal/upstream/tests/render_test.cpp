// The render path against the fake GPU: render::encode's refusals, each on its sentence with nothing reaching the GPU;
// the words it writes for the first draw's case (a 64x64 RGBA8Unorm target, tri_flat and tri_color), each held to the
// literal worked out by hand in a6xx-draw.md and tests/a6xx_test.cpp; the Options switches, each shown to remove or
// change exactly its registers; then draws that complete on the fake, whose checks are read back through lastDraw, and
// for every one of the fake's checks a mutation twin it refuses, by its sentence (compute_test's Encoded/Raw shape).
// The fake rasterizes nothing: coverage, the edge rule, the y orientation and the bytes are the phone's
// (hakios-metal-probe stage 9).
//
// SPDX-License-Identifier: MIT
#include <algorithm>
#include <cstdlib>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <tuple>
#include <functional>
#include <map>
#include <thread>
#include <vector>

#include "hakios-metal/a6xx.hpp"
#include "hakios-metal/command.hpp"
#include "hakios-metal/compiler.hpp"
#include "hakios-metal/fake_gpu.hpp"
#include "hakios-metal/render.hpp"
#include "hakios-metal/texture.hpp"
#include "hakios-metal/hakios_metal.h"   // (ws-hm-ubwc2) hakios_metal_ubwc_rt_ok
#include "fixtures/xr_encode_bc.hpp"   // (redfin hm-int5)
#include "fixtures/end_only.hpp"
#include "fixtures/tri_attr_vs_air.hpp"
#include "fixtures/tri_cflat_fs_air.hpp"
#include "fixtures/tri_tex_fs_air.hpp"
#include "fixtures/tri_lut_fs_bc.hpp"
#include "fixtures/p010_rb_vs_bc.hpp"
#include "fixtures/tri_color_vs_bc.hpp"
#include "fixtures/xr_rb_fs_bc.hpp"
#include "fixtures/tri_null_fs_air.hpp"
#include "fixtures/tri_mrt_fs_air.hpp"
#include "fixtures/tri_fb_fs_air.hpp"
#include "fixtures/tri_mrt1_fs_air.hpp"
#include "fixtures/tri_upos_vs_air.hpp"
#include "fixtures/tri_dpos_vs_air.hpp"
#include "fixtures/tri_color_fs_air.hpp"
#include "fixtures/tri_color_vs_air.hpp"
#include "fixtures/tri_vtex_vs_air.hpp"
#include "fixtures/tri_shadow_fs_air.hpp"
#include "fixtures/tri_arr_vs_air.hpp"
#include "fixtures/tri_flat_fs_air.hpp"
#include "fixtures/tri_flat_vs_air.hpp"
#include "test.hpp"
#include "transport_hook.hpp"

using namespace hakios::metal;
namespace kernels = hakios::metal::kernels;

namespace {
struct Rig {
    Rig() {
        auto f = std::make_unique<FakeGpu>();
        fake = f.get();
        gpu = std::make_unique<Gpu>(HMETAL_TRANSPORT_OF(f));
        std::string why;
        queue = CommandQueue::make(*gpu, &why);
    }
    FakeGpu* fake;
    std::unique_ptr<Gpu> gpu;
    std::shared_ptr<CommandQueue> queue;
};

std::shared_ptr<Texture> target(Rig& r, uint32_t w = 64, uint32_t h = 64, uint32_t usage = kTextureUsageRenderTarget | kTextureUsageRead,
                                PixelFormat format = PixelFormat::kRGBA8Unorm) {
    TextureDesc d;
    d.format = format;
    d.width = w;
    d.height = h;
    d.usage = usage;
    std::string why;
    auto t = Texture::make(*r.gpu, d, &why);
    CHECK(t != nullptr);
    return t;
}

constexpr uint32_t regid(uint32_t n, uint32_t c) { return n * 4 + c; }
constexpr uint8_t kSlotPos = 0, kSlotVar0 = 32, kSlotVertexId = 9, kSlotBaryPerspPixel = 56, kFragData0 = 4;

// A stage with no register read: every regid field kRegidNone, nothing else set. A zero-initialized Stage would name
// r0.x everywhere (regid 0 is a real register), which is why the fixture writer and this helper spell 0xfc out.
Stage emptyStage(uint8_t kind, const Kernel& k) {
    Stage s{};
    s.k = k;
    s.kind = kind;
    s.vertexIdRegid = s.instanceIdRegid = s.positionRegid = s.pointSizeRegid = a6xx::kRegidNone;
    s.fragCoordRegid = s.faceRegid = s.sampleIdRegid = s.sampleMaskInRegid = a6xx::kRegidNone;
    for (uint32_t& ij : s.ijRegid) ij = a6xx::kRegidNone;
    for (uint32_t& c : s.colorRegid) c = a6xx::kRegidNone;
    s.depthRegid = s.sampleMaskRegid = s.stencilRefRegid = a6xx::kRegidNone;
    return s;
}

// The first draw's pair, built by hand from the ir3 listings in air-vs-fs.md (the shape, not the fixtures' words: the
// program is end_only's 32 dwords, which the fake does not run): a VS reading [[vertex_id]] in r0.x and writing its
// position in r0.y (constlen 8, ir3's floor for a VS), an FS writing [[color(0)]] from r0.x with no varying (constlen 0,
// an unused perspective-pixel barycentric entry at r63.x as ir3 leaves it).
Stage handVs() {
    Kernel k = kernels::end_only;
    k.name = "hand_vs";
    k.constlen = 8;
    k.maxReg = 1;
    k.pvtmemPerWave = false;
    k.localSize[0] = k.localSize[1] = k.localSize[2] = 0;
    Stage s = emptyStage(kStageVertex, k);
    s.inputs[0] = StageInput{kSlotVertexId, uint8_t(regid(0, 0)), 0x1, 0, 1, 0, 0, 0};
    s.numInputs = 1;
    s.outputs[0] = StageOutput{kSlotPos, uint8_t(regid(0, 1)), 0, 0};
    s.numOutputs = 1;
    s.vertexIdRegid = regid(0, 0);
    s.positionRegid = regid(0, 1);
    s.writesPos = 1;
    return s;
}
Stage handFs() {
    Kernel k = kernels::end_only;
    k.name = "hand_fs";
    k.maxReg = 0;
    k.pvtmemPerWave = false;
    k.localSize[0] = k.localSize[1] = k.localSize[2] = 0;
    Stage s = emptyStage(kStageFragment, k);
    s.inputs[0] = StageInput{kSlotBaryPerspPixel, a6xx::kRegidNone, 0x3, 0, 1, 0, 0, 0};
    s.numInputs = 1;
    s.outputs[0] = StageOutput{kFragData0, uint8_t(regid(0, 0)), 0, kElemFloat};
    s.numOutputs = 1;
    s.colorRegid[0] = regid(0, 0);
    s.numColorOutputs = 1;
    return s;
}
Program handProgram() { return Program{handVs(), handFs(), Linkage{}, "hand_vs+hand_fs"}; }
// (redfin hm-int4) HM_DEADFILL off for a test whose identical draws must all be recorded
struct NoDeadFill {
    NoDeadFill() {
        setenv("HM_DEADFILL", "0", 1);
        render::reloadDrawEnvForTesting();
    }
    ~NoDeadFill() {
        unsetenv("HM_DEADFILL");
        render::reloadDrawEnvForTesting();
    }
};
Program flatProgram() { return Program{kernels::tri_flat_vs_air, kernels::tri_flat_fs_air, Linkage{}, "tri_flat"}; }
Program colorProgram() { return Program{kernels::tri_color_vs_air, kernels::tri_color_fs_air, Linkage{}, "tri_color"}; }

Draw wholeDraw(uint32_t vertexCount = 3, uint32_t w = 64, uint32_t h = 64) {
    Draw d;
    d.vertexCount = vertexCount;
    d.viewport = Viewport{0, 0, double(w), double(h), 0, 1};
    return d;
}

// a stream built by hand or mutated, run through the raw path: what the fake says about it
struct Raw {
    explicit Raw(Rig& r) : rig(r) {
        int e = 0;
        bo = r.gpu->newBo(65536, 0, &e);
        CHECK(bo != nullptr);
    }
    int submit(const std::vector<uint32_t>& words) {
        CHECK(4 * words.size() <= bo->size());
        memcpy(bo->cpu(), words.data(), 4 * words.size());
        uint32_t fence = 0;
        int e = rig.gpu->submit(0, *bo, 0, uint32_t(words.size()), {}, &fence);
        if (e != 0) return e;
        return rig.gpu->wait(0, fence, 1000000000);
    }
    Rig& rig;
    std::unique_ptr<Bo> bo;
};

// the draw's own words, as render::encode writes them over buffers of this rig, for a test to read or mutate
struct Encoded {
    Encoded(Rig& r, const Program& p, const RenderPass& pass, const Draw& d, const render::Options& o = render::Options{}, const Bindings& vsb = Bindings{},
            const Bindings& fsb = Bindings{}) {
        std::string why;
        vsProgram = newBuffer(*r.gpu, 4ull * p.vs.k.numWords, &why);
        fsProgram = newBuffer(*r.gpu, 4ull * p.fs.k.numWords, &why);
        table = newBuffer(*r.gpu, render::kTableBytes, &why);
        CHECK(vsProgram != nullptr && fsProgram != nullptr && table != nullptr);
        memcpy(vsProgram->contents(), p.vs.k.words, 4ull * p.vs.k.numWords);
        memcpy(fsProgram->contents(), p.fs.k.words, 4ull * p.fs.k.numWords);
        memset(table->contents(), 0xee, render::kTableBytes);   // the encoder must zero what the GPU reads of it
        ok = render::encode(stream, p, pass, d, vsb, fsb, vsProgram->gpuAddress(), fsProgram->gpuAddress(), table->gpuAddress(),
                            static_cast<uint8_t*>(table->contents()), &why, o);
        error = why;
    }
    // the index of the first type-7 header of OPCODE, or -1
    size_t find(uint32_t opcode, size_t from = 0) const {
        const auto& w = stream.words();
        for (size_t i = from; i < w.size();) {
            pm4::Header h = pm4::decode(w[i]);
            if (h.kind == pm4::Header::kCommand && h.opcode == opcode) return i;
            i += 1 + h.count;
        }
        return size_t(-1);
    }
    // the index of the VALUE word of the LAST type-4 write that covers register REG, or -1 (the one the GPU keeps: the
    // batch start zeroes the 32 fetch sizes before the draw writes the ones it uses)
    size_t findLastReg(uint32_t reg) const {
        const auto& w = stream.words();
        size_t found = size_t(-1);
        for (size_t i = 0; i < w.size();) {
            pm4::Header h = pm4::decode(w[i]);
            if (h.kind == pm4::Header::kRegisters && reg >= h.reg && reg < h.reg + h.count) found = i + 1 + (reg - h.reg);
            i += 1 + h.count;
        }
        return found;
    }
    // the index of the VALUE word of the first type-4 write that covers register REG, or -1
    size_t findReg(uint32_t reg) const {
        const auto& w = stream.words();
        for (size_t i = 0; i < w.size();) {
            pm4::Header h = pm4::decode(w[i]);
            if (h.kind == pm4::Header::kRegisters && reg >= h.reg && reg < h.reg + h.count) return i + 1 + (reg - h.reg);
            i += 1 + h.count;
        }
        return size_t(-1);
    }
    // the last value written to REG (the registers hold the last write), or NONE when it is never written
    static constexpr uint32_t kNone = 0xdeadbeef;
    uint32_t reg(uint32_t r) const {
        const auto& w = stream.words();
        uint32_t v = kNone;
        for (size_t i = 0; i < w.size();) {
            pm4::Header h = pm4::decode(w[i]);
            if (h.kind == pm4::Header::kRegisters && r >= h.reg && r < h.reg + h.count) v = w[i + 1 + (r - h.reg)];
            i += 1 + h.count;
        }
        return v;
    }
    // how many type-4 writes cover REG
    uint32_t writes(uint32_t r) const {
        const auto& w = stream.words();
        uint32_t count = 0;
        for (size_t i = 0; i < w.size();) {
            pm4::Header h = pm4::decode(w[i]);
            if (h.kind == pm4::Header::kRegisters && r >= h.reg && r < h.reg + h.count) count++;
            i += 1 + h.count;
        }
        return count;
    }
    // the first CP_EVENT_WRITE of EVENT: its header index, or -1
    size_t findEvent(uint32_t event) const {
        const auto& w = stream.words();
        for (size_t i = 0; i < w.size();) {
            pm4::Header h = pm4::decode(w[i]);
            if (h.kind == pm4::Header::kCommand && h.opcode == a6xx::CP_EVENT_WRITE && h.count >= 1 &&
                (w[i + 1] & a6xx::CP_EVENT_WRITE_0_EVENT__MASK) == event) {
                return i;
            }
            i += 1 + h.count;
        }
        return size_t(-1);
    }
    // the first CP_LOAD_STATE6* header of OPCODE whose word 0 names TYPE into BLOCK, or -1
    size_t findLoad(uint32_t opcode, a6xx::a6xx_state_type type, a6xx::a6xx_state_block block) const {
        const auto& w = stream.words();
        for (size_t i = 0; i < w.size();) {
            pm4::Header h = pm4::decode(w[i]);
            if (h.kind == pm4::Header::kCommand && h.opcode == opcode && h.count >= 1) {
                uint32_t w0 = w[i + 1];
                if (((w0 & a6xx::CP_LOAD_STATE6_0_STATE_TYPE__MASK) >> a6xx::CP_LOAD_STATE6_0_STATE_TYPE__SHIFT) == type &&
                    ((w0 & a6xx::CP_LOAD_STATE6_0_STATE_BLOCK__MASK) >> a6xx::CP_LOAD_STATE6_0_STATE_BLOCK__SHIFT) == block) {
                    return i;
                }
            }
            i += 1 + h.count;
        }
        return size_t(-1);
    }
    uint32_t* tableWords() const { return static_cast<uint32_t*>(table->contents()); }
    std::shared_ptr<Buffer> vsProgram, fsProgram, table;
    pm4::Stream stream;
    bool ok = false;
    std::string error;
};

void expectRefusal(const std::string& got, const char* want) {
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  got      \"%s\"\n  expected \"%s\"\n", got.c_str(), want);
}

// encode refuses with exactly WANT, adds nothing to the stream, and a command buffer carrying the same draw ends with
// that error and nothing submitted
void refused(Rig& r, const Program& p, const RenderPass& pass, const Draw& d, const char* want, const render::Options& o = render::Options{}) {
    Encoded e(r, p, pass, d, o);
    CHECK(!e.ok);
    expectRefusal(e.error, want);
    CHECK_EQ(e.stream.size(), size_t(0));
    auto cb = r.queue->commandBuffer();
    CHECK(!cb->draw(p, pass, d, Bindings{}, Bindings{}, o));
    expectRefusal(cb->error(), want);
    CHECK_EQ(r.fake->stats().submits, 0u);
}
}  // namespace

// --- the refusals, each by its sentence, nothing reaching the GPU -------------------------------------------------------

TEST(render_refuses_what_the_first_draw_does_not_serve_by_name) {
    Rig r;
    auto t = target(r);
    RenderPass pass;
    pass.color0 = t.get();
    Draw d = wholeDraw();
    // the stages' kinds
    {
        Program p = handProgram();
        p.vs = handFs();
        refused(r, p, pass, d, "hand_fs is not a vertex stage");
        p = handProgram();
        p.fs = handVs();
        refused(r, p, pass, d, "hand_vs is not a fragment stage");
    }
    // what a stage shares with a compute kernel: compute.cpp's refusals, the stage's name in them
    {
        Program p = handProgram();
        p.vs.k.instrlen = 2;   // 32 words hold one unit
        refused(r, p, pass, d, "hand_vs: 32 words do not hold its instrlen of 2 units");
        p = handProgram();
        static const std::vector<uint32_t> longWords(128 * 32, 0);   // 128 units of nothing: long enough to hold the instrlen
        p.fs.k.words = longWords.data();
        p.fs.k.numWords = uint32_t(longWords.size());
        p.fs.k.instrlen = 128;
        // longer than the instruction cache: drawn, SP_FS_INSTRLEN the whole program, the preload capped at 127 units
        // (the fake faults on a preload of 128, which hangs this GPU, and on one longer than INSTRLEN); the rest is
        // fetched from SP_FS_OBJ_START as the shader runs, which is what turnip and Gallium leave to the hardware too
        {
            Encoded e(r, p, pass, d);
            CHECK(e.ok);
            if (!e.ok) std::printf("       %s\n", e.error.c_str());
            CHECK_EQ(e.reg(a6xx::REG_A6XX_SP_FS_INSTRLEN), 128u);
        }
        p = handProgram();
        p.fs.k.numSamp = 32;
        refused(r, p, pass, d, "hand_fs: numSamp 32 does not fit SP_xS_CONFIG.NSAMP's 5 bits (31 at most)");
        p = handProgram();
        p.vs.k.numSsbos = 1;   // a device buffer: the 3D IBO table, refused here for want of the buffer
        p.vs.k.numIbos = 1;
        refused(r, p, pass, d, "hand_vs: no buffer bound at index 0 (a device buffer it addresses)");
        p.vs.k.numIbos = 49;   // more IBO slots than the 3D IBO table holds (48)
        refused(r, p, pass, d, "hand_vs has 49 IBO slots for 1 device buffer(s): 3D IBO table holds 48");
        p = handProgram();
        p.fs.k.numUbos = 1;   // an indexed constant buffer: served through a UBO descriptor, refused here for want of the buffer
        refused(r, p, pass, d, "hand_fs: no buffer bound at index 0 (a constant buffer it indexes)");
        p = handProgram();
        p.fs.k.numUboRanges = 1;   // a pushed range, served -- but nothing is bound at its block
        refused(r, p, pass, d, "hand_fs: no buffer bound at index 0 (its constant buffer)");
        p = handProgram();
        p.fs.k.textures[0].kind = kTexSampled;   // ...and numTextureSlots left at 0
        refused(r, p, pass, d, "hand_fs samples texture 0 past its numTextureSlots of 0: the stage's tables disagree");
        p.fs.k.numTextureSlots = 1;
        // nothing bound at a declared slot: the encoder alone refuses it, and a command buffer binds the queue's null
        // texture there (an uber shader declares slots a draw never reaches) and draws
        {
            Encoded e(r, p, pass, d);
            CHECK(!e.ok);
            expectRefusal(e.error, "hand_fs: no texture bound at index 0");
            auto cb = r.queue->commandBuffer();
            CHECK(cb->draw(p, pass, d, Bindings{}, Bindings{}));
            if (!cb->error().empty()) std::printf("       %s\n", cb->error().c_str());
        }
        p = handProgram();
        p.vs.k.textures[0].kind = kTexSampled;
        p.vs.k.numTextureSlots = 1;
        // the VS's textures are served as the FS's (SB6_VS_TEX): the same refusal of an empty slot by the encoder, and the
        // same null texture from a command buffer, which then loads one descriptor into the vertex block
        {
            Encoded e(r, p, pass, d);
            CHECK(!e.ok);
            expectRefusal(e.error, "hand_vs: no texture bound at index 0");
            Rig r2;   // a rig of its own: this one submits, and the refusals around it count on none
            auto t2 = target(r2);
            RenderPass pass2 = pass;
            pass2.color0 = t2.get();
            auto drawOnce = [&](const Program& q) {
                auto cb = r2.queue->commandBuffer();
                CHECK(cb->draw(q, pass2, d, Bindings{}, Bindings{}));
                cb->commit();
                cb->waitUntilCompleted();
            };
            // the twin first: the hand stage's SP_VS_CONFIG says no texture (numSamp 0) while one is loaded, which the
            // fake must call out -- else its VS rule judges nothing
            drawOnce(p);
            CHECK_EQ(r2.fake->stats().faults, 1u);
            expectRefusal(r2.fake->stats().lastFault, "SP_VS_CONFIG names 0 textures and 0 samplers; SP_VS_TEX_COUNT says 1 (NTEX must cover it and equal NSAMP)");
            p.vs.k.numSamp = 1;
            p.vs.k.samplerMask = 1;
            drawOnce(p);
            const auto& st = r2.fake->stats();
            if (st.faults != 1) std::printf("       fake: %s\n", st.lastFault.c_str());
            CHECK_EQ(st.faults, 1u);
            CHECK_EQ(st.submits, 2u);
            CHECK_EQ(st.lastDraw.vsTextureCount, 1u);
            CHECK_EQ(st.lastDraw.vsSamplerCount, 1u);
            CHECK_EQ(st.lastDraw.fsTextureCount, 0u);
        }
        p = handProgram();
        p.fs.k.numIbos = 3;
        p.fs.k.textures[2].kind = kTexImage;
        refused(r, p, pass, d, "hand_fs: no texture bound at index 2 (an image it addresses)");
        p = handProgram();
        p.fs.k.samplerMask = 1u << 16;
        refused(r, p, pass, d, "hand_fs names texture or sampler indices past 15: the tables hold 16");
        p = handProgram();
        p.fs.k.driverParamsOffsetVec4 = 0;
        refused(r, p, pass, d, "hand_fs reads driver params at vec4 0: only a vertex stage's are served");
        p = handProgram();
        p.vs.k.driverParamsOffsetVec4 = 8;
        refused(r, p, pass, d, "hand_vs: its driver params at vec4 8 run past its constlen of 8");
        p = handProgram();
        p.fs.k.constantDataSize = 16;   // with no UBO of ir3's to read it through (constantDataUbo 0): nothing could read it
        refused(r, p, pass, d, "hand_fs carries 16 bytes of constant data that no UBO of ir3's reads, or outside its words");
        p = handProgram();
        static const uint32_t imm[4] = {1, 2, 3, 4};
        p.fs.k.immediates = imm;
        p.fs.k.numImmediates = 4;   // one vec4 at 0 of a constlen of 0
        refused(r, p, pass, d, "hand_fs: 1 vec4 of constants at 0 run past its constlen of 0");
        p = handProgram();
        p.vs.k.constlen = 400;
        p.fs.k.constlen = 116;
        refused(r, p, pass, d, "the two stages need 516 vec4 of constants together (400 + 116): the pipeline has 512 (ir3_compiler.c max_const_pipeline)");
    }
    // the vertex stage's shape
    {
        Program p = handProgram();
        p.vs.inputs[p.vs.numInputs++] = StageInput{15, regid(2, 0), 0x3, 0, 0, 0, 0, 0};   // VERT_ATTRIB_GENERIC0: [[attribute(0)]]
        p.vs.numAttributes = 1;
        refused(r, p, pass, d, "hand_vs reads [[attribute(0)]], which the vertex descriptor does not describe");
        p = handProgram();
        p.vs.pointSizeRegid = regid(1, 0);
        // a point size: linked after the position (VPC_VS_PACK.PSIZELOC, PC_VS_OUT_CNTL.PSIZE) whatever is drawn, and a
        // point draw is a point list of that size (CoreAnimation's fixed_vert_lph_gen writes one into its triangles too)
        {
            using namespace a6xx;
            p.link = Linkage{};
            std::string lwhy;
            CHECK(render::link(p.vs, p.fs, &p.link, &lwhy));
            CHECK(p.link.psizeLoc != 0xffu);
            Draw points = d;
            points.primitive = Primitive::kPoint;
            Encoded e(r, p, pass, points);
            CHECK(e.ok);
            if (!e.ok) std::printf("       %s\n", e.error.c_str());
            CHECK_EQ((e.reg(REG_A6XX_VPC_VS_PACK) & A6XX_VPC_VS_PACK_PSIZELOC__MASK) >> A6XX_VPC_VS_PACK_PSIZELOC__SHIFT, p.link.psizeLoc);
            CHECK(e.reg(REG_A6XX_PC_VS_OUT_CNTL) & A6XX_PC_VS_OUT_CNTL_PSIZE);
            const size_t at = e.find(CP_DRAW_INDX_OFFSET);
            CHECK(at != size_t(-1));
            if (at != size_t(-1)) CHECK_EQ(e.stream.words()[at + 1] & 0x3fu, uint32_t(DI_PT_POINTLIST));
        }
        p = handProgram();
        p.vs.clipMask = 1;
        refused(r, p, pass, d, "hand_vs writes clip or cull distances: not served");
        p = handProgram();
        p.vs.writesLayer = 1;
        refused(r, p, pass, d, "hand_vs writes a layer or viewport index: not served");
        p = handProgram();
        p.vs.positionRegid = a6xx::kRegidNone;
        refused(r, p, pass, d, "hand_vs writes no position: nothing to rasterize");   // render::link's sentence
    }
    // the fragment stage's shape
    {
        Program p = handProgram();
        p.fs.numColorOutputs = 2;
        p.fs.colorRegid[1] = regid(1, 0);
        // [[color(1)]] with no attachment 1, and [[color(2)]] with nothing at 1 or 2: drawn, the output written nowhere
        // (Metal discards an output whose pipeline slot has no format); a_colour_output_with_no_attachment_is_written_nowhere
        // has the registers
        {
            Encoded e(r, p, pass, d);
            CHECK(e.ok);
        }
        p.fs.numColorOutputs = 3;
        p.fs.colorRegid[1] = a6xx::kRegidNone;
        p.fs.colorRegid[2] = regid(1, 0);
        {
            Encoded e(r, p, pass, d);
            CHECK(e.ok);
        }
        p = handProgram();
        p.fs.numColorOutputs = 9;
        refused(r, p, pass, d, "hand_fs writes 9 colour output(s): 8 at most are served");
        // a stage writing depth is drawn: into a pass with no depth attachment its depth goes nowhere (no DEPTH_REGID,
        // no FRAG_WRITES_Z), and with one it is the depth the attachment takes, after the stage (LATE_Z)
        p = handProgram();
        p.fs.depthRegid = regid(1, 0);
        {
            using namespace a6xx;
            Encoded e(r, p, pass, d);
            CHECK(e.ok);
            CHECK_EQ((e.reg(REG_A6XX_SP_FS_OUTPUT_CNTL0) & A6XX_SP_FS_OUTPUT_CNTL0_DEPTH_REGID__MASK) >> A6XX_SP_FS_OUTPUT_CNTL0_DEPTH_REGID__SHIFT,
                     uint32_t(kRegidNone));
            CHECK_EQ(e.reg(REG_A6XX_RB_FS_OUTPUT_CNTL0) & A6XX_RB_FS_OUTPUT_CNTL0_FRAG_WRITES_Z, 0u);
            TextureDesc zd;
            zd.format = PixelFormat::kDepth32Float;
            zd.width = 64;
            zd.height = 64;
            zd.usage = kTextureUsageRenderTarget;
            std::string zwhy;
            auto z = Texture::make(*r.gpu, zd, &zwhy);
            CHECK(z != nullptr);
            if (z != nullptr) {
                RenderPass zp = pass;
                zp.depth = z.get();
                Encoded ez(r, p, zp, d);
                CHECK(ez.ok);
                CHECK_EQ((ez.reg(REG_A6XX_SP_FS_OUTPUT_CNTL0) & A6XX_SP_FS_OUTPUT_CNTL0_DEPTH_REGID__MASK) >> A6XX_SP_FS_OUTPUT_CNTL0_DEPTH_REGID__SHIFT,
                         uint32_t(regid(1, 0)));
                CHECK(ez.reg(REG_A6XX_RB_FS_OUTPUT_CNTL0) & A6XX_RB_FS_OUTPUT_CNTL0_FRAG_WRITES_Z);
                CHECK_EQ(ez.reg(REG_A6XX_GRAS_SU_DEPTH_PLANE_CNTL), A6XX_GRAS_SU_DEPTH_PLANE_CNTL_Z_MODE(A6XX_LATE_Z));
            }
        }
        p = handProgram();
        p.fs.writesStencilref = 1;
        refused(r, p, pass, d, "hand_fs writes a stencil reference: no stencil attachment is served");
        p = handProgram();
        p.fs.sampleMaskRegid = regid(1, 0);
        refused(r, p, pass, d, "hand_fs writes a sample mask: no multisampling is served");
        p = handProgram();
        p.fs.sampleIdRegid = regid(1, 0);
        refused(r, p, pass, d, "hand_fs reads the sample id or the sample mask: no multisampling is served");
        p = handProgram();
        p.fs.ijRegid[a6xx::IJ_PERSP_CENTROID] = regid(1, 0);
        refused(r, p, pass, d, "hand_fs reads centroid or per-sample barycentrics: no multisampling is served");
        p = handProgram();
        p.fs.perSamp = 1;
        refused(r, p, pass, d, "hand_fs runs per sample: no multisampling is served");
        p = handProgram();
        p.fs.fbRead = 1;   // a stage that reads its target with no fetch slot of its own: it gets the barrier, nothing to refuse
        {
            Encoded fb(r, p, pass, d);
            CHECK(fb.ok);
        }
        p = handProgram();
        p.fs.dualSrcBlend = 1;   // served: its second colour (DATA1, register r1.x here) is the blend's second source
        p.fs.numColorOutputs = 2;
        p.fs.colorRegid[1] = regid(1, 0);
        {
            using namespace a6xx;
            Encoded e(r, p, pass, d);
            CHECK(e.ok);
            CHECK(e.reg(REG_A6XX_SP_FS_OUTPUT_CNTL0) & A6XX_SP_FS_OUTPUT_CNTL0_DUAL_COLOR_IN_ENABLE);
            CHECK(e.reg(REG_A6XX_RB_FS_OUTPUT_CNTL0) & A6XX_RB_FS_OUTPUT_CNTL0_DUAL_COLOR_IN_ENABLE);
            CHECK(e.reg(REG_A6XX_SP_BLEND_CNTL) & A6XX_SP_BLEND_CNTL_DUAL_COLOR_IN_ENABLE);
            CHECK(e.reg(REG_A6XX_RB_BLEND_CNTL) & A6XX_RB_BLEND_CNTL_DUAL_COLOR_IN_ENABLE);
            CHECK_EQ(e.reg(REG_A6XX_SP_FS_OUTPUT_CNTL1), A6XX_SP_FS_OUTPUT_CNTL1_MRT(1));      // one attachment
            CHECK_EQ(e.reg(regSpFsOutputReg(1)) & 0xff, uint32_t(regid(1, 0)));      // and the second source's register
        }
        p = handProgram();
        p.fs.readsPrimid = 1;
        refused(r, p, pass, d, "hand_fs reads the primitive id: not served");
        p = handProgram();
        p.fs.numSamplerPrefetch = 1;
        refused(r, p, pass, d, "hand_fs prefetches a texture and loads none: ir3's tables disagree");
        // a varying the vertex stage does not write: render::link's sentence
        p = handProgram();
        p.fs.inputs[1] = StageInput{kSlotVar0, uint8_t(regid(0, 2)), 0xf, 0, 0, 1, 0, 0};
        p.fs.numInputs = 2;
        p.fs.totalIn = 4;
        refused(r, p, pass, d, "the fragment stage reads varying slot 32 (VAR0), which the vertex stage does not write");
    }
    // the target
    {
        Program p = handProgram();
        RenderPass none;
        refused(r, p, none, d, "a render pass with no attachment at all: nothing to draw into");
        auto plain = target(r, 64, 64, kTextureUsageRead | kTextureUsageWrite);
        RenderPass notRt;
        notRt.color0 = plain.get();
        refused(r, p, notRt, d, "the 64 x 64 RGBA8Unorm texture was made without render-target usage (MTLTextureUsageRenderTarget, 4); a draw needs it");
        auto uint32 = target(r, 64, 64, kTextureUsageRenderTarget, PixelFormat::kR32Uint);
        RenderPass ints;
        ints.color0 = uint32.get();
        refused(r, p, ints, d, "hand_fs returns floats into R32Uint, which holds integers");
        Program ip = handProgram();
        ip.fs.outputs[0].pad = kElemUint;
        refused(r, ip, pass, d, "hand_fs returns integers into RGBA8Unorm, which holds floats");
        RenderPass nan = pass;
        nan.load = LoadAction::kClear;
        nan.clearColor[1] = std::nan("");
        refused(r, p, nan, d, "a clear colour with a non-finite channel (channel 1) into RGBA8Unorm");
        RenderPass odd = pass;
        odd.load = LoadAction(7);
        refused(r, p, odd, d, "load action 7: MTLLoadAction is DontCare (0), Load (1) or Clear (2)");
        RenderPass dontStore = pass;   // DontCare is served (stored anyway, in sysmem); another number is not
        dontStore.store = StoreAction::kDontCare;
        Encoded dc(r, p, dontStore, d);
        CHECK(dc.ok);
        dontStore.store = StoreAction(5);
        refused(r, p, dontStore, d, "store action 5: Store (1) and DontCare (0) are served");
    }
    // the draw
    {
        Program p = handProgram();
        Draw x = d;
        x.primitive = Primitive(7);
        refused(r, p, pass, x, "primitive 7: MTLPrimitiveType is Point (0), Line (1), LineStrip (2), Triangle (3) or TriangleStrip (4)");
        x = d;
        x.vertexCount = 0;
        refused(r, p, pass, x, "a draw of 0 vertices");
        x = d;
        x.instanceCount = 0;
        refused(r, p, pass, x, "a draw of 0 instances");
        x = d;
        x.viewport.width = NAN;
        refused(r, p, pass, x, "a viewport with a non-finite value");
        x = d;
        x.viewport.width = 0;
        refused(r, p, pass, x, "a viewport of 0 x 64 pixels: both sides must be positive");
        x = d;
        x.viewport.x = 64;   // past the window altogether (one that only reaches past it is drawn, clipped: below)
        refused(r, p, pass, x, "viewport (64.000000, 0.000000, 64.000000, 64.000000) covers no pixel of the 64 x 64 target");
        x = d;
        x.viewport.y = -64;
        refused(r, p, pass, x, "viewport (0.000000, -64.000000, 64.000000, 64.000000) covers no pixel of the 64 x 64 target");
        {
            using namespace a6xx;
            x = d;
            x.viewport.x = -8;
            x.viewport.y = 4;
            x.viewport.width = 100;   // (the window 64 x 64: the viewport scissor clamped to (0, 4)-(63, 63))
            Encoded e(r, p, pass, x);
            CHECK(e.ok);
            CHECK_EQ(e.reg(regGrasScViewportScissor(REG_A6XX_GRAS_SC_VIEWPORT_SCISSOR_TL, 0)), scissorXY(0, 4));
            CHECK_EQ(e.reg(regGrasScViewportScissor(REG_A6XX_GRAS_SC_VIEWPORT_SCISSOR_TL, 0) + 1), scissorXY(63, 63));
        }
        x = d;
        x.scissor = Scissor{32, 0, 33, 64};
        refused(r, p, pass, x, "scissor (32, 0, 33, 64) lies outside the 64 x 64 target");
        x = d;
        x.scissor = Scissor{0, 0, 5, 0};
        refused(r, p, pass, x, "a scissor of 5 x 0 pixels: an empty scissor draws nothing (width 0 means the whole target)");
    }
    CHECK_EQ(r.fake->stats().submits, 0u);
}

// --- the words, against the literals worked out by hand (a6xx-draw.md; tests/a6xx_test.cpp) ---------------------------------

TEST(render_encodes_the_first_triangles_registers) {
    Rig r;
    auto t = target(r);
    RenderPass pass;
    pass.color0 = t.get();
    Encoded e(r, flatProgram(), pass, wholeDraw());
    CHECK(e.ok);
    if (!e.ok) std::printf("       %s\n", e.error.c_str());
    using namespace a6xx;
    // the table: the timestamps zeroed, the border colour entry zeroed, the hole zeroed; the rest untouched
    const uint32_t* tw = e.tableWords();
    for (uint32_t i = 0; i < render::kTableZeroedBytes / 4; i++) CHECK_EQ(tw[render::kTableTimestampsAt / 4 + i], 0u);   // the tail's, the depth ones, the Clears'
    for (uint32_t i = 0; i < 32; i++) CHECK_EQ(tw[render::kTableBorderColorAt / 4 + i], 0u);
    CHECK_EQ(tw[render::kTableZeroedBytes / 4], 0xeeeeeeeeu);
    // the batch start: CP_SET_MODE first, the three invalidates, HLSQ_INVALIDATE_CMD all, a WFI, the static table...
    const auto& w = e.stream.words();
    CHECK_EQ(e.find(CP_SET_MODE), size_t(0));
    CHECK_EQ(w[1], 0u);
    CHECK_EQ(e.findEvent(PC_CCU_INVALIDATE_COLOR), size_t(2));
    CHECK_EQ(e.findEvent(PC_CCU_INVALIDATE_DEPTH), size_t(4));
    CHECK_EQ(e.findEvent(CACHE_INVALIDATE), size_t(6));
    CHECK_EQ(e.reg(REG_A6XX_SP_FLOAT_CNTL), uint32_t(A6XX_SP_FLOAT_CNTL_F16_NO_INF));   // fd6's value (turnip's is 0): a bisect item
    CHECK_EQ(e.reg(REG_A6XX_GRAS_UNKNOWN_8110), 2u);
    CHECK_EQ(e.reg(REG_A6XX_VFD_ADD_OFFSET), uint32_t(A6XX_VFD_ADD_OFFSET_VERTEX));
    CHECK_EQ(e.reg(REG_A6XX_VPC_SO_DISABLE), 1u);   // turnip's static 1 (fd6 writes 0 in its sysmem prep): not switchable yet
    CHECK_EQ(e.reg(REG_A6XX_RB_ALPHA_CONTROL), 0u);
    CHECK_EQ(e.writes(REG_A6XX_RB_ALPHA_CONTROL), 2u);   // the static tail's and blendZsa's
    for (uint32_t i = 0; i < kVfdFetchCount; i++) CHECK_EQ(e.reg(vfdFetchSize(i)), 0u);
    {
        size_t ds = e.find(CP_SET_DRAW_STATE);
        CHECK(ds != size_t(-1));
        CHECK_EQ(w[ds + 1], uint32_t(CP_SET_DRAW_STATE__0_DISABLE_ALL_GROUPS));
        CHECK_EQ(w[ds + 2], 0u);
        CHECK_EQ(w[ds + 3], 0u);
    }
    uint64_t border = e.table->gpuAddress() + render::kTableBorderColorAt;
    CHECK_EQ(e.reg(REG_A6XX_SP_TP_BORDER_COLOR_BASE_ADDR), uint32_t(border));
    CHECK_EQ(e.reg(REG_A6XX_SP_TP_BORDER_COLOR_BASE_ADDR + 1), uint32_t(border >> 32));
    CHECK_EQ(e.reg(REG_A6XX_SP_PS_TP_BORDER_COLOR_BASE_ADDR), uint32_t(border));
    // RB_CCU_CNTL 0x10000000 right after a WFI
    {
        size_t ccu = e.findReg(REG_A6XX_RB_CCU_CNTL);
        CHECK(ccu != size_t(-1));
        CHECK_EQ(w[ccu], a6xx::rbCcuCntlSysmem(a6xx::chip()));   // (redfin) 0x10000000 on the A635, 0x08000000 on the A620
        CHECK_EQ(w[ccu], a6xx::chip().numCcu == 2 ? 0x10000000u : 0x08000000u);
        pm4::Header before = pm4::decode(w[ccu - 2]);
        CHECK(before.kind == pm4::Header::kCommand && before.opcode == pm4::kWaitForIdle && before.count == 0);
    }
    // the pass begin
    CHECK_EQ(e.reg(REG_A6XX_GRAS_SC_WINDOW_SCISSOR_TL), 0u);
    CHECK_EQ(e.reg(REG_A6XX_GRAS_SC_WINDOW_SCISSOR_BR), 0x003f003fu);
    CHECK_EQ(e.reg(REG_A6XX_GRAS_2D_RESOLVE_CNTL_2), 0x003f003fu);
    CHECK_EQ(e.reg(REG_A6XX_RB_WINDOW_OFFSET), 0u);
    CHECK_EQ(e.reg(REG_A6XX_SP_TP_WINDOW_OFFSET), 0u);
    CHECK_EQ(e.reg(REG_A6XX_GRAS_BIN_CONTROL), 0x00c00000u);
    CHECK_EQ(e.reg(REG_A6XX_RB_BIN_CONTROL), 0x00c00000u);
    CHECK_EQ(e.reg(REG_A6XX_RB_BIN_CONTROL2), 0u);
    {
        size_t marker = e.find(CP_SET_MARKER);
        CHECK(marker != size_t(-1));
        CHECK_EQ(w[marker + 1], 1u);   // RM6_DIRECT_RENDER
        CHECK(e.find(CP_SKIP_IB2_ENABLE_GLOBAL) > marker);
        CHECK_EQ(w[e.find(CP_SKIP_IB2_ENABLE_GLOBAL) + 1], 0u);
        CHECK_EQ(w[e.find(CP_SET_VISIBILITY_OVERRIDE) + 1], 1u);
        CHECK(e.find(CP_SET_MODE, marker) != size_t(-1));
    }
    // the begin LRZ_FLUSH (fd6's), the depth-less zs, the target, no MSAA, RB_RENDER_CNTL, LRZ off
    CHECK(e.findEvent(LRZ_FLUSH) != size_t(-1));
    CHECK_EQ(e.reg(REG_A6XX_RB_DEPTH_BUFFER_INFO), 0u);
    CHECK_EQ(e.reg(REG_A6XX_RB_DEPTH_BUFFER_INFO + 5), 0u);
    CHECK_EQ(e.reg(REG_A6XX_GRAS_SU_DEPTH_BUFFER_INFO), 0u);
    CHECK_EQ(e.reg(REG_A6XX_RB_STENCIL_INFO), 0u);
    {
        size_t mrt = e.findReg(regRbMrt(REG_A6XX_RB_MRT_BUF_INFO, 0));
        CHECK(mrt != size_t(-1));
        CHECK_EQ(pm4::decode(w[mrt - 1]).count, 6u);   // six registers, not seven (a seventh is RB_MRT_CONTROL[1])
        CHECK_EQ(w[mrt], 0x30u);
        CHECK_EQ(w[mrt + 1], 4u);
        CHECK_EQ(w[mrt + 2], 0x100u);
        CHECK_EQ(w[mrt + 3], uint32_t(t->gpuAddress()));
        CHECK_EQ(w[mrt + 4], uint32_t(t->gpuAddress() >> 32));
        CHECK_EQ(w[mrt + 5], 0u);
    }
    CHECK_EQ(e.reg(regSpFsMrtReg(0)), 0x30u);
    CHECK_EQ(e.reg(regRbMrtFlagBuffer(REG_A6XX_RB_MRT_FLAG_BUFFER_ADDR, 0)), 0u);
    CHECK_EQ(e.reg(regRbMrtFlagBuffer(REG_A6XX_RB_MRT_FLAG_BUFFER_PITCH, 0)), 0u);
    CHECK_EQ(e.reg(REG_A6XX_GRAS_LRZ_MRT_BUF_INFO_0), 0x30u);
    CHECK_EQ(e.reg(REG_A6XX_RB_DITHER_CNTL), 0u);
    CHECK_EQ(e.reg(REG_A6XX_RB_SRGB_CNTL), 0u);
    CHECK_EQ(e.reg(REG_A6XX_SP_SRGB_CNTL), 0u);
    CHECK_EQ(e.reg(REG_A6XX_GRAS_MAX_LAYER_INDEX), 0u);
    CHECK_EQ(e.reg(REG_A6XX_SP_TP_RAS_MSAA_CNTL), 0u);
    CHECK_EQ(e.reg(REG_A6XX_SP_TP_DEST_MSAA_CNTL), 4u);
    CHECK_EQ(e.reg(REG_A6XX_GRAS_DEST_MSAA_CNTL), 4u);
    CHECK_EQ(e.reg(REG_A6XX_RB_DEST_MSAA_CNTL), 4u);
    CHECK_EQ(e.reg(REG_A6XX_RB_BLIT_GMEM_MSAA_CNTL), 0u);
    CHECK_EQ(e.reg(REG_A6XX_RB_RENDER_CNTL), 0x10u);
    CHECK_EQ(e.reg(REG_A6XX_GRAS_LRZ_CNTL), 0u);
    CHECK_EQ(e.reg(REG_A6XX_RB_LRZ_CNTL), 0u);
    CHECK_EQ(e.writes(REG_A6XX_GRAS_LRZ_CNTL), 3u);   // the static table's two and lrzOff's
    CHECK_EQ(e.reg(REG_A6XX_GRAS_LRZ_BUFFER_PITCH), 0u);
    // the program config: VS and FS enabled, HS/DS/GS off, the constlens in units of 4 vec4
    CHECK_EQ(e.reg(REG_A6XX_SP_VS_CONFIG), 0x100u);
    CHECK_EQ(e.reg(REG_A6XX_HLSQ_VS_CNTL), 0x102u);
    CHECK_EQ(e.reg(REG_A6XX_SP_HS_CONFIG), 0u);
    CHECK_EQ(e.reg(REG_A6XX_HLSQ_GS_CNTL), 0u);
    CHECK_EQ(e.reg(REG_A6XX_SP_FS_CONFIG), 0x100u);
    CHECK_EQ(e.reg(REG_A6XX_HLSQ_FS_CNTL), 0x100u);
    CHECK_EQ(e.reg(REG_A6XX_SP_IBO_COUNT), 0u);
    // the two programs: tri_flat_vs has maxReg 2 (3 full registers), tri_flat_fs maxReg 0 (1)
    CHECK_EQ(e.reg(REG_A6XX_SP_VS_CTRL_REG0), 0x00100180u);   // FULLREGFOOTPRINT 3 << 7 | MERGEDREGS bit 20
    CHECK_EQ(e.reg(REG_A6XX_SP_VS_INSTRLEN), 1u);
    CHECK_EQ(e.reg(REG_A6XX_SP_VS_OBJ_START), uint32_t(e.vsProgram->gpuAddress()));
    CHECK_EQ(e.reg(REG_A6XX_SP_VS_OBJ_START + 1), uint32_t(e.vsProgram->gpuAddress() >> 32));
    CHECK_EQ(e.reg(REG_A6XX_SP_VS_PVT_MEM_PARAM), 0u);
    CHECK_EQ(e.reg(REG_A6XX_SP_VS_PVT_MEM_HW_STACK_OFFSET), 0u);
    CHECK_EQ(e.reg(REG_A6XX_SP_FS_CTRL_REG0), 0x81000080u);   // FULLREGFOOTPRINT 1 << 7 | THREAD64 | UNK24 | MERGEDREGS bit 31
    CHECK_EQ(e.reg(REG_A6XX_SP_FS_INSTRLEN), 1u);
    CHECK_EQ(e.reg(REG_A6XX_SP_FS_OBJ_START), uint32_t(e.fsProgram->gpuAddress()));
    {
        size_t vsLoad = e.findLoad(CP_LOAD_STATE6_GEOM, ST6_SHADER, SB6_VS_SHADER);
        size_t fsLoad = e.findLoad(CP_LOAD_STATE6_FRAG, ST6_SHADER, SB6_FS_SHADER);
        CHECK(vsLoad != size_t(-1) && fsLoad != size_t(-1));
        CHECK_EQ(w[vsLoad + 1], loadState6_0(0, ST6_SHADER, SS6_INDIRECT, SB6_VS_SHADER, 1));
        CHECK_EQ(w[vsLoad + 2], uint32_t(e.vsProgram->gpuAddress()));
        CHECK_EQ(w[fsLoad + 2], uint32_t(e.fsProgram->gpuAddress()));
        CHECK_EQ(e.findLoad(CP_LOAD_STATE6_FRAG, ST6_SHADER, SB6_VS_SHADER), size_t(-1));   // never the FS opcode for the VS
        // tri_flat_vs's two immediates at vec4 1 (c0 is PRIMITIVE_PARAM), padded to one vec4, direct, by the VS opcode
        size_t imm = e.findLoad(CP_LOAD_STATE6_GEOM, ST6_CONSTANTS, SB6_VS_SHADER);
        CHECK(imm != size_t(-1));
        CHECK_EQ(w[imm + 1], loadState6_0(1, ST6_CONSTANTS, SS6_DIRECT, SB6_VS_SHADER, 1));
        CHECK_EQ(pm4::decode(w[imm]).count, 7u);
        CHECK_EQ(w[imm + 4], 0x3f800000u);
        CHECK_EQ(w[imm + 5], 0xbf800000u);
        CHECK_EQ(w[imm + 7], 0u);
        CHECK_EQ(e.findLoad(CP_LOAD_STATE6_FRAG, ST6_CONSTANTS, SB6_FS_SHADER), size_t(-1));   // the FS has none
    }
    // the vertex fetch: no attributes, vertex id in r0.x, the tess/GS registers none, index offset 0
    CHECK_EQ(e.reg(REG_A6XX_PC_MULTIVIEW_CNTL), 0u);
    CHECK_EQ(e.reg(REG_A6XX_VFD_CONTROL_0), 0u);
    CHECK_EQ(e.reg(REG_A6XX_VFD_CONTROL_1), 0xfcfcfc00u);
    CHECK_EQ(e.reg(REG_A6XX_VFD_CONTROL_2), 0xfcfcu);
    CHECK_EQ(e.reg(REG_A6XX_VFD_CONTROL_3), 0xfcfcfcfcu);
    CHECK_EQ(e.reg(REG_A6XX_VFD_CONTROL_4), 0xfcu);
    CHECK_EQ(e.reg(REG_A6XX_VFD_CONTROL_5), 0xfcfcu);
    CHECK_EQ(e.reg(REG_A6XX_VFD_CONTROL_6), 0u);
    CHECK_EQ(e.reg(REG_A6XX_VFD_INDEX_OFFSET), 0u);
    CHECK_EQ(e.reg(REG_A6XX_VFD_INSTANCE_START_OFFSET), 0u);
    CHECK_EQ(e.reg(REG_A6XX_PC_RESTART_INDEX), 0xffffffffu);
    // the link, position only: r1.z (regid 6) at location 0, stride 4
    CHECK_EQ(e.reg(regSpVsOutReg(0)), 0x00000f06u);
    CHECK_EQ(e.reg(regSpVsVpcDstReg(0)), 0u);
    CHECK_EQ(e.reg(REG_A6XX_VPC_VS_PACK), 0x00ff0004u);
    CHECK_EQ(e.reg(REG_A6XX_VPC_VS_CLIP_CNTL), 0x00ffff00u);
    CHECK_EQ(e.reg(REG_A6XX_VPC_VS_CLIP_CNTL_V2), 0x00ffff00u);
    CHECK_EQ(e.reg(REG_A6XX_GRAS_VS_CL_CNTL), 0u);
    CHECK_EQ(e.reg(REG_A6XX_PC_VS_OUT_CNTL), 4u);
    CHECK_EQ(e.reg(REG_A6XX_SP_VS_PRIMITIVE_CNTL), 1u);
    CHECK_EQ(e.reg(REG_A6XX_VPC_VS_LAYER_CNTL), 0x00ffffffu);
    CHECK_EQ(e.reg(REG_A6XX_VPC_VS_LAYER_CNTL_V2), 0x00ffffffu);
    CHECK_EQ(e.reg(REG_A6XX_GRAS_VS_LAYER_CNTL), 0u);
    for (uint32_t i = 0; i < 8; i++) {
        CHECK_EQ(e.reg(regVpcVaryingInterpMode(i)), 0u);
        CHECK_EQ(e.reg(regVpcVaryingPsReplMode(i)), 0u);
    }
    CHECK_EQ(e.reg(REG_A6XX_PC_PS_CNTL), 0u);
    CHECK_EQ(e.reg(REG_A6XX_VPC_SO_CNTL), 0u);
    CHECK_EQ(e.reg(REG_A6XX_PC_SO_STREAM_CNTL), 0u);
    // the FS's inputs: nothing read, so IJ_WRITE_DISABLE, every regid none, no varying anywhere
    CHECK_EQ(e.reg(REG_A6XX_SP_FS_PREFETCH_CNTL), 0x8u);
    CHECK_EQ(e.reg(REG_A6XX_HLSQ_CONTROL_1_REG), 7u);
    CHECK_EQ(e.reg(REG_A6XX_HLSQ_CONTROL_2_REG), 0xfcfcfcfcu);
    CHECK_EQ(e.reg(REG_A6XX_HLSQ_CONTROL_3_REG), 0xfcfcfcfcu);
    CHECK_EQ(e.reg(REG_A6XX_HLSQ_CONTROL_4_REG), 0xfcfcfcfcu);
    CHECK_EQ(e.reg(REG_A6XX_HLSQ_CONTROL_5_REG), 0xfcfcu);
    CHECK_EQ(e.reg(REG_A6XX_HLSQ_FS_CNTL_0), 0u);
    CHECK_EQ(e.reg(REG_A6XX_GRAS_CNTL), 0u);
    CHECK_EQ(e.reg(REG_A6XX_RB_RENDER_CONTROL0), 0u);
    CHECK_EQ(e.reg(REG_A6XX_RB_RENDER_CONTROL1), 0u);
    CHECK_EQ(e.reg(REG_A6XX_RB_SAMPLE_CNTL), 0u);
    for (uint32_t i = 0; i < 4; i++) CHECK_EQ(e.reg(regVpcVarDisable(i)), 0xffffffffu);
    CHECK_EQ(e.reg(REG_A6XX_VPC_CNTL_0), 0xff00ff00u);
    // the FS's outputs: colour in r0.x, one target, all four components
    CHECK_EQ(e.reg(REG_A6XX_SP_FS_OUTPUT_CNTL0), 0xfcfcfc00u);
    CHECK_EQ(e.reg(REG_A6XX_SP_FS_OUTPUT_CNTL1), 1u);
    CHECK_EQ(e.reg(regSpFsOutputReg(0)), 0u);
    CHECK_EQ(e.reg(REG_A6XX_SP_FS_RENDER_COMPONENTS), 0xfu);
    CHECK_EQ(e.reg(REG_A6XX_RB_FS_OUTPUT_CNTL0), 0u);
    CHECK_EQ(e.reg(REG_A6XX_RB_FS_OUTPUT_CNTL1), 1u);
    CHECK_EQ(e.reg(REG_A6XX_RB_RENDER_COMPONENTS), 0xfu);
    // the rasterizer
    CHECK_EQ(e.reg(REG_A6XX_GRAS_CL_CNTL), 0xc0u);
    CHECK_EQ(e.reg(REG_A6XX_GRAS_SU_CNTL), 0x2014u);   // half-pixel lines, and FRONT_CW: Metal's default Clockwise front (probe 9cu)
    CHECK_EQ(e.reg(REG_A6XX_VPC_POLYGON_MODE), 3u);
    CHECK_EQ(e.reg(REG_A6XX_PC_POLYGON_MODE), 3u);
    CHECK_EQ(e.reg(REG_A6XX_PC_RASTER_CNTL), 0u);
    CHECK_EQ(e.reg(REG_A6XX_GRAS_SU_POINT_MINMAX), 0xffc00001u);
    CHECK_EQ(e.reg(REG_A6XX_GRAS_SU_POINT_SIZE), 0x10u);
    CHECK_EQ(e.reg(REG_A6XX_GRAS_SU_POLY_OFFSET_OFFSET_CLAMP), 0u);
    CHECK_EQ(e.reg(REG_A6XX_RB_UNKNOWN_8A30), 0u);
    CHECK_EQ(e.reg(REG_A6XX_GRAS_SC_CNTL), 2u);
    CHECK_EQ(e.reg(REG_A6XX_PC_PRIMITIVE_CNTL_0), 0u);
    // the viewport: offsets 32, x scale 32, y scale MINUS 32 (Metal's orientation: the probe's orientation line decides),
    // depth 0..1; the two scissors the whole target; the guardband at its maximum
    {
        size_t vp = e.findReg(REG_A6XX_GRAS_CL_VPORT_XOFFSET);
        CHECK(vp != size_t(-1));
        CHECK_EQ(pm4::decode(w[vp - 1]).count, 6u);
        CHECK_EQ(w[vp], 0x42000000u);
        CHECK_EQ(w[vp + 1], 0x42000000u);
        CHECK_EQ(w[vp + 2], 0x42000000u);
        CHECK_EQ(w[vp + 3], 0xc2000000u);
        CHECK_EQ(w[vp + 4], 0u);
        CHECK_EQ(w[vp + 5], 0x3f800000u);
    }
    CHECK_EQ(e.reg(REG_A6XX_GRAS_SC_VIEWPORT_SCISSOR_TL), 0u);
    CHECK_EQ(e.reg(REG_A6XX_GRAS_SC_VIEWPORT_SCISSOR_TL + 1), 0x003f003fu);
    CHECK_EQ(e.reg(REG_A6XX_GRAS_CL_Z_CLAMP_MIN), 0u);
    CHECK_EQ(e.reg(REG_A6XX_GRAS_CL_Z_CLAMP_MIN + 1), 0x3f800000u);
    CHECK_EQ(e.reg(REG_A6XX_GRAS_CL_GUARDBAND_CLIP_ADJ), 0x0007fdffu);
    CHECK_EQ(e.reg(REG_A6XX_RB_Z_CLAMP_MIN), 0u);
    CHECK_EQ(e.reg(REG_A6XX_RB_Z_CLAMP_MAX), 0x3f800000u);
    CHECK_EQ(e.reg(REG_A6XX_GRAS_SC_SCREEN_SCISSOR_TL), 0u);
    CHECK_EQ(e.reg(REG_A6XX_GRAS_SC_SCREEN_SCISSOR_TL + 1), 0x003f003fu);
    // blending, depth and stencil off
    CHECK_EQ(e.reg(REG_A6XX_SP_BLEND_CNTL), 0x100u);
    CHECK_EQ(e.reg(REG_A6XX_RB_BLEND_CNTL), 0xffff0100u);
    CHECK_EQ(e.reg(regRbMrt(REG_A6XX_RB_MRT_CONTROL, 0)), 0x780u);
    CHECK_EQ(e.reg(regRbMrt(REG_A6XX_RB_MRT_BLEND_CONTROL, 0)), 0u);
    CHECK_EQ(e.reg(REG_A6XX_RB_BLEND_RED_F32), 0u);
    CHECK_EQ(e.reg(REG_A6XX_RB_BLEND_ALPHA_F32), 0u);
    CHECK_EQ(e.reg(REG_A6XX_RB_DEPTH_PLANE_CNTL), 0u);
    CHECK_EQ(e.reg(REG_A6XX_RB_DEPTH_CNTL), 0u);
    CHECK_EQ(e.reg(REG_A6XX_GRAS_SU_DEPTH_CNTL), 0u);
    CHECK_EQ(e.reg(REG_A6XX_GRAS_SU_DEPTH_PLANE_CNTL), 0u);
    CHECK_EQ(e.reg(REG_A6XX_RB_STENCIL_CONTROL), 0u);
    CHECK_EQ(e.reg(REG_A6XX_GRAS_SU_STENCIL_CNTL), 0u);
    CHECK_EQ(e.reg(REG_A6XX_RB_STENCILREF), 0u);
    CHECK_EQ(e.reg(REG_A6XX_RB_STENCILWRMASK), 0u);
    CHECK_EQ(e.reg(REG_A6XX_RB_Z_BOUNDS_MIN), 0u);
    CHECK_EQ(e.reg(REG_A6XX_RB_Z_BOUNDS_MAX), 0x3f800000u);
    // the draw: TRILIST, AUTO_INDEX, IGNORE_VISIBILITY, one instance, three vertices
    {
        size_t dr = e.find(CP_DRAW_INDX_OFFSET);
        CHECK(dr != size_t(-1));
        CHECK_EQ(pm4::decode(w[dr]).count, 3u);
        CHECK_EQ(w[dr + 1], 0x84u);
        CHECK_EQ(w[dr + 2], 1u);
        CHECK_EQ(w[dr + 3], 3u);
        // the tail after it: a WFI, the CCU colour flush writing 1 to the table (no TIMESTAMP bit) and its wait, LRZ_FLUSH,
        // the cache flush writing 2 and its wait; no RB_DONE_TS
        CHECK(pm4::decode(w[dr + 4]).opcode == pm4::kWaitForIdle);
        size_t ccu = e.findEvent(PC_CCU_FLUSH_COLOR_TS);
        CHECK(ccu > dr);
        CHECK_EQ(pm4::decode(w[ccu]).count, 4u);
        CHECK_EQ(w[ccu + 1], uint32_t(PC_CCU_FLUSH_COLOR_TS));
        CHECK_EQ(w[ccu + 2], uint32_t(e.table->gpuAddress() + render::kTableTimestampsAt));
        CHECK_EQ(w[ccu + 4], 1u);
        size_t wait = e.find(CP_WAIT_REG_MEM, ccu);
        CHECK_EQ(wait, ccu + 5);
        CHECK_EQ(w[wait + 4], 1u);
        size_t lrz = e.findEvent(LRZ_FLUSH);
        while (lrz != size_t(-1) && lrz < dr) {
            size_t next = size_t(-1);
            for (size_t i = lrz + 1 + pm4::decode(w[lrz]).count; i < w.size() && next == size_t(-1);) {
                pm4::Header h = pm4::decode(w[i]);
                if (h.kind == pm4::Header::kCommand && h.opcode == CP_EVENT_WRITE && (w[i + 1] & CP_EVENT_WRITE_0_EVENT__MASK) == LRZ_FLUSH) next = i;
                i += 1 + h.count;
            }
            lrz = next;
        }
        CHECK(lrz != size_t(-1) && lrz > wait);   // the tail's LRZ_FLUSH, beside the begin's
        size_t cache = e.findEvent(CACHE_FLUSH_TS);
        CHECK(cache > lrz);
        CHECK_EQ(w[cache + 2], uint32_t(e.table->gpuAddress() + render::kTableTimestampsAt + 4));
        CHECK_EQ(w[cache + 4], 2u);
        CHECK_EQ(e.find(CP_WAIT_MEM_GTE, cache), cache + 5);
        CHECK_EQ(e.findEvent(RB_DONE_TS), size_t(-1));
        CHECK_EQ(e.find(CP_WAIT_MEM_GTE, cache) + 5, w.size());   // and nothing after the last wait
    }
}

TEST(render_encodes_the_varying_link_of_tri_color) {
    // pair 2's numbers from air-vs-fs.md worked by hand over the fixtures' tables: the FS's VAR0 at inloc 0 takes the VS's
    // r4.y (0x11), the position r3.y (0x0d) is appended at location 4, stride 8; the FS reads the perspective pixel
    // barycentrics in r0.x and writes r0.z
    Rig r;
    auto t = target(r);
    RenderPass pass;
    pass.color0 = t.get();
    Encoded e(r, colorProgram(), pass, wholeDraw(6));
    CHECK(e.ok);
    if (!e.ok) std::printf("       %s\n", e.error.c_str());
    using namespace a6xx;
    CHECK_EQ(e.reg(regSpVsOutReg(0)), 0x0f0d0f11u);
    CHECK_EQ(e.reg(regSpVsVpcDstReg(0)), 0x00000400u);
    CHECK_EQ(e.reg(REG_A6XX_VPC_VS_PACK), 0x00ff0408u);
    CHECK_EQ(e.reg(REG_A6XX_PC_VS_OUT_CNTL), 8u);
    CHECK_EQ(e.reg(REG_A6XX_SP_VS_PRIMITIVE_CNTL), 2u);
    CHECK_EQ(e.reg(regVpcVarDisable(0)), 0xfffffff0u);
    CHECK_EQ(e.reg(regVpcVarDisable(1)), 0xffffffffu);
    CHECK_EQ(e.reg(REG_A6XX_VPC_CNTL_0), 0xff01ff04u);
    CHECK_EQ(e.reg(regVpcVaryingInterpMode(0)), 0u);   // smooth
    CHECK_EQ(e.reg(REG_A6XX_SP_FS_PREFETCH_CNTL), 0u);   // ij_pixel is read: no IJ_WRITE_DISABLE
    CHECK_EQ(e.reg(REG_A6XX_HLSQ_CONTROL_3_REG), 0xfcfcfc00u);
    CHECK_EQ(e.reg(REG_A6XX_HLSQ_FS_CNTL_0), 2u);
    CHECK_EQ(e.reg(REG_A6XX_GRAS_CNTL), 1u);
    CHECK_EQ(e.reg(REG_A6XX_RB_RENDER_CONTROL0), 0x401u);
    CHECK_EQ(e.reg(REG_A6XX_SP_FS_CTRL_REG0), 0x81400100u);   // FULLREGFOOTPRINT 2 | VARYING | UNK24 | MERGEDREGS
    CHECK_EQ(e.reg(regSpFsOutputReg(0)), 2u);
    CHECK_EQ(e.reg(REG_A6XX_SP_VS_CTRL_REG0), 0x00100300u);   // maxReg 5: 6 full registers
    CHECK_EQ(e.reg(REG_A6XX_SP_VS_INSTRLEN), 2u);
    CHECK_EQ(e.stream.words()[e.find(CP_DRAW_INDX_OFFSET) + 3], 6u);
    CHECK_EQ(e.stream.words()[e.findLoad(CP_LOAD_STATE6_GEOM, ST6_SHADER, SB6_VS_SHADER) + 1], loadState6_0(0, ST6_SHADER, SS6_INDIRECT, SB6_VS_SHADER, 2));
    // and the hand-built pair encodes the same shape as tri_flat (position r0.y, vertex id r0.x, colour r0.x)
    Encoded h(r, handProgram(), pass, wholeDraw());
    CHECK(h.ok);
    CHECK_EQ(h.reg(regSpVsOutReg(0)), 0x00000f01u);
    CHECK_EQ(h.reg(REG_A6XX_VPC_VS_PACK), 0x00ff0004u);
    CHECK_EQ(h.reg(REG_A6XX_VFD_CONTROL_1), 0xfcfcfc00u);
    CHECK_EQ(h.reg(REG_A6XX_SP_VS_CTRL_REG0), 0x00100100u);
    CHECK_EQ(h.reg(REG_A6XX_HLSQ_VS_CNTL), 0x102u);
    CHECK_EQ(h.reg(regSpFsOutputReg(0)), 0u);
}

TEST(render_options_switch_each_group_and_each_alternative) {
    Rig r;
    auto t = target(r);
    RenderPass pass;
    pass.color0 = t.get();
    Draw d = wholeDraw();
    Program p = flatProgram();
    using namespace a6xx;
    const Encoded whole(r, p, pass, d);
    CHECK(whole.ok);
    auto with = [&](void (*change)(render::Options&)) {
        render::Options o;
        change(o);
        return Encoded(r, p, pass, d, o);
    };
    // each group off removes its registers and packets, and only its
    {
        Encoded e = with([](render::Options& o) { o.batchStart = false; });
        CHECK(e.ok);
        CHECK_EQ(e.reg(REG_A6XX_SP_FLOAT_CNTL), Encoded::kNone);
        CHECK_EQ(e.find(CP_SET_DRAW_STATE), size_t(-1));
        CHECK_EQ(e.reg(REG_A6XX_SP_TP_BORDER_COLOR_BASE_ADDR), Encoded::kNone);
        CHECK_EQ(e.writes(REG_A6XX_RB_ALPHA_CONTROL), 1u);   // blendZsa's alone
        CHECK_EQ(e.reg(REG_A6XX_RB_CCU_CNTL), a6xx::rbCcuCntlSysmem(a6xx::chip()));   // ccuCntl is its own group
        CHECK(e.stream.size() < whole.stream.size());
    }
    {
        Encoded e = with([](render::Options& o) { o.ccuCntl = false; });
        CHECK(e.ok);
        CHECK_EQ(e.reg(REG_A6XX_RB_CCU_CNTL), Encoded::kNone);
    }
    {
        Encoded e = with([](render::Options& o) { o.ccuConcurrentResolve = true; });
        CHECK_EQ(e.reg(REG_A6XX_RB_CCU_CNTL), a6xx::rbCcuCntlSysmem(a6xx::chip()) | 4u);   // 0x10000004 / 0x08000004
    }
    {
        Encoded e = with([](render::Options& o) { o.passBegin = false; });
        CHECK(e.ok);
        CHECK_EQ(e.reg(REG_A6XX_GRAS_SC_WINDOW_SCISSOR_BR), Encoded::kNone);
        CHECK_EQ(e.reg(REG_A6XX_GRAS_BIN_CONTROL), Encoded::kNone);
        CHECK_EQ(e.find(CP_SET_VISIBILITY_OVERRIDE), size_t(-1));
        CHECK_EQ(e.find(CP_SKIP_IB2_ENABLE_GLOBAL), size_t(-1));
        CHECK(e.find(CP_SET_MARKER) != size_t(-1));   // the marker is its own switch
    }
    {
        Encoded e = with([](render::Options& o) { o.binControlLrzFeedback = true; });
        // (redfin) the switch is honoured only on a chip with lrz feedback: the A620 keeps fd6's 0x00c00000
        const uint32_t want = a6xx::chip().hasLrzFeedback ? 0x03c00000u : 0x00c00000u;
        CHECK_EQ(e.reg(REG_A6XX_GRAS_BIN_CONTROL), want);
        CHECK_EQ(e.reg(REG_A6XX_RB_BIN_CONTROL), want);
    }
    {
        Encoded e = with([](render::Options& o) { o.marker = false; });
        CHECK_EQ(e.find(CP_SET_MARKER), size_t(-1));
        CHECK(e.find(CP_SET_VISIBILITY_OVERRIDE) != size_t(-1));
    }
    {
        Encoded e = with([](render::Options& o) { o.zsNone = false; });
        CHECK_EQ(e.reg(REG_A6XX_RB_DEPTH_BUFFER_INFO), Encoded::kNone);
        CHECK_EQ(e.reg(REG_A6XX_RB_STENCIL_INFO), Encoded::kNone);
    }
    {
        Encoded e = with([](render::Options& o) { o.mrt = false; });
        CHECK_EQ(e.reg(regRbMrt(REG_A6XX_RB_MRT_BUF_INFO, 0)), Encoded::kNone);
        CHECK_EQ(e.reg(regSpFsMrtReg(0)), Encoded::kNone);
        CHECK_EQ(e.reg(REG_A6XX_GRAS_LRZ_MRT_BUF_INFO_0), Encoded::kNone);
        CHECK_EQ(e.reg(REG_A6XX_RB_SRGB_CNTL), Encoded::kNone);
    }
    {
        Encoded e = with([](render::Options& o) { o.msaaOff = false; });
        CHECK_EQ(e.reg(REG_A6XX_RB_DEST_MSAA_CNTL), Encoded::kNone);
        CHECK_EQ(e.reg(REG_A6XX_RB_BLIT_GMEM_MSAA_CNTL), Encoded::kNone);
    }
    {
        Encoded e = with([](render::Options& o) { o.renderCntl = false; });
        CHECK_EQ(e.reg(REG_A6XX_RB_RENDER_CNTL), Encoded::kNone);
        Encoded z = with([](render::Options& o) { o.renderCntlZero = true; });
        CHECK_EQ(z.reg(REG_A6XX_RB_RENDER_CNTL), 0u);
    }
    {
        Encoded e = with([](render::Options& o) { o.lrzOff = false; });
        CHECK_EQ(e.writes(REG_A6XX_GRAS_LRZ_CNTL), 2u);   // the static table's two remain
        CHECK_EQ(e.reg(REG_A6XX_GRAS_LRZ_BUFFER_PITCH), Encoded::kNone);
        size_t lrz = e.findEvent(LRZ_FLUSH);
        CHECK(lrz > e.find(CP_DRAW_INDX_OFFSET));   // only the tail's LRZ_FLUSH is left
    }
    {
        Encoded e = with([](render::Options& o) { o.programConfig = false; });
        CHECK_EQ(e.reg(REG_A6XX_HLSQ_VS_CNTL), Encoded::kNone);
        CHECK_EQ(e.reg(REG_A6XX_SP_FS_CONFIG), Encoded::kNone);
        CHECK_EQ(e.writes(REG_A6XX_HLSQ_INVALIDATE_CMD), 1u);   // the batch start's alone
    }
    {
        Encoded e = with([](render::Options& o) { o.programVs = false; });
        CHECK_EQ(e.reg(REG_A6XX_SP_VS_CTRL_REG0), Encoded::kNone);
        CHECK_EQ(e.findLoad(CP_LOAD_STATE6_GEOM, ST6_SHADER, SB6_VS_SHADER), size_t(-1));
        CHECK(e.findLoad(CP_LOAD_STATE6_FRAG, ST6_SHADER, SB6_FS_SHADER) != size_t(-1));
        Encoded f = with([](render::Options& o) { o.programFs = false; });
        CHECK_EQ(f.reg(REG_A6XX_SP_FS_CTRL_REG0), Encoded::kNone);
        CHECK_EQ(f.findLoad(CP_LOAD_STATE6_FRAG, ST6_SHADER, SB6_FS_SHADER), size_t(-1));
    }
    {
        Encoded e = with([](render::Options& o) { o.vfd = false; });
        CHECK_EQ(e.reg(REG_A6XX_VFD_CONTROL_1), Encoded::kNone);
        CHECK_EQ(e.reg(REG_A6XX_PC_RESTART_INDEX), Encoded::kNone);
        CHECK_EQ(e.writes(REG_A6XX_PC_MULTIVIEW_CNTL), 1u);   // the static table's
    }
    {
        Encoded e = with([](render::Options& o) { o.vpc = false; });
        CHECK_EQ(e.reg(REG_A6XX_VPC_VS_PACK), Encoded::kNone);
        CHECK_EQ(e.reg(regSpVsOutReg(0)), Encoded::kNone);
        CHECK_EQ(e.reg(regVpcVaryingInterpMode(7)), Encoded::kNone);
    }
    {
        Encoded e = with([](render::Options& o) { o.fsInputs = false; });
        CHECK_EQ(e.reg(REG_A6XX_HLSQ_CONTROL_3_REG), Encoded::kNone);
        CHECK_EQ(e.reg(REG_A6XX_VPC_CNTL_0), Encoded::kNone);
        CHECK_EQ(e.reg(regVpcVarDisable(3)), Encoded::kNone);
        CHECK_EQ(e.writes(REG_A6XX_HLSQ_CONTROL_5_REG), 1u);   // the static table's
    }
    {
        Encoded e = with([](render::Options& o) { o.fsOutputs = false; });
        CHECK_EQ(e.reg(regSpFsOutputReg(0)), Encoded::kNone);
        CHECK_EQ(e.reg(REG_A6XX_RB_RENDER_COMPONENTS), Encoded::kNone);
    }
    {
        Encoded e = with([](render::Options& o) { o.rast = false; });
        CHECK_EQ(e.reg(REG_A6XX_GRAS_SU_CNTL), Encoded::kNone);
        CHECK_EQ(e.reg(REG_A6XX_GRAS_CL_CNTL), Encoded::kNone);
        CHECK_EQ(e.writes(REG_A6XX_GRAS_SC_CNTL), 1u);   // the static table's
    }
    {
        Encoded e = with([](render::Options& o) { o.viewportScissor = false; });
        CHECK_EQ(e.reg(REG_A6XX_GRAS_CL_VPORT_XOFFSET), Encoded::kNone);
        CHECK_EQ(e.reg(REG_A6XX_GRAS_CL_GUARDBAND_CLIP_ADJ), Encoded::kNone);
        CHECK_EQ(e.reg(REG_A6XX_GRAS_SC_SCREEN_SCISSOR_TL), Encoded::kNone);
    }
    {
        Encoded e = with([](render::Options& o) { o.blendZsa = false; });
        CHECK_EQ(e.reg(REG_A6XX_RB_BLEND_CNTL), Encoded::kNone);
        CHECK_EQ(e.reg(regRbMrt(REG_A6XX_RB_MRT_CONTROL, 0)), Encoded::kNone);
        CHECK_EQ(e.reg(REG_A6XX_RB_Z_BOUNDS_MAX), Encoded::kNone);
    }
    {
        Encoded e = with([](render::Options& o) { o.visCullUse = true; });
        CHECK_EQ(e.stream.words()[e.find(CP_DRAW_INDX_OFFSET) + 1], 0x184u);
    }
    {
        Encoded e = with([](render::Options& o) { o.tailCcuFlush = false; });
        CHECK_EQ(e.findEvent(PC_CCU_FLUSH_COLOR_TS), size_t(-1));
        CHECK_EQ(e.find(CP_WAIT_REG_MEM), size_t(-1));
        CHECK(e.findEvent(CACHE_FLUSH_TS) != size_t(-1));
    }
    {
        Encoded e = with([](render::Options& o) { o.tailLrzFlush = false; });
        CHECK(e.findEvent(LRZ_FLUSH) < e.find(CP_DRAW_INDX_OFFSET));   // the begin's stays, the tail's goes
        size_t dr = e.find(CP_DRAW_INDX_OFFSET);
        bool after = false;
        for (size_t i = dr; i < e.stream.size();) {
            pm4::Header h = pm4::decode(e.stream.words()[i]);
            after = after || (h.kind == pm4::Header::kCommand && h.opcode == CP_EVENT_WRITE && (e.stream.words()[i + 1] & CP_EVENT_WRITE_0_EVENT__MASK) == LRZ_FLUSH);
            i += 1 + h.count;
        }
        CHECK(!after);
    }
    {
        Encoded e = with([](render::Options& o) { o.tailCacheFlush = false; });
        CHECK_EQ(e.findEvent(CACHE_FLUSH_TS), size_t(-1));
        CHECK_EQ(e.find(CP_WAIT_MEM_GTE), size_t(-1));
    }
    {
        Encoded e = with([](render::Options& o) { o.tailRbDone = true; });
        size_t rb = e.findEvent(RB_DONE_TS);
        CHECK(rb != size_t(-1));
        CHECK_EQ(e.stream.words()[rb + 2], uint32_t(e.table->gpuAddress() + render::kTableTimestampsAt + 8));
        CHECK_EQ(e.stream.words()[rb + 4], 3u);
        CHECK(e.findEvent(PC_CCU_FLUSH_COLOR_TS) < rb && rb < e.findEvent(CACHE_FLUSH_TS));
    }
    {
        Encoded e = with([](render::Options& o) { o.tailTimestampBit = true; });
        size_t ccu = e.findEvent(PC_CCU_FLUSH_COLOR_TS);
        CHECK((e.stream.words()[ccu + 1] & CP_EVENT_WRITE_0_TIMESTAMP) != 0);
        CHECK((whole.stream.words()[whole.findEvent(PC_CCU_FLUSH_COLOR_TS) + 1] & CP_EVENT_WRITE_0_TIMESTAMP) == 0);
    }
    // the draw's own knobs: a half viewport, a scissor, a vertex start, a strip, a 48x20 target
    {
        Draw half = d;
        half.viewport = Viewport{0, 0, 32, 64, 0, 1};
        Encoded e(r, p, pass, half);
        CHECK(e.ok);
        size_t vp = e.findReg(REG_A6XX_GRAS_CL_VPORT_XOFFSET);
        CHECK_EQ(e.stream.words()[vp], 0x41800000u);       // x offset 16
        CHECK_EQ(e.stream.words()[vp + 1], 0x41800000u);   // x scale 16
        CHECK_EQ(e.stream.words()[vp + 2], 0x42000000u);   // y offset 32
        CHECK_EQ(e.stream.words()[vp + 3], 0xc2000000u);   // y scale -32
        CHECK_EQ(e.reg(REG_A6XX_GRAS_SC_VIEWPORT_SCISSOR_TL + 1), 0x003f001fu);
        CHECK_EQ(e.reg(REG_A6XX_GRAS_SC_SCREEN_SCISSOR_TL + 1), 0x003f003fu);   // the scissor stays the whole target
        CHECK_EQ(e.reg(REG_A6XX_GRAS_CL_GUARDBAND_CLIP_ADJ), 0x0007fdffu);       // 16/16: still MAX_GB (exponent 11)
        Draw sc = d;
        sc.scissor = Scissor{8, 4, 16, 32};
        Encoded s(r, p, pass, sc);
        CHECK(s.ok);
        CHECK_EQ(s.reg(REG_A6XX_GRAS_SC_SCREEN_SCISSOR_TL), 0x00040008u);
        CHECK_EQ(s.reg(REG_A6XX_GRAS_SC_SCREEN_SCISSOR_TL + 1), 0x00230017u);
        Draw from3 = d;
        from3.vertexStart = 3;
        Encoded f(r, p, pass, from3);
        CHECK_EQ(f.reg(REG_A6XX_VFD_INDEX_OFFSET), 3u);
        Draw strip = d;
        strip.primitive = Primitive::kTriangleStrip;
        strip.vertexCount = 4;
        Encoded st(r, p, pass, strip);
        CHECK_EQ(st.stream.words()[st.find(CP_DRAW_INDX_OFFSET) + 1], 0x86u);   // DI_PT_TRISTRIP 6
        CHECK_EQ(st.stream.words()[st.find(CP_DRAW_INDX_OFFSET) + 3], 4u);
        auto small = target(r, 48, 20);
        RenderPass sp;
        sp.color0 = small.get();
        Encoded o(r, p, sp, wholeDraw(3, 48, 20));
        CHECK(o.ok);
        CHECK_EQ(o.reg(REG_A6XX_GRAS_SC_WINDOW_SCISSOR_BR), 0x0013002fu);
        CHECK_EQ(o.reg(regRbMrt(REG_A6XX_RB_MRT_PITCH, 0)), 4u);
        CHECK_EQ(o.reg(regRbMrt(REG_A6XX_RB_MRT_ARRAY_PITCH, 0)), 0x80u);
        size_t ovp = o.findReg(REG_A6XX_GRAS_CL_VPORT_XOFFSET);
        CHECK_EQ(o.stream.words()[ovp], 0x41c00000u);       // 24
        CHECK_EQ(o.stream.words()[ovp + 2], 0x41200000u);   // 10
        CHECK_EQ(o.stream.words()[ovp + 3], 0xc1200000u);   // -10
        // an sRGB target sets both sRGB bits; a BGRA one the swap
        auto srgb = target(r, 64, 64, kTextureUsageRenderTarget, PixelFormat::kBGRA8UnormSrgb);
        RenderPass sg;
        sg.color0 = srgb.get();
        Encoded g(r, p, sg, d);
        CHECK(g.ok);
        CHECK_EQ(g.reg(REG_A6XX_RB_SRGB_CNTL), 1u);
        CHECK_EQ(g.reg(REG_A6XX_SP_SRGB_CNTL), 1u);
        CHECK_EQ(g.reg(regRbMrt(REG_A6XX_RB_MRT_BUF_INFO, 0)), 0x2030u);
    }
}

// --- draws that complete on the fake, read back through lastDraw --------------------------------------------------------

namespace {
// one draw through CommandBuffer::draw, committed and waited for; the command buffer is returned for its status and error
std::shared_ptr<CommandBuffer> drawOnce(Rig& r, const Program& p, const RenderPass& pass, const Draw& d, const render::Options& o = render::Options{},
                                        const Bindings& vsb = Bindings{}, const Bindings& fsb = Bindings{}) {
    auto cb = r.queue->commandBuffer();
    if (cb->draw(p, pass, d, vsb, fsb, o)) {
        cb->commit();
        cb->waitUntilCompleted();
    }
    return cb;
}

bool allWords(const Texture& t, uint32_t value) {
    auto* w = static_cast<const uint32_t*>(t.contents());
    for (uint64_t i = 0; i < t.buffer()->length() / 4; i++) {
        if (w[i] != value) return false;
    }
    return true;
}

void fillWords(const Texture& t, uint32_t value) {
    auto* w = static_cast<uint32_t*>(t.contents());
    for (uint64_t i = 0; i < t.buffer()->length() / 4; i++) w[i] = value;
}
}  // namespace

TEST(a_draw_of_tri_flat_holds_together_and_the_fake_does_not_rasterize_it) {
    Rig r;
    auto t = target(r);
    fillWords(*t, 0xa5a5a5a5u);
    RenderPass pass;
    pass.color0 = t.get();
    auto cb = drawOnce(r, flatProgram(), pass, wholeDraw());
    CHECK(cb->error().empty());
    if (!cb->error().empty()) std::printf("       %s\n", cb->error().c_str());
    CHECK(cb->status() == CommandBuffer::kCompleted);
    FakeGpu::Stats s = r.fake->stats();
    CHECK_EQ(s.faults, 0u);
    CHECK_EQ(s.submits, 1u);
    CHECK_EQ(s.draws, 1u);
    CHECK_EQ(s.dispatches, 0u);
    const FakeGpu::Draw& d = s.lastDraw;
    CHECK_EQ(d.primType, 4u);        // DI_PT_TRILIST
    CHECK_EQ(d.sourceSelect, 2u);    // DI_SRC_SEL_AUTO_INDEX
    CHECK_EQ(d.visCull, 0u);         // IGNORE_VISIBILITY
    CHECK_EQ(d.numInstances, 1u);
    CHECK_EQ(d.numIndices, 3u);
    CHECK_EQ(d.vsProgram % 128, 0u);
    CHECK_EQ(d.fsProgram % 128, 0u);
    CHECK(d.vsProgram != d.fsProgram);
    CHECK_EQ(d.vsInstrlen, 1u);
    CHECK_EQ(d.fsInstrlen, 1u);
    CHECK_EQ(d.vsConstlen, 8u);
    CHECK_EQ(d.fsConstlen, 0u);
    CHECK_EQ(d.vsConsts.size(), size_t(1));   // tri_flat_vs's immediates: one vec4 at 1, direct
    CHECK_EQ(d.vsConsts[0].dstOffVec4, 1u);
    CHECK_EQ(d.vsConsts[0].units, 1u);
    CHECK(d.vsConsts[0].direct);
    CHECK_EQ(d.fsConsts.size(), size_t(0));
    // the target as the registers name it, against the Texture
    CHECK_EQ(d.mrtFormat, 48u);
    CHECK_EQ(d.mrtSwap, 0u);
    CHECK_EQ(d.mrtTileMode, 0u);
    CHECK_EQ(d.mrtPitch, uint32_t(t->bytesPerRow()));
    CHECK_EQ(d.mrtPitch, 256u);
    CHECK_EQ(d.mrtArrayPitch, uint32_t(t->buffer()->length()));
    CHECK_EQ(d.mrtBase, t->gpuAddress());
    CHECK_EQ(d.spFsMrtReg, 0x30u);
    CHECK_EQ(d.renderComponents, 0xfu);
    CHECK_EQ(d.fsRenderComponents, 0xfu);
    CHECK_EQ(d.mrtCount, 1u);
    for (int i = 0; i < 2; i++) {
        CHECK_EQ(d.windowScissor[i], 0u);
        CHECK_EQ(d.screenScissor[i], 0u);
        CHECK_EQ(d.viewportScissor[i], 0u);
        CHECK_EQ(d.windowScissor[2 + i], 63u);
        CHECK_EQ(d.screenScissor[2 + i], 63u);
        CHECK_EQ(d.viewportScissor[2 + i], 63u);
    }
    // the viewport's six floats, the y scale NEGATIVE
    CHECK(d.viewport[0] == 32.0f && d.viewport[1] == 32.0f && d.viewport[2] == 32.0f);
    CHECK(d.viewport[3] == -32.0f);
    CHECK(d.viewport[4] == 0.0f && d.viewport[5] == 1.0f);
    CHECK_EQ(d.vertexIdRegid, 0u);   // r0.x
    CHECK_EQ(d.vfdFetchCount, 0u);
    CHECK_EQ(d.vfdDecodeCount, 0u);
    CHECK_EQ(d.vertexIndexOffset, 0u);
    CHECK_EQ(d.positionLoc, 0u);
    CHECK_EQ(d.strideInVpc, 4u);
    CHECK_EQ(d.vsOutCount, 1u);
    CHECK_EQ(d.numNonPosVar, 0u);
    CHECK_EQ(d.spFsOutputReg0, 0u);   // r0.x
    CHECK(d.ccuFlushed && d.cacheFlushed);
    // the fake has no rasterizer: it says so here, so that nobody reads "completed" as "drawn"
    CHECK(allWords(*t, 0xa5a5a5a5u));
}

TEST(a_draw_of_tri_color_and_of_the_hand_built_pair_hold_together) {
    Rig r;
    auto t = target(r);
    RenderPass pass;
    pass.color0 = t.get();
    auto cb = drawOnce(r, colorProgram(), pass, wholeDraw(6));
    CHECK(cb->status() == CommandBuffer::kCompleted);
    if (!cb->error().empty()) std::printf("       %s\n", cb->error().c_str());
    FakeGpu::Stats s = r.fake->stats();
    CHECK_EQ(s.faults, 0u);
    CHECK_EQ(s.draws, 1u);
    CHECK_EQ(s.lastDraw.numIndices, 6u);
    CHECK_EQ(s.lastDraw.vsInstrlen, 2u);
    CHECK_EQ(s.lastDraw.positionLoc, 4u);
    CHECK_EQ(s.lastDraw.strideInVpc, 8u);
    CHECK_EQ(s.lastDraw.vsOutCount, 2u);
    CHECK_EQ(s.lastDraw.numNonPosVar, 4u);
    CHECK_EQ(s.lastDraw.spFsOutputReg0, 2u);   // r0.z
    CHECK_EQ(s.lastDraw.vsConsts.size(), size_t(1));
    // the hand-built pair, then a half viewport, a scissor, a vertex start and a strip, each its own command buffer
    auto h = drawOnce(r, handProgram(), pass, wholeDraw());
    CHECK(h->status() == CommandBuffer::kCompleted);
    CHECK_EQ(r.fake->stats().lastDraw.spFsOutputReg0, 0u);
    CHECK_EQ(r.fake->stats().lastDraw.vsConsts.size(), size_t(0));
    Draw half = wholeDraw();
    half.viewport = Viewport{0, 0, 32, 64, 0, 1};
    half.vertexStart = 3;
    half.scissor = Scissor{8, 4, 16, 32};
    half.primitive = Primitive::kTriangleStrip;
    half.vertexCount = 4;
    auto hv = drawOnce(r, flatProgram(), pass, half);
    CHECK(hv->status() == CommandBuffer::kCompleted);
    s = r.fake->stats();
    CHECK_EQ(s.faults, 0u);
    CHECK_EQ(s.draws, 3u);
    CHECK_EQ(s.lastDraw.primType, 6u);   // DI_PT_TRISTRIP
    CHECK_EQ(s.lastDraw.numIndices, 4u);
    CHECK_EQ(s.lastDraw.vertexIndexOffset, 3u);
    CHECK(s.lastDraw.viewport[0] == 16.0f && s.lastDraw.viewport[1] == 16.0f && s.lastDraw.viewport[2] == 32.0f && s.lastDraw.viewport[3] == -32.0f);
    CHECK_EQ(s.lastDraw.viewportScissor[2], 31u);
    CHECK_EQ(s.lastDraw.viewportScissor[3], 63u);
    CHECK_EQ(s.lastDraw.screenScissor[0], 8u);
    CHECK_EQ(s.lastDraw.screenScissor[1], 4u);
    CHECK_EQ(s.lastDraw.screenScissor[2], 23u);
    CHECK_EQ(s.lastDraw.screenScissor[3], 35u);
    // two passes in one command buffer: two draws, each flushed by its own tail
    auto two = r.queue->commandBuffer();
    CHECK(two->draw(flatProgram(), pass, wholeDraw(), Bindings{}, Bindings{}));
    CHECK(two->draw(flatProgram(), pass, wholeDraw(6), Bindings{}, Bindings{}));
    two->commit();
    two->waitUntilCompleted();
    CHECK(two->status() == CommandBuffer::kCompleted);
    CHECK_EQ(r.fake->stats().draws, 5u);
    CHECK_EQ(r.fake->stats().faults, 0u);
    // a 48x20 target: 192-byte rows at a pitch of 256, 20 rows counted to 24 inside the 8192-byte buffer
    auto small = target(r, 48, 20);
    RenderPass sp;
    sp.color0 = small.get();
    render::Options sysmem;
    sysmem.gmem = false;   // (the window checked is a sysmem pass's: a tile's is its bin)
    auto sm = drawOnce(r, flatProgram(), sp, wholeDraw(3, 48, 20), sysmem);
    CHECK(sm->status() == CommandBuffer::kCompleted);
    CHECK_EQ(r.fake->stats().lastDraw.windowScissor[2], 47u);
    CHECK_EQ(r.fake->stats().lastDraw.windowScissor[3], 19u);
    CHECK_EQ(r.fake->stats().lastDraw.mrtArrayPitch, 8192u);
    // the alternatives the bisect runs all hold together on the fake (what the hardware wants of them is the phone's)
    for (auto change : {+[](render::Options& o) { o.visCullUse = true; }, +[](render::Options& o) { o.binControlLrzFeedback = true; },
                        +[](render::Options& o) { o.ccuConcurrentResolve = true; }, +[](render::Options& o) { o.renderCntlZero = true; },
                        +[](render::Options& o) { o.tailRbDone = true; }, +[](render::Options& o) { o.batchStart = false; },
                        +[](render::Options& o) { o.tailLrzFlush = false; }, +[](render::Options& o) { o.lrzOff = false; },
                        +[](render::Options& o) { o.zsNone = false; }, +[](render::Options& o) { o.renderCntl = false; },
                        +[](render::Options& o) { o.rast = false; }, +[](render::Options& o) { o.vfd = false; },
                        +[](render::Options& o) { o.fsInputs = false; }}) {
        render::Options o;
        change(o);
        auto c = drawOnce(r, flatProgram(), pass, wholeDraw(), o);
        CHECK(c->status() == CommandBuffer::kCompleted);
        if (c->status() != CommandBuffer::kCompleted) std::printf("       %s\n", r.fake->stats().lastFault.c_str());
    }
    CHECK_EQ(r.fake->stats().faults, 0u);
    CHECK_EQ(r.fake->stats().lastDraw.visCull, 0u);
    auto v = drawOnce(r, flatProgram(), pass, wholeDraw(), [] { render::Options o; o.visCullUse = true; return o; }());
    CHECK(v->status() == CommandBuffer::kCompleted);
    CHECK_EQ(r.fake->stats().lastDraw.visCull, 1u);
}

// --- the fake can fail: one class of fault at a time, a mutation twin per check -----------------------------------------------

namespace {
bool has(const std::string& text, const char* part) { return text.find(part) != std::string::npos; }

// WORDS run raw: the fault the fake stopped on (and a check that it did stop)
std::string faultOf(Rig& r, const std::vector<uint32_t>& words) {
    uint32_t faultsBefore = r.fake->stats().faults;
    Raw raw(r);
    int e = raw.submit(words);
    CHECK_EQ(e, ETIMEDOUT);
    CHECK_EQ(r.fake->stats().faults, faultsBefore + 1);
    return r.fake->stats().lastFault;
}

// the flat draw encoded over a fresh rig, with its words as a vector to mutate
struct Twin {
    explicit Twin(const render::Options& o = render::Options{}) : t(target(r)), pass(), e(r, flatProgram(), (pass.color0 = t.get(), pass), wholeDraw(), o) {
        CHECK(e.ok);
        words = e.stream.words();
    }
    // the value word of register REG in the stream, asserting it is there
    uint32_t& at(uint32_t reg) {
        size_t i = e.findReg(reg);
        CHECK(i != size_t(-1));
        return words[i == size_t(-1) ? 0 : i];
    }
    std::string fault() { return faultOf(r, words); }
    Rig r;
    std::shared_ptr<Texture> t;
    RenderPass pass;
    Encoded e;
    std::vector<uint32_t> words;
};
}  // namespace

TEST(the_fake_accepts_the_unmutated_flat_draw_raw) {
    // the twins below start from this stream: it must pass as it is, or every refusal below would pass for the wrong reason
    Twin w;
    Raw raw(w.r);
    CHECK_EQ(raw.submit(w.words), 0);
    CHECK_EQ(w.r.fake->stats().faults, 0u);
    CHECK_EQ(w.r.fake->stats().draws, 1u);
    // the pass's table was written by the tail's two events (the values their waits read): 1 by the CCU flush, 2 by the cache flush
    CHECK_EQ(w.e.tableWords()[0], 1u);
    CHECK_EQ(w.e.tableWords()[1], 2u);
    CHECK_EQ(w.e.tableWords()[2], 0u);   // RB_DONE_TS's word, off by default
}

TEST(the_fake_refuses_a_draw_packet_that_is_not_the_three_word_triangle_form) {
    using namespace a6xx;
    {
        // the 7-word form pointing at no index buffer: outside every buffer
        Twin w;
        size_t dr = w.e.find(CP_DRAW_INDX_OFFSET);
        std::vector<uint32_t> seven = {drawIndxOffset0(DI_PT_TRILIST, DI_SRC_SEL_DMA, IGNORE_VISIBILITY) | CP_DRAW_INDX_OFFSET_0_INDEX_SIZE(INDEX4_SIZE_16_BIT),
                                       1, 3, 0, 0, 0, 3};
        w.words.erase(w.words.begin() + dr, w.words.begin() + dr + 4);
        w.words.insert(w.words.begin() + dr, pm4::type7(CP_DRAW_INDX_OFFSET, 7));
        w.words.insert(w.words.begin() + dr + 1, seven.begin(), seven.end());
        CHECK(has(w.fault(), "an indexed draw of 3 indices from 0, MAX_INDICES 3, FIRST_INDX 0: outside every buffer, misaligned, or more than the buffer holds"));
    }
    {
        Twin w;
        size_t dr = w.e.find(CP_DRAW_INDX_OFFSET);
        w.words.erase(w.words.begin() + dr, w.words.begin() + dr + 4);
        std::vector<uint32_t> five = {pm4::type7(CP_DRAW_INDX_OFFSET, 5), drawIndxOffset0(DI_PT_TRILIST, DI_SRC_SEL_DMA, IGNORE_VISIBILITY), 1, 3, 0, 0};
        w.words.insert(w.words.begin() + dr, five.begin(), five.end());
        CHECK(has(w.fault(), "CP_DRAW_INDX_OFFSET of 5 words"));
    }
    {
        Twin w;
        w.words[w.e.find(CP_DRAW_INDX_OFFSET) + 1] = drawIndxOffset0(DI_PT_POINTLIST, DI_SRC_SEL_AUTO_INDEX, IGNORE_VISIBILITY);
        CHECK(has(w.fault(), "a draw of primitive type 9: triangle lists (4) and strips (6) and line lists (2) and strips (3) are what this GPU model runs"));
    }
    {
        Twin w;
        w.words[w.e.find(CP_DRAW_INDX_OFFSET) + 1] = drawIndxOffset0(DI_PT_TRILIST, DI_SRC_SEL_DMA, IGNORE_VISIBILITY);
        CHECK(has(w.fault(), "a draw whose indices come from source 0 in a 3-word packet: AUTO_INDEX (2) takes 3 words, DMA (0) 7"));
    }
    {
        Twin w;
        w.words[w.e.find(CP_DRAW_INDX_OFFSET) + 2] = 0;
        CHECK(has(w.fault(), "a draw of 0 instances"));
    }
    {
        Twin w;
        w.words[w.e.find(CP_DRAW_INDX_OFFSET) + 3] = 0;
        CHECK(has(w.fault(), "a draw of 0 vertices"));
    }
}

TEST(the_fake_refuses_a_draw_outside_a_begun_sysmem_pass) {
    using namespace a6xx;
    {
        render::Options o;
        o.marker = false;
        Twin w(o);
        CHECK(has(w.fault(), "a draw before CP_SET_MARKER RM6_DIRECT_RENDER: the sysmem pass was not begun in this submission"));
    }
    {
        Twin w;
        w.at(REG_A6XX_GRAS_BIN_CONTROL) = binControl(RENDERING_PASS, BUFFERS_IN_GMEM, LRZ_FEEDBACK_NONE, 64, 64);
        CHECK(has(w.fault(), "GRAS_BIN_CONTROL 0x402: a draw outside a sysmem pass (BUFFERS_IN_SYSMEM, no bins, RENDERING_PASS): GMEM rendering is not what this GPU model runs"));
    }
    {
        Twin w;
        w.at(REG_A6XX_RB_BIN_CONTROL) = binControl(BINNING_PASS, BUFFERS_IN_SYSMEM, LRZ_FEEDBACK_NONE);
        CHECK(has(w.fault(), "RB_BIN_CONTROL 0xc40000: a draw outside a sysmem pass"));
    }
    {
        render::Options o;
        o.passBegin = false;   // the marker alone, no BIN_CONTROL: the registers' power-up zeros say GMEM
        Twin w(o);
        CHECK(has(w.fault(), "GRAS_BIN_CONTROL 0: a draw outside a sysmem pass"));
    }
}

TEST(the_fake_refuses_a_draw_whose_stages_do_not_hold_together) {
    using namespace a6xx;
    {
        Twin w;
        w.at(REG_A6XX_HLSQ_VS_CNTL) = 0;
        CHECK(has(w.fault(), "a draw with the vertex stage not enabled in both HLSQ_xS_CNTL and SP_xS_CONFIG"));
    }
    {
        Twin w;
        w.at(REG_A6XX_SP_FS_CONFIG) = 0;
        CHECK(has(w.fault(), "a draw with the fragment stage not enabled in both HLSQ_xS_CNTL and SP_xS_CONFIG"));
    }
    {
        Twin w;
        w.at(REG_A6XX_SP_HS_CONFIG) = 0x100;
        CHECK(has(w.fault(), "a geometry or tessellation stage enabled (HLSQ_HS/DS/GS_CNTL or SP_HS/DS/GS_CONFIG not 0): not served"));
    }
    {
        render::Options o;
        o.programConfig = false;
        Twin w(o);
        CHECK(has(w.fault(), "a draw with the vertex stage not enabled"));
    }
    {
        Twin w;
        w.at(REG_A6XX_SP_VS_INSTRLEN) = 0;
        CHECK(has(w.fault(), "a draw with the vertex stage's SP_xS_INSTRLEN 0"));
    }
    {
        Twin w;
        w.at(REG_A6XX_SP_FS_OBJ_START) += 32;   // 32-aligned, as the XML allows, is not the 128 the preload unit wants
        CHECK(has(w.fault(), "the fragment program at SP_xS_OBJ_START"));
        CHECK(has(w.r.fake->stats().lastFault, "outside every buffer or not 128-byte aligned"));
    }
    {
        Twin w;
        w.at(REG_A6XX_SP_VS_OBJ_START + 1) = 0x7;   // a high word that no buffer has
        CHECK(has(w.fault(), "the vertex program at SP_xS_OBJ_START 0x7"));
    }
    {
        Twin w;
        size_t load = w.e.findLoad(CP_LOAD_STATE6_GEOM, ST6_SHADER, SB6_VS_SHADER);
        w.words[load + 2] += 128;   // preloaded from 128 bytes further into the same page
        CHECK(has(w.fault(), "a draw without the vertex program preloaded from where SP_xS_OBJ_START points (ST6_SHADER into its own block, by its own opcode)"));
    }
    {
        Twin w;
        size_t load = w.e.findLoad(CP_LOAD_STATE6_FRAG, ST6_SHADER, SB6_FS_SHADER);
        w.words[load + 1] = loadState6_0(0, ST6_SHADER, SS6_INDIRECT, SB6_FS_SHADER, 2);
        CHECK(has(w.fault(), "a preload of 2 units for a fragment program of 1"));
    }
    {
        Twin w;
        size_t load = w.e.findLoad(CP_LOAD_STATE6_GEOM, ST6_SHADER, SB6_VS_SHADER);
        w.words[load] = pm4::type7(CP_LOAD_STATE6_FRAG, 3);   // the VS's program by the FS's opcode
        CHECK(has(w.fault(), "CP_LOAD_STATE6_FRAG for state block 8: the vertex stage's loads go by CP_LOAD_STATE6_GEOM (tu6_stage2opcode)"));
    }
    {
        Twin w;
        size_t load = w.e.findLoad(CP_LOAD_STATE6_FRAG, ST6_SHADER, SB6_FS_SHADER);
        w.words[load] = pm4::type7(CP_LOAD_STATE6_GEOM, 3);
        CHECK(has(w.fault(), "CP_LOAD_STATE6_GEOM for state block 12: the fragment stage's loads go by CP_LOAD_STATE6_FRAG (tu6_stage2opcode)"));
    }
    {
        Twin w;
        size_t imm = w.e.findLoad(CP_LOAD_STATE6_GEOM, ST6_CONSTANTS, SB6_VS_SHADER);
        w.words[imm + 1] = loadState6_0(8, ST6_CONSTANTS, SS6_DIRECT, SB6_VS_SHADER, 1);   // at vec4 8 of a constlen of 8
        CHECK(has(w.fault(), "vertex constants at vec4 8, 1 of them: past the stage's constlen of 8"));
    }
    {
        Twin w;
        w.at(REG_A6XX_HLSQ_FS_CNTL_0) = hlsqFsCntl0(THREAD128, false);
        CHECK(has(w.fault(), "SP_FS_CTRL_REG0 and HLSQ_FS_CNTL_0 disagree about the fragment thread size"));
    }
    {
        render::Options o;
        o.programVs = false;
        Twin w(o);
        CHECK(has(w.fault(), "a draw with the vertex stage's SP_xS_INSTRLEN 0"));
    }
}

TEST(the_fake_refuses_a_draw_whose_target_does_not_hold_together) {
    using namespace a6xx;
    {
        Twin w;
        w.at(regRbMrt(REG_A6XX_RB_MRT_BUF_INFO, 0)) = 0x7f;
        CHECK(has(w.fault(), "RB_MRT_BUF_INFO[0]: COLOR_FORMAT 127 is not one this GPU model knows"));
    }
    {
        Twin w;
        w.at(regRbMrt(REG_A6XX_RB_MRT_BUF_INFO, 0)) = rbMrtBufInfo(FMT6_8_8_8_8_UNORM, a6xx_tile_mode(3), WZYX);   // TILE6_3 (a6xx.xml.h:60), which the enum here does not name
        CHECK(has(w.fault(), "RB_MRT_BUF_INFO[0]: tile mode 3 without its FLAG_MRTS bit"));   // (redfin ws-hm-ubwc: a UBWC target needs its bit)
    }
    {
        Twin w;
        w.at(regRbMrt(REG_A6XX_RB_MRT_PITCH, 0)) = 2;   // 128 bytes
        CHECK(has(w.fault(), "RB_MRT_PITCH[0] 128 bytes for rows of 64 pixels of 4 bytes and 1 sample(s): shorter than a row"));
    }
    {
        Twin w;
        w.at(regRbMrt(REG_A6XX_RB_MRT_BASE, 0)) += 32;
        CHECK(has(w.fault(), "RB_MRT[0]: 64 rows (64 counted) of 256 bytes at"));
        CHECK(has(w.r.fake->stats().lastFault, "outside every buffer or not 64-byte aligned"));
    }
    {
        Twin w;
        w.at(regRbMrt(REG_A6XX_RB_MRT_BASE, 0)) += 64 * 4;   // 64 rows from 256 bytes in run past the 16384-byte buffer
        CHECK(has(w.fault(), "outside every buffer or not 64-byte aligned"));
    }
    {
        Twin w;
        w.at(regRbMrt(REG_A6XX_RB_MRT_BASE, 0) + 1) = 0x7;
        CHECK(has(w.fault(), "RB_MRT[0]: 64 rows (64 counted) of 256 bytes at 0x7"));
    }
    {
        Twin w;
        w.at(regSpFsMrtReg(0)) = spFsMrtReg(FMT6_32_FLOAT, false, false);
        CHECK(has(w.fault(), "SP_FS_MRT_REG[0] names format 74, RB_MRT_BUF_INFO 48"));
    }
    {
        Twin w;
        w.at(REG_A6XX_GRAS_LRZ_MRT_BUF_INFO_0) = 74;
        CHECK(has(w.fault(), "GRAS_LRZ_MRT_BUF_INFO_0 names format 74, RB_MRT_BUF_INFO[0] 48"));
    }
    {
        Twin w;
        w.at(regRbMrt(REG_A6XX_RB_MRT_BASE_GMEM, 0)) = 0x1000;
        CHECK(has(w.fault(), "RB_MRT_BASE_GMEM[0] is 0x1000: a sysmem draw has no GMEM base"));
    }
    {
        render::Options o;
        o.mrt = false;
        Twin w(o);
        CHECK(has(w.fault(), "RB_MRT_BUF_INFO[0]: COLOR_FORMAT 0 is not one this GPU model knows"));
    }
    // a draw into a 48x20 target whose window scissor says 128 rows: 32768 bytes of rows run past the texture's one
    // 16 KiB page (8192 bytes of layout, rounded to the phone's page by Gpu::newBo)
    {
        Rig r;
        auto small = target(r, 48, 20);
        RenderPass sp;
        sp.color0 = small.get();
        Encoded e(r, flatProgram(), sp, wholeDraw(3, 48, 20));
        CHECK(e.ok);
        std::vector<uint32_t> words = e.stream.words();
        words[e.findReg(REG_A6XX_GRAS_SC_WINDOW_SCISSOR_BR)] = regXY(47, 127);
        CHECK(has(faultOf(r, words), "RB_MRT[0]: 128 rows (128 counted) of 256 bytes at"));
    }
}

TEST(the_fake_refuses_a_draw_whose_fragment_output_path_is_broken) {
    using namespace a6xx;
    {
        Twin w;
        w.at(REG_A6XX_SP_FS_OUTPUT_CNTL1) = 2;
        CHECK(has(w.fault(), "SP_FS_OUTPUT_CNTL1.MRT 2 and RB_FS_OUTPUT_CNTL1.MRT 1: 1 to 8 targets, the same in both"));
    }
    {
        Twin w;
        // no register and still four components: the RB would write what an unset register holds
        w.at(regSpFsOutputReg(0)) = spFsOutputReg(kRegidNone, false);
        CHECK(has(w.fault(), "RENDER_COMPONENTS 0xf (SP) and 0xf (RB): RT0 is written by no register and must name no component"));
    }
    {
        Twin w;
        w.at(REG_A6XX_RB_RENDER_COMPONENTS) = 0x7;
        CHECK(has(w.fault(), "RENDER_COMPONENTS 0xf (SP) and 0x7 (RB): RT0 needs all four components in both"));
    }
    {
        // a write mask of none is Metal's to ask for (MTLColorWriteMaskNone): the draw writes nothing, and is no fault
        Twin w;
        w.at(regRbMrt(REG_A6XX_RB_MRT_CONTROL, 0)) = 0;
        Raw raw(w.r);
        CHECK_EQ(raw.submit(w.words), 0);
        CHECK_EQ(w.r.fake->stats().lastDraw.mrtControl, 0u);
    }
    {
        Twin w;
        w.at(regRbMrt(REG_A6XX_RB_MRT_CONTROL, 0)) |= A6XX_RB_MRT_CONTROL_BLEND;   // BLEND without BLEND2, and the two ENABLE_BLENDs off
        CHECK(has(w.fault(), "the blend of target 0 is on in some of RB_MRT_CONTROL (0x781: BLEND and BLEND2)"));
    }
    {
        Twin w;
        w.at(regRbMrt(REG_A6XX_RB_MRT_CONTROL, 0)) |= A6XX_RB_MRT_CONTROL_BLEND | A6XX_RB_MRT_CONTROL_BLEND2;
        w.at(REG_A6XX_SP_BLEND_CNTL) |= 1;
        w.at(REG_A6XX_RB_BLEND_CNTL) |= 1;
        w.at(regRbMrt(REG_A6XX_RB_MRT_BLEND_CONTROL, 0)) = A6XX_RB_MRT_BLEND_CONTROL_RGB_SRC_FACTOR(adreno_rb_blend_factor(2));
        CHECK(has(w.fault(), "names blend factor 2, which adreno_rb_blend_factor does not have"));
    }
    {
        Twin w;
        w.at(regRbMrt(REG_A6XX_RB_MRT_CONTROL, 0)) |= A6XX_RB_MRT_CONTROL_BLEND | A6XX_RB_MRT_CONTROL_BLEND2;
        w.at(REG_A6XX_SP_BLEND_CNTL) |= 1;
        w.at(REG_A6XX_RB_BLEND_CNTL) |= 1;
        w.at(regRbMrt(REG_A6XX_RB_MRT_BLEND_CONTROL, 0)) = A6XX_RB_MRT_BLEND_CONTROL_ALPHA_BLEND_OPCODE(a3xx_rb_blend_opcode(5)) |
                                                          A6XX_RB_MRT_BLEND_CONTROL_RGB_SRC_FACTOR(FACTOR_ONE) | A6XX_RB_MRT_BLEND_CONTROL_ALPHA_SRC_FACTOR(FACTOR_ONE);
        CHECK(has(w.fault(), "names a blend opcode past BLEND_MAX_DST_SRC (4)"));
    }
    {
        render::Options o;
        o.fsOutputs = false;
        Twin w(o);
        CHECK(has(w.fault(), "SP_FS_OUTPUT_CNTL1.MRT 0 and RB_FS_OUTPUT_CNTL1.MRT 0: 1 to 8 targets, the same in both"));
    }
    {
        render::Options o;
        o.blendZsa = false;
        Twin w(o);
        CHECK(has(w.fault(), "blend register 0x8820 not written in this submission: the draw's write mask and blend would be the last owner's"));
    }
    {
        Twin w;
        w.at(REG_A6XX_RB_DEPTH_CNTL) = A6XX_RB_DEPTH_CNTL_Z_TEST_ENABLE;
        CHECK(has(w.fault(), "a depth test or write with no depth buffer (RB_DEPTH_BUFFER_INFO DEPTH6_NONE)"));
    }
    {
        Twin w;
        w.at(REG_A6XX_RB_STENCIL_CONTROL) = A6XX_RB_STENCIL_CONTROL_STENCIL_ENABLE;   // the enable in one copy only
        CHECK(has(w.fault(), "the stencil enable must agree"));
    }
    {
        Twin w;
        w.at(REG_A6XX_RB_STENCIL_CONTROL) = A6XX_RB_STENCIL_CONTROL_STENCIL_ENABLE;
        w.at(REG_A6XX_GRAS_SU_STENCIL_CNTL) = A6XX_GRAS_SU_STENCIL_CNTL_STENCIL_ENABLE;   // both, and no stencil buffer
        CHECK(has(w.fault(), "stencil state with no separate stencil buffer beside a depth buffer"));
    }
    {
        // a depth format with nothing behind it: GRAS_SU's copy still says none
        Twin w;
        w.at(REG_A6XX_RB_DEPTH_BUFFER_INFO) = A6XX_RB_DEPTH_BUFFER_INFO_DEPTH_FORMAT(DEPTH6_32);
        CHECK(has(w.fault(), "depth format 4 in RB_DEPTH_BUFFER_INFO and 0 in GRAS_SU_DEPTH_BUFFER_INFO"));
    }
}

TEST(the_fake_refuses_a_draw_whose_viewport_scissors_or_fetch_are_off) {
    using namespace a6xx;
    {
        Twin w;
        w.at(REG_A6XX_GRAS_SC_SCREEN_SCISSOR_TL + 1) = scissorXY(64, 63);
        CHECK(has(w.fault(), "GRAS_SC_SCREEN_SCISSOR[0] (0, 0)-(64, 63) is not inside the window scissor (63, 63)"));
    }
    {
        Twin w;
        w.at(REG_A6XX_GRAS_SC_VIEWPORT_SCISSOR_TL) = scissorXY(5, 70);
        CHECK(has(w.fault(), "GRAS_SC_VIEWPORT_SCISSOR[0] (5, 70)-(63, 63) is not inside the window scissor (63, 63)"));
    }
    {
        Twin w;
        w.at(REG_A6XX_GRAS_CL_VPORT_XOFFSET + 3) = 0;   // y scale 0
        CHECK(has(w.fault(), "GRAS_CL_VPORT[0]: a scale of 0 or a non-finite offset or scale"));
    }
    {
        Twin w;
        w.at(REG_A6XX_GRAS_CL_VPORT_XOFFSET) = 0x7fc00000;   // a NaN x offset
        CHECK(has(w.fault(), "GRAS_CL_VPORT[0]: a scale of 0 or a non-finite offset or scale"));
    }
    {
        Twin w;
        size_t gb = w.e.findReg(REG_A6XX_GRAS_CL_GUARDBAND_CLIP_ADJ);
        w.words[gb - 1] = pm4::type7(pm4::kNop, 1);   // the write becomes a NOP over its word
        CHECK(has(w.fault(), "GRAS_CL_GUARDBAND_CLIP_ADJ was never written"));
    }
    {
        render::Options o;
        o.viewportScissor = false;
        Twin w(o);
        CHECK(has(w.fault(), "GRAS_CL_VPORT[0]: a scale of 0"));
    }
    {
        Twin w;
        w.at(REG_A6XX_VFD_CONTROL_0) = A6XX_VFD_CONTROL_0_FETCH_CNT(1);
        CHECK(has(w.fault(), "VFD_CONTROL_0 counts 1 fetches and 0 decodes"));
    }
    {
        Twin w;
        w.at(REG_A6XX_VFD_CONTROL_0) = A6XX_VFD_CONTROL_0_FETCH_CNT(1) | A6XX_VFD_CONTROL_0_DECODE_CNT(1);
        CHECK(has(w.fault(), "vertex attribute 0 has a destination register and no VFD_DECODE_INSTR"));
    }
}

TEST(the_fake_refuses_a_draw_whose_link_or_fs_inputs_disagree) {
    using namespace a6xx;
    {
        Twin w;
        w.at(REG_A6XX_VPC_VS_PACK) = vpcVsPack(4, kLocNone);
        CHECK(has(w.fault(), "VPC_VS_PACK names no position location"));
    }
    {
        Twin w;
        w.at(REG_A6XX_PC_VS_OUT_CNTL) = pcVsOutCntl(8);
        CHECK(has(w.fault(), "VPC_VS_PACK and PC_VS_OUT_CNTL disagree about the VPC stride"));
    }
    {
        Twin w;
        w.at(REG_A6XX_SP_VS_PRIMITIVE_CNTL) = spVsPrimitiveCntl(2);
        CHECK(has(w.fault(), "SP_VS_PRIMITIVE_CNTL.OUT 2, but 1 outputs are named in SP_VS_OUT_REG"));
    }
    {
        render::Options o;
        o.vpc = false;
        Twin w(o);
        CHECK(has(w.fault(), "SP_VS_PRIMITIVE_CNTL.OUT 0, but 0 outputs are named in SP_VS_OUT_REG"));
    }
    {
        Twin w;
        w.at(REG_A6XX_HLSQ_FS_CNTL_0) = hlsqFsCntl0(THREAD64, true);
        CHECK(has(w.fault(), "the VARYING flags disagree across VPC_CNTL_0 (NUMNONPOSVAR, VARYING), SP_FS_CTRL_REG0, HLSQ_FS_CNTL_0 and RB_RENDER_CONTROL0"));
    }
    {
        Twin w;
        w.at(REG_A6XX_VPC_CNTL_0) = vpcCntl0(4, kLocNone, true, kLocNone);
        CHECK(has(w.fault(), "the VARYING flags disagree"));
    }
    {
        Twin w;
        w.at(REG_A6XX_GRAS_CNTL) = A6XX_GRAS_CNTL_IJ_PERSP_PIXEL;
        CHECK(has(w.fault(), "the barycentric and coordinate registers disagree across HLSQ_CONTROL_3/4_REG, GRAS_CNTL and RB_RENDER_CONTROL0"));
    }
    {
        Twin w;
        w.at(REG_A6XX_HLSQ_CONTROL_3_REG) = hlsqControl3Reg(0, kRegidNone, kRegidNone, kRegidNone);   // an ij regid the bits do not announce
        CHECK(has(w.fault(), "the barycentric and coordinate registers disagree"));
    }
    {
        Twin w;
        w.at(REG_A6XX_RB_RENDER_CONTROL0) = A6XX_RB_RENDER_CONTROL0_COORD_MASK(0xf);
        CHECK(has(w.fault(), "the barycentric and coordinate registers disagree"));
    }
    // tri_color, whose FS reads the barycentrics: its GRAS_CNTL bit removed is the same disagreement
    {
        Rig r;
        auto t = target(r);
        RenderPass pass;
        pass.color0 = t.get();
        Encoded e(r, colorProgram(), pass, wholeDraw(6));
        CHECK(e.ok);
        std::vector<uint32_t> words = e.stream.words();
        words[e.findReg(REG_A6XX_GRAS_CNTL)] = 0;
        CHECK(has(faultOf(r, words), "the barycentric and coordinate registers disagree"));
    }
}

TEST(the_fake_refuses_a_draw_with_msaa_without_the_ccu_cntl_or_without_its_flushes) {
    using namespace a6xx;
    {
        Twin w;   // one block's DEST without MSAA_DISABLE at one sample: the blocks disagree
        w.at(REG_A6XX_RB_DEST_MSAA_CNTL) = 0;
        CHECK(has(w.fault(), "the MSAA registers disagree (0 against GRAS_DEST_MSAA_CNTL's count 0)"));
    }
    {
        Twin w;   // GRAS alone at four samples: the others still say one
        w.at(REG_A6XX_GRAS_DEST_MSAA_CNTL) = A6XX_GRAS_DEST_MSAA_CNTL_MSAA_DISABLE | A6XX_GRAS_DEST_MSAA_CNTL_SAMPLES(MSAA_FOUR);
        CHECK(has(w.fault(), "the MSAA registers disagree"));
    }
    {
        render::Options o;
        o.msaaOff = false;   // none of them written: zeros, MSAA_DISABLE missing at one sample
        Twin w(o);
        CHECK(has(w.fault(), "the MSAA registers disagree (0 against GRAS_DEST_MSAA_CNTL's count 0)"));
    }
    {
        render::Options o;
        o.ccuCntl = false;
        Twin w(o);
        CHECK(has(w.fault(), "RB_CCU_CNTL (0) was not written in this submission right after a CP_WAIT_FOR_IDLE with the sysmem shape"));
    }
    {
        Twin w;
        size_t ccu = w.e.findReg(REG_A6XX_RB_CCU_CNTL);
        w.words[ccu - 2] = pm4::type7(pm4::kNop, 0);   // the WFI before it, gone
        char text[96];
        snprintf(text, sizeof(text), "RB_CCU_CNTL (%#x) was not written in this submission right after a CP_WAIT_FOR_IDLE", a6xx::rbCcuCntlSysmem(a6xx::chip()));
        CHECK(has(w.fault(), text));
    }
    {
        Twin w;
        w.at(REG_A6XX_RB_CCU_CNTL) = A6XX_RB_CCU_CNTL_DEPTH_OFFSET(0x20000);   // the GMEM shape: depth cache not at 0, no colour offset
        CHECK(has(w.fault(), "RB_CCU_CNTL (0x20000) was not written in this submission right after a CP_WAIT_FOR_IDLE with the sysmem shape"));
    }
    {
        render::Options o;
        o.tailCcuFlush = false;
        Twin w(o);
        CHECK(has(w.fault(), "the colour stays in the CCU: no PC_CCU_FLUSH_COLOR_TS (4-word) after the draw"));
        CHECK(!w.r.fake->stats().lastDraw.ccuFlushed);
    }
    {
        render::Options o;
        o.tailCacheFlush = false;
        Twin w(o);
        CHECK(has(w.fault(), "the colour may stay in the cache: no CACHE_FLUSH_TS (4-word) after the draw"));
        CHECK(w.r.fake->stats().lastDraw.ccuFlushed && !w.r.fake->stats().lastDraw.cacheFlushed);
    }
    {
        // a 1-word PC_CCU_FLUSH_COLOR_TS (no address) is not the flush a draw needs
        Twin w;
        size_t ccu = w.e.findEvent(PC_CCU_FLUSH_COLOR_TS);
        w.words[ccu] = pm4::type7(CP_EVENT_WRITE, 1);
        w.words.erase(w.words.begin() + ccu + 2, w.words.begin() + ccu + 5);
        CHECK(has(w.fault(), "would wait forever"));   // the wait that followed reads a word nothing wrote
    }
    {
        render::Options o;
        o.tailTimestampBit = true;   // the 28 October form: a timestamp where the wait expects 1
        Twin w(o);
        CHECK(has(w.fault(), "CP_WAIT_REG_MEM would wait forever"));
    }
    // and through the command buffer: the error is the fake's
    {
        Rig r;
        auto t = target(r);
        RenderPass pass;
        pass.color0 = t.get();
        render::Options o;
        o.tailCcuFlush = false;
        auto cb = drawOnce(r, flatProgram(), pass, wholeDraw(), o);
        CHECK(cb->status() == CommandBuffer::kError);
        CHECK_EQ(r.fake->stats().faults, 1u);
        CHECK_EQ(r.fake->stats().draws, 1u);   // the draw itself held together; the submission's end did not
    }
}

TEST(the_fake_refuses_the_packets_a_draw_stream_may_not_carry) {
    using namespace a6xx;
    {
        Twin w;
        size_t ds = w.e.find(CP_SET_DRAW_STATE);
        w.words[ds + 1] = setDrawState0(4, 0, 1);   // a group of 4 dwords at an address: applied at the draw over the direct writes
        w.words[ds + 2] = uint32_t(w.e.table->gpuAddress());
        CHECK(has(w.fault(), "draw-state groups are not what this GPU model runs: registers are written directly (only CP_SET_DRAW_STATE's 3-word disable-all form is taken)"));
    }
    {
        Twin w;
        size_t m = w.e.find(CP_SET_MODE);
        w.words[m] = pm4::type7(CP_SET_MODE, 2);   // two words: the second eats the next packet's header
        w.words.insert(w.words.begin() + m + 2, 0u);
        CHECK(has(w.fault(), "opcode 0x63 of 2 words, not 1"));
    }
    {
        Twin w;
        size_t load = w.e.findLoad(CP_LOAD_STATE6_GEOM, ST6_SHADER, SB6_VS_SHADER);
        w.words[load] = pm4::type7(CP_LOAD_STATE6, 3);
        w.words[load + 1] = loadState6_0(0, ST6_IBO, SS6_INDIRECT, SB6_IBO, 1);
        // ST6_IBO into SB6_IBO: the 3D table takes ST6_SHADER, as both witnesses load it
        CHECK(has(w.fault(), "CP_LOAD_STATE6 into SB6_IBO of type 3, source 2: the plain CP_LOAD_STATE6 of ST6_SHADER from memory is what this GPU model runs"));
    }
    {
        Twin w;
        size_t load = w.e.findLoad(CP_LOAD_STATE6_GEOM, ST6_SHADER, SB6_VS_SHADER);
        w.words[load + 1] = loadState6_0(0, ST6_SHADER, SS6_INDIRECT, SB6_CS_SHADER, 1);   // the compute block by the VS's opcode
        CHECK(has(w.fault(), "CP_LOAD_STATE6_GEOM for state block 13: the compute stage's loads go by CP_LOAD_STATE6_FRAG"));
    }
    {
        Twin w;
        size_t load = w.e.findLoad(CP_LOAD_STATE6_GEOM, ST6_SHADER, SB6_VS_SHADER);
        w.words[load + 1] = loadState6_0(0, ST6_IBO, SS6_INDIRECT, SB6_VS_SHADER, 1);
        CHECK(has(w.fault(), "an IBO load into the vertex shader block: the 3D pipeline's IBOs go through SB6_IBO, which this GPU model does not run"));
    }
    {
        Twin w;
        size_t load = w.e.findLoad(CP_LOAD_STATE6_FRAG, ST6_SHADER, SB6_FS_SHADER);
        w.words[load + 1] = loadState6_0(0, ST6_SHADER, SS6_INDIRECT, a6xx_state_block(9), 1);   // SB6_HS_SHADER
        CHECK(has(w.fault(), "CP_LOAD_STATE6_FRAG for state block 9: not one this GPU model runs"));
    }
    {
        Twin w;
        size_t load = w.e.findLoad(CP_LOAD_STATE6_FRAG, ST6_SHADER, SB6_FS_SHADER);
        w.words[load + 1] = loadState6_0(0, ST6_IBO, SS6_INDIRECT, SB6_FS_TEX, 1);
        CHECK(has(w.fault(), "a load of type 3 into the fragment texture block (SB6_FS_TEX): not samplers (ST6_SHADER) or textures (ST6_CONSTANTS)"));
    }
}

// --- the first buffer in a draw: a fragment stage's `constant float4&`, pushed into its constant file ----------------------

TEST(a_draw_pushes_a_fragment_constant_range_out_of_the_bound_buffer) {
    // tri_cflat_fs reads its colour from [[buffer(0)]]: ir3 pushes block 0, 16 dwords (a 16-byte float4 padded to 4 vec4)
    // into c0, constlen 4 -- loaded with CP_LOAD_STATE6_FRAG ST6_CONSTANTS SS6_INDIRECT into SB6_FS_SHADER at DST_OFF 0
    // straight out of the bound buffer, as compute pushes fill_id_air's c
    Rig r;
    auto t = target(r);
    fillWords(*t, 0xa5a5a5a5u);
    RenderPass pass;
    pass.color0 = t.get();
    const Program p{kernels::tri_flat_vs_air, kernels::tri_cflat_fs_air, Linkage{}, "tri_cflat"};
    CHECK_EQ(p.fs.k.numUboRanges, 1u);
    CHECK_EQ(p.fs.k.uboRanges[0].sizeDwords, 16u);
    std::string why;
    auto colour = newBuffer(*r.gpu, 16, &why);
    CHECK(colour != nullptr);
    Bindings fsb;
    fsb.buffers = {Binding{colour.get(), 0}};
    Encoded e(r, p, pass, wholeDraw(), render::Options{}, Bindings{}, fsb);
    CHECK(e.ok);
    if (!e.ok) std::printf("       %s\n", e.error.c_str());
    size_t at = e.findLoad(a6xx::CP_LOAD_STATE6_FRAG, a6xx::ST6_CONSTANTS, a6xx::SB6_FS_SHADER);
    CHECK(at != size_t(-1));
    if (at != size_t(-1)) {
        const auto& w = e.stream.words();
        uint32_t w0 = w[at + 1];
        CHECK_EQ((w0 & a6xx::CP_LOAD_STATE6_0_STATE_SRC__MASK) >> a6xx::CP_LOAD_STATE6_0_STATE_SRC__SHIFT, uint32_t(a6xx::SS6_INDIRECT));
        CHECK_EQ((w0 & a6xx::CP_LOAD_STATE6_0_NUM_UNIT__MASK) >> a6xx::CP_LOAD_STATE6_0_NUM_UNIT__SHIFT, 4u);
        CHECK_EQ((w0 & a6xx::CP_LOAD_STATE6_0_DST_OFF__MASK) >> a6xx::CP_LOAD_STATE6_0_DST_OFF__SHIFT, 0u);
        CHECK_EQ(uint64_t(w[at + 2]) | uint64_t(w[at + 3]) << 32, colour->gpuAddress());
    }
    // the vertex stage's table is empty and its stage pushes nothing indirect
    CHECK(e.findLoad(a6xx::CP_LOAD_STATE6_GEOM, a6xx::ST6_CONSTANTS, a6xx::SB6_VS_SHADER) != size_t(-1));   // (its immediates, direct)
    // the whole draw on the fake: the load is inside the bound buffer and within the decoded CONSTLEN
    auto cb = drawOnce(r, p, pass, wholeDraw(), render::Options{}, Bindings{}, fsb);
    CHECK(cb->error().empty());
    if (!cb->error().empty()) std::printf("       %s\n", cb->error().c_str());
    CHECK(cb->status() == CommandBuffer::kCompleted);
    FakeGpu::Stats s = r.fake->stats();
    CHECK_EQ(s.faults, 0u);
    CHECK_EQ(s.draws, 1u);
    CHECK_EQ(s.lastDraw.fsConstlen, 4u);
    CHECK_EQ(s.lastDraw.fsConsts.size(), size_t(1));
    if (!s.lastDraw.fsConsts.empty()) {
        CHECK_EQ(s.lastDraw.fsConsts[0].units, 4u);
        CHECK(!s.lastDraw.fsConsts[0].direct);
    }
}

// A pushed range whose source is not a multiple of 16 is copied by the command processor into the draw's table and
// loaded from there: the CP rounds an indirect source down to 16 (probe 9o4), and the fake faults on one, so the draw
// completing is the copy having been taken, and the words loaded are the buffer's from byte 8 at the draw's execution
// (written after encoding: the copy is the GPU's, not a snapshot). The same range at 16 is loaded straight from the buffer.
TEST(a_pushed_range_off_16_bytes_is_copied_by_the_gpu) {
    using namespace a6xx;
    Rig r;
    auto t = target(r);
    RenderPass pass;
    pass.color0 = t.get();
    const Program p{kernels::tri_flat_vs_air, kernels::tri_cflat_fs_air, Linkage{}, "tri_cflat"};
    std::string why;
    auto b = newBuffer(*r.gpu, 4096, &why);
    float* f = static_cast<float*>(b->contents());
    for (int i = 0; i < 64; i++) f[i] = float(i);
    for (uint32_t off : {8u, 16u}) {
        Bindings fsb;
        fsb.buffers = {Binding{b.get(), off}};
        Encoded e(r, p, pass, wholeDraw(3), render::Options{}, Bindings{}, fsb);
        CHECK(e.ok);
        size_t at = e.findLoad(CP_LOAD_STATE6_FRAG, ST6_CONSTANTS, SB6_FS_SHADER);
        CHECK(at != size_t(-1));
        if (at != size_t(-1)) {
            const auto& w = e.stream.words();
            const bool direct = ((w[at + 1] & CP_LOAD_STATE6_0_STATE_SRC__MASK) >> CP_LOAD_STATE6_0_STATE_SRC__SHIFT) == SS6_DIRECT;
            CHECK(!direct);
        }
        auto cb = r.queue->commandBuffer();
        CHECK(cb->draw(p, pass, wholeDraw(3), Bindings{}, fsb));
        f[2] = 42.0f;   // (after the draw's encoding, before its execution: the copy reads it then)
        cb->commit();
        cb->waitUntilCompleted();
        f[2] = 2.0f;
        CHECK(cb->status() == CommandBuffer::kCompleted);
        if (cb->status() != CommandBuffer::kCompleted) std::printf("       %s | %s\n", cb->error().c_str(), r.fake->stats().lastFault.c_str());
        const auto s = r.fake->stats();
        CHECK(!s.lastDraw.fsConsts.empty() && !s.lastDraw.fsConsts[0].words.empty());
        if (!s.lastDraw.fsConsts.empty() && !s.lastDraw.fsConsts[0].words.empty()) {
            float first;
            memcpy(&first, &s.lastDraw.fsConsts[0].words[0], 4);
            CHECK_EQ(first, off == 8 ? 42.0f : 4.0f);   // the float at byte OFF
        }
    }
}

TEST(a_draw_refuses_a_constant_range_it_cannot_serve_by_name) {
    Rig r;
    auto t = target(r);
    RenderPass pass;
    pass.color0 = t.get();
    const Program p{kernels::tri_flat_vs_air, kernels::tri_cflat_fs_air, Linkage{}, "tri_cflat"};
    std::string why;
    auto colour = newBuffer(*r.gpu, 16, &why);
    auto refusedWith = [&](const Program& q, const Bindings& fsb, const char* want) {
        Encoded e(r, q, pass, wholeDraw(), render::Options{}, Bindings{}, fsb);
        CHECK(!e.ok);
        expectRefusal(e.error, want);
        CHECK_EQ(e.stream.size(), size_t(0));
    };
    // nothing bound at the range's block
    refusedWith(p, Bindings{}, "tri_cflat_fs_air: no buffer bound at index 0 (its constant buffer)");
    // a binding at an offset that is not a word
    Bindings odd;
    odd.buffers = {Binding{colour.get(), 2}};
    refusedWith(p, odd, "tri_cflat_fs_air: buffer 0: offset 2 is not a multiple of 4 inside it");
    // the padded 64-byte range running off the object's pages: a buffer as long as its pages, bound 16 bytes before the end
    auto page = newBuffer(*r.gpu, colour->bo().size(), &why);
    Bindings tail;
    tail.buffers = {Binding{page.get(), page->bo().size() - 16}};
    // (redfin hmv2) HM_CB_PAD, on by default: that short binding is padded instead of refused -- the 16 bound bytes and 48
    // zeros -- and said once for the program, with what the stage's loads reach (not known for a fixture)
    {
        static std::string said;
        render::setNotice([](const char* text) { said += text; said += "\n"; });
        Encoded e(r, p, pass, wholeDraw(), render::Options{}, Bindings{}, tail);
        CHECK(e.ok);
        Encoded again(r, p, pass, wholeDraw(), render::Options{}, Bindings{}, tail);
        CHECK(again.ok);
        render::setNotice(nullptr);
        CHECK(said.find("padded: tri_cflat_fs_air pushes 64 bytes at 0 of constant buffer 0, 16 bound: the bound bytes and zeros past them; its loads reach ? (not known)") == 0);
        CHECK_EQ(std::count(said.begin(), said.end(), '\n'), 1);
    }
    // a range past the stage's constlen (the twin of the constlen the fixture carries)
    Program short_ = p;
    short_.fs.k.constlen = 0;
    Bindings ok;
    ok.buffers = {Binding{colour.get(), 0}};
    refusedWith(short_, ok, "tri_cflat_fs_air: constant buffer 0's range at vec4 0 runs past its constlen of 0");
    CHECK_EQ(r.fake->stats().submits, 0u);
}

// --- the first vertex fetch: tri_attr_vs's two [[stage_in]] attributes through a vertex descriptor ------------------------

namespace {
// one interleaved buffer of 12-byte vertices: Float2 position at 0, UChar4Normalized colour at 8 ([[buffer(0)]])
Program attrProgram() {
    Program p{kernels::tri_attr_vs_air, kernels::tri_color_fs_air, Linkage{}, "tri_attr"};
    p.vertexDescriptor.attributes[0] = VertexAttribute{VertexFormat::kFloat2, 0, 0};
    p.vertexDescriptor.attributes[1] = VertexAttribute{VertexFormat::kUChar4Normalized, 8, 0};
    p.vertexDescriptor.layouts[0] = VertexLayout{12, VertexStep::kPerVertex, 1};
    return p;
}
}  // namespace

// A VS that reads driver params ([[base_vertex]], or [[instance_id]], which the front end makes the hardware's id plus
// base_instance) gets turnip's one vec4 every draw: draw id 0, the vertex offset VFD_INDEX_OFFSET also adds, the first
// instance VFD_INSTANCE_START_OFFSET also holds, 0. The values are made distinct so a swapped pair or a vertex offset
// taken from the wrong kind of draw shows.
// An FS that writes no colour (CoreAnimation's path_edges_fragment, drawn for its stencil) and one that counts a slot it
// never writes are both drawn as one slot with nothing to write: RB_MRT_CONTROL[0] 0, so attachment 0 keeps its bytes.
TEST(a_fragment_stage_that_writes_no_colour_is_drawn_with_nothing_written) {
    using namespace a6xx;
    Rig r;
    auto t = target(r);
    RenderPass pass;
    pass.color0 = t.get();
    for (uint32_t outputs : {0u, 1u}) {
        Program p = handProgram();
        p.fs.numColorOutputs = outputs;
        p.fs.colorRegid[0] = a6xx::kRegidNone;
        Encoded e(r, p, pass, wholeDraw(3));
        CHECK(e.ok);
        if (!e.ok) std::printf("       %s\n", e.error.c_str());
        CHECK_EQ(e.reg(regRbMrt(REG_A6XX_RB_MRT_CONTROL, 0)), 0u);
        CHECK_EQ(e.reg(REG_A6XX_RB_FS_OUTPUT_CNTL1), A6XX_RB_FS_OUTPUT_CNTL1_MRT(1));
        auto cb = drawOnce(r, p, pass, wholeDraw(3));
        CHECK(cb->status() == CommandBuffer::kCompleted);
        if (cb->status() != CommandBuffer::kCompleted) std::printf("       %s | %s\n", cb->error().c_str(), r.fake->stats().lastFault.c_str());
    }
}

// Private memory: encoded alone, a stage that wants some and is given none is refused by name, and one given too little
// or the other layout too; through a command buffer the queue's buffer is bound, its address, MEMSIZEPERITEM (512 >> 9),
// TOTALPVTMEMSIZE (512 x 4096 fibers = 2 MiB >> 12) and the HW stack past it in the stage's registers, the other stage
// all zeros, and the same buffer again for the next program that fits in it.
TEST(a_stage_that_wants_private_memory_gets_the_queues) {
    using namespace a6xx;
    Rig r;
    auto t = target(r);
    RenderPass pass;
    pass.color0 = t.get();
    Program p = handProgram();
    p.fs.k.pvtmemSize = 64;
    {
        Encoded e(r, p, pass, wholeDraw(3));
        CHECK(!e.ok);
        expectRefusal(e.error, "hand_fs wants 64 bytes of private memory a fiber and none is bound");
        Bindings small;
        small.privateMemory = PrivateMemory{0x100000, 32, 4096, false};
        Encoded f(r, p, pass, wholeDraw(3), render::Options{}, Bindings{}, small);
        CHECK(!f.ok);
        expectRefusal(f.error, "hand_fs wants 64 bytes a fiber: the private memory bound has 32 at 1048576");
    }
    PrivateMemory pm;
    std::string why;
    auto scratch = r.queue->privateMemory(64, false, &pm, &why);
    CHECK(scratch != nullptr);
    CHECK_EQ(pm.perFiber, 512u);
    // (redfin) per chip: 2 SPs of 4096 fibers (A635), 1 of 2048 (A620)
    const uint32_t fibers = a6xx::chip().fibersPerSp, sps = a6xx::chip().numSpCores;
    CHECK_EQ(pm.perSp, 512u * fibers);
    CHECK_EQ(scratch->length(), uint64_t(sps) * 512u * fibers);
    Bindings fsb;
    fsb.privateMemory = pm;
    Encoded e(r, p, pass, wholeDraw(3), render::Options{}, Bindings{}, fsb);
    CHECK(e.ok);
    if (!e.ok) std::printf("       %s\n", e.error.c_str());
    CHECK_EQ(e.reg(REG_A6XX_SP_FS_OBJ_FIRST_EXEC_OFFSET + 3), A6XX_SP_CS_PVT_MEM_PARAM_MEMSIZEPERITEM(512));
    CHECK_EQ(e.reg(REG_A6XX_SP_FS_OBJ_FIRST_EXEC_OFFSET + 4), uint32_t(scratch->gpuAddress()));
    CHECK_EQ(e.reg(REG_A6XX_SP_FS_OBJ_FIRST_EXEC_OFFSET + 6), (512u * fibers) >> 12);
    CHECK_EQ(e.reg(REG_A6XX_SP_FS_PVT_MEM_HW_STACK_OFFSET), (512u * fibers) >> 11);
    CHECK_EQ(e.reg(REG_A6XX_SP_VS_OBJ_FIRST_EXEC_OFFSET + 4), 0u);
    CHECK_EQ(e.reg(REG_A6XX_SP_VS_PVT_MEM_HW_STACK_OFFSET), 0u);
    auto cb = drawOnce(r, p, pass, wholeDraw(3));
    CHECK(cb->status() == CommandBuffer::kCompleted);
    if (cb->status() != CommandBuffer::kCompleted) std::printf("       %s | %s\n", cb->error().c_str(), r.fake->stats().lastFault.c_str());
    PrivateMemory again;
    CHECK(r.queue->privateMemory(300, false, &again, &why) == scratch);   // 300 fits in the 512 already there
    CHECK(r.queue->privateMemory(600, false, &again, &why) != scratch);   // 600 grows it to 1024
    CHECK_EQ(again.perFiber, 1024u);
}

// Lines: Metal's Line and LineStrip are the hardware's line list and strip, one pixel wide (LINEHALFWIDTH 2 quarters)
TEST(lines_are_drawn_as_the_hardwares_line_list_and_strip) {
    using namespace a6xx;
    Rig r;
    auto t = target(r);
    RenderPass pass;
    pass.color0 = t.get();
    for (auto [prim, want] : {std::pair<Primitive, uint32_t>{Primitive::kLine, DI_PT_LINELIST}, {Primitive::kLineStrip, DI_PT_LINESTRIP}}) {
        Draw d = wholeDraw(2);
        d.primitive = prim;
        Encoded e(r, flatProgram(), pass, d);
        CHECK(e.ok);
        size_t at = e.find(CP_DRAW_INDX_OFFSET);
        CHECK(at != size_t(-1));
        if (at != size_t(-1)) {
            CHECK_EQ((e.stream.words()[at + 1] & CP_DRAW_INDX_OFFSET_0_PRIM_TYPE__MASK) >> CP_DRAW_INDX_OFFSET_0_PRIM_TYPE__SHIFT, want);
        }
        CHECK_EQ((e.reg(REG_A6XX_GRAS_SU_CNTL) & A6XX_GRAS_SU_CNTL_LINEHALFWIDTH__MASK) >> A6XX_GRAS_SU_CNTL_LINEHALFWIDTH__SHIFT, 2u);
        auto cb = drawOnce(r, flatProgram(), pass, d);
        CHECK(cb->status() == CommandBuffer::kCompleted);
    }
}

TEST(a_vertex_stage_gets_its_driver_params_every_draw) {
    Rig r;
    auto t = target(r);
    RenderPass pass;
    pass.color0 = t.get();
    Program p = handProgram();
    p.vs.k.driverParamsOffsetVec4 = 5;
    Draw d = wholeDraw(3);
    d.vertexStart = 3;
    d.baseInstance = 7;
    Encoded e(r, p, pass, d);
    CHECK(e.ok);
    if (!e.ok) std::printf("       %s\n", e.error.c_str());
    using namespace a6xx;
    const auto& w = e.stream.words();
    size_t at = e.findLoad(CP_LOAD_STATE6_GEOM, ST6_CONSTANTS, SB6_VS_SHADER);
    CHECK(at != size_t(-1));
    if (at != size_t(-1)) {
        CHECK_EQ(w[at + 1], loadState6_0(5, ST6_CONSTANTS, SS6_DIRECT, SB6_VS_SHADER, 1));
        CHECK_EQ(w[at + 4], 0u);
        CHECK_EQ(w[at + 5], 3u);
        CHECK_EQ(w[at + 6], 7u);
        CHECK_EQ(w[at + 7], 0u);
    }
    CHECK_EQ(e.reg(REG_A6XX_VFD_INDEX_OFFSET), 3u);
    CHECK_EQ(e.reg(REG_A6XX_VFD_INSTANCE_START_OFFSET), 7u);
    // a VS without driver params gets no constant load of its own
    Program q = handProgram();
    Encoded f(r, q, pass, d);
    CHECK(f.ok);
    CHECK_EQ(f.findLoad(CP_LOAD_STATE6_GEOM, ST6_CONSTANTS, SB6_VS_SHADER), size_t(-1));
}

TEST(a_draw_fetches_two_attributes_through_the_vertex_descriptor) {
    Rig r;
    auto t = target(r);
    RenderPass pass;
    pass.color0 = t.get();
    const Program p = attrProgram();
    CHECK_EQ(p.vs.numAttributes, 2u);
    std::string why;
    auto vb = newBuffer(*r.gpu, 6 * 12, &why);
    CHECK(vb != nullptr);
    Bindings vsb;
    vsb.buffers = {Binding{vb.get(), 0}};
    Encoded e(r, p, pass, wholeDraw(6), render::Options{}, vsb, Bindings{});
    CHECK(e.ok);
    if (!e.ok) std::printf("       %s\n", e.error.c_str());
    using namespace a6xx;
    const auto& w = e.stream.words();
    auto value = [&](uint32_t reg) { size_t i = e.findLastReg(reg); CHECK(i != size_t(-1)); return i == size_t(-1) ? 0u : w[i]; };
    // two attributes: both counts 2 (turnip's attr_count, tu_shader.cc:1592-1595)
    CHECK_EQ(value(REG_A6XX_VFD_CONTROL_0), A6XX_VFD_CONTROL_0_FETCH_CNT(2) | A6XX_VFD_CONTROL_0_DECODE_CNT(2));
    // decode 0: buffer 0, offset 0, FMT6_32_32_FLOAT 103, WZYX, UNK30, FLOAT = 0xc6700000 (a6xx_test's literal)
    CHECK_EQ(value(regVfdDecodeInstr(0)), 0xc6700000u);
    // decode 1: buffer 0, offset 8, FMT6_8_8_8_8_UNORM 48, FLOAT: 0xc3000100
    CHECK_EQ(value(regVfdDecodeInstr(1)), 0xc3000100u);
    // destinations: r0.x xy (0x3 | 0 << 4) and r1.x xyzw (0xf | 4 << 4), from the fixture's inputs
    CHECK_EQ(value(regVfdDestCntlInstr(0)), vfdDestCntlInstr(0x3, regid(0, 0)));
    CHECK_EQ(value(regVfdDestCntlInstr(1)), vfdDestCntlInstr(0xf, regid(1, 0)));
    // fetch 0 = the buffer: base, its 72 bytes, stride 12
    CHECK_EQ(uint64_t(value(regVfdFetchBase(0))) | uint64_t(w[e.findLastReg(regVfdFetchBase(0)) + 1]) << 32, vb->gpuAddress());
    CHECK_EQ(value(vfdFetchSize(0)), 72u);
    CHECK_EQ(value(regVfdFetchStride(0)), 12u);
    // the whole draw on the fake
    auto cb = drawOnce(r, p, pass, wholeDraw(6), render::Options{}, vsb, Bindings{});
    CHECK(cb->error().empty());
    if (!cb->error().empty()) std::printf("       %s\n", cb->error().c_str());
    CHECK(cb->status() == CommandBuffer::kCompleted);
    CHECK_EQ(r.fake->stats().faults, 0u);
    CHECK_EQ(r.fake->stats().lastDraw.vfdDecodeCount, 2u);
    // the twin: the fetch's size cut below the sixth vertex's colour (5 * 12 + 8 + 4 = 72 bytes): the fake refuses it
    std::vector<uint32_t> cut = w;
    cut[e.findLastReg(vfdFetchSize(0))] = 71;
    CHECK(has(faultOf(r, cut), "vertex attribute 1: vertex 5's element ends at byte 72 of fetch 0, whose size is 71"));
    // and a decode naming a format the model does not know
    std::vector<uint32_t> fmt = w;
    fmt[e.findLastReg(regVfdDecodeInstr(0))] = vfdDecodeInstr(0, 0, false, FMT6_5_6_5_UNORM, WZYX, true);   // a texture format only
    CHECK(has(faultOf(r, fmt), "vertex attribute 0: VFD_DECODE_INSTR.FORMAT is not a vertex format this model knows"));
}

// The colour attribute in each family of formats: the decode word's FORMAT, SWAP and FLOAT bit as MTLVertexDescriptor.h
// and fd6_format_table.c name them, written out here rather than read from render.cpp's table. A format whose element
// does not fit is refused by the driver's own size: an 8-byte element at offset 8 of a 12-byte vertex runs the sixth
// vertex past the 72 bytes bound, a 4-byte one does not.
TEST(each_vertex_format_family_decodes_as_metal_names_it) {
    using namespace a6xx;
    Rig r;
    auto t = target(r);
    RenderPass pass;
    pass.color0 = t.get();
    std::string why;
    auto vb = newBuffer(*r.gpu, 6 * 12, &why);
    Bindings vsb;
    vsb.buffers = {Binding{vb.get(), 0}};
    struct Case {
        uint32_t mtl;
        a6xx_format fmt;
        a3xx_color_swap swap;
        bool isFloat;
        bool fits;
    };
    const Case cases[] = {
        {7, FMT6_8_8_UNORM, WZYX, true, true},             // UChar2Normalized
        {12, FMT6_8_8_8_8_SNORM, WZYX, true, true},        // Char4Normalized
        {3, FMT6_8_8_8_8_UINT, WZYX, false, true},         // UChar4
        {42, FMT6_8_8_8_8_UNORM, WXYZ, true, true},        // UChar4Normalized_BGRA: R and B swapped on the way in
        {19, FMT6_16_16_UNORM, WZYX, true, true},          // UShort2Normalized (sokol-debugtext's texture coordinate)
        {22, FMT6_16_16_SNORM, WZYX, true, true},          // Short2Normalized
        {16, FMT6_16_16_SINT, WZYX, false, true},          // Short2
        {53, FMT6_16_FLOAT, WZYX, true, true},             // Half
        {36, FMT6_32_UINT, WZYX, false, true},             // UInt
        {32, FMT6_32_SINT, WZYX, false, true},             // Int
        {21, FMT6_16_16_16_16_UNORM, WZYX, true, false},   // UShort4Normalized: 8 bytes
        {33, FMT6_32_32_SINT, WZYX, false, false},         // Int2: 8 bytes
    };
    for (const Case& c : cases) {
        Program p = attrProgram();
        p.vertexDescriptor.attributes[1].format = VertexFormat(c.mtl);
        Encoded e(r, p, pass, wholeDraw(6), render::Options{}, vsb, Bindings{});
        CHECK_EQ(e.ok, c.fits);
        if (e.ok != c.fits) std::printf("       MTLVertexFormat %u: %s\n", c.mtl, e.ok ? "accepted" : e.error.c_str());
        if (!c.fits) {
            CHECK(has(e.error, "[[attribute(1)]]"));
            continue;
        }
        CHECK_EQ(e.reg(regVfdDecodeInstr(1)), vfdDecodeInstr(0, 8, false, c.fmt, c.swap, c.isFloat));
        auto cb = drawOnce(r, p, pass, wholeDraw(6), render::Options{}, vsb, Bindings{});
        CHECK(cb->status() == CommandBuffer::kCompleted);
        if (cb->status() != CommandBuffer::kCompleted) std::printf("       MTLVertexFormat %u: %s\n", c.mtl, r.fake->stats().lastFault.c_str());
    }
}

TEST(a_draw_refuses_a_vertex_fetch_it_cannot_serve_by_name) {
    Rig r;
    auto t = target(r);
    RenderPass pass;
    pass.color0 = t.get();
    std::string why;
    auto vb = newBuffer(*r.gpu, 6 * 12, &why);
    Bindings vsb;
    vsb.buffers = {Binding{vb.get(), 0}};
    auto refusedWith = [&](const Program& q, const Bindings& b, uint32_t vertexCount, const char* want) {
        Encoded e(r, q, pass, wholeDraw(vertexCount), render::Options{}, b, Bindings{});
        CHECK(!e.ok);
        expectRefusal(e.error, want);
        CHECK_EQ(e.stream.size(), size_t(0));
    };
    Program p = attrProgram();
    p.vertexDescriptor.attributes[1] = VertexAttribute{};
    refusedWith(p, vsb, 6, "tri_attr_vs_air reads [[attribute(1)]], which the vertex descriptor does not describe");
    p = attrProgram();
    p.vertexDescriptor.attributes[1].format = VertexFormat(41);   // UInt1010102Normalized
    refusedWith(p, vsb, 6, "tri_attr_vs_air: [[attribute(1)]] is MTLVertexFormat 41: the 1010102, RG11B10 and RGB9E5 formats are not served");
    p = attrProgram();
    p.vertexDescriptor.layouts[0].step = VertexStep(99);
    refusedWith(p, vsb, 6, "tri_attr_vs_air: buffer 0 steps in an unknown way: constant, per-vertex and per-instance fetch are served");
    // (GPU-18) MTLVertexStepFunctionConstant: VFD_FETCH_STRIDE 0 (stride 0 allowed), element 0 fetched for every vertex
    {
        Program cp = attrProgram();
        cp.vertexDescriptor.layouts[0] = VertexLayout{0, VertexStep::kConstant, 0};
        Encoded ec(r, cp, pass, wholeDraw(100), render::Options{}, vsb);
        CHECK(ec.ok);
        if (!ec.ok) std::printf("       %s\n", ec.error.c_str());
        CHECK_EQ(ec.reg(a6xx::regVfdFetchStride(0)), 0u);
        CHECK_EQ(ec.reg(a6xx::regVfdDecodeInstr(0)) & a6xx::A6XX_VFD_DECODE_INSTR_INSTANCED, 0u);
        std::string swhy;
        auto smallBuf = newBuffer(*r.gpu, 8, &swhy);
        Bindings sb;
        sb.buffers = {Binding{smallBuf.get(), 0}};
        refusedWith(cp, sb, 6, "tri_attr_vs_air: [[attribute(1)]] of constant step 0 ends at byte 12 of buffer 0; 8 are bound");
    }
    p = attrProgram();
    p.vertexDescriptor.layouts[0].step = VertexStep::kPerInstance;
    p.vertexDescriptor.layouts[0].stepRate = 0;
    refusedWith(p, vsb, 6, "tri_attr_vs_air: buffer 0 steps per instance at a rate of 0: Metal's step rate is 1 or more");
    p = attrProgram();
    p.vertexDescriptor.layouts[0].stride = 0;
    refusedWith(p, vsb, 6, "tri_attr_vs_air: buffer 0's stride of 0: 1 to 4095 bytes (VFD_FETCH_STRIDE holds 12 bits)");
    p = attrProgram();
    p.vertexDescriptor.attributes[0].offset = 4096;
    refusedWith(p, vsb, 6, "tri_attr_vs_air: [[attribute(0)]] at offset 4096: VFD_DECODE_INSTR.OFFSET holds 12 bits");
    refusedWith(attrProgram(), Bindings{}, 6, "tri_attr_vs_air: no buffer bound at index 0 (the vertex buffer of [[attribute(0)]])");
    // seven vertices over six vertices' bytes: the seventh's position ends at byte 6 * 12 + 8 = 80 of 72
    refusedWith(attrProgram(), vsb, 7, "tri_attr_vs_air: [[attribute(0)]] of vertex 6 ends at byte 80 of buffer 0; 72 are bound");
    CHECK_EQ(r.fake->stats().submits, 0u);
}


// --- a Clear: the 2D engine's solid fill, as turnip clears a single-sampled sysmem attachment ----------------------------

namespace {
// every pixel of T is the BPP bytes of WANT
bool allPixels(const Texture& t, const uint8_t* want, uint32_t bpp) {
    auto* b = static_cast<const uint8_t*>(t.contents());
    for (uint32_t y = 0; y < t.height(); y++) {
        for (uint32_t x = 0; x < t.width(); x++) {
            if (memcmp(b + y * t.bytesPerRow() + x * bpp, want, bpp) != 0) return false;
        }
    }
    return true;
}

void seed(const Texture& t) { memset(const_cast<void*>(static_cast<const void*>(t.contents())), 0xa5, t.buffer()->length()); }

// a pass with no draw through CommandBuffer::clear, committed and waited for
std::shared_ptr<CommandBuffer> clearOnce(Rig& r, const RenderPass& pass) {
    auto cb = r.queue->commandBuffer();
    if (cb->clear(pass)) {
        cb->commit();
        cb->waitUntilCompleted();
    }
    return cb;
}

RenderPass clearPass(const Texture* t, double r, double g, double b, double a) {
    RenderPass p;
    p.color0 = t;
    p.load = LoadAction::kClear;
    p.clearColor[0] = r;
    p.clearColor[1] = g;
    p.clearColor[2] = b;
    p.clearColor[3] = a;
    return p;
}
}  // namespace

// a copy turned by a quarter: RB_2D_BLIT_CNTL and GRAS_2D_BLIT_CNTL carry the a6xx_rotation in bits 0..2, the
// destination is the source's sides swapped, and a destination of the source's own size (a scale, turned) is refused
TEST(a_turned_copy_sets_the_2d_rotation_and_takes_the_sides_swapped) {
    using namespace a6xx;
    Rig r;
    std::string why;
    TextureDesc a, b;
    a.format = b.format = PixelFormat::kBGRA8Unorm;
    a.width = 64;
    a.height = 32;
    b.width = 32;
    b.height = 64;
    a.usage = b.usage = kTextureUsageRead | kTextureUsageRenderTarget;
    std::shared_ptr<Texture> src = Texture::make(*r.gpu, a, &why);
    std::shared_ptr<Texture> dst = Texture::make(*r.gpu, b, &why);
    std::shared_ptr<Texture> same = Texture::make(*r.gpu, a, &why);
    CHECK(src != nullptr && dst != nullptr && same != nullptr);
    if (src == nullptr || dst == nullptr || same == nullptr) return;
    auto table = newBuffer(*r.gpu, render::kTableBytes, &why);
    auto lastReg = [](const pm4::Stream& st, uint32_t reg) {
        uint32_t v = 0xdeadbeef;
        const auto& w = st.words();
        for (size_t i = 0; i < w.size();) {
            pm4::Header h = pm4::decode(w[i]);
            if (h.kind == pm4::Header::kRegisters && reg >= h.reg && reg < h.reg + h.count) v = w[i + 1 + (reg - h.reg)];
            i += 1 + h.count;
        }
        return v;
    };
    for (uint32_t rot : {1u, 3u}) {
        render::Options o;
        o.rotate2d = rot;
        pm4::Stream st;
        CHECK(render::encodeBlit(st, *src, 0, render::BlitRect{0, 0, 64, 32}, *dst, 0, render::BlitRect{0, 0, 32, 64}, false, table->gpuAddress(),
                                 static_cast<uint8_t*>(table->contents()), &why, o));
        CHECK_EQ(lastReg(st, REG_A6XX_RB_2D_BLIT_CNTL) & 7u, rot);
        CHECK_EQ(lastReg(st, REG_A6XX_GRAS_2D_BLIT_CNTL) & 7u, rot);
        CHECK_EQ(lastReg(st, REG_A6XX_GRAS_2D_DST_BR), (63u << 16) | 31u);
        pm4::Stream bad;
        CHECK(!render::encodeBlit(bad, *src, 0, render::BlitRect{0, 0, 64, 32}, *same, 0, render::BlitRect{0, 0, 64, 32}, false, table->gpuAddress(),
                                  static_cast<uint8_t*>(table->contents()), &why, o));
    }
    pm4::Stream plain;
    CHECK(render::encodeBlit(plain, *src, 0, render::BlitRect{0, 0, 64, 32}, *same, 0, render::BlitRect{0, 0, 64, 32}, false, table->gpuAddress(),
                             static_cast<uint8_t*>(table->contents()), &why, render::Options{}));
    CHECK_EQ(lastReg(plain, REG_A6XX_RB_2D_BLIT_CNTL) & 7u, 0u);
}

TEST(a_clear_fills_the_target_through_the_2d_engine_before_the_draw) {
    using namespace a6xx;
    Rig r;
    auto t = target(r);
    seed(*t);
    RenderPass pass = clearPass(t.get(), 0.25, 0.5, 0.75, 1.0);
    Encoded e(r, flatProgram(), pass, wholeDraw());
    CHECK(e.ok);
    // in the pass, before the first draw state: after the RM6_DIRECT_RENDER marker, before the draw and before RB_MRT
    size_t marker = e.find(CP_SET_MARKER), blit = e.find(CP_BLIT), draw = e.find(CP_DRAW_INDX_OFFSET);
    CHECK(marker != size_t(-1) && blit != size_t(-1) && draw != size_t(-1));
    CHECK(marker < blit && blit < draw);
    CHECK(blit < e.findReg(regRbMrt(REG_A6XX_RB_MRT_BUF_INFO, 0)));
    CHECK_EQ(e.find(CP_BLIT, blit + 1), size_t(-1));   // one fill
    // the words, as literals: SOLID_COLOR 0x80, FMT6_8_8_8_8_UNORM (48) << 8, MASK 0xf << 20, R2D_UNORM8 (16) << 24
    CHECK_EQ(e.reg(REG_A6XX_RB_2D_BLIT_CNTL), 0x10f03080u);
    CHECK_EQ(e.reg(REG_A6XX_GRAS_2D_BLIT_CNTL), 0x10f03080u);
    CHECK_EQ(e.reg(REG_A6XX_SP_2D_DST_FORMAT), 0xf000u | (48u << 3));
    CHECK_EQ(e.reg(REG_A6XX_RB_2D_DST_INFO), 48u);                    // linear, WZYX, no sRGB
    CHECK_EQ(e.reg(REG_A6XX_RB_2D_DST_PITCH), 4u);                    // 256 bytes in units of 64
    CHECK_EQ(e.reg(REG_A6XX_GRAS_2D_DST_TL), 0u);
    CHECK_EQ(e.reg(REG_A6XX_GRAS_2D_DST_BR), (63u << 16) | 63u);
    // 0.25 * 255 = 63.75 -> 64, 0.5 * 255 = 127.5 -> 128 (even), 0.75 * 255 = 191.25 -> 191, 1 -> 255
    CHECK_EQ(e.reg(REG_A6XX_RB_2D_SRC_SOLID_C0), 64u);
    CHECK_EQ(e.reg(REG_A6XX_RB_2D_SRC_SOLID_C0 + 1), 128u);
    CHECK_EQ(e.reg(REG_A6XX_RB_2D_SRC_SOLID_C0 + 2), 191u);
    CHECK_EQ(e.reg(REG_A6XX_RB_2D_SRC_SOLID_C0 + 3), 255u);
    CHECK_EQ(uint64_t(e.reg(REG_A6XX_RB_2D_DST)) | uint64_t(e.reg(REG_A6XX_RB_2D_DST + 1)) << 32, t->gpuAddress());
    // through the command buffer in sysmem: the fake carries the fill out (and rasterizes nothing), so every pixel is
    // the colour (a GMEM pass clears in its tiles instead: a_clear_in_gmem_comes_out_as_the_fill_does)
    render::Options sysmem;
    sysmem.gmem = false;
    auto cb = drawOnce(r, flatProgram(), pass, wholeDraw(), sysmem);
    CHECK(cb->status() == CommandBuffer::kCompleted);
    const uint8_t want[4] = {64, 128, 191, 255};
    CHECK(allPixels(*t, want, 4));
    CHECK_EQ(r.fake->stats().fills, 1u);
    CHECK_EQ(r.fake->stats().draws, 1u);
    CHECK_EQ(r.fake->stats().faults, 0u);
    // the twin: a Load pass draws without a fill, so the canary stays
    seed(*t);
    RenderPass load = pass;
    load.load = LoadAction::kLoad;
    Encoded l(r, flatProgram(), load, wholeDraw());
    CHECK(l.ok);
    CHECK_EQ(l.find(CP_BLIT), size_t(-1));
    auto lc = drawOnce(r, flatProgram(), load, wholeDraw(), sysmem);
    CHECK(lc->status() == CommandBuffer::kCompleted);
    const uint8_t canary[4] = {0xa5, 0xa5, 0xa5, 0xa5};
    CHECK(allPixels(*t, canary, 4));
    CHECK_EQ(r.fake->stats().fills, 1u);
}

TEST(a_clear_packs_the_colour_as_each_format_holds_it) {
    struct Case {
        PixelFormat format;
        double c[4];
        uint32_t bpp;
        uint8_t want[16];
    };
    // the halves: 0.25 = 0x3400, -2 = 0xc000, 65504 = 0x7bff (the largest), 1e-7 = 2 units of 2^-24 (a subnormal, rounded)
    // the words: 1.5f = 0x3fc00000, -0.0f = 0x80000000
    const Case cases[] = {
        {PixelFormat::kRGBA8Unorm, {0.25, 0.5, 0.75, 1.0}, 4, {64, 128, 191, 255}},
        {PixelFormat::kBGRA8Unorm, {0.25, 0.5, 0.75, 1.0}, 4, {191, 128, 64, 255}},
        // clamped; 0.5/255 and 1.5/255 as floats are 0.50000003 and 1.50000003 units: to nearest, 1 and 2 (redfin: the
        // A620's answer through Turnip; with HM_CLEAR_ROUND=even the float product 0.5 / 1.5 went to even, 0 and 2)
        {PixelFormat::kRGBA8Unorm, {-1.0, 2.0, 0.5 / 255.0, 1.5 / 255.0}, 4, {0, 255, uint8_t(getenv("HM_CLEAR_ROUND") ? 0 : 1), 2}},
        {PixelFormat::kBGRA8Unorm, {0.3, 0.3, 0.3, 1.0}, 4, {uint8_t(getenv("HM_CLEAR_ROUND") ? 76 : 77), uint8_t(getenv("HM_CLEAR_ROUND") ? 76 : 77), uint8_t(getenv("HM_CLEAR_ROUND") ? 76 : 77), 255}},   // hmbench W2's colour: m2v 77
        // linear 0.5 is sRGB 0.7354 -> 187.5 -> 188; alpha stays linear: 0.5 -> 128
        {PixelFormat::kRGBA8UnormSrgb, {0.5, 0.5, 0.5, 0.5}, 4, {188, 188, 188, 128}},
        {PixelFormat::kBGRA8UnormSrgb, {1.0, 0.0, 0.002, 1.0}, 4, {7, 0, 255, 255}},   // 0.002 * 12.92 * 255 = 6.6 -> 7, then swapped
        {PixelFormat::kR8Unorm, {1.0, 0.5, 0.5, 0.5}, 1, {255}},
        {PixelFormat::kRG8Unorm, {0.0, 1.0, 0.5, 0.5}, 2, {0, 255}},
        {PixelFormat::kRGBA16Float, {0.25, -2.0, 65504.0, 1e-7}, 8, {0x00, 0x34, 0x00, 0xc0, 0xff, 0x7b, 0x02, 0x00}},
        {PixelFormat::kR32Float, {1.5, 9.0, 9.0, 9.0}, 4, {0x00, 0x00, 0xc0, 0x3f}},
        {PixelFormat::kRGBA32Float, {1.5, -0.0, 0.0, 1.0}, 16, {0, 0, 0xc0, 0x3f, 0, 0, 0, 0x80, 0, 0, 0, 0, 0, 0, 0x80, 0x3f}},
        {PixelFormat::kR32Uint, {7.0, 0.0, 0.0, 0.0}, 4, {7, 0, 0, 0}},
        {PixelFormat::kRGBA32Uint, {1.0, 2.0, 4294967295.0, 0.0}, 16, {1, 0, 0, 0, 2, 0, 0, 0, 0xff, 0xff, 0xff, 0xff, 0, 0, 0, 0}},
    };
    for (const Case& c : cases) {
        Rig r;
        auto t = target(r, 64, 64, kTextureUsageRenderTarget | kTextureUsageRead, c.format);
        seed(*t);
        auto cb = clearOnce(r, clearPass(t.get(), c.c[0], c.c[1], c.c[2], c.c[3]));
        CHECK(cb->status() == CommandBuffer::kCompleted);
        bool ok = allPixels(*t, c.want, c.bpp);
        CHECK(ok);
        if (!ok) {
            const uint8_t* b = static_cast<const uint8_t*>(t->contents());
            std::fprintf(stderr, "  %s: pixel 0 is", t->info().name);
            for (uint32_t i = 0; i < c.bpp; i++) std::fprintf(stderr, " %02x", b[i]);
            std::fprintf(stderr, "\n");
        }
        CHECK_EQ(r.fake->stats().fills, 1u);
        CHECK_EQ(r.fake->stats().faults, 0u);
    }
}

TEST(a_clear_without_a_draw_is_a_pass_of_its_own) {
    using namespace a6xx;
    Rig r;
    auto t = target(r, 48, 20);
    seed(*t);
    RenderPass pass = clearPass(t.get(), 0.0, 0.0, 1.0, 1.0);
    pm4::Stream s;
    std::string why;
    auto table = newBuffer(*r.gpu, render::kTableBytes, &why);
    CHECK(render::encodeClear(s, pass, table->gpuAddress(), static_cast<uint8_t*>(table->contents()), &why));
    bool sawBlit = false, sawDraw = false, sawMarker = false;
    for (size_t i = 0; i < s.words().size();) {
        pm4::Header h = pm4::decode(s.words()[i]);
        if (h.kind == pm4::Header::kCommand) {
            sawBlit |= h.opcode == CP_BLIT;
            sawDraw |= h.opcode == CP_DRAW_INDX_OFFSET;
            sawMarker |= h.opcode == CP_SET_MARKER;
        }
        i += 1 + h.count;
    }
    CHECK(sawBlit && sawMarker && !sawDraw);
    auto cb = clearOnce(r, pass);
    CHECK(cb->status() == CommandBuffer::kCompleted);
    const uint8_t blue[4] = {0, 0, 255, 255};
    CHECK(allPixels(*t, blue, 4));   // 48 x 20: the rectangle is the target's, not a fixed 64 x 64
    // the rows past the target's height (the layout pads to 4 rows) and the bytes past its width keep the canary
    const uint8_t* b = static_cast<const uint8_t*>(t->contents());
    CHECK_EQ(b[48 * 4], 0xa5u);
    CHECK_EQ(b[20 * t->bytesPerRow()], 0xa5u);
    CHECK_EQ(r.fake->stats().fills, 1u);
    CHECK_EQ(r.fake->stats().draws, 0u);
    // refused: nothing to write without a Clear, and the target rules a draw has
    for (LoadAction a : {LoadAction::kLoad, LoadAction::kDontCare}) {
        RenderPass p = pass;
        p.load = a;
        auto c = r.queue->commandBuffer();
        CHECK(!c->clear(p));
        expectRefusal(c->error(), a == LoadAction::kLoad ? "a pass without a draw and with load action 1: only a Clear writes anything then"
                                                          : "a pass without a draw and with load action 0: only a Clear writes anything then");
    }
    auto plain = target(r, 64, 64, kTextureUsageRead);
    auto c = r.queue->commandBuffer();
    CHECK(!c->clear(clearPass(plain.get(), 0, 0, 0, 0)));
    expectRefusal(c->error(), "the 64 x 64 RGBA8Unorm texture was made without render-target usage (MTLTextureUsageRenderTarget, 4); a draw needs it");
    CHECK_EQ(r.fake->stats().submits, 1u);
}

TEST(a_clear_refuses_a_colour_it_cannot_pack) {
    Rig r;
    auto t = target(r);
    auto u = target(r, 64, 64, kTextureUsageRenderTarget, PixelFormat::kR32Uint);
    struct Case {
        const Texture* t;
        double c[4];
        const char* want;
    };
    const Case cases[] = {
        {t.get(), {0, 0, 0, INFINITY}, "a clear colour with a non-finite channel (channel 3) into RGBA8Unorm"},
        {u.get(), {2.5, 0, 0, 0}, "a clear colour of 2.500000 in channel 0 of R32Uint: an integer target takes whole numbers 0 to 4294967295"},
        {u.get(), {-1, 0, 0, 0}, "a clear colour of -1.000000 in channel 0 of R32Uint: an integer target takes whole numbers 0 to 4294967295"},
        {u.get(), {4294967296.0, 0, 0, 0}, "a clear colour of 4294967296.000000 in channel 0 of R32Uint: an integer target takes whole numbers 0 to 4294967295"},
    };
    for (const Case& c : cases) {
        auto cb = r.queue->commandBuffer();
        CHECK(!cb->clear(clearPass(c.t, c.c[0], c.c[1], c.c[2], c.c[3])));
        expectRefusal(cb->error(), c.want);
    }
    CHECK_EQ(r.fake->stats().submits, 0u);
}

namespace {
// a clear-only pass over a fresh rig, its words to mutate
struct ClearTwin {
    ClearTwin() : t(target(r)) {
        seed(*t);
        pass = clearPass(t.get(), 0.25, 0.5, 0.75, 1.0);
        std::string why;
        table = newBuffer(*r.gpu, render::kTableBytes, &why);
        CHECK(render::encodeClear(s, pass, table->gpuAddress(), static_cast<uint8_t*>(table->contents()), &why));
        words = s.words();
    }
    uint32_t& at(uint32_t reg) {
        for (size_t i = 0; i < words.size();) {
            pm4::Header h = pm4::decode(words[i]);
            if (h.kind == pm4::Header::kRegisters && reg >= h.reg && reg < h.reg + h.count) return words[i + 1 + (reg - h.reg)];
            i += 1 + h.count;
        }
        CHECK(false);
        return words[0];
    }
    std::string fault() { return faultOf(r, words); }
    Rig r;
    std::shared_ptr<Texture> t;
    RenderPass pass;
    std::shared_ptr<Buffer> table;
    pm4::Stream s;
    std::vector<uint32_t> words;
};
}  // namespace

TEST(the_fake_refuses_a_fill_whose_registers_do_not_hold_together) {
    using namespace a6xx;
    {
        // unmutated it passes and fills: the twins below fail for their own reason
        ClearTwin w;
        Raw raw(w.r);
        CHECK_EQ(raw.submit(w.words), 0);
        const uint8_t want[4] = {64, 128, 191, 255};
        CHECK(allPixels(*w.t, want, 4));
        CHECK_EQ(w.r.fake->stats().fills, 1u);
        const uint32_t* tw = static_cast<const uint32_t*>(w.table->contents());
        CHECK_EQ(tw[render::kTableClearFlushAt / 4], render::kClearFlushValue);   // the clear's own CCU flush landed
        CHECK_EQ(tw[0], 1u);
    }
    {
        ClearTwin w;
        w.at(REG_A6XX_GRAS_2D_BLIT_CNTL) ^= 0x10u << 24 ^ 0x3u << 24;
        CHECK(has(w.fault(), "RB_2D_BLIT_CNTL 0x10f03080 and GRAS_2D_BLIT_CNTL 0x3f03080 differ"));
    }
    {
        ClearTwin w;
        w.at(REG_A6XX_GRAS_2D_BLIT_CNTL) &= ~A6XX_RB_2D_BLIT_CNTL_SOLID_COLOR;
        w.at(REG_A6XX_RB_2D_BLIT_CNTL) &= ~A6XX_RB_2D_BLIT_CNTL_SOLID_COLOR;
        // (a copy now, with no source set up: refused for that)
        CHECK(has(w.fault(), "a copy from format 0 into 48"));
    }
    {
        ClearTwin w;
        w.at(REG_A6XX_SP_2D_DST_FORMAT) &= ~A6XX_SP_2D_DST_FORMAT_MASK__MASK;
        CHECK(has(w.fault(), "component mask is not 0xf"));
    }
    {
        ClearTwin w;
        w.at(REG_A6XX_SP_2D_DST_FORMAT) = sp2dDstFormat(FMT6_32_FLOAT, false, false, false);
        CHECK(has(w.fault(), "the fill's format differs between RB_2D_BLIT_CNTL (48), RB_2D_DST_INFO (48) and SP_2D_DST_FORMAT (74)"));
    }
    {
        ClearTwin w;
        w.at(REG_A6XX_RB_2D_BLIT_CNTL) = w.at(REG_A6XX_GRAS_2D_BLIT_CNTL) = rb2dBlitCntlClear(FMT6_8_8_8_8_UNORM, R2D_FLOAT16);
        CHECK(has(w.fault(), "a fill of format 48 through intermediate format 3: format_to_ifmt picks 16"));
    }
    {
        ClearTwin w;
        w.at(REG_A6XX_RB_2D_DST_INFO) |= A6XX_RB_2D_DST_INFO_SRGB;
        CHECK(has(w.fault(), "the sRGB bits"));
    }
    {
        ClearTwin w;
        w.at(REG_A6XX_RB_2D_DST_PITCH) = A6XX_RB_2D_DST_PITCH(192);
        CHECK(has(w.fault(), "rows wider than the pitch"));
    }
    {
        ClearTwin w;
        w.at(REG_A6XX_RB_2D_DST + 1) = 0x7;
        CHECK(has(w.fault(), "outside every buffer"));
    }
    {
        // the rectangle's last row exactly at the end of the GPU's buffer passes; one row more is outside it
        ClearTwin w;
        const uint32_t rows = uint32_t(w.t->buffer()->bo().size() / w.t->bytesPerRow());
        w.at(REG_A6XX_GRAS_2D_DST_BR) = regXY(63, rows - 1);
        Raw raw(w.r);
        CHECK_EQ(raw.submit(w.words), 0);
        w.at(REG_A6XX_GRAS_2D_DST_BR) = regXY(63, rows);
        CHECK(has(w.fault(), "rows of 256 bytes: outside every buffer"));
    }
}

// --- blending: colour attachment 0's blend state into RB_MRT_CONTROL / RB_MRT_BLEND_CONTROL, the constants as floats ---

TEST(a_draw_blends_as_the_pipeline_says) {
    using namespace a6xx;
    Rig r;
    auto t = target(r);
    RenderPass pass;
    pass.color0 = t.get();
    // off (Metal's default): the write mask alone, all four components, no blend anywhere
    {
        Encoded e(r, flatProgram(), pass, wholeDraw());
        CHECK(e.ok);
        CHECK_EQ(e.reg(regRbMrt(REG_A6XX_RB_MRT_CONTROL, 0)), 0x780u);
        CHECK_EQ(e.reg(regRbMrt(REG_A6XX_RB_MRT_BLEND_CONTROL, 0)), 0u);
        CHECK_EQ(e.reg(REG_A6XX_SP_BLEND_CNTL), 0x100u);
        CHECK_EQ(e.reg(REG_A6XX_RB_BLEND_CNTL), 0xffff0100u);
    }
    // source-over, straight alpha: rgb SourceAlpha / OneMinusSourceAlpha, alpha One / OneMinusSourceAlpha, both Add.
    // As literals: FACTOR_SRC_ALPHA 6, FACTOR_ONE_MINUS_SRC_ALPHA 7 << 8, FACTOR_ONE 1 << 16, 7 << 24
    Program p = flatProgram();
    p.blend = ColorBlend{true, 0, 0, 4, 5, 1, 5, 0xf};
    Draw d = wholeDraw();
    d.blendColor[0] = 0.5f;
    d.blendColor[3] = -1.0f;
    {
        Encoded e(r, p, pass, d);
        CHECK(e.ok);
        CHECK_EQ(e.reg(regRbMrt(REG_A6XX_RB_MRT_CONTROL, 0)), 0x783u);   // BLEND, BLEND2, the four components
        CHECK_EQ(e.reg(regRbMrt(REG_A6XX_RB_MRT_BLEND_CONTROL, 0)), 0x07010706u);
        CHECK_EQ(e.reg(REG_A6XX_SP_BLEND_CNTL), 0x101u);
        CHECK_EQ(e.reg(REG_A6XX_RB_BLEND_CNTL), 0xffff0101u);
        CHECK_EQ(e.reg(REG_A6XX_RB_BLEND_RED_F32), 0x3f000000u);
        CHECK_EQ(e.reg(REG_A6XX_RB_BLEND_GREEN_F32), 0u);
        CHECK_EQ(e.reg(REG_A6XX_RB_BLEND_ALPHA_F32), 0xbf800000u);
        auto cb = drawOnce(r, p, pass, d);
        CHECK(cb->status() == CommandBuffer::kCompleted);
        CHECK_EQ(r.fake->stats().lastDraw.mrtBlendControl, 0x07010706u);
    }
    // every Metal factor onto its adreno number (MTLBlendFactor 0..14 -> adreno_rb_blend_factor), as source RGB, and the
    // five operations as the RGB opcode
    const uint32_t adreno[15] = {0, 1, 4, 5, 6, 7, 8, 9, 10, 11, 16, 12, 13, 14, 15};
    for (uint32_t f = 0; f < 15; f++) {
        Program q = flatProgram();
        q.blend = ColorBlend{true, f % 5, 0, f, 0, 1, 0, 0xf};
        Encoded e(r, q, pass, wholeDraw());
        CHECK(e.ok);
        CHECK_EQ(e.reg(regRbMrt(REG_A6XX_RB_MRT_BLEND_CONTROL, 0)), adreno[f] | (f % 5) << 5 | 1u << 16);
    }
    // the write mask: MTLColorWriteMask Red 8 | Alpha 1 is the component enable's R 1 | A 8; Green 4 alone is G 2
    {
        Program q = flatProgram();
        q.blend.writeMask = 8 | 1;
        Encoded e(r, q, pass, wholeDraw());
        CHECK_EQ(e.reg(regRbMrt(REG_A6XX_RB_MRT_CONTROL, 0)), 0x9u << 7);
        q.blend.writeMask = 4;
        Encoded g(r, q, pass, wholeDraw());
        CHECK_EQ(g.reg(regRbMrt(REG_A6XX_RB_MRT_CONTROL, 0)), 0x2u << 7);
        q.blend.writeMask = 0;   // None: legal, writes nothing
        Encoded z(r, q, pass, wholeDraw());
        CHECK(z.ok);
        CHECK_EQ(z.reg(regRbMrt(REG_A6XX_RB_MRT_CONTROL, 0)), 0u);
        auto cb = drawOnce(r, q, pass, wholeDraw());
        CHECK(cb->status() == CommandBuffer::kCompleted);
    }
    CHECK_EQ(r.fake->stats().faults, 0u);
}

// What a buffer holds, counted as it is recorded (metal_fps reads these beside the GPU time): two draws into one pass
// share it, a draw into another target opens a second, a copy is a pass of its own and is counted as a copy
TEST(a_command_buffer_counts_its_passes_and_draws) {
    Rig r;
    auto t = target(r), u = target(r);
    RenderPass a, b;
    a.color0 = t.get();
    b.color0 = u.get();
    auto cb = r.queue->commandBuffer();
    CHECK(cb->draw(flatProgram(), a, wholeDraw(), Bindings{}, Bindings{}));
    CHECK(cb->draw(flatProgram(), a, wholeDraw(), Bindings{}, Bindings{}));
    CHECK(cb->draw(flatProgram(), b, wholeDraw(), Bindings{}, Bindings{}));
    CHECK(cb->blit(*t, 0, render::BlitRect{0, 0, 16, 16}, *u, 0, render::BlitRect{0, 0, 16, 16}, false));
    const CommandBuffer::Counts& c = cb->counts();
    CHECK_EQ(c.passes, 2u);
    CHECK_EQ(c.draws, 3u);
    CHECK_EQ(c.copies, 1u);
    CHECK_EQ(c.dispatches, 0u);
}

// Profiling: a stamp at each pass's start and after its tail. The buffer still completes on the fake, and the passes
// are described as they were recorded -- a draw pass of 64 x 64 with two draws, then a 16 x 16 copy
TEST(a_profiled_command_buffer_lists_its_passes) {
    Rig r;
    auto t = target(r), u = target(r);
    RenderPass a;
    a.color0 = t.get();
    auto cb = r.queue->commandBuffer();
    cb->setProfile(true);
    CHECK(cb->draw(flatProgram(), a, wholeDraw(), Bindings{}, Bindings{}));
    CHECK(cb->draw(flatProgram(), a, wholeDraw(), Bindings{}, Bindings{}));
    CHECK(cb->blit(*t, 0, render::BlitRect{0, 0, 16, 16}, *u, 0, render::BlitRect{0, 0, 16, 16}, false));
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kCompleted);
    const auto p = cb->passTimes();
    CHECK_EQ(p.size(), size_t(2));
    if (p.size() == 2) {
        CHECK(p[0].kind == CommandBuffer::kPassDraw && p[0].width == 64 && p[0].height == 64 && p[0].draws == 2);
        CHECK(p[1].kind == CommandBuffer::kPassCopy && p[1].width == 16 && p[1].draws == 0);
        // (the fake's counter steps once a stamp: each pass's end one after its start, the copy's after the draw's)
        CHECK(p[0].us > 0 && p[1].us > 0);
    }
    CHECK_EQ(r.fake->stats().faults, 0u);
}

// (a measurement, not a rule: how many words a draw adds to its pass, and of which packets -- the per-draw cost on the
// phone is the command processor reading these)
// A second draw of the same state into the same pass writes only what changed: far fewer words than the first, which
// carries the pass's whole state; with dedupRegs off it writes as many. Both buffers complete on the fake, whose checks
// hold each draw's state together, so the registers left out were the ones already holding their values.
TEST(a_draw_in_an_open_pass_leaves_out_registers_already_holding_their_values) {
    NoDeadFill noDeadFill;   // (redfin hm-int4: its identical draws are counted as recorded, none taken back)
    Rig r;
    auto t = target(r);
    RenderPass a;
    a.color0 = t.get();
    size_t grew[2][2] = {};
    for (int dedup = 0; dedup < 2; dedup++) {
        render::Options o;
        o.dedupRegs = dedup != 0;
        o.gmem = false;   // (a GMEM pass's draws are gathered off the stream until its end)
        auto cb = r.queue->commandBuffer();
        const size_t at0 = cb->streamWords();
        CHECK(cb->draw(flatProgram(), a, wholeDraw(), Bindings{}, Bindings{}, o));
        const size_t at1 = cb->streamWords();
        CHECK(cb->draw(flatProgram(), a, wholeDraw(), Bindings{}, Bindings{}, o));
        const size_t at2 = cb->streamWords();
        grew[dedup][0] = at1 - at0;
        grew[dedup][1] = at2 - at1;
        cb->commit();
        cb->waitUntilCompleted();
        CHECK(cb->status() == CommandBuffer::kCompleted);
    }
    std::printf("       a draw then the same draw: %zu and %zu words written in full, %zu and %zu deduplicated\n", grew[0][0], grew[0][1],
                grew[1][0], grew[1][1]);
    CHECK(grew[1][1] * 3 < grew[0][1]);   // the second draw, deduplicated: under a third of its full size
    CHECK(grew[0][1] + 64 > grew[0][0] - 64 || grew[0][1] > 300);   // (in full, the second draw is a draw's full size)
    CHECK_EQ(r.fake->stats().faults, 0u);
}

TEST(the_words_of_a_draw_counted) {
    Rig r;
    auto t = target(r);
    RenderPass a;
    a.color0 = t.get();
    Encoded e(r, flatProgram(), a, wholeDraw());
    CHECK(e.ok);
    std::map<std::string, uint32_t> words;
    const auto& w = e.stream.words();
    uint32_t regs = 0, total = 0;
    for (size_t i = 0; i < w.size();) {
        pm4::Header h = pm4::decode(w[i]);
        if (h.kind == pm4::Header::kRegisters) regs += 1 + h.count;
        else words["opcode " + std::to_string(h.opcode)] += 1 + h.count;
        total += 1 + h.count;
        i += 1 + h.count;
    }
    std::printf("       a draw with its pass start and end: %u words, %u of them register writes", total, regs);
    for (const auto& [k, v] : words) std::printf("; %s %u", k.c_str(), v);
    std::printf("\n");
}

TEST(a_draw_refuses_a_blend_it_cannot_serve) {
    Rig r;
    auto t = target(r);
    RenderPass pass;
    pass.color0 = t.get();
    auto blendOf = [](uint32_t rgbOp, uint32_t srcRgb, uint32_t dstRgb, uint32_t writeMask = 0xf) {
        Program p = flatProgram();
        p.blend = ColorBlend{true, rgbOp, 0, srcRgb, dstRgb, 1, 0, writeMask};
        return p;
    };
    refused(r, blendOf(0, 15, 0), pass, wholeDraw(), "the source RGB blend factor 15 reads a second source colour, and tri_flat_fs_air writes none ([[color(0), index(1)]])");
    refused(r, blendOf(0, 1, 18), pass, wholeDraw(), "the destination RGB blend factor 18 reads a second source colour, and tri_flat_fs_air writes none ([[color(0), index(1)]])");
    refused(r, blendOf(0, 19, 0), pass, wholeDraw(), "the source RGB blend factor 19: MTLBlendFactor runs 0 to 18");
    refused(r, blendOf(5, 1, 0), pass, wholeDraw(), "blend operation 5: MTLBlendOperation runs Add 0 to Max 4");
    Program mask = flatProgram();
    mask.blend.writeMask = 0x10;
    refused(r, mask, pass, wholeDraw(), "a colour write mask of 16: MTLColorWriteMask has the four bits Red 8, Green 4, Blue 2, Alpha 1");
    Draw d = wholeDraw();
    d.blendColor[2] = std::nanf("");
    refused(r, blendOf(0, 11, 0), pass, d, "a blend colour with a non-finite channel (channel 2)");
    // an integer target does not blend (the FS writes integers: the hand program's integer twin)
    auto u = target(r, 64, 64, kTextureUsageRenderTarget, PixelFormat::kR32Uint);
    RenderPass ints;
    ints.color0 = u.get();
    Program ip = handProgram();
    ip.fs.outputs[0].pad = kElemUint;
    ip.blend = ColorBlend{true, 0, 0, 1, 1, 1, 1, 0xf};
    refused(r, ip, ints, wholeDraw(), "blending into R32Uint: an integer format has no blend (Metal refuses the pipeline too)");
    // ...while the same program with the blend off draws there
    ip.blend.enabled = false;
    Encoded e(r, ip, ints, wholeDraw());
    CHECK(e.ok);
}

// --- textures in the fragment stage: the FS_TEX tables and the prefetch ---------------------------------------------------

namespace {
Program texProgram() { return Program{kernels::tri_color_vs_air, kernels::tri_tex_fs_air, Linkage{}, "tri_tex"}; }

Sampler nearestClamp() {
    Sampler s;
    std::string why;
    CHECK(makeSampler(SamplerDesc{}, &s, &why));
    return s;
}
}  // namespace

// A draw whose program and pass are the last draw's leaves their state out (CommandBuffer::draw's staticKey), and one
// whose program is not takes it all again: in one pass tri_flat, tri_tex, tri_tex end with the GPU holding tri_tex's
// prefetch and outputs, as a pass of tri_tex alone does (left out by the pass alone, the second would keep tri_flat's)
TEST(a_draw_like_the_last_leaves_out_its_program_and_pass_state) {
    using namespace a6xx;
    Rig r;
    auto t = target(r);
    auto tex = target(r, 4, 4, kTextureUsageRead);
    Sampler smp = nearestClamp();
    RenderPass pass;
    pass.color0 = t.get();
    Bindings fsb;
    fsb.textures = {tex.get()};
    fsb.samplers = {&smp};
    const Program tp = texProgram(), fp = flatProgram();
    auto run = [&](std::initializer_list<const Program*> list) {
        auto cb = r.queue->commandBuffer();
        for (const Program* p : list) CHECK(cb->draw(*p, pass, wholeDraw(6), Bindings{}, p == &tp ? fsb : Bindings{}));
        cb->commit();
        cb->waitUntilCompleted();
        CHECK(cb->status() == CommandBuffer::kCompleted);
        return r.fake->stats().lastDraw;
    };
    const auto mixed = run({&fp, &tp, &tp});
    const auto alone = run({&tp});
    CHECK_EQ(mixed.prefetchCount, alone.prefetchCount);
    CHECK_EQ(mixed.prefetchCmd[0], alone.prefetchCmd[0]);
    CHECK_EQ(mixed.renderComponents, alone.renderComponents);
    CHECK_EQ(mixed.fsRenderComponents, alone.fsRenderComponents);
    CHECK_EQ(mixed.spFsMrtReg, alone.spFsMrtReg);
    CHECK_EQ(mixed.mrtFormat, alone.mrtFormat);
    CHECK_EQ(r.fake->stats().faults, 0u);
}

// A compressed texture (TextureDesc::compressed, UBWC): its rows are what replace and read see, and the first draw that
// samples it after they changed copies them in by the 2D engine (the fake faults on a UBWC texture sampled before a
// copy wrote it); a second draw copies nothing, and after another replace the next draw copies again (the twin)
TEST(a_compressed_texture_is_copied_in_before_a_draw_samples_it_after_its_rows_changed) {
    Rig r;
    auto t = target(r);
    TextureDesc cd;
    cd.format = PixelFormat::kBGRA8Unorm;
    cd.width = 256;
    cd.height = 64;
    cd.usage = kTextureUsageRead;
    cd.compressed = true;
    std::string why;
    auto ct = Texture::make(*r.gpu, cd, &why);
    if (ct == nullptr && why.find("this build has none") != std::string::npos) {
        std::printf("       (no Mesa in this build: %s; the compressed copy-in did not run)\n", why.c_str());
        return;
    }
    CHECK(ct != nullptr);
    if (ct == nullptr) { std::printf("       %s\n", why.c_str()); return; }
    CHECK(ct->compressed() && ct->contents() == nullptr && ct->staging() != nullptr);
    std::vector<uint8_t> rows(256 * 64 * 4), back(rows.size());
    for (size_t i = 0; i < rows.size(); i++) rows[i] = uint8_t(i * 7);
    CHECK(ct->replace(0, 0, 256, 64, rows.data(), 256 * 4, &why));
    CHECK(ct->read(0, 0, 256, 64, back.data(), 256 * 4, &why) && back == rows);
    Sampler smp = nearestClamp();
    RenderPass pass;
    pass.color0 = t.get();
    Bindings fsb;
    fsb.textures = {ct.get()};
    fsb.samplers = {&smp};
    auto copiesFor = [&](int draws) {
        const uint32_t before = r.fake->stats().ubwcCopies;
        auto cb = r.queue->commandBuffer();
        for (int i = 0; i < draws; i++) CHECK(cb->draw(texProgram(), pass, wholeDraw(6), Bindings{}, fsb));
        cb->commit();
        cb->waitUntilCompleted();
        CHECK(cb->status() == CommandBuffer::kCompleted);
        return r.fake->stats().ubwcCopies - before;
    };
    CHECK_EQ(copiesFor(2), 1u);
    CHECK_EQ(copiesFor(1), 0u);
    CHECK(ct->replace(0, 0, 16, 16, rows.data(), 256 * 4, &why));
    CHECK_EQ(copiesFor(1), 1u);
    // (GPU-18) CPU-replaced compressed texture sampled mid-pass defers freshen into a pre-submit buffer instead of
    // splitting an open GMEM pass, and encodeGmem bit 8 forces depth store on mid-encoder splits even when DontCare.
    {
        CHECK(ct->replace(0, 0, 16, 16, rows.data(), 256 * 4, &why));
        const uint32_t before = r.fake->stats().ubwcCopies;
        auto cb = r.queue->commandBuffer();
        cb->setGmem(true);
        RenderPass p1 = pass;
        p1.load = LoadAction::kClear;
        RenderPass p2 = p1;
        p2.load = LoadAction::kLoad;
        CHECK(cb->draw(flatProgram(), p1, wholeDraw(6), Bindings{}, Bindings{}));
        CHECK(cb->draw(texProgram(), p2, wholeDraw(6), Bindings{}, fsb));
        cb->commit();
        cb->waitUntilCompleted();
        CHECK(cb->status() == CommandBuffer::kCompleted);
        CHECK_EQ(cb->counts().gmemPasses, 1u);
        CHECK_EQ(cb->counts().passes, 1u);
        CHECK_EQ(r.fake->stats().ubwcCopies - before, 1u);

        TextureDesc dd;
        dd.format = PixelFormat::kDepth32Float;
        dd.width = t->width();
        dd.height = t->height();
        dd.usage = kTextureUsageRenderTarget;
        auto dep = Texture::make(*r.gpu, dd, &why);
        CHECK(dep != nullptr);
        if (dep != nullptr) {
            RenderPass dp = p1;
            dp.depth = dep.get();
            dp.depthLoad = LoadAction::kClear;
            dp.depthStore = StoreAction::kDontCare;
            render::GmemPlan plan{};
            plan.binW = 64; plan.binH = 64; plan.cols = 1; plan.rows = 1;
            plan.area[0] = 0; plan.area[1] = 0; plan.area[2] = 63; plan.area[3] = 63;
            plan.base[0] = 0; plan.depthBase = 64 * 64 * 4;
            auto countDepthStores = [&](uint32_t storeMask) {
                pm4::Stream s;
                render::encodeGmem(s, dp, plan, {}, 0x100000, render::Options{}, 0, storeMask, false);
                uint32_t n = 0;
                const auto& sw = s.words();
                for (size_t i = 0; i < sw.size();) {
                    pm4::Header h = pm4::decode(sw[i]);
                    if (h.kind == pm4::Header::kRegisters) {
                        for (uint32_t k = 0; k < h.count; k++) {
                            if (h.reg + k == a6xx::REG_A6XX_RB_BLIT_INFO &&
                                sw[i + 1 + k] == a6xx::rbBlitInfo(a6xx::BLIT_EVENT_STORE, true, 0, true)) {
                                n++;
                            }
                        }
                    }
                    i += 1 + h.count;
                }
                return n;
            };
            CHECK_EQ(countDepthStores(1u), 0u);
            CHECK(countDepthStores(1u | (1u << 8)) >= 1u);
        }
    }
    CHECK_EQ(r.fake->stats().faults, 0u);
    if (r.fake->stats().faults) std::printf("       %s\n", r.fake->stats().lastFault.c_str());
}

// (redfin ws-hm-ubwc) HM_UBWC_RT: a compressed render target of CoreAnimation's kind (2D, one level, one sample, BGRA8,
// render target and shader read). Null when this build has no Mesa (the UBWC layout is fdl6's).
std::shared_ptr<Texture> ubwcTarget(Rig& r, uint32_t w, uint32_t h, PixelFormat format = PixelFormat::kBGRA8Unorm) {
    TextureDesc d;
    d.format = format;
    d.width = w;
    d.height = h;
    d.usage = kTextureUsageRenderTarget | kTextureUsageRead;
    d.compressed = true;
    std::string why;
    auto t = Texture::make(*r.gpu, d, &why);
    if (t == nullptr && why.find("this build has none") != std::string::npos) {
        std::printf("       (no Mesa in this build: %s; the UBWC render target test did not run)\n", why.c_str());
        return nullptr;
    }
    CHECK(t != nullptr);
    if (t == nullptr) std::printf("       %s\n", why.c_str());
    if (t != nullptr) CHECK(t->compressed() && t->staging() == nullptr && t->contents() == nullptr);
    return t;
}

bool runAll(Rig& r, const std::function<void(CommandBuffer&)>& record) {
    auto cb = r.queue->commandBuffer();
    record(*cb);
    cb->commit();
    cb->waitUntilCompleted();
    if (cb->status() != CommandBuffer::kCompleted) std::printf("       %s | %s\n", cb->error().c_str(), r.fake->stats().lastFault.c_str());
    return cb->status() == CommandBuffer::kCompleted;
}

// A compressed render target as the RB writes it (tu6_emit_mrt, tu6_emit_render_cntl): TILE6_3, WZYX whatever the
// format's swap (the CCU ignores the swap of a tiled layout), its flag buffer in RB_MRT_FLAG_BUFFER[0] and its bit in
// RB_RENDER_CNTL.FLAG_MRTS; its flag buffer zeroed when it is made; then Cleared (a 2D fill through its flags), drawn,
// and sampled by the next pass through a FLAG descriptor -- the fake faulting on any linear read or write of it.
TEST(a_compressed_render_target_is_cleared_drawn_and_sampled_through_its_flags) {
    using namespace a6xx;
    Rig r;
    auto u = ubwcTarget(r, 64, 64);
    if (u == nullptr) return;
    // (a fresh buffer is zero in the fake; the made texture's flags are zero whatever the buffer held)
    CHECK_EQ(u->flagAddress() - u->buffer()->gpuAddress() + u->flagLayerSize() <= u->buffer()->length(), true);
    RenderPass up;
    up.color0 = u.get();
    up.load = LoadAction::kClear;
    up.clearColor[0] = 0.25;
    up.clearColor[3] = 1.0;
    Encoded e(r, flatProgram(), up, wholeDraw());
    CHECK(e.ok);
    const uint32_t info = e.reg(REG_A6XX_RB_MRT_BUF_INFO);
    CHECK_EQ((info & A6XX_RB_MRT_BUF_INFO_COLOR_TILE_MODE__MASK) >> A6XX_RB_MRT_BUF_INFO_COLOR_TILE_MODE__SHIFT, uint32_t(TILE6_3));
    CHECK_EQ((info & A6XX_RB_MRT_BUF_INFO_COLOR_SWAP__MASK) >> A6XX_RB_MRT_BUF_INFO_COLOR_SWAP__SHIFT, uint32_t(WZYX));
    CHECK_EQ(e.reg(REG_A6XX_RB_MRT_FLAG_BUFFER_ADDR), uint32_t(u->flagAddress()));
    CHECK_EQ((e.reg(REG_A6XX_RB_RENDER_CNTL) & A6XX_RB_RENDER_CNTL_FLAG_MRTS__MASK) >> A6XX_RB_RENDER_CNTL_FLAG_MRTS__SHIFT, 1u);
    auto t = target(r);
    RenderPass tp;
    tp.color0 = t.get();
    Sampler smp = nearestClamp();
    Bindings fsb;
    fsb.textures = {u.get()};
    fsb.samplers = {&smp};
    const auto before = r.fake->stats();
    CHECK(runAll(r, [&](CommandBuffer& cb) {
        CHECK(cb.draw(flatProgram(), up, wholeDraw(), Bindings{}, Bindings{}));
        CHECK(cb.draw(texProgram(), tp, wholeDraw(6), Bindings{}, fsb));
    }));
    const auto after = r.fake->stats();
    CHECK_EQ(after.ubwcFills - before.ubwcFills, 1u);
    CHECK_EQ(after.ubwcDraws - before.ubwcDraws, 1u);
    CHECK(after.ubwcSamples - before.ubwcSamples >= 1u);
    CHECK_EQ(after.faults, 0u);
    // the sampled descriptor: TILE6_3, FLAG and TILE_ALL, WZYX, the flag buffer in dwords 7-8
    const TexConst d = u->sampledDescriptor();
    CHECK_EQ((d.dword[0] & A6XX_TEX_CONST_0_TILE_MODE__MASK) >> A6XX_TEX_CONST_0_TILE_MODE__SHIFT, uint32_t(TILE6_3));
    CHECK_EQ((d.dword[0] & A6XX_TEX_CONST_0_SWAP__MASK) >> A6XX_TEX_CONST_0_SWAP__SHIFT, uint32_t(WZYX));
    CHECK((d.dword[3] & A6XX_TEX_CONST_3_FLAG) != 0 && (d.dword[3] & A6XX_TEX_CONST_3_TILE_ALL) != 0);
    CHECK_EQ(d.dword[7], uint32_t(u->flagAddress()));
    // a view in the format of the same storage reads it compressed; one with the other swap (RGBA8 over BGRA8) is refused
    std::string why;
    auto srgb = Texture::view(u, PixelFormat::kBGRA8UnormSrgb, TextureType::k2D, 0, 1, 0, 1, &why);
    CHECK(srgb != nullptr && srgb->compressed());
    CHECK(Texture::view(u, PixelFormat::kRGBA8Unorm, TextureType::k2D, 0, 1, 0, 1, &why) == nullptr);
}

// The model catches the bug behind HM_UBWC_RT's whitish-green dock (hmt4): a UBWC target read through a LINEAR
// descriptor (what Texture::levelDescriptor gave a framebuffer fetch before hmv3) -- its compressed blocks taken as
// pixels. Here a linear texture over the target's data, as that descriptor described it, sampled after a draw.
TEST(the_fake_faults_on_a_linear_read_of_a_compressed_render_target) {
    Rig r;
    auto u = ubwcTarget(r, 64, 64);
    if (u == nullptr) return;
    RenderPass up;
    up.color0 = u.get();
    up.load = LoadAction::kClear;
    CHECK(runAll(r, [&](CommandBuffer& cb) { CHECK(cb.draw(flatProgram(), up, wholeDraw(), Bindings{}, Bindings{})); }));
    CHECK_EQ(r.fake->stats().faults, 0u);
    TextureDesc ld;
    ld.format = PixelFormat::kBGRA8Unorm;
    ld.width = 64;
    ld.height = 64;
    ld.usage = kTextureUsageRead;
    std::string why;
    auto linear = Texture::overBuffer(u->buffer(), u->gpuAddress() - u->buffer()->gpuAddress(), u->level(0).pitch, ld, &why);
    CHECK(linear != nullptr);
    if (linear == nullptr) { std::printf("       %s\n", why.c_str()); return; }
    auto t = target(r);
    RenderPass tp;
    tp.color0 = t.get();
    Sampler smp = nearestClamp();
    Bindings fsb;
    fsb.textures = {linear.get()};
    fsb.samplers = {&smp};
    runAll(r, [&](CommandBuffer& cb) { CHECK(cb.draw(texProgram(), tp, wholeDraw(6), Bindings{}, fsb)); });
    CHECK_EQ(r.fake->stats().faults, 1u);
    CHECK(r.fake->stats().lastFault.find("linear read") != std::string::npos);
}

// A framebuffer fetch from a compressed target in sysmem (CoreAnimation's materials blend by fetch): the slot gets the
// target's level descriptor WITH its tiles and flags (hmv3's levelDescriptor fix), after the CCU flush and the cache
// invalidate; two fetching draws in one pass, the fake judging the descriptor (a linear one is a fault, above).
TEST(a_framebuffer_fetch_from_a_compressed_target_reads_it_through_its_flags) {
    using namespace a6xx;
    Rig r;
    auto u = ubwcTarget(r, 64, 64);
    if (u == nullptr) return;
    const Program fb{kernels::tri_flat_vs_air, kernels::tri_fb_fs_air, Linkage{}, "tri_fb"};
    RenderPass up;
    up.color0 = u.get();
    up.load = LoadAction::kClear;
    render::Options sysmem;
    sysmem.gmem = false;
    sysmem.fbReadOrdered = false;
    const auto before = r.fake->stats();
    CHECK(runAll(r, [&](CommandBuffer& cb) {
        CHECK(cb.draw(flatProgram(), up, wholeDraw(6), Bindings{}, Bindings{}, sysmem));
        RenderPass again = up;
        again.load = LoadAction::kLoad;
        CHECK(cb.draw(fb, again, wholeDraw(6), Bindings{}, Bindings{}, sysmem));
        CHECK(cb.draw(fb, again, wholeDraw(6), Bindings{}, Bindings{}, sysmem));
    }));
    const auto after = r.fake->stats();
    CHECK_EQ(after.faults, 0u);
    CHECK(after.ubwcSamples - before.ubwcSamples >= 2u);
    const auto d = r.fake->memory(after.lastDraw.fsTexConst, 64);
    const TexConst want = u->levelDescriptor(0);
    CHECK(d.size() == 64 && memcmp(d.data(), want.dword, 64) == 0);
    CHECK((want.dword[3] & A6XX_TEX_CONST_3_FLAG) != 0);
}

// CoreAnimation's blur chain over compressed targets: a full-size target drawn, downsampled by a draw sampling it
// into a half-size compressed target, that one sampled into a quarter-size linear one; the full one copied into another
// compressed target (the backdrop capture: UBWC to UBWC by the 2D engine, flags at both ends) and resolved into linear
// rows (UBWC to linear, what a consumer that cannot take UBWC is given). No linear read or write of any UBWC image.
TEST(a_blur_chain_runs_over_compressed_targets_with_copies_in_and_out_of_them) {
    Rig r;
    auto full = ubwcTarget(r, 256, 128), half = ubwcTarget(r, 128, 64), capture = ubwcTarget(r, 256, 128);
    if (full == nullptr || half == nullptr || capture == nullptr) return;
    auto quarter = target(r, 64, 32, kTextureUsageRenderTarget | kTextureUsageRead, PixelFormat::kBGRA8Unorm);
    auto rows = target(r, 256, 128, kTextureUsageRenderTarget | kTextureUsageRead, PixelFormat::kBGRA8Unorm);
    Sampler smp = nearestClamp();
    RenderPass fp, hp, qp;
    fp.color0 = full.get();
    fp.load = LoadAction::kClear;
    hp.color0 = half.get();
    hp.load = LoadAction::kDontCare;
    qp.color0 = quarter.get();
    qp.load = LoadAction::kDontCare;
    Bindings fromFull, fromHalf;
    fromFull.textures = {full.get()};
    fromFull.samplers = {&smp};
    fromHalf.textures = {half.get()};
    fromHalf.samplers = {&smp};
    const auto before = r.fake->stats();
    CHECK(runAll(r, [&](CommandBuffer& cb) {
        CHECK(cb.draw(flatProgram(), fp, wholeDraw(6, 256, 128), Bindings{}, Bindings{}));
        CHECK(cb.draw(texProgram(), hp, wholeDraw(6, 128, 64), Bindings{}, fromFull));
        CHECK(cb.draw(texProgram(), qp, wholeDraw(6, 64, 32), Bindings{}, fromHalf));
        CHECK(cb.blit(*full, 0, render::BlitRect{0, 0, 256, 128}, *capture, 0, render::BlitRect{0, 0, 256, 128}, false));
        CHECK(cb.blit(*full, 0, render::BlitRect{16, 8, 64, 32}, *capture, 0, render::BlitRect{32, 16, 64, 32}, false));
        CHECK(cb.blit(*capture, 0, render::BlitRect{0, 0, 256, 128}, *rows, 0, render::BlitRect{0, 0, 256, 128}, false));
    }));
    const auto after = r.fake->stats();
    CHECK_EQ(after.faults, 0u);
    CHECK_EQ(after.ubwcDraws - before.ubwcDraws, 2u);
    CHECK(after.ubwcSamples - before.ubwcSamples >= 2u);
    CHECK_EQ(after.ubwcToUbwcCopies - before.ubwcToUbwcCopies, 2u);
    CHECK_EQ(after.ubwcResolves - before.ubwcResolves, 1u);
    // what still refuses: a scaled or filtered copy into a compressed target, a copy from a level past 0
    std::string why;
    auto cb = r.queue->commandBuffer();
    CHECK(!cb->blit(*full, 0, render::BlitRect{0, 0, 256, 128}, *half, 0, render::BlitRect{0, 0, 128, 64}, true));
}

// (ws-hm-ubwc2) HM_UBWC_RT's rule set: Mesa's 16-wide floor always (fdl6 lays out narrower images linear), and
// HM_UBWC_MIN (default 512x512) keeping CoreAnimation's low-resolution blur intermediates linear while the full-screen
// 1125x2436-class and half-size targets stay compressed; HM_UBWC_ALIGN=1 whole 16x4 blocks only
TEST(ubwc2_the_rule_set_keeps_small_intermediates_linear_and_full_screen_targets_compressed) {
    const UbwcRules saved = ubwcRules();
    const uint32_t rt = kTextureUsageRenderTarget | kTextureUsageRead;
    UbwcRules r;   // the defaults
    setUbwcRules(r);
    CHECK(ubwcRenderTargetEligible(1125, 2436, rt));
    CHECK(ubwcRenderTargetEligible(1127, 2438, rt));
    CHECK(ubwcRenderTargetEligible(1131, 2442, rt));
    CHECK(ubwcRenderTargetEligible(565, 1220, rt));
    CHECK(ubwcRenderTargetEligible(1028, 2052, rt));
    std::string why;
    for (auto [w, h] : {std::pair<uint32_t, uint32_t>{284, 611}, {146, 310}, {74, 156}, {76, 158}, {128, 64}, {192, 64}, {269, 107}, {173, 384}, {8, 8}}) {
        CHECK(!ubwcRenderTargetEligible(w, h, rt, &why));
        CHECK(why.find("stays linear") != std::string::npos);
    }
    CHECK(!ubwcRenderTargetEligible(1125, 2436, rt | kTextureUsageWrite, &why));
    r.minWidth = 16;
    r.minHeight = 4;
    setUbwcRules(r);
    CHECK(ubwcRenderTargetEligible(74, 156, rt));
    CHECK(ubwcRenderTargetEligible(16, 4, rt));
    CHECK(!ubwcRenderTargetEligible(15, 64, rt, &why));
    CHECK(why.find("FDL_MIN_UBWC_WIDTH") != std::string::npos);
    r.minWidth = r.minHeight = 0;   // (Mesa's floor holds whatever HM_UBWC_MIN says)
    setUbwcRules(r);
    CHECK(!ubwcRenderTargetEligible(8, 8, rt));
    r.aligned = true;
    setUbwcRules(r);
    CHECK(!ubwcRenderTargetEligible(1127, 2438, rt, &why));
    CHECK(why.find("16x4") != std::string::npos);
    CHECK(ubwcRenderTargetEligible(1136, 2436, rt));
    CHECK_EQ(hakios_metal_ubwc_rt_ok(1136, 2436, rt), 1);
    CHECK_EQ(hakios_metal_ubwc_rt_ok(1127, 2438, rt), 0);
    setUbwcRules(saved);
    // and Texture::make itself refuses a compressed texture under 16 wide (the plug-in asks the rules first)
    Rig rig;
    TextureDesc d;
    d.format = PixelFormat::kBGRA8Unorm;
    d.width = 8;
    d.height = 64;
    d.usage = rt;
    d.compressed = true;
    CHECK(Texture::make(*rig.gpu, d, &why) == nullptr);
    CHECK(why.find("16") != std::string::npos || why.find("this build has none") != std::string::npos);   // (a build without Mesa refuses every one)
}

// (ws-hm-ubwc2) the folder backdrop's white texels: a framebuffer fetch from a small, odd-sized compressed target in
// a downsample chain (a full target, a 75x38 one drawn from it -- partial 16x4 blocks at its right and bottom edges --
// then fetched from twice in sysmem). Under HM_UBWC_FETCH=1 (the default) the fetching draws run FLUSH_PER_OVERLAP_
// AND_OVERWRITE, as turnip's sysmem feedback loops do; under 0 (int6's NO_FLUSH) the model names both as out-of-step
// reads: the RB's blocks and flags leave the CCU apart inside the draw, and another primitive's fetch reads them so
TEST(ubwc2_a_fetch_from_a_small_odd_sized_compressed_intermediate_flushes_per_overlap_in_sysmem) {
    using namespace a6xx;
    const UbwcRules saved = ubwcRules();
    Rig r;
    auto full = ubwcTarget(r, 300, 152), small = ubwcTarget(r, 75, 38);
    if (full == nullptr || small == nullptr) return;
    const Program fb{kernels::tri_flat_vs_air, kernels::tri_fb_fs_air, Linkage{}, "tri_fb"};
    Sampler smp = nearestClamp();
    RenderPass fp, sp;
    fp.color0 = full.get();
    fp.load = LoadAction::kClear;
    sp.color0 = small.get();
    sp.load = LoadAction::kDontCare;
    RenderPass again = sp;
    again.load = LoadAction::kLoad;
    Bindings fromFull;
    fromFull.textures = {full.get()};
    fromFull.samplers = {&smp};
    render::Options sysmem;
    sysmem.gmem = false;
    sysmem.fbReadOrdered = false;
    auto chain = [&](CommandBuffer& cb) {
        CHECK(cb.draw(flatProgram(), fp, wholeDraw(6, 300, 152), Bindings{}, Bindings{}, sysmem));
        CHECK(cb.draw(texProgram(), sp, wholeDraw(6, 75, 38), Bindings{}, fromFull, sysmem));
        CHECK(cb.draw(fb, again, wholeDraw(6, 75, 38), Bindings{}, Bindings{}, sysmem));
        CHECK(cb.draw(fb, again, wholeDraw(6, 75, 38), Bindings{}, Bindings{}, sysmem));
    };
    UbwcRules on = saved;
    on.fetch = 1;
    setUbwcRules(on);
    auto before = r.fake->stats();
    CHECK(runAll(r, chain));
    auto after = r.fake->stats();
    CHECK_EQ(after.faults, 0u);
    CHECK_EQ(after.ubwcFetchDraws - before.ubwcFetchDraws, 2u);
    CHECK_EQ(after.ubwcFetchFlushed - before.ubwcFetchFlushed, 2u);
    {   // the word itself, and a linear target's fetch keeps NO_FLUSH under 1 (int6's, the known-good) and gets it under 2
        Encoded e(r, fb, again, wholeDraw(6, 75, 38), sysmem);
        CHECK(e.ok);
        CHECK_EQ((e.reg(REG_A6XX_GRAS_SC_CNTL) & A6XX_GRAS_SC_CNTL_SINGLE_PRIM_MODE__MASK) >> A6XX_GRAS_SC_CNTL_SINGLE_PRIM_MODE__SHIFT,
                 uint32_t(FLUSH_PER_OVERLAP_AND_OVERWRITE));
        auto lin = target(r, 75, 38, kTextureUsageRenderTarget | kTextureUsageRead, PixelFormat::kBGRA8Unorm);
        RenderPass lp;
        lp.color0 = lin.get();
        Encoded l1(r, fb, lp, wholeDraw(6, 75, 38), sysmem);
        CHECK_EQ((l1.reg(REG_A6XX_GRAS_SC_CNTL) & A6XX_GRAS_SC_CNTL_SINGLE_PRIM_MODE__MASK) >> A6XX_GRAS_SC_CNTL_SINGLE_PRIM_MODE__SHIFT, uint32_t(NO_FLUSH));
        UbwcRules all = on;
        all.fetch = 2;
        setUbwcRules(all);
        Encoded l2(r, fb, lp, wholeDraw(6, 75, 38), sysmem);
        CHECK_EQ((l2.reg(REG_A6XX_GRAS_SC_CNTL) & A6XX_GRAS_SC_CNTL_SINGLE_PRIM_MODE__MASK) >> A6XX_GRAS_SC_CNTL_SINGLE_PRIM_MODE__SHIFT,
                 uint32_t(FLUSH_PER_OVERLAP_AND_OVERWRITE));
        // a non-fetching draw into the compressed target keeps NO_FLUSH
        setUbwcRules(on);
        Encoded plain(r, flatProgram(), sp, wholeDraw(6, 75, 38), sysmem);
        CHECK_EQ((plain.reg(REG_A6XX_GRAS_SC_CNTL) & A6XX_GRAS_SC_CNTL_SINGLE_PRIM_MODE__MASK) >> A6XX_GRAS_SC_CNTL_SINGLE_PRIM_MODE__SHIFT, uint32_t(NO_FLUSH));
    }
    // int6's encoding (HM_UBWC_FETCH=0): the model names the out-of-step fetches
    UbwcRules off = saved;
    off.fetch = 0;
    setUbwcRules(off);
    before = r.fake->stats();
    CHECK(runAll(r, chain));
    after = r.fake->stats();
    CHECK_EQ(after.ubwcFetchDraws - before.ubwcFetchDraws, 2u);
    CHECK_EQ(after.ubwcFetchFlushed - before.ubwcFetchFlushed, 0u);
    CHECK(after.lastUbwcFetch.find("SINGLE_PRIM_MODE 0") != std::string::npos);
    setUbwcRules(saved);
}

// (ws-hm-ubwc2) a compressed target made over a recycled buffer (the kernel's reuse list hands a client back a closed
// buffer of the same size without zeroing it, xnu 0156; the fake's recycleBuffers): its make clears the flags the last
// owner left -- and, for a small one under HM_UBWC_ZERO, its pixels too -- so a first pass that draws only part of it
// (a scissor) and the sample after read what a fresh buffer reads. A make that left the flags (scribbled here after
// it) is what the model faults on at the first write.
TEST(ubwc2_a_reused_buffer_under_a_new_compressed_target_starts_from_clean_flags) {
    const UbwcRules saved = ubwcRules();
    Rig r;
    r.fake->recycleBuffers(true);
    uint64_t flagsAt = 0, dataAt = 0, length = 0;
    {
        auto a = ubwcTarget(r, 120, 40);
        if (a == nullptr) { r.fake->recycleBuffers(false); return; }
        RenderPass ap;
        ap.color0 = a.get();
        ap.load = LoadAction::kClear;
        CHECK(runAll(r, [&](CommandBuffer& cb) { CHECK(cb.draw(flatProgram(), ap, wholeDraw(6, 120, 40), Bindings{}, Bindings{})); }));
        flagsAt = a->flagAddress();
        dataAt = a->gpuAddress();
        length = a->buffer()->length();
        // what the GPU left in it: flags and blocks of some other content
        std::vector<uint8_t> junk(length, 0xa5);
        CHECK(r.fake->scribble(a->buffer()->gpuAddress(), junk.data(), length));
    }
    auto drawPart = [&](const Texture& t, std::string* fault) {
        auto out = target(r);
        RenderPass bp;
        bp.color0 = &t;
        bp.load = LoadAction::kLoad;
        Draw part = wholeDraw(6, 120, 40);
        part.scissor = Scissor{16, 8, 40, 16};
        RenderPass op;
        op.color0 = out.get();
        Sampler smp = nearestClamp();
        Bindings fsb;
        fsb.textures = {&t};
        fsb.samplers = {&smp};
        auto cb = r.queue->commandBuffer();
        CHECK(cb->draw(flatProgram(), bp, part, Bindings{}, Bindings{}));
        CHECK(cb->draw(texProgram(), op, wholeDraw(6), Bindings{}, fsb));
        cb->commit();
        cb->waitUntilCompleted();
        if (fault != nullptr) *fault = r.fake->stats().lastFault;
        return cb->status() == CommandBuffer::kCompleted;
    };
    UbwcRules z = saved;
    z.zeroKiB = 2048;
    setUbwcRules(z);
    {
        // (GPU-37) HM_UBWC_FASTZERO=1 (default): flag buffer zeroed on CPU, pixels deferred to GPU CP_BLIT on non-Clear first use
        setenv("HM_UBWC_FASTZERO", "1", 1);
        auto bf = ubwcTarget(r, 120, 40);
        CHECK(bf != nullptr);
        if (bf == nullptr) { unsetenv("HM_UBWC_FASTZERO"); setUbwcRules(saved); return; }
        CHECK(bf->needsUbwcZero());
        const auto flagsF = r.fake->memory(flagsAt, dataAt - flagsAt);
        CHECK(!flagsF.empty() && std::all_of(flagsF.begin(), flagsF.end(), [](uint8_t v) { return v == 0; }));
        const auto faultsF = r.fake->stats().faults;
        CHECK(drawPart(*bf, nullptr));
        CHECK(!bf->needsUbwcZero());
        CHECK_EQ(r.fake->stats().faults, faultsF);
        std::vector<uint8_t> junkF(length, 0x5a);
        CHECK(r.fake->scribble(bf->buffer()->gpuAddress(), junkF.data(), length));
    }
    {
        // Legacy HM_UBWC_FASTZERO=0: CPU memset zeroes pixels at Texture::make()
        setenv("HM_UBWC_FASTZERO", "0", 1);
        auto b = ubwcTarget(r, 120, 40);
        unsetenv("HM_UBWC_FASTZERO");
        CHECK(b != nullptr);
        if (b == nullptr) { setUbwcRules(saved); return; }
        CHECK_EQ(b->flagAddress(), flagsAt);   // the same memory
        CHECK_EQ(b->gpuAddress(), dataAt);
        const auto flags = r.fake->memory(flagsAt, dataAt - flagsAt), pixels = r.fake->memory(dataAt, 64);
        CHECK(!flags.empty() && std::all_of(flags.begin(), flags.end(), [](uint8_t v) { return v == 0; }));
        CHECK(!pixels.empty() && std::all_of(pixels.begin(), pixels.end(), [](uint8_t v) { return v == 0; }));   // (HM_UBWC_ZERO: a small one's pixels too)
        const auto faults = r.fake->stats().faults;
        CHECK(drawPart(*b, nullptr));
        CHECK_EQ(r.fake->stats().faults, faults);
        std::vector<uint8_t> junk(length, 0x5a);
        CHECK(r.fake->scribble(b->buffer()->gpuAddress(), junk.data(), length));
    }
    z.zeroKiB = 0;   // int6's: flags only, the pixels as the buffer held them
    setUbwcRules(z);
    {
        auto c = ubwcTarget(r, 120, 40);
        CHECK(c != nullptr && c->flagAddress() == flagsAt);
        if (c == nullptr) { setUbwcRules(saved); return; }
        const auto flags = r.fake->memory(flagsAt, dataAt - flagsAt), pixels = r.fake->memory(dataAt, 64);
        CHECK(std::all_of(flags.begin(), flags.end(), [](uint8_t v) { return v == 0; }));
        CHECK(std::all_of(pixels.begin(), pixels.end(), [](uint8_t v) { return v == 0x5a; }));
        // a make that left the last owner's flags: the first write into it is the model's fault
        std::vector<uint8_t> stale(dataAt - flagsAt, 0x3c);
        CHECK(r.fake->scribble(flagsAt, stale.data(), stale.size()));
        std::string fault;
        CHECK(!drawPart(*c, &fault));
        CHECK(fault.find("flag byte") != std::string::npos);
    }
    setUbwcRules(saved);
    r.fake->recycleBuffers(false);
}

// (ws-hm-ubwc2) HM_UBWC_LOG: the lines one phone run settles the folder backdrop with -- each compressed target made
// (size, layout, partial edge blocks), each kept linear by the rules, a first use that is not a Clear, a fetch and the
// SINGLE_PRIM_MODE it gets, a draw of part of one, a copy by a part or off the block bounds; none with the log off
TEST(ubwc2_the_ubwc_log_names_targets_fetches_partial_draws_and_copies) {
    const UbwcRules saved = ubwcRules();
    static std::string said;
    said.clear();
    render::setNotice([](const char* text) { said += text; said += "\n"; });
    UbwcRules quiet = saved;
    quiet.log = false;
    setUbwcRules(quiet);
    Rig r;
    CHECK(!ubwcRenderTargetEligible(100, 100, kTextureUsageRenderTarget));
    auto q = ubwcTarget(r, 64, 64);
    CHECK(said.empty());
    UbwcRules loud = saved;
    loud.log = true;
    setUbwcRules(loud);
    CHECK(!ubwcRenderTargetEligible(101, 99, kTextureUsageRenderTarget));
    auto u = ubwcTarget(r, 75, 38), v = ubwcTarget(r, 80, 40);
    if (u == nullptr || v == nullptr) { render::setNotice(nullptr); setUbwcRules(saved); return; }
    const Program fb{kernels::tri_flat_vs_air, kernels::tri_fb_fs_air, Linkage{}, "tri_fb"};
    RenderPass up;
    up.color0 = u.get();
    up.load = LoadAction::kDontCare;
    Draw part = wholeDraw(6, 75, 38);
    part.scissor = Scissor{0, 0, 40, 20};
    render::Options sysmem;
    sysmem.gmem = false;
    CHECK(runAll(r, [&](CommandBuffer& cb) {
        RenderPass vp;
        vp.color0 = v.get();
        vp.load = LoadAction::kClear;
        CHECK(cb.draw(flatProgram(), vp, wholeDraw(6, 80, 40), Bindings{}, Bindings{}, sysmem));
        CHECK(cb.draw(flatProgram(), up, part, Bindings{}, Bindings{}, sysmem));
        RenderPass again = up;
        again.load = LoadAction::kLoad;
        CHECK(cb.draw(fb, again, wholeDraw(6, 75, 38), Bindings{}, Bindings{}, sysmem));
        CHECK(cb.blit(*v, 0, render::BlitRect{0, 0, 40, 20}, *u, 0, render::BlitRect{3, 5, 40, 20}, false));
    }));
    render::setNotice(nullptr);
    setUbwcRules(saved);
    if (getenv("HM_TEST_SAY")) std::printf("%s", said.c_str());
    CHECK(said.find("ubwc: 101x99 stays linear: under HM_UBWC_MIN") != std::string::npos);
    CHECK(said.find("ubwc: made 75x38 fmt 80") != std::string::npos);
    CHECK(said.find("partial edge blocks") != std::string::npos);
    CHECK(said.find("ubwc: first use of UBWC 75x38 (attachment 0) by a dontcare pass, not a Clear") != std::string::npos);
    CHECK(said.find("ubwc: part of UBWC 75x38 drawn (dontcare pass): scissor 0,0 40x20") != std::string::npos);
    CHECK(said.find("ubwc: fetch from UBWC 75x38 (attachment 0, load pass, tri_fb): sysmem SINGLE_PRIM_MODE FLUSH_PER_OVERLAP_AND_OVERWRITE") != std::string::npos);
    CHECK(said.find("ubwc: copy UBWC 80x40 [0,0 40x20] -> UBWC 75x38 [3,5 40x20], not on 16x4 block bounds") != std::string::npos);
    CHECK(said.find("first use of UBWC 80x40") == std::string::npos);   // (a Clear is not said)
    if (said.find("ubwc: fetch from") == std::string::npos) std::printf("%s", said.c_str());
}

TEST(a_draw_samples_a_texture_through_the_fs_prefetch) {
    using namespace a6xx;
    Rig r;
    auto t = target(r);
    auto tex = target(r, 4, 4, kTextureUsageRead);
    Sampler smp = nearestClamp();
    RenderPass pass;
    pass.color0 = t.get();
    Bindings fsb;
    fsb.textures = {tex.get()};
    fsb.samplers = {&smp};
    Encoded e(r, texProgram(), pass, wholeDraw(6), render::Options{}, Bindings{}, fsb);
    CHECK(e.ok);
    if (!e.ok) std::printf("       %s\n", e.error.c_str());
    // the prefetch, as literals: COUNT 1 (the FS reads its perspective barycentric, so no IJ_WRITE_DISABLE) and ENDOFQUAD
    // (0x10: an implicit-level sample needs its quads whole, compiler.cpp: needsQuadHelpers), then the command: src 0,
    // sampler 0, texture 0, dst r0.z (2) << 16, wrmask 0xf << 22, TEX_PREFETCH_SAM (1) << 29
    CHECK_EQ(e.reg(REG_A6XX_SP_FS_PREFETCH_CNTL), 0x11u);
    CHECK_EQ(e.reg(REG_A6XX_SP_FS_PREFETCH_CMD), 0x23c20000u);
    CHECK_EQ(e.reg(REG_A6XX_SP_FS_PREFETCH_CNTL + 1), 0x23c20000u);   // ...in the same pkt4 as the CNTL
    // the tables in the pass's FS part, the counts in the registers
    CHECK_EQ(e.reg(REG_A6XX_SP_FS_TEX_COUNT), 1u);
    const uint64_t texAt = uint64_t(e.reg(REG_A6XX_SP_FS_TEX_CONST)) | uint64_t(e.reg(REG_A6XX_SP_FS_TEX_CONST + 1)) << 32;
    const uint64_t sampAt = uint64_t(e.reg(REG_A6XX_SP_FS_TEX_SAMP)) | uint64_t(e.reg(REG_A6XX_SP_FS_TEX_SAMP + 1)) << 32;
    CHECK_EQ(texAt, e.table->gpuAddress() + render::kTableFsAt);
    CHECK_EQ(sampAt, e.table->gpuAddress() + render::kTableFsAt + 16 * 64);
    TexConst want = tex->sampledDescriptor();
    CHECK(memcmp(e.tableWords() + render::kTableFsAt / 4, want.dword, sizeof want.dword) == 0);
    CHECK(memcmp(e.tableWords() + (render::kTableFsAt + 16 * 64) / 4, smp.words, 16) == 0);
    CHECK_EQ((e.reg(REG_A6XX_SP_FS_CONFIG) & A6XX_SP_FS_CONFIG_NTEX__MASK) >> A6XX_SP_FS_CONFIG_NTEX__SHIFT, 1u);
    CHECK_EQ((e.reg(REG_A6XX_SP_FS_CONFIG) & A6XX_SP_FS_CONFIG_NSAMP__MASK) >> A6XX_SP_FS_CONFIG_NSAMP__SHIFT, 1u);
    // the two SB6_FS_TEX loads by CP_LOAD_STATE6_FRAG: samplers (ST6_SHADER, 1 unit) and textures (ST6_CONSTANTS, 1 unit)
    bool sampLoad = false, texLoad = false;
    for (size_t i = e.find(CP_LOAD_STATE6_FRAG); i != size_t(-1); i = e.find(CP_LOAD_STATE6_FRAG, i + 1)) {
        uint32_t w0 = e.stream.words()[i + 1];
        if (((w0 & CP_LOAD_STATE6_0_STATE_BLOCK__MASK) >> CP_LOAD_STATE6_0_STATE_BLOCK__SHIFT) != SB6_FS_TEX) continue;
        uint32_t type = (w0 & CP_LOAD_STATE6_0_STATE_TYPE__MASK) >> CP_LOAD_STATE6_0_STATE_TYPE__SHIFT;
        uint32_t units = (w0 & CP_LOAD_STATE6_0_NUM_UNIT__MASK) >> CP_LOAD_STATE6_0_NUM_UNIT__SHIFT;
        sampLoad |= type == ST6_SHADER && units == 1 && e.stream.words()[i + 2] == uint32_t(sampAt);
        texLoad |= type == ST6_CONSTANTS && units == 1 && e.stream.words()[i + 2] == uint32_t(texAt);
    }
    CHECK(sampLoad && texLoad);
    // through the command buffer, the fake judging the tables and the prefetch
    auto cb = drawOnce(r, texProgram(), pass, wholeDraw(6), render::Options{}, Bindings{}, fsb);
    CHECK(cb->status() == CommandBuffer::kCompleted);
    if (cb->status() != CommandBuffer::kCompleted) std::printf("       %s | %s\n", cb->error().c_str(), r.fake->stats().lastFault.c_str());
    CHECK_EQ(r.fake->stats().lastDraw.fsTextureCount, 1u);
    CHECK_EQ(r.fake->stats().lastDraw.fsSamplerCount, 1u);
    CHECK_EQ(r.fake->stats().lastDraw.prefetchCount, 1u);
    CHECK_EQ(r.fake->stats().lastDraw.prefetchCmd[0], 0x23c20000u);
    // a draw without textures writes the count 0 (and no prefetch)
    Encoded f(r, flatProgram(), pass, wholeDraw());
    CHECK_EQ(f.reg(REG_A6XX_SP_FS_TEX_COUNT), 0u);
    CHECK_EQ(f.reg(REG_A6XX_SP_FS_PREFETCH_CNTL) & A6XX_SP_FS_PREFETCH_CNTL_COUNT__MASK, 0u);
    CHECK_EQ(r.fake->stats().faults, 0u);
}

// --- textures in the vertex stage: the VS_TEX tables ----------------------------------------------------------------------

TEST(a_draw_samples_a_texture_in_the_vertex_stage) {
    using namespace a6xx;
    Rig r;
    auto t = target(r);
    auto tex = target(r, 4, 1, kTextureUsageRead);
    auto other = target(r, 4, 1, kTextureUsageRead);
    Sampler smp = nearestClamp();
    RenderPass pass;
    pass.color0 = t.get();
    const Program p{kernels::tri_vtex_vs_air, kernels::tri_color_fs_air, Linkage{}, "tri_vtex"};
    const Draw d = wholeDraw(6);   // as triangles: the fake runs no points (the phone's probe 9vt draws them)
    Bindings vsb;
    vsb.textures = {tex.get()};
    vsb.samplers = {&smp};
    Encoded e(r, p, pass, d, render::Options{}, vsb, Bindings{});
    CHECK(e.ok);
    if (!e.ok) std::printf("       %s\n", e.error.c_str());
    // the VS's tables past the FS's in the pass's FS part, the count in its register, the FS's count 0
    CHECK_EQ(e.reg(REG_A6XX_SP_VS_TEX_COUNT), 1u);
    CHECK_EQ(e.reg(REG_A6XX_SP_FS_TEX_COUNT), 0u);
    const uint64_t texAt = uint64_t(e.reg(REG_A6XX_SP_VS_TEX_CONST)) | uint64_t(e.reg(REG_A6XX_SP_VS_TEX_CONST + 1)) << 32;
    const uint64_t sampAt = uint64_t(e.reg(REG_A6XX_SP_VS_TEX_SAMP)) | uint64_t(e.reg(REG_A6XX_SP_VS_TEX_SAMP + 1)) << 32;
    CHECK_EQ(texAt, e.table->gpuAddress() + render::kTableFsAt + 16 * 64 + 16 * 16);
    CHECK_EQ(sampAt, texAt + 16 * 64);
    // the descriptor is the bound texture's and not its twin's (same size and format, another address)
    TexConst want = tex->sampledDescriptor(), twin = other->sampledDescriptor();
    CHECK(memcmp(want.dword, twin.dword, sizeof want.dword) != 0);
    CHECK(memcmp(e.tableWords() + (texAt - e.table->gpuAddress()) / 4, want.dword, sizeof want.dword) == 0);
    CHECK(memcmp(e.tableWords() + (sampAt - e.table->gpuAddress()) / 4, smp.words, 16) == 0);
    CHECK_EQ((e.reg(REG_A6XX_SP_VS_CONFIG) & A6XX_SP_VS_CONFIG_NTEX__MASK) >> A6XX_SP_VS_CONFIG_NTEX__SHIFT, 1u);
    // the two SB6_VS_TEX loads go by CP_LOAD_STATE6_GEOM, none by _FRAG
    bool sampLoad = false, texLoad = false;
    for (size_t i = e.find(CP_LOAD_STATE6_GEOM); i != size_t(-1); i = e.find(CP_LOAD_STATE6_GEOM, i + 1)) {
        uint32_t w0 = e.stream.words()[i + 1];
        if (((w0 & CP_LOAD_STATE6_0_STATE_BLOCK__MASK) >> CP_LOAD_STATE6_0_STATE_BLOCK__SHIFT) != SB6_VS_TEX) continue;
        uint32_t type = (w0 & CP_LOAD_STATE6_0_STATE_TYPE__MASK) >> CP_LOAD_STATE6_0_STATE_TYPE__SHIFT;
        uint32_t units = (w0 & CP_LOAD_STATE6_0_NUM_UNIT__MASK) >> CP_LOAD_STATE6_0_NUM_UNIT__SHIFT;
        sampLoad |= type == ST6_SHADER && units == 1 && e.stream.words()[i + 2] == uint32_t(sampAt);
        texLoad |= type == ST6_CONSTANTS && units == 1 && e.stream.words()[i + 2] == uint32_t(texAt);
    }
    CHECK(sampLoad && texLoad);
    // with the VS group switched off the fake must refuse the draw (no SP_VS_TEX_COUNT): its rule is not vacuous
    render::Options off;
    off.vsTextures = false;
    auto bad = drawOnce(r, p, pass, d, off, vsb, Bindings{});
    CHECK(bad->status() != CommandBuffer::kCompleted || r.fake->stats().faults != 0);
    expectRefusal(r.fake->stats().lastFault, "SP_VS_TEX_COUNT not written in this submission: the draw would sample the last owner's texture table");
    // through a command buffer on a rig of its own, the fake judging the VS tables
    Rig r2;
    auto t2 = target(r2);
    auto tex2 = target(r2, 4, 1, kTextureUsageRead);
    RenderPass pass2;
    pass2.color0 = t2.get();
    Bindings vsb2;
    vsb2.textures = {tex2.get()};
    vsb2.samplers = {&smp};
    auto cb = drawOnce(r2, p, pass2, d, render::Options{}, vsb2, Bindings{});
    CHECK(cb->status() == CommandBuffer::kCompleted);
    if (cb->status() != CommandBuffer::kCompleted) std::printf("       %s | %s\n", cb->error().c_str(), r2.fake->stats().lastFault.c_str());
    CHECK_EQ(r2.fake->stats().faults, 0u);
    CHECK_EQ(r2.fake->stats().lastDraw.vsTextureCount, 1u);
    CHECK_EQ(r2.fake->stats().lastDraw.vsSamplerCount, 1u);
    CHECK_EQ(r2.fake->stats().lastDraw.fsTextureCount, 0u);
}

TEST(a_draw_refuses_a_texture_the_fs_cannot_sample) {
    Rig r;
    auto t = target(r);
    auto tex = target(r, 4, 4, kTextureUsageRead);
    auto ints = target(r, 4, 4, kTextureUsageRead, PixelFormat::kR32Uint);
    auto writeOnly = target(r, 4, 4, kTextureUsageWrite);
    Sampler smp = nearestClamp();
    RenderPass pass;
    pass.color0 = t.get();
    auto refusedWith = [&](const Program& p, const Bindings& fsb, const char* want) {
        Encoded e(r, p, pass, wholeDraw(6), render::Options{}, Bindings{}, fsb);
        CHECK(!e.ok);
        expectRefusal(e.error, want);
        auto cb = r.queue->commandBuffer();
        CHECK(!cb->draw(p, pass, wholeDraw(6), Bindings{}, fsb));
        expectRefusal(cb->error(), want);
    };
    // nothing bound at all: the encoder alone refuses the texture slot; a command buffer puts the queue's null texture
    // there (uncommitted, so nothing is submitted); an unbound sampler is the all-zero sampler, in the encoder too
    Bindings none;
    {
        Encoded e(r, texProgram(), pass, wholeDraw(6), render::Options{}, Bindings{}, none);
        CHECK(!e.ok);
        expectRefusal(e.error, "tri_tex_fs_air: no texture bound at index 0");
        auto cb = r.queue->commandBuffer();
        CHECK(cb->draw(texProgram(), pass, wholeDraw(6), Bindings{}, none));
    }
    Bindings noSampler;
    noSampler.textures = {tex.get()};
    {
        Encoded e(r, texProgram(), pass, wholeDraw(6), render::Options{}, Bindings{}, noSampler);
        CHECK(e.ok);
        if (!e.ok) std::printf("       %s\n", e.error.c_str());
    }
    Bindings wrongClass;
    wrongClass.textures = {ints.get()};
    wrongClass.samplers = {&smp};
    refusedWith(texProgram(), wrongClass, "texture 0 is R32Uint (uint); tri_tex_fs_air reads it as texture2d<float>");
    // (upstream 22e6af71) a texture made without shader-read usage is sampled all the same, as Apple's driver samples it
    Bindings unreadable;
    unreadable.textures = {writeOnly.get()};
    unreadable.samplers = {&smp};
    {
        Encoded e(r, texProgram(), pass, wholeDraw(6), render::Options{}, Bindings{}, unreadable);
        CHECK(e.ok);
        if (!e.ok) std::printf("       %s\n", e.error.c_str());
    }
    // the prefetch's own slots: a texture index the FS does not declare, a bindless or unknown command
    Bindings ok;
    ok.textures = {tex.get()};
    ok.samplers = {&smp};
    Program p = texProgram();
    p.fs.prefetch[0].texId = 3;
    refusedWith(p, ok, "tri_tex_fs_air's prefetch 0 samples texture 3 with sampler 0: not a texture and a sampler the FS declares");
    p = texProgram();
    p.fs.prefetch[0].bindless = 1;
    refusedWith(p, ok, "tri_tex_fs_air's prefetch 0 is bindless: the textures here are SB6_FS_TEX tables");
    p = texProgram();
    p.fs.prefetch[0].cmd = 0;
    refusedWith(p, ok, "tri_tex_fs_air's prefetch 0 is not a plain sample (TEX_PREFETCH_SAM): no other prefetch is written here");
    CHECK_EQ(r.fake->stats().submits, 0u);
}

namespace {
// the textured draw encoded over a fresh rig, its words to mutate
struct TexTwin {
    explicit TexTwin(const render::Options& o = render::Options{}) : t(target(r)), tex(target(r, 4, 4, kTextureUsageRead)) {
        smp = nearestClamp();
        pass.color0 = t.get();
        fsb.textures = {tex.get()};
        fsb.samplers = {&smp};
        e = std::make_unique<Encoded>(r, texProgram(), pass, wholeDraw(6), o, Bindings{}, fsb);
        CHECK(e->ok);
        words = e->stream.words();
    }
    uint32_t& at(uint32_t reg) {
        size_t i = e->findReg(reg);
        CHECK(i != size_t(-1));
        return words[i == size_t(-1) ? 0 : i];
    }
    std::string fault() { return faultOf(r, words); }
    Rig r;
    std::shared_ptr<Texture> t, tex;
    Sampler smp;
    RenderPass pass;
    Bindings fsb;
    std::unique_ptr<Encoded> e;
    std::vector<uint32_t> words;
};
}  // namespace

TEST(the_fake_refuses_fs_textures_or_a_prefetch_that_do_not_hold_together) {
    using namespace a6xx;
    {
        TexTwin w;
        Raw raw(w.r);
        CHECK_EQ(raw.submit(w.words), 0);
        CHECK_EQ(w.r.fake->stats().lastDraw.prefetchCount, 1u);
    }
    {
        render::Options o;
        o.fsTextures = false;
        TexTwin w(o);
        CHECK(has(w.fault(), "SP_FS_TEX_COUNT not written in this submission"));
    }
    {
        TexTwin w;
        w.at(REG_A6XX_SP_FS_TEX_COUNT) = 2;
        CHECK(has(w.fault(), "the FS's texture descriptors were not loaded from where SP_FS_TEX_CONST points, or not as many as SP_FS_TEX_COUNT says"));
    }
    {
        TexTwin w;
        w.at(REG_A6XX_SP_FS_TEX_SAMP) += 16;
        CHECK(has(w.fault(), "the FS's sampler descriptors were not loaded from where SP_FS_TEX_SAMP points"));
    }
    {
        TexTwin w;
        w.at(REG_A6XX_SP_FS_CONFIG) &= ~A6XX_SP_FS_CONFIG_NSAMP__MASK;
        CHECK(has(w.fault(), "SP_FS_CONFIG names 1 textures and 0 samplers; SP_FS_TEX_COUNT says 1"));
    }
    {
        TexTwin w;
        w.at(REG_A6XX_SP_FS_PREFETCH_CNTL + 1) = spFsPrefetchCmd(0, 0, 1, 2, 0xf, false, TEX_PREFETCH_SAM);
        CHECK(has(w.fault(), "SP_FS_PREFETCH_CMD[0] samples texture 1 with sampler 0: past the loaded tables (1 textures, 1 samplers)"));
    }
    {
        TexTwin w;
        w.at(REG_A6XX_SP_FS_PREFETCH_CNTL + 1) |= A6XX_SP_FS_PREFETCH_CMD_BINDLESS;
        CHECK(has(w.fault(), "is not a plain, non-bindless sample (TEX_PREFETCH_SAM)"));
    }
    {
        TexTwin w;
        w.at(REG_A6XX_SP_FS_PREFETCH_CNTL + 1) &= ~A6XX_SP_FS_PREFETCH_CMD_WRMASK__MASK;
        CHECK(has(w.fault(), "SP_FS_PREFETCH_CMD[0] writes components 0 into register 0x2: nothing, or no register"));
    }
    {
        // the texture's descriptor zeroed in the table after encoding: the prefetch samples a slot nothing is bound at
        TexTwin w;
        memset(static_cast<uint8_t*>(w.e->table->contents()) + render::kTableFsAt, 0, 64);
        CHECK(has(w.fault(), "SP_FS_PREFETCH_CMD[0] samples texture 0, whose descriptor is zero"));
    }
}

// --- depth: a Depth32Float attachment, the depth test, its Clear and its flush ----------------------------------------------

namespace {
std::shared_ptr<Texture> depthTarget(Rig& r, uint32_t w = 64, uint32_t h = 64, uint32_t usage = kTextureUsageRenderTarget) {
    return target(r, w, h, usage, PixelFormat::kDepth32Float);
}
}  // namespace

TEST(a_depth32float_texture_is_tiled_and_an_attachment_only) {
    Rig r;
    auto d = depthTarget(r, 48, 20);
    CHECK(d != nullptr);
    CHECK_EQ(d->bytesPerRow(), 256u);               // 48 * 4 rounded to 64 pixels
    CHECK_EQ(d->buffer()->length(), 8192u);         // 20 rows counted to 32 (the tiled height alignment of 16), 4096-aligned
    uint32_t px = 0;
    std::string why;
    CHECK(!d->replace(0, 0, 1, 1, &px, 4, &why));
    CHECK(has(why, "a Depth32Float texture is tiled (TILE6_3): its bytes are not rows the CPU can address"));
    CHECK(!d->read(0, 0, 1, 1, &px, 4, &why));
    TextureDesc td;
    td.format = PixelFormat::kDepth32Float;
    td.width = td.height = 16;
    td.usage = kTextureUsageRenderTarget | kTextureUsageWrite;
    CHECK(Texture::make(*r.gpu, td, &why) == nullptr);
    CHECK(has(why, "a Depth32Float texture with usage 6: a depth texture is tiled (TILE6_3) and is served as a render target (4), sampled too (5), not stored"));
    // sampled too: its view is the tiled layout, TILE6_3 with TILE_ALL, FMT6_32_FLOAT, at the texture's own address
    {
        using namespace a6xx;
        td.usage = kTextureUsageRenderTarget | kTextureUsageRead;
        auto sd = Texture::make(*r.gpu, td, &why);
        CHECK(sd != nullptr);
        if (sd != nullptr) {
            const TexConst c = sd->sampledDescriptor();
            CHECK_EQ((c.dword[0] & A6XX_TEX_CONST_0_TILE_MODE__MASK) >> A6XX_TEX_CONST_0_TILE_MODE__SHIFT, uint32_t(TILE6_3));
            CHECK((c.dword[3] & A6XX_TEX_CONST_3_TILE_ALL) != 0);
            CHECK_EQ((c.dword[0] & A6XX_TEX_CONST_0_FMT__MASK) >> A6XX_TEX_CONST_0_FMT__SHIFT, uint32_t(FMT6_32_FLOAT));
            CHECK_EQ(uint64_t(c.dword[4]), uint64_t(uint32_t(sd->gpuAddress())));
        }
    }
}

TEST(a_draw_tests_and_writes_depth_through_its_attachment) {
    using namespace a6xx;
    Rig r;
    auto t = target(r);
    auto d = depthTarget(r);
    RenderPass pass;
    pass.color0 = t.get();
    pass.depth = d.get();
    pass.depthLoad = LoadAction::kClear;
    pass.clearDepth = 1.0;
    Draw dr = wholeDraw();
    dr.depth = DepthState{1, true};   // Less, write
    Encoded e(r, flatProgram(), pass, dr);
    CHECK(e.ok);
    if (!e.ok) std::printf("       %s\n", e.error.c_str());
    // the attachment, as literals: DEPTH6_32 (4), pitch 256 >> 6, layer 16384 >> 6, its base, BASE_GMEM 0
    CHECK_EQ(e.reg(REG_A6XX_RB_DEPTH_BUFFER_INFO), 4u);
    CHECK_EQ(e.reg(REG_A6XX_RB_DEPTH_BUFFER_PITCH), 4u);
    CHECK_EQ(e.reg(REG_A6XX_RB_DEPTH_BUFFER_ARRAY_PITCH), 256u);
    CHECK_EQ(uint64_t(e.reg(REG_A6XX_RB_DEPTH_BUFFER_BASE)) | uint64_t(e.reg(REG_A6XX_RB_DEPTH_BUFFER_BASE + 1)) << 32, d->gpuAddress());
    CHECK_EQ(e.reg(REG_A6XX_GRAS_SU_DEPTH_BUFFER_INFO), 4u);
    // the test: Z_TEST 1 | Z_WRITE 2 | ZFUNC(Less 1) << 2 | Z_READ 0x40; the GRAS copy; EARLY_Z (no kill)
    CHECK_EQ(e.reg(REG_A6XX_RB_DEPTH_CNTL), 0x47u);
    CHECK_EQ(e.reg(REG_A6XX_GRAS_SU_DEPTH_CNTL), 1u);
    CHECK_EQ(e.reg(REG_A6XX_RB_DEPTH_PLANE_CNTL), 0u);
    CHECK_EQ(e.reg(REG_A6XX_GRAS_SU_DEPTH_PLANE_CNTL), 0u);
    // the depth Clear: one CP_BLIT into FMT6_32_FLOAT (74) TILE6_3, R2D_FLOAT32 (4), SOLID_C0 the bits of 1.0f
    size_t blit = e.find(CP_BLIT);
    CHECK(blit != size_t(-1) && e.find(CP_BLIT, blit + 1) == size_t(-1));
    CHECK_EQ(e.reg(REG_A6XX_RB_2D_DST_INFO), 74u | 3u << 8);
    CHECK_EQ(e.reg(REG_A6XX_RB_2D_BLIT_CNTL), 0x04f04a80u);
    CHECK_EQ(e.reg(REG_A6XX_RB_2D_SRC_SOLID_C0), 0x3f800000u);
    CHECK_EQ(uint64_t(e.reg(REG_A6XX_RB_2D_DST)) | uint64_t(e.reg(REG_A6XX_RB_2D_DST + 1)) << 32, d->gpuAddress());
    // through the command buffer: the fake judges the attachment and wants the depth flushed at the end
    auto cb = drawOnce(r, flatProgram(), pass, dr);
    CHECK(cb->status() == CommandBuffer::kCompleted);
    if (cb->status() != CommandBuffer::kCompleted) std::printf("       %s | %s\n", cb->error().c_str(), r.fake->stats().lastFault.c_str());
    CHECK_EQ(r.fake->stats().tiledFills, 1u);
    CHECK_EQ(r.fake->stats().lastDraw.depthCntl, 0x47u);
    CHECK_EQ(r.fake->stats().lastDraw.depthBase, d->gpuAddress());
    // Metal's default depth state with the attachment bound: the test off -- ZFUNC Always (7) alone, LATE_Z
    Encoded off(r, flatProgram(), pass, wholeDraw());
    CHECK(off.ok);
    CHECK_EQ(off.reg(REG_A6XX_RB_DEPTH_CNTL), 7u << 2);
    CHECK_EQ(off.reg(REG_A6XX_GRAS_SU_DEPTH_CNTL), 0u);
    CHECK_EQ(off.reg(REG_A6XX_RB_DEPTH_PLANE_CNTL), uint32_t(A6XX_LATE_Z));
    // a pass that only clears the depth (the colour loads): a pass of its own
    RenderPass depthOnly = pass;
    depthOnly.load = LoadAction::kLoad;
    auto c = r.queue->commandBuffer();
    CHECK(c->clear(depthOnly));
    c->commit();
    c->waitUntilCompleted();
    CHECK(c->status() == CommandBuffer::kCompleted);
    CHECK_EQ(r.fake->stats().tiledFills, 2u);
    CHECK_EQ(r.fake->stats().faults, 0u);
}

// A pass of depth alone (a shadow map's; SpringBoard's Siri orb has one): no colour attachment, so the window is the
// depth texture's, the FS's [[color(0)]] is written nowhere (RB_MRT_CONTROL 0, no output register), and the MRT
// registers name the depth texture's memory, which nothing lets them write. The control first: the same draw with a colour attachment writes colour.
TEST(a_pass_of_depth_alone_draws_depth) {
    using namespace a6xx;
    Rig r;
    auto t = target(r);
    auto d = depthTarget(r);
    RenderPass withColour;
    withColour.color0 = t.get();
    withColour.depth = d.get();
    withColour.depthLoad = LoadAction::kClear;
    withColour.clearDepth = 1.0;
    Draw dr = wholeDraw();
    dr.depth = DepthState{1, true};
    Encoded c(r, flatProgram(), withColour, dr);
    CHECK(c.ok);
    CHECK(c.reg(REG_A6XX_RB_MRT_CONTROL) != 0u);
    CHECK_EQ(uint64_t(c.reg(REG_A6XX_RB_MRT_BASE)) | uint64_t(c.reg(REG_A6XX_RB_MRT_BASE + 1)) << 32, t->gpuAddress());
    RenderPass pass = withColour;
    pass.color0 = nullptr;
    Encoded e(r, flatProgram(), pass, dr);
    CHECK(e.ok);
    if (!e.ok) std::printf("       %s\n", e.error.c_str());
    CHECK_EQ(e.reg(REG_A6XX_RB_MRT_CONTROL), 0u);
    CHECK_EQ(uint64_t(e.reg(REG_A6XX_RB_MRT_BASE)) | uint64_t(e.reg(REG_A6XX_RB_MRT_BASE + 1)) << 32, d->gpuAddress());   // never written
    CHECK_EQ(e.reg(REG_A6XX_RB_DEPTH_CNTL), 0x47u);
    CHECK_EQ(uint64_t(e.reg(REG_A6XX_RB_DEPTH_BUFFER_BASE)) | uint64_t(e.reg(REG_A6XX_RB_DEPTH_BUFFER_BASE + 1)) << 32, d->gpuAddress());
    // the window is the depth texture's 64 x 64: the scissor's bottom right (63, 63)
    CHECK_EQ(e.reg(REG_A6XX_GRAS_SC_WINDOW_SCISSOR_BR), A6XX_GRAS_SC_WINDOW_SCISSOR_BR_X(63) | A6XX_GRAS_SC_WINDOW_SCISSOR_BR_Y(63));
    auto cb = drawOnce(r, flatProgram(), pass, dr);
    CHECK(cb->status() == CommandBuffer::kCompleted);
    if (cb->status() != CommandBuffer::kCompleted) std::printf("       %s | %s\n", cb->error().c_str(), r.fake->stats().lastFault.c_str());
    CHECK_EQ(r.fake->stats().lastDraw.depthBase, d->gpuAddress());
    CHECK_EQ(r.fake->stats().faults, 0u);
    // with no attachment at all there is nothing to draw into
    RenderPass none;
    Encoded n(r, flatProgram(), none, wholeDraw());
    CHECK(!n.ok);
    expectRefusal(n.error, "a render pass with no attachment at all: nothing to draw into");
}

TEST(a_draw_refuses_a_depth_setup_it_cannot_serve) {
    Rig r;
    auto t = target(r);
    auto d = depthTarget(r);
    auto small = depthTarget(r, 32, 32);
    auto colour = target(r);
    RenderPass pass;
    pass.color0 = t.get();
    Draw dr = wholeDraw();
    dr.depth = DepthState{1, true};
    // (GPU-27) Metal spec: depth test with no depth attachment runs with depth test disabled
    {
        Encoded eNoDepth(r, flatProgram(), pass, dr);
        CHECK(eNoDepth.ok);
        CHECK_EQ(eNoDepth.reg(a6xx::REG_A6XX_RB_DEPTH_CNTL), 0u);
        CHECK_EQ(eNoDepth.reg(a6xx::REG_A6XX_GRAS_SU_DEPTH_CNTL), 0u);
    }
    pass.depth = colour.get();
    refused(r, flatProgram(), pass, dr, "a RGBA8Unorm texture as the depth attachment: Depth32Float (252) and Depth16Unorm (250) are served");
    pass.depth = small.get();
    refused(r, flatProgram(), pass, dr, "a 32 x 32 depth attachment (level 0) beside a 64 x 64 colour attachment (level 0): a depth attachment smaller than the colour leaves pixels without one");
    pass.depth = d.get();
    Draw bad = dr;
    bad.depth.compare = 8;
    refused(r, flatProgram(), pass, bad, "depth compare function 8: MTLCompareFunction runs Never 0 to Always 7");
    RenderPass far = pass;
    far.depthLoad = LoadAction::kClear;
    far.clearDepth = 2.0;
    refused(r, flatProgram(), far, dr, "a clear depth of 2.000000: Metal's clearDepth is 0 to 1");
    RenderPass swapped;
    swapped.color0 = d.get();
    refused(r, flatProgram(), swapped, wholeDraw(), "a Depth32Float texture as colour attachment 0: a depth format is the depth attachment's");
    // a pass without a draw that clears nothing
    auto cb = r.queue->commandBuffer();
    CHECK(!cb->clear(pass));
    expectRefusal(cb->error(), "a pass without a draw and with load action 1: only a Clear writes anything then");
}

TEST(the_fake_refuses_a_depth_draw_that_does_not_hold_together) {
    using namespace a6xx;
    auto twin = [](const render::Options& o, auto mutate) {
        Rig r;
        auto t = target(r);
        auto d = depthTarget(r);
        RenderPass pass;
        pass.color0 = t.get();
        pass.depth = d.get();
        Draw dr = wholeDraw();
        dr.depth = DepthState{1, true};
        Encoded e(r, flatProgram(), pass, dr, o);
        CHECK(e.ok);
        std::vector<uint32_t> w = e.stream.words();
        mutate(e, w);
        return faultOf(r, w);
    };
    auto none = [](Encoded&, std::vector<uint32_t>&) {};
    {
        render::Options o;
        o.tailDepthFlush = false;
        CHECK(has(twin(o, none), "the depth stays in the CCU: no PC_CCU_FLUSH_DEPTH_TS (4-word) after a draw that writes depth"));
    }
    CHECK(has(twin(render::Options{}, [](Encoded& e, std::vector<uint32_t>& w) { w[e.findReg(REG_A6XX_GRAS_SU_DEPTH_CNTL)] = 0; }),
              "the test enable must agree, and a write needs the test"));
    CHECK(has(twin(render::Options{}, [](Encoded& e, std::vector<uint32_t>& w) { w[e.findReg(REG_A6XX_RB_DEPTH_BUFFER_BASE)] += 64; }),
              "not 4096-aligned, not a multiple of 256 a sample, narrower than the window, or outside every buffer"));
    CHECK(has(twin(render::Options{}, [](Encoded& e, std::vector<uint32_t>& w) { w[e.findReg(REG_A6XX_RB_DEPTH_BUFFER_PITCH)] = 2; }),
              "not 4096-aligned, not a multiple of 256 a sample, narrower than the window, or outside every buffer"));
    CHECK(has(twin(render::Options{}, [](Encoded& e, std::vector<uint32_t>& w) { w[e.findReg(REG_A6XX_GRAS_SU_DEPTH_BUFFER_INFO)] = 0; }),
              "depth format 4 in RB_DEPTH_BUFFER_INFO and 0 in GRAS_SU_DEPTH_BUFFER_INFO"));
    // unmutated, the same stream passes (each refusal above is its mutation's)
    {
        Rig r;
        auto t = target(r);
        auto d = depthTarget(r);
        RenderPass pass;
        pass.color0 = t.get();
        pass.depth = d.get();
        Draw dr = wholeDraw();
        dr.depth = DepthState{1, true};
        Encoded e(r, flatProgram(), pass, dr);
        Raw raw(r);
        CHECK_EQ(raw.submit(e.stream.words()), 0);
        CHECK_EQ(e.tableWords()[render::kTableDepthFlushAt / 4], render::kDepthFlushValue);
    }
}

// (redfin hm-int5) Depth16Unorm (250, PridePosterExtension's) as a draw's depth attachment, end to end: fdl6's tiled
// layout at cpp 2 (pitch to 256 bytes: 136 texels -> 272 -> 512, where hm-int4's 128-byte unit gave 384), DEPTH6_16 (1)
// in RB_DEPTH_BUFFER_INFO and GRAS_SU_DEPTH_BUFFER_INFO, the depth Clear a CP_BLIT into FMT6_16_UNORM TILE6_3 through
// R2D_FLOAT32 with the float's bits (tu_clear_blit.cc: Z16 is R2D_FLOAT32 too), the test and bias registers as a
// Depth32Float's (the RB scales the bias by the format), the stream run by the fake GPU, which now models DEPTH6_16; its
// sampled view FMT6_16_UNORM, TILE6_3, PITCHALIGN 2
TEST(a_depth16_attachment_is_drawn_tested_cleared_and_sampled) {
    using namespace a6xx;
    Rig r;
    auto t = target(r, 136, 40);
    auto d = target(r, 136, 40, kTextureUsageRenderTarget | kTextureUsageRead, PixelFormat::kDepth16Unorm);
    CHECK(t != nullptr && d != nullptr);
    if (t == nullptr || d == nullptr) return;
    CHECK_EQ(d->bytesPerRow(), 512u);
    RenderPass pass;
    pass.color0 = t.get();
    pass.depth = d.get();
    pass.depthLoad = LoadAction::kClear;
    pass.clearDepth = 1.0;
    Draw dr = wholeDraw();
    dr.depth = DepthState{1, true};   // Less, write
    dr.depthBias = DepthBias{2.0f, 1.5f, 0.0f};
    Encoded e(r, flatProgram(), pass, dr);
    CHECK(e.ok);
    if (!e.ok) {
        std::printf("       %s\n", e.error.c_str());
        return;
    }
    CHECK_EQ(e.reg(REG_A6XX_RB_DEPTH_BUFFER_INFO), uint32_t(DEPTH6_16));
    CHECK_EQ(e.reg(REG_A6XX_GRAS_SU_DEPTH_BUFFER_INFO), uint32_t(DEPTH6_16));
    CHECK_EQ(e.reg(REG_A6XX_RB_DEPTH_BUFFER_PITCH), 512u >> 6);
    CHECK_EQ(e.reg(REG_A6XX_RB_DEPTH_CNTL), 0x47u);
    CHECK_EQ(e.reg(REG_A6XX_GRAS_SU_DEPTH_CNTL), 1u);
    CHECK_EQ(e.reg(REG_A6XX_RB_2D_DST_INFO), uint32_t(FMT6_16_UNORM) | 3u << 8);
    CHECK_EQ(e.reg(REG_A6XX_RB_2D_SRC_SOLID_C0), 0x3f800000u);
    // the bias as given (slope 1.5, 2 units: the RB scales the units by Z16's resolution), POLY_OFFSET on
    CHECK_EQ(e.reg(REG_A6XX_GRAS_SU_POLY_OFFSET_SCALE), 0x3fc00000u);
    CHECK_EQ(e.reg(REG_A6XX_GRAS_SU_POLY_OFFSET_OFFSET), 0x40000000u);
    CHECK_EQ(e.reg(REG_A6XX_GRAS_SU_POLY_OFFSET_OFFSET_CLAMP), 0u);
    CHECK((e.reg(REG_A6XX_GRAS_SU_CNTL) & A6XX_GRAS_SU_CNTL_POLY_OFFSET) != 0);
    {
        Raw raw(r);
        CHECK_EQ(raw.submit(e.stream.words()), 0);
        CHECK_EQ(r.fake->stats().faults, 0u);
        if (r.fake->stats().faults != 0) std::printf("       %s\n", r.fake->stats().lastFault.c_str());
    }
    // the hm-int4 layout (pitch 384) is what the fake now refuses: a DEPTH6_16 pitch is a multiple of 256
    {
        std::vector<uint32_t> w = e.stream.words();
        w[e.findReg(REG_A6XX_RB_DEPTH_BUFFER_PITCH)] = 384u >> 6;
        CHECK(has(faultOf(r, w), "not 4096-aligned, not a multiple of 256 a sample"));
    }
    const TexConst c = d->sampledDescriptor();
    CHECK_EQ((c.dword[0] & A6XX_TEX_CONST_0_FMT__MASK) >> A6XX_TEX_CONST_0_FMT__SHIFT, uint32_t(FMT6_16_UNORM));
    CHECK_EQ((c.dword[0] & A6XX_TEX_CONST_0_TILE_MODE__MASK) >> A6XX_TEX_CONST_0_TILE_MODE__SHIFT, uint32_t(TILE6_3));
    CHECK_EQ((c.dword[2] & A6XX_TEX_CONST_2_PITCHALIGN__MASK) >> A6XX_TEX_CONST_2_PITCHALIGN__SHIFT, 2u);
    // a pass that only clears it, through a command buffer on the fake: one tiled fill, no fault
    RenderPass depthOnly = pass;
    depthOnly.load = LoadAction::kLoad;
    const uint32_t faultsBefore = r.fake->stats().faults, fillsBefore = r.fake->stats().tiledFills;   // (the one above)
    auto cb = r.queue->commandBuffer();
    CHECK(cb->clear(depthOnly));
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kCompleted);
    CHECK_EQ(r.fake->stats().faults, faultsBefore);
    CHECK_EQ(r.fake->stats().tiledFills, fillsBefore + 1);
    // GMEM keeps a pass with a depth attachment in sysmem, for Depth16Unorm as for Depth32Float
    render::GmemPlan plan;
    std::string why;
    CHECK(!render::gmemPlan(pass, &plan, &why));
    CHECK(has(why, "with depth or stencil: sysmem"));
}

// --- a texture over an IOSurface: the path to the screen's memory -----------------------------------------------------------

// (redfin ws-hm-ubwc) HM_UBWC_DISPLAY: a surface the kernel made compressed (its layout answered by kHakiosSurfaceUbwc,
// the redfin kernel's BO metadata) is not asked under 0 (ws-hm-ubwc3: the surface stays linear), and under 1 is a
// compressed render target over the surface's memory: the flag plane at the kernel's meta offset, the colour plane at
// its data offset, drawn through RB_MRT's flags and sampled through a FLAG descriptor; a layout that is not fdl6's for
// the size (another meta pitch) or another highest bank bit is refused by name.
TEST(a_compressed_display_surface_is_drawn_through_its_flags_only_under_HM_UBWC_DISPLAY) {
    using namespace a6xx;
    Rig r;
    const uint32_t kBGRA = 0x42475241u, W = 128, H = 72;
    // the layout fdl6 gives (the kernel must allocate the same): from a compressed render target of the size
    auto probe = ubwcTarget(r, W, H);
    if (probe == nullptr) return;
    const uint32_t metaSize = (probe->flagLayerSize() + 4095) & ~4095u;
    HakiosSurfaceUbwc u{0, 3, 0, probe->flagPitch(), metaSize, metaSize, uint32_t(probe->level(0).pitch), r.gpu->ubwc().highestBankBit};
    r.fake->addSurface(21, W, H, uint32_t(probe->level(0).pitch), kBGRA);
    r.fake->addSurfaceUbwc(21, u);
    TextureDesc d;
    d.format = PixelFormat::kBGRA8Unorm;
    d.width = W;
    d.height = H;
    d.usage = kTextureUsageRenderTarget | kTextureUsageRead;
    std::string why;
    unsetenv("HM_UBWC_DISPLAY");
    {   // (redfin ws-hm-ubwc3) under 0 the layout is not asked (the kernel would commit the surface): a linear texture
        auto lin = Texture::wrapSurface(*r.gpu, 21, d, &why);
        CHECK(lin != nullptr && !lin->compressed());
    }
    setenv("HM_UBWC_DISPLAY", "1", 1);
    auto t = Texture::wrapSurface(*r.gpu, 21, d, &why);
    CHECK(t != nullptr);
    if (t == nullptr) { std::printf("       %s\n", why.c_str()); unsetenv("HM_UBWC_DISPLAY"); return; }
    CHECK(t->compressed() && t->contents() == nullptr && t->surface() == 21u);
    CHECK_EQ(t->flagAddress(), t->buffer()->gpuAddress());
    CHECK_EQ(t->gpuAddress(), t->buffer()->gpuAddress() + metaSize);
    RenderPass pass;
    pass.color0 = t.get();
    pass.load = LoadAction::kClear;
    auto out = target(r);
    RenderPass op;
    op.color0 = out.get();
    Sampler smp = nearestClamp();
    Bindings fsb;
    fsb.textures = {t.get()};
    fsb.samplers = {&smp};
    const auto before = r.fake->stats();
    CHECK(runAll(r, [&](CommandBuffer& cb) {
        CHECK(cb.draw(flatProgram(), pass, wholeDraw(6, W, H), Bindings{}, Bindings{}));
        CHECK(cb.draw(texProgram(), op, wholeDraw(6), Bindings{}, fsb));
    }));
    CHECK_EQ(r.fake->stats().ubwcFills - before.ubwcFills, 1u);
    CHECK_EQ(r.fake->stats().ubwcDraws - before.ubwcDraws, 1u);
    CHECK_EQ(r.fake->stats().faults, 0u);
    // a layout the GPU does not share: refused
    r.fake->addSurface(22, W, H, uint32_t(probe->level(0).pitch), kBGRA);
    HakiosSurfaceUbwc bad = u;
    bad.metaPitch *= 2;
    r.fake->addSurfaceUbwc(22, bad);
    CHECK(Texture::wrapSurface(*r.gpu, 22, d, &why) == nullptr);
    CHECK(has(why, "is not this GPU's for the size"));
    r.fake->addSurface(23, W, H, uint32_t(probe->level(0).pitch), kBGRA);
    bad = u;
    bad.highestBankBit = 15;
    r.fake->addSurfaceUbwc(23, bad);
    CHECK(Texture::wrapSurface(*r.gpu, 23, d, &why) == nullptr);
    // and a surface the kernel did not compress stays linear under 1
    r.fake->addSurface(24, W, H, 512, kBGRA);
    auto lin = Texture::wrapSurface(*r.gpu, 24, d, &why);
    CHECK(lin != nullptr && !lin->compressed());
    unsetenv("HM_UBWC_DISPLAY");
}

TEST(a_texture_over_an_iosurface_draws_into_the_surfaces_memory) {
    Rig r;
    const uint32_t kBGRA = 0x42475241u, kRGBA = 0x52474241u;
    r.fake->addSurface(7, 64, 64, 256, kBGRA);
    TextureDesc d;
    d.format = PixelFormat::kBGRA8Unorm;
    d.width = d.height = 64;
    d.usage = kTextureUsageRenderTarget | kTextureUsageRead;
    std::string why;
    uint32_t before = r.fake->liveBuffers();
    auto t = Texture::wrapSurface(*r.gpu, 7, d, &why);
    CHECK(t != nullptr);
    if (t == nullptr) {
        std::printf("       %s\n", why.c_str());
        return;
    }
    CHECK_EQ(t->surface(), 7u);
    CHECK_EQ(t->bytesPerRow(), 256u);
    CHECK_EQ(r.fake->liveBuffers(), before + 1);
    // the same surface again: the same buffer, as the kernel hands out the same handle
    auto t2 = Texture::wrapSurface(*r.gpu, 7, d, &why);
    CHECK(t2 != nullptr && t2->buffer() == t->buffer());
    CHECK_EQ(r.fake->liveBuffers(), before + 1);
    // a Clear of it lands in the surface: BGRA in memory, B first
    RenderPass pass;
    pass.color0 = t.get();
    pass.load = LoadAction::kClear;
    pass.clearColor[0] = 0.25;
    pass.clearColor[1] = 0.5;
    pass.clearColor[2] = 0.75;
    pass.clearColor[3] = 1.0;
    auto cb = r.queue->commandBuffer();
    CHECK(cb->clear(pass));
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kCompleted);
    std::vector<uint8_t> px = r.fake->surfaceBytes(7);
    const uint8_t want[4] = {0xbf, 0x80, 0x40, 0xff};
    bool all = px.size() >= 64 * 256;
    for (uint32_t y = 0; all && y < 64; y++)
        for (uint32_t x = 0; all && x < 64; x++) all = memcmp(px.data() + y * 256 + x * 4, want, 4) == 0;
    CHECK(all);
    // the surface outlives its buffer: both textures and the command buffer that kept it gone, the handle closed once,
    // the pixels kept
    cb.reset();
    const uint32_t withSurface = r.fake->liveBuffers();   // (the queue keeps buffers of its own past a command buffer)
    t.reset();
    CHECK_EQ(r.fake->liveBuffers(), withSurface);         // the other texture holds the surface's buffer still
    const Buffer* keptPtr = t2->buffer().get();
    t2.reset();
    // (upstream 3eafdc21d) kept past its last user: a third wrap reuses the same buffer without the kernel,
    // and wrapping four other surfaces lets it go
    CHECK_EQ(r.fake->liveBuffers(), withSurface);
    auto t3 = Texture::wrapSurface(*r.gpu, 7, d, &why);
    CHECK(t3 != nullptr && t3->buffer().get() == keptPtr);
    CHECK_EQ(r.fake->liveBuffers(), withSurface);
    t3.reset();
    for (uint32_t id = 100; id < 104; id++) {
        r.fake->addSurface(id, 64, 64, 256, kBGRA);
        CHECK(Texture::wrapSurface(*r.gpu, id, d, &why) != nullptr);
    }
    // 4 other surfaces now occupy the keep-alive cache, so surface 7's buffer was closed (total = withSurface - 1 + 4)
    CHECK_EQ(r.fake->liveBuffers(), withSurface + 3);
    px = r.fake->surfaceBytes(7);
    CHECK(px.size() >= 4 && memcmp(px.data(), want, 4) == 0);
    // ...and a surface whose rows start at an offset and are 320 bytes apart (64-aligned, not 256-aligned): the Clear
    // lands from the offset on, the bytes before it untouched, the descriptor's PITCHALIGN 0
    r.fake->addSurface(8, 48, 20, 320, kRGBA, 128);
    TextureDesc e;
    e.format = PixelFormat::kRGBA8Unorm;
    e.width = 48;
    e.height = 20;
    e.usage = kTextureUsageRenderTarget | kTextureUsageRead;
    auto o = Texture::wrapSurface(*r.gpu, 8, e, &why);
    CHECK(o != nullptr);
    if (o != nullptr) {
        CHECK_EQ(o->gpuAddress(), o->buffer()->gpuAddress() + 128);
        CHECK_EQ((o->sampledDescriptor().dword[2] & a6xx::A6XX_TEX_CONST_2_PITCHALIGN__MASK) >> a6xx::A6XX_TEX_CONST_2_PITCHALIGN__SHIFT, 0u);
        RenderPass p2;
        p2.color0 = o.get();
        p2.load = LoadAction::kClear;
        p2.clearColor[1] = 1.0;
        p2.clearColor[3] = 1.0;
        auto c2 = r.queue->commandBuffer();
        CHECK(c2->clear(p2));
        c2->commit();
        c2->waitUntilCompleted();
        std::vector<uint8_t> q = r.fake->surfaceBytes(8);
        const uint8_t green[4] = {0, 0xff, 0, 0xff};
        bool rows = true;
        for (uint32_t y = 0; rows && y < 20; y++)
            for (uint32_t x = 0; rows && x < 48; x++) rows = memcmp(q.data() + 128 + y * 320 + x * 4, green, 4) == 0;
        CHECK(rows);
        bool head = true;
        for (uint32_t i = 0; i < 128; i++) head = head && q[i] == 0;
        CHECK(head);
        CHECK_EQ(q[128 + 48 * 4], 0u);   // past the width in the first row: not the texture's
    }
}

// CoreAnimation's YCbCr8_420_2P (500) over a '420f' surface: one texture of both planes, the luma at the surface's
// offset and the chroma where the caller says, in the descriptor as fdl6_view_init writes NV12 -- FMT
// R8_G8B8_2PLANE_420_UNORM, the chroma pitch in dword 6, its address in 7 and 8 -- and refused when it is not that.
TEST(a_two_plane_surface_is_one_ycbcr_texture) {
    using namespace a6xx;
    Rig r;
    const uint32_t k420f = 0x34323066u, kBGRA = 0x42475241u;
    r.fake->addSurface(11, 64, 64, 128, k420f, 0, 2);
    r.fake->addSurface(12, 64, 64, 128, kBGRA);
    TextureDesc d;
    d.format = PixelFormat::kYCbCr8_420_2P;
    d.width = d.height = 64;
    d.usage = kTextureUsageRead;
    const Texture::SurfacePlane chroma{128 * 64, 128};
    std::string why;
    auto t = Texture::wrapSurface(*r.gpu, 11, d, &why, &chroma);
    CHECK(t != nullptr);
    if (t == nullptr) {
        std::fprintf(stderr, "  %s\n", why.c_str());
        return;
    }
    const TexConst c = t->sampledDescriptor();
    CHECK_EQ((c.dword[0] & A6XX_TEX_CONST_0_FMT__MASK) >> A6XX_TEX_CONST_0_FMT__SHIFT, uint32_t(FMT6_R8_G8B8_2PLANE_420_UNORM));
    CHECK_EQ(c.dword[0] & A6XX_TEX_CONST_0_MIPLVLS__MASK, 0u);
    CHECK_EQ(c.dword[4], uint32_t(t->gpuAddress()));
    CHECK_EQ(c.dword[6], 128u << 8);
    CHECK_EQ(c.dword[7], uint32_t(t->buffer()->gpuAddress() + 128 * 64));
    CHECK_EQ(c.dword[8], uint32_t((t->buffer()->gpuAddress() + 128 * 64) >> 32));
    // refused: no second plane, a one-plane surface, a usage it does not serve, a chroma plane off the end, a texture
    // of its own memory, and a CPU write
    auto refusedWith = [&](uint32_t id, const TextureDesc& desc, const Texture::SurfacePlane* p, const char* want) {
        std::string w;
        CHECK(Texture::wrapSurface(*r.gpu, id, desc, &w, p) == nullptr);
        CHECK(has(w, want));
        if (!has(w, want)) std::fprintf(stderr, "  got \"%s\"\n", w.c_str());
    };
    refusedWith(11, d, nullptr, "with no second plane given");
    refusedWith(12, d, &chroma, "a two-plane '420f' or '420v' surface and its second plane are what it takes");
    TextureDesc rt = d;
    rt.usage = kTextureUsageRead | kTextureUsageRenderTarget;
    refusedWith(11, rt, &chroma, "one level, read by shaders, is what it serves");
    const Texture::SurfacePlane far{128 * 64 * 2, 128};
    refusedWith(11, d, &far, "chroma rows of 128 from 16384");
    CHECK(Texture::make(*r.gpu, d, &why) == nullptr);
    CHECK(has(why, "served over a two-plane IOSurface alone"));
    uint8_t px[4] = {};
    CHECK(!t->replace(0, 0, 0, 1, 1, px, 4, &why));
    CHECK(has(why, "two planes of different sizes"));
}

// (GPU-23 part 2) RGB8_420_2P (540) over a '420v' surface is read in place: the NV12 two-plane descriptor (luma at the
// surface's rows, chroma where the caller says) seen through the swizzle that gives R Cr, G Y, B Cb, A one -- the TP's
// WZYX NV12 read puts Y in x, Cb in y, Cr in z, so SWIZ_X..W are Z, X, Y, ONE; a luma plane that is not the surface's
// own rows is refused (the caller then decodes as before)
TEST(a_540_texture_reads_a_two_plane_surface_in_place) {
    using namespace a6xx;
    Rig r;
    const uint32_t k420v = 0x34323076u;
    r.fake->addSurface(13, 64, 64, 128, k420v, 0, 2);
    Texture::Ycbcr yc;
    yc.matrix = 2;
    yc.planes = 1;
    yc.lumaOffset = 0;
    yc.lumaRow = 128;
    yc.chromaOffset = 128 * 64;
    yc.chromaRow = 128;
    std::string why;
    auto t = Texture::wrapSurface540(*r.gpu, 13, 64, 64, yc, &why);
    CHECK(t != nullptr);
    if (t == nullptr) {
        std::fprintf(stderr, "  %s\n", why.c_str());
        return;
    }
    const TexConst c = t->sampledDescriptor();
    CHECK_EQ((c.dword[0] & A6XX_TEX_CONST_0_FMT__MASK) >> A6XX_TEX_CONST_0_FMT__SHIFT, uint32_t(FMT6_R8_G8B8_2PLANE_420_UNORM));
    CHECK_EQ((c.dword[0] & A6XX_TEX_CONST_0_SWIZ_X__MASK) >> A6XX_TEX_CONST_0_SWIZ_X__SHIFT, uint32_t(A6XX_TEX_Z));
    CHECK_EQ((c.dword[0] & A6XX_TEX_CONST_0_SWIZ_Y__MASK) >> A6XX_TEX_CONST_0_SWIZ_Y__SHIFT, uint32_t(A6XX_TEX_X));
    CHECK_EQ((c.dword[0] & A6XX_TEX_CONST_0_SWIZ_Z__MASK) >> A6XX_TEX_CONST_0_SWIZ_Z__SHIFT, uint32_t(A6XX_TEX_Y));
    CHECK_EQ((c.dword[0] & A6XX_TEX_CONST_0_SWIZ_W__MASK) >> A6XX_TEX_CONST_0_SWIZ_W__SHIFT, uint32_t(A6XX_TEX_ONE));
    CHECK_EQ(c.dword[6], 128u << 8);
    CHECK_EQ(c.dword[7], uint32_t(t->buffer()->gpuAddress() + 128 * 64));
    Texture::Ycbcr off = yc;
    off.lumaOffset = 64;
    std::string w;
    CHECK(Texture::wrapSurface540(*r.gpu, 13, 64, 64, off, &w) == nullptr);
    CHECK(has(w, "is not its own rows"));
}

TEST(a_texture_over_an_iosurface_refuses_what_the_gpu_cannot_take) {
    Rig r;
    const uint32_t kBGRA = 0x42475241u, kRGBA = 0x52474241u;
    r.fake->addSurface(1, 64, 64, 100 * 4 + 12, kBGRA);   // 412-byte rows: not a multiple of 64
    r.fake->addSurface(2, 64, 64, 256, kRGBA);
    r.fake->addSurface(3, 64, 64, 256, kBGRA, 0, 2);
    r.fake->addSurface(4, 64, 64, 256, kBGRA, 0, 1, true);
    r.fake->addSurface(5, 32, 32, 128, kBGRA);
    TextureDesc d;
    d.format = PixelFormat::kBGRA8Unorm;
    d.width = d.height = 64;
    d.usage = kTextureUsageRenderTarget;
    auto refusedWith = [&](uint32_t id, const TextureDesc& desc, const char* want) {
        std::string why;
        CHECK(Texture::wrapSurface(*r.gpu, id, desc, &why) == nullptr);
        CHECK(has(why, want));
        if (!has(why, want)) std::fprintf(stderr, "  got \"%s\"\n", why.c_str());
    };
    refusedWith(99, d, "IOSurface 99: the driver gave no buffer for it: no such surface");
    refusedWith(4, d, "a surface around a program's own memory is not one the GPU takes");
    refusedWith(1, d, "IOSurface 1's rows of 412 bytes from offset 0");
    // a four-byte surface reads in any four-byte colour format, its bytes as they are (an 'RGBA' one as BGRA8Unorm has
    // red and blue the other way round, as on an Apple GPU); a format of another size is refused
    {
        std::string w;
        CHECK(Texture::wrapSurface(*r.gpu, 2, d, &w) != nullptr);
        TextureDesc two = d;
        two.format = PixelFormat::kRG8Unorm;
        refusedWith(2, two, "IOSurface 2's pixel format 1380401729 is not RG8Unorm's");
    }
    refusedWith(3, d, "IOSurface 3 has 2 planes: a single-plane surface is what is served");
    refusedWith(5, d, "a 64 x 64 texture over the 32 x 32 IOSurface 5");
    // a luminance-and-alpha mask surface ('LA08') is RG8Unorm's, and no other format's
    r.fake->addSurface(6, 64, 64, 128, 0x4c413038u);
    TextureDesc la = d;
    la.format = PixelFormat::kRG8Unorm;
    {
        std::string w;
        CHECK(Texture::wrapSurface(*r.gpu, 6, la, &w) != nullptr);
        if (!w.empty()) std::fprintf(stderr, "  %s\n", w.c_str());
    }
    refusedWith(6, d, "IOSurface 6's pixel format 1279340600 is not BGRA8Unorm's");
    TextureDesc z = d;
    z.format = PixelFormat::kDepth32Float;
    refusedWith(5, z, "a depth texture is tiled, a surface's rows are linear");
    // a refused wrap leaves no buffer open (the surface's own was closed again)
    CHECK_EQ(r.fake->liveBuffers(), 0u);
}

// --- indexed and instanced draws ---------------------------------------------------------------------------------------------

namespace {
std::shared_ptr<Buffer> bufferWith(Rig& r, const void* bytes, uint64_t length) {
    std::string why;
    auto b = newBuffer(*r.gpu, length, &why);
    CHECK(b != nullptr);
    if (b != nullptr) memcpy(b->contents(), bytes, length);
    return b;
}
}  // namespace

TEST(an_indexed_draw_is_the_seven_word_form_with_primitive_restart) {
    using namespace a6xx;
    Rig r;
    auto t = target(r);
    RenderPass pass;
    pass.color0 = t.get();
    // four 12-byte vertices (tri_attr's layout) and the quad as two triangles through six 16-bit indices
    uint8_t verts[4 * 12] = {};
    auto vb = bufferWith(r, verts, sizeof verts);
    const uint16_t idx16[6] = {0, 1, 2, 2, 1, 3};
    auto ib = bufferWith(r, idx16, sizeof idx16);
    Bindings vsb;
    vsb.buffers = {Binding{vb.get(), 0}};
    Draw d = wholeDraw(6);
    d.indexBuffer = ib.get();
    d.indexType = 0;
    Encoded e(r, attrProgram(), pass, d, render::Options{}, vsb);
    CHECK(e.ok);
    if (!e.ok) std::printf("       %s\n", e.error.c_str());
    size_t at = e.find(CP_DRAW_INDX_OFFSET);
    CHECK(at != size_t(-1));
    if (at != size_t(-1)) {
        const auto& w = e.stream.words();
        CHECK_EQ(pm4::decode(w[at]).count, 7u);
        CHECK_EQ(w[at + 1], 0x404u);   // TRILIST 4, DMA 0 << 6, IGNORE_VISIBILITY 0 << 8, INDEX4_SIZE_16_BIT 1 << 10
        CHECK_EQ(w[at + 2], 1u);       // instances
        CHECK_EQ(w[at + 3], 6u);       // indices
        CHECK_EQ(w[at + 4], 0u);       // FIRST_INDX
        CHECK_EQ(uint64_t(w[at + 5]) | uint64_t(w[at + 6]) << 32, ib->gpuAddress());
        CHECK_EQ(w[at + 7], uint32_t(ib->length() / 2));   // MAX_INDICES: what the buffer holds
    }
    CHECK_EQ(e.reg(REG_A6XX_PC_PRIMITIVE_CNTL_0), A6XX_PC_PRIMITIVE_CNTL_0_PRIMITIVE_RESTART);
    CHECK_EQ(e.reg(REG_A6XX_PC_RESTART_INDEX), 0xffffu);
    CHECK_EQ(e.reg(REG_A6XX_VFD_INDEX_OFFSET), 0u);
    auto cb = drawOnce(r, attrProgram(), pass, d, render::Options{}, vsb);
    CHECK(cb->status() == CommandBuffer::kCompleted);
    if (cb->status() != CommandBuffer::kCompleted) std::printf("       %s | %s\n", cb->error().c_str(), r.fake->stats().lastFault.c_str());
    CHECK(r.fake->stats().lastDraw.indexed);
    // 32-bit indices from an offset, a base vertex: INDEX4_SIZE_32_BIT, the base past the offset, the restart all-ones
    const uint32_t idx32[4] = {9, 0, 1, 2};
    auto ib32 = bufferWith(r, idx32, sizeof idx32);
    Draw d32 = wholeDraw(3);
    d32.indexBuffer = ib32.get();
    d32.indexType = 1;
    d32.indexOffset = 4;
    d32.baseVertex = 1;
    uint8_t five[5 * 12] = {};
    auto vb5 = bufferWith(r, five, sizeof five);
    Bindings vsb5;
    vsb5.buffers = {Binding{vb5.get(), 0}};
    Encoded e32(r, attrProgram(), pass, d32, render::Options{}, vsb5);
    CHECK(e32.ok);
    size_t at32 = e32.find(CP_DRAW_INDX_OFFSET);
    if (at32 != size_t(-1)) {
        const auto& w = e32.stream.words();
        CHECK_EQ(w[at32 + 1], 0x804u);
        CHECK_EQ(uint64_t(w[at32 + 5]) | uint64_t(w[at32 + 6]) << 32, ib32->gpuAddress() + 4);
        CHECK_EQ(w[at32 + 7], 3u);
    }
    CHECK_EQ(e32.reg(REG_A6XX_PC_RESTART_INDEX), 0xffffffffu);
    CHECK_EQ(e32.reg(REG_A6XX_VFD_INDEX_OFFSET), 1u);
    auto cb32 = drawOnce(r, attrProgram(), pass, d32, render::Options{}, vsb5);
    CHECK(cb32->status() == CommandBuffer::kCompleted);
    // an index past what the vertex buffer holds (index 9 + base 1 = vertex 10 of 5) is the fake's to catch: it reads
    // the indices; drawn from offset 0 the 9 is in the draw
    Draw bad = d32;
    bad.indexOffset = 0;
    auto cbBad = drawOnce(r, attrProgram(), pass, bad, render::Options{}, vsb5);
    CHECK(cbBad->status() == CommandBuffer::kError);
    CHECK(has(r.fake->stats().lastFault, "vertex attribute 0: vertex 10's element ends at byte"));
    // a draw without indices leaves restart off
    Encoded plain(r, attrProgram(), pass, wholeDraw(3), render::Options{}, vsb);
    CHECK_EQ(plain.reg(REG_A6XX_PC_PRIMITIVE_CNTL_0), 0u);
}

TEST(an_indexed_or_instanced_draw_refuses_what_it_cannot_serve) {
    Rig r;
    auto t = target(r);
    RenderPass pass;
    pass.color0 = t.get();
    uint8_t verts[6 * 12] = {};
    auto vb = bufferWith(r, verts, sizeof verts);
    const uint16_t idx[3] = {0, 1, 2};
    auto ib = bufferWith(r, idx, sizeof idx);
    Bindings vsb;
    vsb.buffers = {Binding{vb.get(), 0}};
    auto refusedWith = [&](const Program& p, const Draw& d, const char* want) {
        Encoded e(r, p, pass, d, render::Options{}, vsb);
        CHECK(!e.ok);
        expectRefusal(e.error, want);
    };
    Draw d = wholeDraw(3);
    d.indexBuffer = ib.get();
    Draw x = d;
    x.indexType = 2;
    refusedWith(attrProgram(), x, "index type 2: MTLIndexType is UInt16 (0) or UInt32 (1)");
    x = d;
    x.indexOffset = 1;
    refusedWith(attrProgram(), x, "an index buffer offset of 1: a multiple of the index size (2) inside the buffer");
    x = d;
    x.vertexCount = ib->length() / 2 + 1;
    refusedWith(attrProgram(), x, ("a draw of " + std::to_string(ib->length() / 2 + 1) + " indices from an index buffer holding " + std::to_string(ib->length() / 2) +
                                   " past its offset").c_str());
    x = d;
    x.baseVertex = -1;
    refusedWith(attrProgram(), x, "a base vertex of -1: a negative one is not served (VFD_INDEX_OFFSET is added unsigned)");
    // per instance: the last instance step past the buffer
    Program inst = attrProgram();
    inst.vertexDescriptor.layouts[0] = VertexLayout{12, VertexStep::kPerInstance, 1};
    Draw many = wholeDraw(3);
    many.instanceCount = 7;
    refusedWith(inst, many, "tri_attr_vs_air: [[attribute(0)]] of instance step 6 ends at byte 80 of buffer 0; 72 are bound");
    // ...while a step rate of 2 over the same 7 instances reads steps 0 to 3: inside
    inst.vertexDescriptor.layouts[0].stepRate = 2;
    Encoded ok(r, inst, pass, many, render::Options{}, vsb);
    CHECK(ok.ok);
    CHECK_EQ(ok.reg(a6xx::REG_A6XX_VFD_DECODE_INSTR) & a6xx::A6XX_VFD_DECODE_INSTR_INSTANCED, a6xx::A6XX_VFD_DECODE_INSTR_INSTANCED);
    CHECK_EQ(ok.reg(a6xx::regVfdDecodeStepRate(0)), 2u);
    size_t at = ok.find(a6xx::CP_DRAW_INDX_OFFSET);
    CHECK(at != size_t(-1) && ok.stream.words()[at + 2] == 7u);
    auto cb = drawOnce(r, inst, pass, many, render::Options{}, vsb);
    CHECK(cb->status() == CommandBuffer::kCompleted);
    CHECK_EQ(r.fake->stats().lastDraw.numInstances, 7u);
}

// --- an indexed constant buffer: an ldc through a UBO descriptor --------------------------------------------------------------

TEST(a_draw_loads_the_ubo_descriptors_an_ldc_reads_through) {
    using namespace a6xx;
    Rig r;
    auto t = target(r);
    RenderPass pass;
    pass.color0 = t.get();
    const float xy[6][2] = {{-1, -1}, {1, -1}, {-1, 1}, {1, -1}, {1, 1}, {-1, 1}};
    auto pos = bufferWith(r, xy, sizeof xy);
    Program p{kernels::tri_upos_vs_air, kernels::tri_flat_fs_air, Linkage{}, "tri_upos"};
    CHECK_EQ(p.vs.k.numUbos, 1u);
    Bindings vsb;
    vsb.buffers = {Binding{pos.get(), 0}};
    Encoded e(r, p, pass, wholeDraw(6), render::Options{}, vsb);
    CHECK(e.ok);
    if (!e.ok) std::printf("       %s\n", e.error.c_str());
    // the load: CP_LOAD_STATE6_GEOM, ST6_UBO, SS6_DIRECT, SB6_VS_SHADER, one unit, then the descriptor: the buffer's
    // address and, above its high bits, its length in vec4 -- the buffer object's whole page (4096 / 16 = 256) is what
    // bufferWith's length is not: the length asked for is 48 bytes, 3 vec4
    bool found = false;
    for (size_t i = e.find(CP_LOAD_STATE6_GEOM); i != size_t(-1); i = e.find(CP_LOAD_STATE6_GEOM, i + 1)) {
        const auto& w = e.stream.words();
        const uint32_t w0 = w[i + 1];
        if (((w0 & CP_LOAD_STATE6_0_STATE_TYPE__MASK) >> CP_LOAD_STATE6_0_STATE_TYPE__SHIFT) != ST6_UBO) continue;
        found = true;
        CHECK_EQ((w0 & CP_LOAD_STATE6_0_STATE_BLOCK__MASK) >> CP_LOAD_STATE6_0_STATE_BLOCK__SHIFT, uint32_t(SB6_VS_SHADER));
        CHECK_EQ((w0 & CP_LOAD_STATE6_0_STATE_SRC__MASK) >> CP_LOAD_STATE6_0_STATE_SRC__SHIFT, uint32_t(SS6_DIRECT));
        CHECK_EQ((w0 & CP_LOAD_STATE6_0_NUM_UNIT__MASK) >> CP_LOAD_STATE6_0_NUM_UNIT__SHIFT, 1u);
        CHECK_EQ(w[i + 4], uint32_t(pos->gpuAddress()));
        CHECK_EQ(w[i + 5], uint32_t(pos->gpuAddress() >> 32) | 3u << 17);
    }
    CHECK(found);
    auto cb = drawOnce(r, p, pass, wholeDraw(6), render::Options{}, vsb);
    CHECK(cb->status() == CommandBuffer::kCompleted);
    if (cb->status() != CommandBuffer::kCompleted) std::printf("       %s | %s\n", cb->error().c_str(), r.fake->stats().lastFault.c_str());
    CHECK_EQ(r.fake->stats().lastDraw.vsUbos, 1u);
    // refused: nothing bound, an offset off a vec4
    Encoded none(r, p, pass, wholeDraw(6));
    CHECK(!none.ok);
    expectRefusal(none.error, "tri_upos_vs_air: no buffer bound at index 0 (a constant buffer it indexes)");
    Bindings off;
    off.buffers = {Binding{pos.get(), 6}};
    Encoded misaligned(r, p, pass, wholeDraw(6), render::Options{}, off);
    CHECK(!misaligned.ok);
    expectRefusal(misaligned.error, "tri_upos_vs_air: buffer 0: offset 6 is not a multiple of 4 inside it");
    // ...and 8, off a vec4 but a multiple of 4, is drawn (probe 9o2)
    Bindings eight;
    eight.buffers = {Binding{pos.get(), 8}};
    Encoded at8(r, p, pass, wholeDraw(6), render::Options{}, eight);
    CHECK(at8.ok);
    CHECK(drawOnce(r, p, pass, wholeDraw(6), render::Options{}, eight)->status() == CommandBuffer::kCompleted);
    // a gap below the highest UBO, which no ldc reads (path_blit_vert_lph's 0 beside its 1 and 2): a descriptor of size 0
    // there, the bound one after it; and the highest itself unbound is still refused by name
    {
        Program gap = p;
        gap.vs.k.numUbos = 2;
        Bindings g;
        g.buffers = {Binding{nullptr, 0}, Binding{pos.get(), 0}};
        Encoded eg(r, gap, pass, wholeDraw(6), render::Options{}, g);
        CHECK(eg.ok);
        if (!eg.ok) std::printf("       %s\n", eg.error.c_str());
        bool seen = false;
        for (size_t i = eg.find(CP_LOAD_STATE6_GEOM); i != size_t(-1); i = eg.find(CP_LOAD_STATE6_GEOM, i + 1)) {
            const auto& w = eg.stream.words();
            if (((w[i + 1] & CP_LOAD_STATE6_0_STATE_TYPE__MASK) >> CP_LOAD_STATE6_0_STATE_TYPE__SHIFT) != ST6_UBO) continue;
            seen = true;
            CHECK_EQ((w[i + 1] & CP_LOAD_STATE6_0_NUM_UNIT__MASK) >> CP_LOAD_STATE6_0_NUM_UNIT__SHIFT, 2u);
            CHECK_EQ(w[i + 4], 0u);
            CHECK_EQ(w[i + 5], 0u);
            CHECK_EQ(w[i + 6], uint32_t(pos->gpuAddress()));
        }
        CHECK(seen);
        Bindings top;
        top.buffers = {Binding{pos.get(), 0}};
        Encoded et(r, gap, pass, wholeDraw(6), render::Options{}, top);
        CHECK(!et.ok);
        expectRefusal(et.error, "tri_upos_vs_air: no buffer bound at index 1 (a constant buffer it indexes)");
    }
    // (GPU-18) Dense UBO remapping (uboMapped=1) for sparse high buffer / argbuf indices within Adreno's 20-slot
    // ST6_UBO hardware limit, plus constantDataUbo at the top dense slot, and >kMaxHwUbos refusal
    {
        Program hi = p;
        hi.vs.k.numUbos = 3;
        hi.vs.k.constantDataUbo = 3;
        hi.vs.k.constantDataOffset = 0;
        hi.vs.k.constantDataSize = 16;
        hi.vs.k.uboMapped = 1;
        hi.vs.k.uboMap[0] = 25;
        hi.vs.k.uboMap[1] = 34;
        Bindings hb;
        hb.buffers.resize(35);
        hb.buffers[25] = Binding{pos.get(), 0};
        hb.buffers[34] = Binding{pos.get(), 16};
        Encoded eh(r, hi, pass, wholeDraw(6), render::Options{}, hb);
        CHECK(eh.ok);
        if (!eh.ok) std::printf("       %s\n", eh.error.c_str());
        bool seenMap = false;
        for (size_t i = eh.find(CP_LOAD_STATE6_GEOM); i != size_t(-1); i = eh.find(CP_LOAD_STATE6_GEOM, i + 1)) {
            const auto& w = eh.stream.words();
            if (((w[i + 1] & CP_LOAD_STATE6_0_STATE_TYPE__MASK) >> CP_LOAD_STATE6_0_STATE_TYPE__SHIFT) != ST6_UBO) continue;
            seenMap = true;
            CHECK_EQ((w[i + 1] & CP_LOAD_STATE6_0_NUM_UNIT__MASK) >> CP_LOAD_STATE6_0_NUM_UNIT__SHIFT, 3u);
            CHECK_EQ(w[i + 4 + 2 * 0], uint32_t(pos->gpuAddress()));
            CHECK_EQ(w[i + 4 + 2 * 1], uint32_t(pos->gpuAddress() + 16));
            CHECK_EQ((w[i + 5 + 2 * 2] & A6XX_UBO_1_SIZE__MASK) >> A6XX_UBO_1_SIZE__SHIFT, 1u);
        }
        CHECK(seenMap);
        auto cbh = drawOnce(r, hi, pass, wholeDraw(6), render::Options{}, hb);
        CHECK(cbh->status() == CommandBuffer::kCompleted);
        if (cbh->status() != CommandBuffer::kCompleted) std::printf("       %s | %s\n", cbh->error().c_str(), r.fake->stats().lastFault.c_str());
        CHECK_EQ(r.fake->stats().lastDraw.vsUbos, 3u);

        Program over = p;
        over.vs.k.numUbos = kMaxHwUbos + 1;
        Encoded eo(r, over, pass, wholeDraw(6), render::Options{}, hb);
        CHECK(!eo.ok);
        expectRefusal(eo.error, "tri_upos_vs_air indexes 21 constant buffers: Adreno's UBO descriptor table holds 20");
    }
    // the fake's twin: a descriptor whose size runs past every buffer
    std::vector<uint32_t> words = e.stream.words();
    for (size_t i = e.find(CP_LOAD_STATE6_GEOM); i != size_t(-1); i = e.find(CP_LOAD_STATE6_GEOM, i + 1)) {
        if (((words[i + 1] & CP_LOAD_STATE6_0_STATE_TYPE__MASK) >> CP_LOAD_STATE6_0_STATE_TYPE__SHIFT) == ST6_UBO) words[i + 5] |= A6XX_UBO_1_SIZE__MASK;
    }
    CHECK(has(faultOf(r, words), "UBO descriptor 0 of the vertex stage: 32767 vec4 at"));
}

// --- a device buffer in a draw: the 3D pipeline's IBO table ------------------------------------------------------------------

TEST(a_draw_loads_the_3d_ibo_table_an_ldib_reads_through) {
    using namespace a6xx;
    Rig r;
    auto t = target(r);
    RenderPass pass;
    pass.color0 = t.get();
    const float xy[6][2] = {{-1, -1}, {1, -1}, {-1, 1}, {1, -1}, {1, 1}, {-1, 1}};
    auto pos = bufferWith(r, xy, sizeof xy);
    Program p{kernels::tri_dpos_vs_air, kernels::tri_flat_fs_air, Linkage{}, "tri_dpos"};
    CHECK_EQ(p.vs.k.numSsbos, 1u);
    Bindings vsb;
    vsb.buffers = {Binding{pos.get(), 0}};
    Encoded e(r, p, pass, wholeDraw(6), render::Options{}, vsb);
    CHECK(e.ok);
    if (!e.ok) std::printf("       %s\n", e.error.c_str());
    CHECK_EQ(e.reg(REG_A6XX_SP_IBO_COUNT), 1u);
    CHECK_EQ((e.reg(REG_A6XX_SP_VS_CONFIG) & A6XX_SP_CS_CONFIG_NIBO__MASK) >> A6XX_SP_CS_CONFIG_NIBO__SHIFT, 1u);
    CHECK_EQ((e.reg(REG_A6XX_SP_FS_CONFIG) & A6XX_SP_CS_CONFIG_NIBO__MASK) >> A6XX_SP_CS_CONFIG_NIBO__SHIFT, 0u);
    const uint64_t iboAt = uint64_t(e.reg(REG_A6XX_SP_IBO)) | uint64_t(e.reg(REG_A6XX_SP_IBO + 1)) << 32;
    CHECK_EQ(iboAt, e.table->gpuAddress() + render::kTableVsAt);
    // the load: the plain CP_LOAD_STATE6, ST6_SHADER into SB6_IBO, from the table, one unit
    size_t load = e.find(CP_LOAD_STATE6);
    CHECK(load != size_t(-1));
    if (load != size_t(-1)) CHECK_EQ(e.stream.words()[load + 1], loadState6_0(0, ST6_SHADER, SS6_INDIRECT, SB6_IBO, 1));
    TexConst want = bufferIbo(pos->gpuAddress(), uint32_t(pos->length() / 4));
    CHECK(memcmp(e.tableWords() + render::kTableVsAt / 4, want.dword, sizeof want.dword) == 0);
    auto cb = drawOnce(r, p, pass, wholeDraw(6), render::Options{}, vsb);
    CHECK(cb->status() == CommandBuffer::kCompleted);
    if (cb->status() != CommandBuffer::kCompleted) std::printf("       %s | %s\n", cb->error().c_str(), r.fake->stats().lastFault.c_str());
    CHECK_EQ(r.fake->stats().lastDraw.gfxIbos, 1u);
    // a draw without device buffers: the count 0 and no load
    Encoded flat(r, flatProgram(), pass, wholeDraw());
    CHECK_EQ(flat.reg(REG_A6XX_SP_IBO_COUNT), 0u);
    CHECK_EQ(flat.find(CP_LOAD_STATE6), size_t(-1));
    // refused: nothing bound; the two stages at one index with different buffers (one table for both)
    Encoded none(r, p, pass, wholeDraw(6));
    CHECK(!none.ok);
    expectRefusal(none.error, "tri_dpos_vs_air: no buffer bound at index 0 (a device buffer it addresses)");
    // a slot below the highest left unbound (mask_color_fragment's 1): turnip's null descriptor there, the bound one
    // after it; the highest unbound is still refused
    {
        Program gap = p;
        gap.vs.k.numSsbos = 2;
        gap.vs.k.numIbos = 2;
        Bindings g;
        g.buffers = {Binding{nullptr, 0}, Binding{pos.get(), 0}};
        Encoded eg(r, gap, pass, wholeDraw(6), render::Options{}, g);
        CHECK(eg.ok);
        if (!eg.ok) std::printf("       %s\n", eg.error.c_str());
        CHECK_EQ(eg.reg(REG_A6XX_SP_IBO_COUNT), 2u);
        const uint32_t zeros[16] = {};
        CHECK(memcmp(eg.tableWords() + render::kTableVsAt / 4, zeros, sizeof zeros) == 0);
        CHECK(memcmp(eg.tableWords() + render::kTableVsAt / 4 + 16, want.dword, sizeof want.dword) == 0);
        Bindings first;
        first.buffers = {Binding{pos.get(), 0}};
        Encoded et(r, gap, pass, wholeDraw(6), render::Options{}, first);
        CHECK(!et.ok);
        expectRefusal(et.error, "tri_dpos_vs_air: no buffer bound at index 1 (a device buffer it addresses)");
    }
    auto other = bufferWith(r, xy, sizeof xy);
    Program both = p;
    both.fs.k.numSsbos = 1;
    both.fs.k.numIbos = 1;
    Bindings fsb;
    fsb.buffers = {Binding{other.get(), 0}};
    Encoded clash(r, both, pass, wholeDraw(6), render::Options{}, vsb, fsb);
    CHECK(!clash.ok);
    expectRefusal(clash.error, "the vertex and fragment stages bind different device buffers at table slot 0: the 3D pipeline has one IBO table for both");
    // compiled as compileStage does for a program (Program::fsIboBase: the FS's buffers past the VS's), the same two
    // bindings share the table: slot 0 the VS's buffer, slot 1 the FS's [[buffer(0)]]
    {
        Program based = p;
        based.fs.k.numSsbos = 2;
        based.fs.k.numIbos = 2;
        based.fsIboBase = 1;
        Encoded e(r, based, pass, wholeDraw(6), render::Options{}, vsb, fsb);
        CHECK(e.ok);
        if (!e.ok) std::printf("       %s\n", e.error.c_str());
        CHECK_EQ(e.reg(REG_A6XX_SP_IBO_COUNT), 2u);
        const TexConst vsWant = bufferIbo(pos->gpuAddress(), uint32_t(pos->length() / 4));
        const TexConst fsWant = bufferIbo(other->gpuAddress(), uint32_t(other->length() / 4));
        CHECK(memcmp(e.tableWords() + render::kTableVsAt / 4, vsWant.dword, sizeof vsWant.dword) == 0);
        CHECK(memcmp(e.tableWords() + render::kTableVsAt / 4 + 16, fsWant.dword, sizeof fsWant.dword) == 0);
    }
    fsb.buffers = {Binding{pos.get(), 0}};   // the same binding in both: one table entry serves them
    Encoded shared(r, both, pass, wholeDraw(6), render::Options{}, vsb, fsb);
    CHECK(shared.ok);
    CHECK_EQ(shared.reg(REG_A6XX_SP_IBO_COUNT), 1u);
    // the fake's twins: a count past the load, and the descriptor zeroed
    std::vector<uint32_t> words = e.stream.words();
    words[e.findLastReg(REG_A6XX_SP_IBO_COUNT)] = 2;   // (the batch start's static table writes it 0 first)
    CHECK(has(faultOf(r, words), "the 3D IBO descriptors were not loaded into SB6_IBO from where SP_IBO points, or not as many as SP_IBO_COUNT says"));
    memset(static_cast<uint8_t*>(e.table->contents()) + render::kTableVsAt, 0, 64);
    CHECK(has(faultOf(r, e.stream.words()), "IBO 0 is all zeros"));
}

// --- draws into one pass: the command buffer joins a draw to the open pass into the same attachments -------------------------

TEST(draws_into_the_same_attachments_share_one_pass) {
    Rig r;
    auto t = target(r);
    auto other = target(r);
    RenderPass pass;
    pass.color0 = t.get();
    auto run = [&](const std::function<void(CommandBuffer&)>& record) {
        const uint32_t before = r.fake->stats().passes;
        auto cb = r.queue->commandBuffer();
        record(*cb);
        cb->commit();
        cb->waitUntilCompleted();
        CHECK(cb->status() == CommandBuffer::kCompleted);
        if (cb->status() != CommandBuffer::kCompleted) std::printf("       %s | %s\n", cb->error().c_str(), r.fake->stats().lastFault.c_str());
        return r.fake->stats().passes - before;
    };
    // three draws, one pass (and the tail at submit: the fake faults a submission whose colour stays in the CCU)
    CHECK_EQ(run([&](CommandBuffer& cb) {
                 for (int i = 0; i < 3; i++) CHECK(cb.draw(flatProgram(), pass, wholeDraw(), Bindings{}, Bindings{}));
             }),
             1u);
    CHECK_EQ(r.fake->stats().draws, 3u);
    // another target between them: a pass each time the attachments change
    RenderPass pass2;
    pass2.color0 = other.get();
    CHECK_EQ(run([&](CommandBuffer& cb) {
                 cb.draw(flatProgram(), pass, wholeDraw(), Bindings{}, Bindings{});
                 cb.draw(flatProgram(), pass2, wholeDraw(), Bindings{}, Bindings{});
                 cb.draw(flatProgram(), pass, wholeDraw(), Bindings{}, Bindings{});
             }),
             3u);
    // a Clear asked for by a later draw begins a pass of its own (its fill must not land over the first draw unseen)
    RenderPass cleared = pass;
    cleared.load = LoadAction::kClear;
    CHECK_EQ(run([&](CommandBuffer& cb) {
                 cb.draw(flatProgram(), pass, wholeDraw(), Bindings{}, Bindings{});
                 cb.draw(flatProgram(), cleared, wholeDraw(), Bindings{}, Bindings{});
             }),
             2u);
    // a blit between two draws closes the pass: the blit sees the first draw's colour in memory
    std::string why;
    auto b = newBuffer(*r.gpu, 64, &why);
    CHECK_EQ(run([&](CommandBuffer& cb) {
                 cb.draw(flatProgram(), pass, wholeDraw(), Bindings{}, Bindings{});
                 cb.fill(*b, 0, 64, 7);
                 cb.draw(flatProgram(), pass, wholeDraw(), Bindings{}, Bindings{});
             }),
             2u);
    CHECK_EQ(r.fake->stats().faults, 0u);
}

// A command buffer let go of right after its commit is destroyed by the queue's own thread, the queue holding the last
// reference: its buffers go back to the pool then without the queue's lock (taking that lock there hung the window
// server at boot). Fifty such, then one waited for: they all ran, and the pool gave their slabs to the later ones.
TEST(a_command_buffer_released_in_flight_gives_its_buffers_back) {
    Rig r;
    auto t = target(r);
    RenderPass pass;
    pass.color0 = t.get();
    for (int i = 0; i < 50; i++) {
        auto cb = r.queue->commandBuffer();
        for (int k = 0; k < 3; k++) CHECK(cb->draw(flatProgram(), pass, wholeDraw(), Bindings{}, Bindings{}));
        cb->commit();
    }
    auto last = r.queue->commandBuffer();
    CHECK(last->draw(flatProgram(), pass, wholeDraw(), Bindings{}, Bindings{}));
    last->commit();
    last->waitUntilCompleted();
    CHECK(last->status() == CommandBuffer::kCompleted);
    CHECK(r.fake->liveBuffers() < 40u);   // (each of the 51 made its own slab and stamps without the pool: over 100)
    CHECK_EQ(r.fake->stats().faults, 0u);
}

TEST(draws_take_their_tables_and_programs_from_a_few_buffers_and_upload_changed_words_again) {
    Rig r;
    auto t = target(r);
    RenderPass pass;
    pass.color0 = t.get();
    // forty draws recorded: a buffer from the kernel for each table and program was 120 of them (now the tables' slab,
    // the passes' counter stamps, which CommandQueue::preferGmem reads, and the two programs' own buffers)
    auto cb = r.queue->commandBuffer();
    const uint32_t before = r.fake->liveBuffers();
    for (int i = 0; i < 40; i++) CHECK(cb->draw(flatProgram(), pass, wholeDraw(), Bindings{}, Bindings{}));
    const uint32_t asked = r.fake->liveBuffers() - before;
    CHECK(asked >= 1 && asked <= 5);
    if (asked > 5) std::printf("       %u buffers for 40 draws\n", asked);
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kCompleted);
    // ...and the next command buffer draws the programs from the queue's buffers: none made for them again
    {
        auto again = r.queue->commandBuffer();
        const uint32_t was = r.fake->liveBuffers();
        for (int i = 0; i < 40; i++) CHECK(again->draw(flatProgram(), pass, wholeDraw(), Bindings{}, Bindings{}));
        const uint32_t more = r.fake->liveBuffers() - was;
        CHECK(more + 2 <= asked);
        again->commit();
        again->waitUntilCompleted();
        CHECK(again->status() == CommandBuffer::kCompleted);
    }
    // ...and its table slab is the one the first gave back when it completed: the next one makes none of its own either
    {
        auto third = r.queue->commandBuffer();
        const uint32_t was = r.fake->liveBuffers();
        for (int i = 0; i < 40; i++) CHECK(third->draw(flatProgram(), pass, wholeDraw(), Bindings{}, Bindings{}));
        const uint32_t more = r.fake->liveBuffers() - was;
        CHECK(more + 3 <= asked);
        if (more + 3 > asked) std::printf("       %u buffers for 40 more draws, %u for the first 40\n", more, asked);
        third->commit();
        third->waitUntilCompleted();
        CHECK(third->status() == CommandBuffer::kCompleted);
    }
    // the same pointer with other words in it: the second draw's VS must be the new words, not the first upload. Both
    // word sets are the same length, so only the contents tell them apart.
    const Program base = flatProgram();
    std::vector<uint32_t> words(base.vs.k.words, base.vs.k.words + base.vs.k.numWords);
    Program p = base;
    p.vs.k.words = words.data();
    auto cb2 = r.queue->commandBuffer();
    CHECK(cb2->draw(p, pass, wholeDraw(), Bindings{}, Bindings{}));
    words.back() ^= 0x5a5a5a5au;   // (past the instructions the fake checks: the constants or the padding)
    CHECK(cb2->draw(p, pass, wholeDraw(), Bindings{}, Bindings{}));
    cb2->commit();
    cb2->waitUntilCompleted();
    CHECK(cb2->status() == CommandBuffer::kCompleted);
    const auto at = r.fake->memory(r.fake->stats().lastDraw.vsProgram, 4ull * words.size());
    CHECK_EQ(at.size(), 4ull * words.size());
    CHECK(at.size() == 4ull * words.size() && std::memcmp(at.data(), words.data(), at.size()) == 0);
    // and the unchanged FS was uploaded once: the same address in both draws is all one submission shows, so this
    // compares the last draw's FS words with the program's
    const auto fs = r.fake->memory(r.fake->stats().lastDraw.fsProgram, 4ull * base.fs.k.numWords);
    CHECK(fs.size() == 4ull * base.fs.k.numWords && std::memcmp(fs.data(), base.fs.k.words, fs.size()) == 0);
    CHECK_EQ(r.fake->stats().faults, 0u);
}

TEST(a_draw_binds_the_queues_null_texture_at_the_reserved_slot_over_anything_bound_there) {
    using namespace a6xx;
    Rig r;
    auto t = target(r);
    auto other = target(r, 4, 4, kTextureUsageRead);
    Sampler smp = nearestClamp();
    RenderPass pass;
    pass.color0 = t.get();
    const Program nullProg{kernels::tri_color_vs_air, kernels::tri_null_fs_air, Linkage{}, "tri_null"};
    CHECK_EQ(uint32_t(kernels::tri_null_fs_air.k.textures[0].isNull), 1u);
    std::string why;
    auto null = r.queue->nullTexture(&why);
    CHECK(null != nullptr);
    if (null == nullptr) return;
    CHECK(null == r.queue->nullTexture(&why));   // one per queue
    CHECK(null->width() == 1 && null->height() == 1 && null->format() == PixelFormat::kRGBA8Unorm);
    const auto texel = r.fake->memory(null->gpuAddress(), 4);
    CHECK(texel.size() == 4 && texel[0] == 0 && texel[1] == 0 && texel[2] == 0 && texel[3] == 0);
    const TexConst want = null->sampledDescriptor();
    auto slot0 = [&](const Bindings& fsb, std::string* error) -> std::vector<uint8_t> {
        auto cb = drawOnce(r, nullProg, pass, wholeDraw(6), render::Options{}, Bindings{}, fsb);
        *error = cb->status() == CommandBuffer::kCompleted ? "" : cb->error() + " | " + r.fake->stats().lastFault;
        if (!error->empty()) return {};
        CHECK_EQ(r.fake->stats().lastDraw.fsTextureCount, 1u);
        return r.fake->memory(r.fake->stats().lastDraw.fsTexConst, 64);
    };
    // nothing bound at 0: the queue's texture is
    Bindings samplerOnly;
    samplerOnly.samplers = {&smp};
    std::string error;
    auto d = slot0(samplerOnly, &error);
    CHECK(error.empty());
    if (!error.empty()) std::printf("       %s\n", error.c_str());
    CHECK(d.size() == 64 && memcmp(d.data(), want.dword, 64) == 0);
    // the application's texture at 0 is not the shader's null texture: the queue's goes over it
    Bindings bound = samplerOnly;
    bound.textures = {other.get()};
    d = slot0(bound, &error);
    CHECK(error.empty());
    CHECK(d.size() == 64 && memcmp(d.data(), want.dword, 64) == 0);
    const TexConst theirs = other->sampledDescriptor();
    CHECK(memcmp(want.dword, theirs.dword, 64) != 0);   // (else the line above could not tell the two apart)
    // without the mark the slot is an ordinary one with nothing bound, which gets the queue's texture too (an unbound
    // slot is read as the null texture); with something bound there it keeps the application's (bound, above, is the
    // marked slot's case)
    Program unmarked = nullProg;
    unmarked.fs.k.textures[0].isNull = 0;
    auto cb = r.queue->commandBuffer();
    CHECK(cb->draw(unmarked, pass, wholeDraw(6), Bindings{}, samplerOnly));
    if (!cb->error().empty()) std::printf("       %s\n", cb->error().c_str());
    // and the encoder alone binds nothing of its own: the substitution is the command buffer's
    Encoded e(r, nullProg, pass, wholeDraw(6), render::Options{}, Bindings{}, samplerOnly);
    CHECK(!e.ok);
    expectRefusal(e.error, "tri_null_fs_air: no texture bound at index 0");
    CHECK_EQ(r.fake->stats().faults, 0u);
}

// Two colour targets: tri_mrt_fs writes [[color(0)]] and [[color(1)]], each into an attachment of its own -- RB_MRT[i]
// at its texture, SP_FS_OUTPUT_REG[i] its register, MRT 2 and both components' nibbles, each target's blend registers --
// and what the fake judges of each. The refusals by name: an output without an attachment, a second attachment of
// another size; a Clear on each is two fills; and a pass with the second attachment joins only the same second one.
TEST(a_draw_writes_two_colour_targets_each_into_its_own_attachment) {
    using namespace a6xx;
    Rig r;
    auto t0 = target(r), t1 = target(r), other = target(r), small = target(r, 32, 32);
    const Program mrt{kernels::tri_flat_vs_air, kernels::tri_mrt_fs_air, Linkage{}, "tri_mrt"};
    RenderPass pass;
    pass.color0 = t0.get();
    pass.more[0].texture = t1.get();
    Encoded e(r, mrt, pass, wholeDraw(6));
    CHECK(e.ok);
    if (!e.ok) std::printf("       %s\n", e.error.c_str());
    CHECK_EQ(e.reg(REG_A6XX_RB_FS_OUTPUT_CNTL1), A6XX_RB_FS_OUTPUT_CNTL1_MRT(2));
    CHECK_EQ(e.reg(REG_A6XX_SP_FS_OUTPUT_CNTL1), A6XX_SP_FS_OUTPUT_CNTL1_MRT(2));
    CHECK_EQ(e.reg(regSpFsOutputReg(0)) & A6XX_SP_FS_OUTPUT_REG_REGID__MASK, 0x00u);   // r0.x
    CHECK_EQ(e.reg(regSpFsOutputReg(1)) & A6XX_SP_FS_OUTPUT_REG_REGID__MASK, 0x04u);   // r1.x
    CHECK_EQ(e.reg(REG_A6XX_RB_RENDER_COMPONENTS), 0xffu);
    CHECK_EQ(uint64_t(e.reg(regRbMrt(REG_A6XX_RB_MRT_BASE, 1))) | uint64_t(e.reg(regRbMrt(REG_A6XX_RB_MRT_BASE, 1) + 1)) << 32, t1->gpuAddress());
    CHECK_EQ(e.reg(regRbMrt(REG_A6XX_RB_MRT_CONTROL, 1)), e.reg(regRbMrt(REG_A6XX_RB_MRT_CONTROL, 0)));   // the full write mask in both
    auto cb = drawOnce(r, mrt, pass, wholeDraw(6));
    CHECK(cb->status() == CommandBuffer::kCompleted);
    if (cb->status() != CommandBuffer::kCompleted) std::printf("       %s | %s\n", cb->error().c_str(), r.fake->stats().lastFault.c_str());
    CHECK_EQ(r.fake->stats().lastDraw.mrtCount, 2u);
    CHECK_EQ(r.fake->stats().lastDraw.mrtBases[0], t0->gpuAddress());
    CHECK_EQ(r.fake->stats().lastDraw.mrtBases[1], t1->gpuAddress());
    // one attachment and a [[color(1)]] written: the output with no attachment is written nowhere -- no register for
    // slot 1, RB_MRT_CONTROL[1] 0, its components out of SP_FS_RENDER_COMPONENTS -- and attachment 0 is drawn as before
    RenderPass one;
    one.color0 = t0.get();
    Encoded noSecond(r, mrt, one, wholeDraw(6));
    CHECK(noSecond.ok);
    if (!noSecond.ok) std::printf("       %s\n", noSecond.error.c_str());
    CHECK_EQ(noSecond.reg(regRbMrt(REG_A6XX_RB_MRT_CONTROL, 1)), 0u);
    CHECK_EQ(noSecond.reg(REG_A6XX_SP_FS_RENDER_COMPONENTS) & 0xf0u, 0u);
    CHECK_EQ(noSecond.reg(REG_A6XX_SP_FS_RENDER_COMPONENTS) & 0xfu, 0xfu);
    {
        auto cb1 = drawOnce(r, mrt, one, wholeDraw(6));
        CHECK(cb1->status() == CommandBuffer::kCompleted);
        if (cb1->status() != CommandBuffer::kCompleted) std::printf("       %s | %s\n", cb1->error().c_str(), r.fake->stats().lastFault.c_str());
    }
    RenderPass mixed = pass;
    mixed.more[0].texture = small.get();
    // attachments of different sizes: the window is the smaller (Metal's render target size), a viewport past it clipped
    // to it by the viewport scissor
    Encoded sizes(r, mrt, mixed, wholeDraw(6));
    CHECK(sizes.ok);
    CHECK_EQ(sizes.reg(a6xx::regGrasScViewportScissor(a6xx::REG_A6XX_GRAS_SC_VIEWPORT_SCISSOR_TL, 0) + 1), a6xx::scissorXY(31, 31));
    Encoded fits(r, mrt, mixed, wholeDraw(6, 32, 32));
    CHECK(fits.ok);
    if (!fits.ok) std::printf("       %s\n", fits.error.c_str());
    CHECK_EQ(fits.reg(REG_A6XX_GRAS_SC_WINDOW_SCISSOR_BR), A6XX_GRAS_SC_WINDOW_SCISSOR_BR_X(31) | A6XX_GRAS_SC_WINDOW_SCISSOR_BR_Y(31));
    // a Clear on each: two fills, each waited for on a word of its own (attachment 1's at kTableMoreClearFlushAt)
    RenderPass cleared = pass;
    cleared.load = LoadAction::kClear;
    cleared.more[0].load = LoadAction::kClear;
    const uint32_t fillsBefore = r.fake->stats().fills;
    Encoded c(r, mrt, cleared, wholeDraw(6));
    CHECK(c.ok);
    bool ownWord = false;
    for (size_t i = c.find(CP_WAIT_REG_MEM); i != size_t(-1); i = c.find(CP_WAIT_REG_MEM, i + 1)) {
        ownWord |= c.stream.words()[i + 2] == uint32_t(c.table->gpuAddress() + render::kTableMoreClearFlushAt);
    }
    CHECK(ownWord);
    render::Options sysmem;
    sysmem.gmem = false;
    auto cb2 = drawOnce(r, mrt, cleared, wholeDraw(6), sysmem);
    CHECK(cb2->status() == CommandBuffer::kCompleted);
    CHECK_EQ(r.fake->stats().fills - fillsBefore, 2u);
    // joined passes: the same second attachment joins, another one begins a pass
    auto passesOf = [&](const RenderPass& second) {
        const uint32_t before = r.fake->stats().passes;
        auto b = r.queue->commandBuffer();
        CHECK(b->draw(mrt, pass, wholeDraw(6), Bindings{}, Bindings{}));
        CHECK(b->draw(mrt, second, wholeDraw(6), Bindings{}, Bindings{}));
        b->commit();
        b->waitUntilCompleted();
        CHECK(b->status() == CommandBuffer::kCompleted);
        return r.fake->stats().passes - before;
    };
    CHECK_EQ(passesOf(pass), 1u);
    RenderPass elsewhere = pass;
    elsewhere.more[0].texture = other.get();
    CHECK_EQ(passesOf(elsewhere), 2u);
    CHECK_EQ(r.fake->stats().faults, 0u);
}

// A framebuffer fetch: tri_fb_fs reads [[color(0)]] through ir3's isamm at the slot after its textures (it has none:
// slot 0), so colour attachment 0's sampled descriptor goes there. With fbReadOrdered the rasterizer keeps the fetches in
// raster order (GRAS_SC_CNTL.SINGLE_PRIM_MODE FLUSH_PER_OVERLAP_AND_OVERWRITE in sysmem) and there is no barrier; by
// default, before the draw the colour CCU is flushed on the draw table's own word and the texture caches invalidated,
// so that it reads what the draws before it wrote. Two such draws in one pass: each its own flush, on its
// own table.
TEST(a_draw_that_reads_its_target_gets_the_target_as_a_texture_and_a_barrier_before_it) {
    using namespace a6xx;
    Rig r;
    auto t = target(r);
    const Program fb{kernels::tri_flat_vs_air, kernels::tri_fb_fs_air, Linkage{}, "tri_fb"};
    CHECK_EQ(uint32_t(kernels::tri_fb_fs_air.fbRead), 1u);
    CHECK_EQ(kernels::tri_fb_fs_air.k.numSamp, 1u);
    RenderPass pass;
    pass.color0 = t.get();
    {
        // In sysmem a fetch is never left to the rasterizer's ordering (FLUSH_PER_OVERLAP_AND_OVERWRITE flushes at every
        // overlap): the barrier, NO_FLUSH. In a tile it is: FLUSH_PER_OVERLAP, and the texture caches dropped before the
        // first fetching draw of a run alone (a CACHE_INVALIDATE before the draw; none for the one after it).
        render::Options ord;
        ord.fbReadOrdered = true;
        Encoded o(r, fb, pass, wholeDraw(6), ord);
        CHECK(o.ok);
        CHECK_EQ(o.reg(REG_A6XX_GRAS_SC_CNTL) & A6XX_GRAS_SC_CNTL_SINGLE_PRIM_MODE__MASK, 0u);
        auto invalidates = [&](const pm4::Stream& st) {
            uint32_t n = 0;
            for (size_t i = 0; i + 1 < st.words().size();) {
                const pm4::Header h = pm4::decode(st.words()[i]);
                n += h.kind == pm4::Header::kCommand && h.opcode == CP_EVENT_WRITE && (st.words()[i + 1] & CP_EVENT_WRITE_0_EVENT__MASK) == CACHE_INVALIDATE;
                i += 1 + h.count;
            }
            return n;
        };
        render::GmemPlan plan;
        CHECK(render::gmemPlan(pass, &plan, nullptr));
        std::string owhy;
        auto ot = newBuffer(*r.gpu, render::kTableBytes, &owhy);
        pm4::Stream first, next;
        CHECK(ot != nullptr && render::encodeInPass(first, fb, pass, wholeDraw(6), Bindings{}, Bindings{}, o.vsProgram->gpuAddress(), o.fsProgram->gpuAddress(),
                                                    ot->gpuAddress(), static_cast<uint8_t*>(ot->contents()), &owhy, ord, &plan, false));
        CHECK(ot != nullptr && render::encodeInPass(next, fb, pass, wholeDraw(6), Bindings{}, Bindings{}, o.vsProgram->gpuAddress(), o.fsProgram->gpuAddress(),
                                                    ot->gpuAddress(), static_cast<uint8_t*>(ot->contents()), &owhy, ord, &plan, true));
        CHECK(invalidates(first) == 1 && invalidates(next) == 0);
        uint32_t sc = 0;
        for (size_t i = 0; i < next.words().size();) {
            const pm4::Header h = pm4::decode(next.words()[i]);
            if (h.kind == pm4::Header::kRegisters)
                for (uint32_t k = 0; k < h.count; k++) if (h.reg + k == REG_A6XX_GRAS_SC_CNTL) sc = next.words()[i + 1 + k];
            i += 1 + h.count;
        }
        CHECK_EQ((sc & A6XX_GRAS_SC_CNTL_SINGLE_PRIM_MODE__MASK) >> A6XX_GRAS_SC_CNTL_SINGLE_PRIM_MODE__SHIFT, uint32_t(FLUSH_PER_OVERLAP));
        Encoded plain(r, flatProgram(), pass, wholeDraw(6));
        CHECK_EQ(plain.reg(REG_A6XX_GRAS_SC_CNTL) & A6XX_GRAS_SC_CNTL_SINGLE_PRIM_MODE__MASK, 0u);
    }
    render::Options barrier;
    barrier.fbReadOrdered = false;
    Encoded e(r, fb, pass, wholeDraw(6), barrier);
    CHECK(e.ok);
    if (!e.ok) std::printf("       %s\n", e.error.c_str());
    const TexConst want = t->sampledDescriptor();
    CHECK(memcmp(e.tableWords() + render::kTableFsAt / 4, want.dword, 64) == 0);
    CHECK_EQ(e.reg(REG_A6XX_SP_FS_TEX_COUNT), 1u);
    // the flush on the draw's word, waited for, and the invalidate, all before the draw packet
    size_t flush = size_t(-1);
    for (size_t i = e.find(CP_EVENT_WRITE); i != size_t(-1); i = e.find(CP_EVENT_WRITE, i + 1)) {
        if ((e.stream.words()[i + 1] & CP_EVENT_WRITE_0_EVENT__MASK) == PC_CCU_FLUSH_COLOR_TS &&
            e.stream.words()[i + 2] == uint32_t(e.table->gpuAddress() + render::kTableFbReadFlushAt)) {
            flush = i;
            break;
        }
    }
    const size_t draw = e.find(CP_DRAW_INDX_OFFSET);
    CHECK(flush != size_t(-1) && flush < draw);
    size_t inval = size_t(-1);
    for (size_t i = e.find(CP_EVENT_WRITE, flush == size_t(-1) ? 0 : flush); i != size_t(-1); i = e.find(CP_EVENT_WRITE, i + 1)) {
        if ((e.stream.words()[i + 1] & CP_EVENT_WRITE_0_EVENT__MASK) == CACHE_INVALIDATE) {
            inval = i;
            break;
        }
    }
    CHECK(inval != size_t(-1) && inval < draw);
    // ...and a draw that does not read its target has neither: the barrier is the fetch's
    Encoded plain(r, flatProgram(), pass, wholeDraw(6));
    bool plainFlush = false;
    for (size_t i = plain.find(CP_EVENT_WRITE); i != size_t(-1); i = plain.find(CP_EVENT_WRITE, i + 1)) {
        plainFlush |= plain.stream.words()[i + 2] == uint32_t(plain.table->gpuAddress() + render::kTableFbReadFlushAt);
    }
    CHECK(!plainFlush);
    // through the command buffer: two in one sysmem pass, the fake judging the descriptor at slot 0
    render::Options sysmem;
    sysmem.gmem = false;
    sysmem.fbReadOrdered = false;
    auto cb = r.queue->commandBuffer();
    CHECK(cb->draw(fb, pass, wholeDraw(6), Bindings{}, Bindings{}, sysmem));
    CHECK(cb->draw(fb, pass, wholeDraw(6), Bindings{}, Bindings{}, sysmem));
    const uint32_t before = r.fake->stats().passes;
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kCompleted);
    if (cb->status() != CommandBuffer::kCompleted) std::printf("       %s | %s\n", cb->error().c_str(), r.fake->stats().lastFault.c_str());
    CHECK_EQ(r.fake->stats().passes - before, 1u);
    CHECK_EQ(r.fake->stats().lastDraw.fsTextureCount, 1u);
    const auto d = r.fake->memory(r.fake->stats().lastDraw.fsTexConst, 64);
    CHECK(d.size() == 64 && memcmp(d.data(), want.dword, 64) == 0);
    CHECK_EQ(r.fake->stats().faults, 0u);
    // In GMEM the fetch reads the attachment's bin where the draws before it in the tile left it: GMEM's layout
    // (TILE6_2), the bin's rows (64 pixels of 4 bytes), at the bin's place (0), no swap; and with no barrier, which would
    // flush a tile's colour to memory the fetch no longer reads
    auto g = r.queue->commandBuffer();
    CHECK(g->draw(fb, pass, wholeDraw(6), Bindings{}, Bindings{}));
    CHECK(g->draw(fb, pass, wholeDraw(6), Bindings{}, Bindings{}));
    g->commit();
    g->waitUntilCompleted();
    CHECK(g->status() == CommandBuffer::kCompleted);
    if (g->status() != CommandBuffer::kCompleted) std::printf("       %s | %s\n", g->error().c_str(), r.fake->stats().lastFault.c_str());
    CHECK_EQ(g->counts().gmemPasses, 1u);
    const auto gd = r.fake->memory(r.fake->stats().lastDraw.fsTexConst, 64);
    uint32_t gw[16] = {};
    if (gd.size() == 64) memcpy(gw, gd.data(), 64);
    CHECK_EQ((gw[0] & A6XX_TEX_CONST_0_TILE_MODE__MASK) >> A6XX_TEX_CONST_0_TILE_MODE__SHIFT, uint32_t(TILE6_2));
    CHECK_EQ(gw[0] & A6XX_TEX_CONST_0_SWAP__MASK, 0u);
    CHECK_EQ((gw[2] & A6XX_TEX_CONST_2_PITCH__MASK) >> A6XX_TEX_CONST_2_PITCH__SHIFT, 64u * 4);
    CHECK(gw[4] == 0 && (gw[5] & A6XX_TEX_CONST_5_BASE_HI__MASK) == 0);
    pm4::Stream gb;
    std::string gwhy;
    auto gt = newBuffer(*r.gpu, render::kTableBytes, &gwhy);
    render::GmemPlan plan;
    CHECK(render::gmemPlan(pass, &plan, nullptr));
    CHECK(gt != nullptr && render::encodeInPass(gb, fb, pass, wholeDraw(6), Bindings{}, Bindings{}, e.vsProgram->gpuAddress(), e.fsProgram->gpuAddress(),
                                                gt->gpuAddress(), static_cast<uint8_t*>(gt->contents()), &gwhy, render::Options{}, &plan));
    bool gmemFlush = false;
    for (size_t i = 0; gt != nullptr && i + 2 < gb.words().size(); i++) gmemFlush |= gb.words()[i + 2] == uint32_t(gt->gpuAddress() + render::kTableFbReadFlushAt);
    CHECK(!gmemFlush);
    CHECK_EQ(r.fake->stats().faults, 0u);
}

// Mip levels drawn into and made: tri_flat into level 2 of a 64 x 64 texture of seven (RB_MRT[0] at the level's address,
// the window 16 x 16); a copy of a 16 x 8 rectangle into another texture (the fake carries copies out texel for
// texel); generateMipmaps over a level 0 of 0x20 and 0x60 in a checkerboard: every 2 x 2 block averages to 0x40, so
// every level below is 0x40 in every byte, through six filtered blits.
TEST(mip_levels_are_drawn_into_copied_and_generated) {
    using namespace a6xx;
    Rig r;
    TextureDesc d;
    d.format = PixelFormat::kRGBA8Unorm;
    d.width = d.height = 64;
    d.mipLevels = 7;
    d.usage = kTextureUsageRenderTarget | kTextureUsageRead;
    std::string why;
    auto t = Texture::make(*r.gpu, d, &why);
    CHECK(t != nullptr);
    if (t == nullptr) return;
    RenderPass pass;
    pass.color0 = t.get();
    pass.level = 2;
    render::Options sysmem;
    sysmem.gmem = false;   // (the window checked is a sysmem pass's: a tile's is its bin)
    auto cb = drawOnce(r, flatProgram(), pass, wholeDraw(6, 16, 16), sysmem);
    CHECK(cb->status() == CommandBuffer::kCompleted);
    if (cb->status() != CommandBuffer::kCompleted) std::printf("       %s | %s\n", cb->error().c_str(), r.fake->stats().lastFault.c_str());
    CHECK_EQ(r.fake->stats().lastDraw.mrtBases[0], t->levelAddress(2));
    CHECK_EQ(r.fake->stats().lastDraw.windowScissor[2], 15u);
    RenderPass past = pass;
    past.level = 7;
    Encoded e(r, flatProgram(), past, wholeDraw(6, 16, 16));
    CHECK(!e.ok);
    expectRefusal(e.error, "colour attachment 0 names mip level 7 of a texture of 7");
    // a copy: 16 x 8 of level 0 at (8, 4) into another 64 x 64 texture at (0, 0)
    std::vector<uint32_t> rows(64 * 64);
    for (uint32_t i = 0; i < rows.size(); i++) rows[i] = 0x01000000u * (i & 0xff) + i;
    CHECK(t->replace(0, 0, 0, 64, 64, rows.data(), 256, &why));
    TextureDesc od = d;
    od.mipLevels = 1;
    auto other = Texture::make(*r.gpu, od, &why);
    auto cb2 = r.queue->commandBuffer();
    CHECK(cb2->blit(*t, 0, render::BlitRect{8, 4, 16, 8}, *other, 0, render::BlitRect{0, 0, 16, 8}, false));
    cb2->commit();
    cb2->waitUntilCompleted();
    CHECK(cb2->status() == CommandBuffer::kCompleted);
    std::vector<uint32_t> back(16 * 8);
    CHECK(other->read(0, 0, 16, 8, back.data(), 64, &why));
    bool same = true;
    for (uint32_t y = 0; y < 8; y++)
        for (uint32_t x = 0; x < 16; x++) same = same && back[y * 16 + x] == rows[(y + 4) * 64 + x + 8];
    CHECK(same);
    // generateMipmaps over a checkerboard
    for (uint32_t y = 0; y < 64; y++)
        for (uint32_t x = 0; x < 64; x++) rows[y * 64 + x] = (x + y) % 2 ? 0x60606060u : 0x20202020u;
    CHECK(t->replace(0, 0, 0, 64, 64, rows.data(), 256, &why));
    const uint32_t copiesBefore = r.fake->stats().copies;
    auto cb3 = r.queue->commandBuffer();
    CHECK(cb3->generateMipmaps(*t));
    cb3->commit();
    cb3->waitUntilCompleted();
    CHECK(cb3->status() == CommandBuffer::kCompleted);
    CHECK_EQ(r.fake->stats().copies - copiesBefore, 6u);
    bool all40 = true;
    for (uint32_t l = 1; l < 7; l++) {
        const TextureLevel L = t->level(l);
        std::vector<uint32_t> lv(L.width * L.height);
        CHECK(t->read(l, 0, 0, L.width, L.height, lv.data(), L.width * 4, &why));
        for (uint32_t v : lv) all40 = all40 && v == 0x40404040u;
    }
    CHECK(all40);
    // refusals: another format, an integer format filtered
    TextureDesc fd = od;
    fd.format = PixelFormat::kRGBA16Float;
    auto f16 = Texture::make(*r.gpu, fd, &why);
    auto cb4 = r.queue->commandBuffer();
    CHECK(!cb4->blit(*t, 0, render::BlitRect{0, 0, 8, 8}, *f16, 0, render::BlitRect{0, 0, 8, 8}, false));
    expectRefusal(cb4->error(), "a copy from RGBA8Unorm to RGBA16Float: the two must be one pixel format (an sRGB pair is one)");
    // a level onto itself (VectorKit does both): in place it is nothing, so no copy reaches the engine; shifted by
    // less than its size it reads as a memmove -- through a texture of its own, two copies
    for (uint32_t i = 0; i < rows.size(); i++) rows[i] = 0x01000000u * (i & 0xff) + i;
    CHECK(t->replace(0, 0, 0, 64, 64, rows.data(), 256, &why));
    const uint32_t copiesBeforeSelf = r.fake->stats().copies;
    auto cb5 = r.queue->commandBuffer();
    CHECK(cb5->blit(*t, 0, render::BlitRect{0, 0, 8, 8}, *t, 0, render::BlitRect{0, 0, 8, 8}, false));
    CHECK(cb5->blit(*t, 0, render::BlitRect{0, 0, 8, 8}, *t, 0, render::BlitRect{4, 4, 8, 8}, false));
    cb5->commit();
    cb5->waitUntilCompleted();
    CHECK(cb5->status() == CommandBuffer::kCompleted);
    CHECK_EQ(r.fake->stats().copies - copiesBeforeSelf, 2u);
    std::vector<uint32_t> moved(12 * 12);
    CHECK(t->read(0, 0, 0, 12, 12, moved.data(), 48, &why));
    bool memmove = true;
    for (uint32_t y = 0; y < 12; y++)
        for (uint32_t x = 0; x < 12; x++) {
            // inside the destination: the source as it was before the copy; elsewhere: untouched
            const bool inside = x >= 4 && y >= 4;
            const uint32_t want = inside ? rows[(y - 4) * 64 + x - 4] : rows[y * 64 + x];
            memmove = memmove && moved[y * 12 + x] == want;
        }
    CHECK(memmove);
    CHECK_EQ(r.fake->stats().faults, 0u);
}

// [[color(1)]] written alone: slot 0 an RB_MRT entry nothing writes (no register, no components), slot 1 the attachment
TEST(a_draw_that_writes_only_color_1_leaves_attachment_0_unwritten) {
    using namespace a6xx;
    Rig r;
    auto t0 = target(r), t1 = target(r);
    const Program p{kernels::tri_flat_vs_air, kernels::tri_mrt1_fs_air, Linkage{}, "tri_mrt1"};
    RenderPass pass;
    pass.color0 = t0.get();
    pass.more[0].texture = t1.get();
    Encoded e(r, p, pass, wholeDraw(6));
    CHECK(e.ok);
    if (!e.ok) std::printf("       %s\n", e.error.c_str());
    CHECK_EQ(e.reg(REG_A6XX_RB_FS_OUTPUT_CNTL1), A6XX_RB_FS_OUTPUT_CNTL1_MRT(2));
    CHECK_EQ(e.reg(regSpFsOutputReg(0)) & A6XX_SP_FS_OUTPUT_REG_REGID__MASK, uint32_t(kRegidNone));
    CHECK_EQ(e.reg(REG_A6XX_RB_RENDER_COMPONENTS), 0xf0u);
    CHECK_EQ(e.reg(regRbMrt(REG_A6XX_RB_MRT_CONTROL, 0)), 0u);
    auto cb = drawOnce(r, p, pass, wholeDraw(6));
    CHECK(cb->status() == CommandBuffer::kCompleted);
    if (cb->status() != CommandBuffer::kCompleted) std::printf("       %s | %s\n", cb->error().c_str(), r.fake->stats().lastFault.c_str());
    CHECK_EQ(r.fake->stats().lastDraw.mrtBases[1], t1->gpuAddress());
    // no attachment 1: the one output it writes is written nowhere, and the pass draws nothing into attachment 0
    RenderPass one;
    one.color0 = t0.get();
    Encoded none(r, p, one, wholeDraw(6));
    CHECK(none.ok);
    CHECK_EQ(none.reg(REG_A6XX_SP_FS_RENDER_COMPONENTS), 0u);
}

// A stencil attachment: the S8 plane of a Depth32Float_Stencil8 texture after its depth plane, in RB_STENCIL_INFO's
// six registers (SEPARATE_STENCIL, the plane's pitch and layer, its base); a stencil Clear is a TILE6_3 fill of the
// plane (FMT6_8_UINT through R2D_INT8); a draw's stencil state in RB_STENCIL_CONTROL and the three mask registers.
TEST(a_stencil_attachment_is_the_s8_plane_and_its_test_the_draws_state) {
    using namespace a6xx;
    Rig r;
    auto t = target(r);
    TextureDesc dd;
    dd.format = PixelFormat::kDepth32FloatStencil8;
    dd.width = dd.height = 64;
    dd.usage = kTextureUsageRenderTarget;
    std::string why;
    auto ds = Texture::make(*r.gpu, dd, &why);
    CHECK(ds != nullptr);
    if (ds == nullptr) return;
    CHECK_EQ(ds->depthPlaneBytes(), 16384u);   // 64 rows (to 16) of 256 bytes, to 4096
    CHECK_EQ(ds->stencilOffset(), 16384u);
    CHECK_EQ(ds->stencilPitch(), 128u);        // 64 bytes to 128
    CHECK_EQ(ds->stencilPlaneBytes(), 8192u);  // 64 rows (to 32) of 128, to 4096
    RenderPass pass;
    pass.color0 = t.get();
    pass.depth = ds.get();
    pass.stencil = ds.get();
    pass.stencilLoad = LoadAction::kClear;
    pass.clearStencil = 0x5a;
    Draw d = wholeDraw(6);
    d.stencil.enabled = true;
    d.stencil.front = StencilFace{3, 0, 0, 2, 0xff, 0x0f};   // LessEqual, Keep / Keep / Replace, write mask 0x0f
    d.stencil.back = d.stencil.front;
    d.stencil.frontReference = 7;
    d.stencil.backReference = 7;
    Encoded e(r, flatProgram(), pass, d);
    CHECK(e.ok);
    if (!e.ok) std::printf("       %s\n", e.error.c_str());
    const uint64_t plane = ds->gpuAddress() + 16384;
    CHECK_EQ(e.reg(REG_A6XX_RB_STENCIL_INFO), A6XX_RB_STENCIL_INFO_SEPARATE_STENCIL);
    CHECK_EQ(e.reg(REG_A6XX_RB_STENCIL_INFO + 1), 128u >> 6);
    CHECK_EQ(e.reg(REG_A6XX_RB_STENCIL_INFO + 2), 8192u >> 6);
    CHECK_EQ(uint64_t(e.reg(REG_A6XX_RB_STENCIL_INFO + 3)) | uint64_t(e.reg(REG_A6XX_RB_STENCIL_INFO + 4)) << 32, plane);
    CHECK_EQ(e.reg(REG_A6XX_RB_STENCILREF), 0x0707u);
    CHECK_EQ(e.reg(REG_A6XX_RB_STENCILREF + 2), 0x0f0fu);   // RB_STENCILWRMASK
    const uint32_t control = e.reg(REG_A6XX_RB_STENCIL_CONTROL);
    CHECK((control & A6XX_RB_STENCIL_CONTROL_STENCIL_ENABLE) != 0);
    CHECK_EQ((control & A6XX_RB_STENCIL_CONTROL_FUNC__MASK) >> A6XX_RB_STENCIL_CONTROL_FUNC__SHIFT, 3u);
    CHECK_EQ((control & A6XX_RB_STENCIL_CONTROL_ZPASS__MASK) >> A6XX_RB_STENCIL_CONTROL_ZPASS__SHIFT, 2u);
    // the Clear: a tiled fill into the plane (the fake judges it and counts it; the tiled order is not modelled)
    const uint32_t tiledBefore = r.fake->stats().tiledFills;
    auto cb = drawOnce(r, flatProgram(), pass, d);
    CHECK(cb->status() == CommandBuffer::kCompleted);
    if (cb->status() != CommandBuffer::kCompleted) std::printf("       %s | %s\n", cb->error().c_str(), r.fake->stats().lastFault.c_str());
    CHECK_EQ(r.fake->stats().tiledFills - tiledBefore, 1u);
    // (GPU-27) Metal spec: stencil test with no stencil attachment runs with stencil disabled; a mismatched stencil attachment is still refused
    RenderPass noStencil = pass;
    noStencil.stencil = nullptr;
    Encoded e2(r, flatProgram(), noStencil, d);
    CHECK(e2.ok);
    CHECK_EQ(e2.reg(REG_A6XX_RB_STENCIL_CONTROL), 0u);
    CHECK_EQ(e2.reg(REG_A6XX_GRAS_SU_STENCIL_CNTL), 0u);
    TextureDesc d32 = dd;
    d32.format = PixelFormat::kDepth32Float;
    auto plain = Texture::make(*r.gpu, d32, &why);
    RenderPass other = pass;
    other.depth = plain.get();
    Encoded e3(r, flatProgram(), other, d);
    CHECK(!e3.ok);
    expectRefusal(e3.error, "a stencil attachment that is not the depth attachment's own Depth32Float_Stencil8 texture: the S8 plane of that one texture is what is served");
    CHECK_EQ(r.fake->stats().faults, 0u);
}

// A program longer than the instruction cache, through the fake: the preload it checks (at most 127 units, never more
// than INSTRLEN) is what a 128-unit FS gets, and the draw completes. The twin preloads all 128 and must fault.
TEST(a_program_longer_than_the_instruction_cache_is_preloaded_in_part) {
    Rig r;
    auto t = target(r);
    RenderPass pass;
    pass.color0 = t.get();
    Program p = handProgram();
    static const std::vector<uint32_t> longWords(128 * 32, 0);
    p.fs.k.words = longWords.data();
    p.fs.k.numWords = uint32_t(longWords.size());
    p.fs.k.instrlen = 128;
    auto cb = drawOnce(r, p, pass, wholeDraw(3));
    CHECK(cb->status() == CommandBuffer::kCompleted);
    if (cb->status() != CommandBuffer::kCompleted) std::printf("       %s | %s\n", cb->error().c_str(), r.fake->stats().lastFault.c_str());
    // the twin: the FS program's preload raised to the whole 128 units, which the fake refuses as this GPU hangs on it
    Encoded e(r, p, pass, wholeDraw(3));
    CHECK(e.ok);
    std::vector<uint32_t> w = e.stream.words();
    bool found = false;
    for (size_t i = e.find(a6xx::CP_LOAD_STATE6_FRAG); i != size_t(-1); i = e.find(a6xx::CP_LOAD_STATE6_FRAG, i + 1)) {
        const uint32_t d0 = w[i + 1];
        const uint32_t type = (d0 & a6xx::CP_LOAD_STATE6_0_STATE_TYPE__MASK) >> a6xx::CP_LOAD_STATE6_0_STATE_TYPE__SHIFT;
        const uint32_t block = (d0 & a6xx::CP_LOAD_STATE6_0_STATE_BLOCK__MASK) >> a6xx::CP_LOAD_STATE6_0_STATE_BLOCK__SHIFT;
        if (type == a6xx::ST6_SHADER && block == a6xx::SB6_FS_SHADER) {
            // (redfin) capped at the chip's cache: 127 on the A635, 64 on the A620; the twin asks one more
            CHECK_EQ((d0 & a6xx::CP_LOAD_STATE6_0_NUM_UNIT__MASK) >> a6xx::CP_LOAD_STATE6_0_NUM_UNIT__SHIFT, a6xx::chip().instrCacheSize);
            w[i + 1] = (d0 & ~a6xx::CP_LOAD_STATE6_0_NUM_UNIT__MASK) | a6xx::CP_LOAD_STATE6_0_NUM_UNIT(a6xx::chip().instrCacheSize + 1);
            found = true;
        }
    }
    CHECK(found);
    const std::string over = std::to_string(a6xx::chip().instrCacheSize + 1);
    CHECK(has(faultOf(r, w), ("a program preload of " + over + " units: " + over + " hangs this GPU").c_str()));
}

// Occlusion queries (-setVisibilityResultMode:offset:): around the draw the running sample count is copied out twice
// (RB_SAMPLE_COUNT_ADDR, ZPASS_DONE) and the result word gets end - begin added (CP_MEM_TO_MEM, DOUBLE | NEG_C), after
// a zeroing CP_MEM_WRITE on the encoder's first draw into it. The fake counts one sample per index: 6 from a seeded word
// reset first is 6, 3 more without the reset 9, a reset again 3. A mode past Counting, a mode with no buffer and an
// offset off 8 or past the end are refused by name.
TEST(an_occlusion_query_adds_the_draws_samples_to_its_word) {
    Rig r;
    auto t = target(r);
    RenderPass pass;
    pass.color0 = t.get();
    std::string why;
    auto vis = newBuffer(*r.gpu, 64, &why);
    CHECK(vis != nullptr);
    if (vis == nullptr) return;
    auto* words = static_cast<uint64_t*>(vis->contents());
    for (int i = 0; i < 8; i++) words[i] = 0xdeadbeefcafef00dull;
    auto counted = [&](uint32_t vertices, bool reset) {
        Draw d = wholeDraw(vertices);
        d.visibility = vis.get();
        d.visibilityMode = 2;
        d.visibilityOffset = 16;
        d.visibilityReset = reset;
        auto cb = drawOnce(r, flatProgram(), pass, d);
        CHECK(cb->status() == CommandBuffer::kCompleted);
        if (cb->status() != CommandBuffer::kCompleted) std::printf("       %s | %s\n", cb->error().c_str(), r.fake->stats().lastFault.c_str());
        return words[2];
    };
    CHECK_EQ(counted(6, true), uint64_t(6));
    CHECK_EQ(counted(3, false), uint64_t(9));
    CHECK_EQ(counted(3, true), uint64_t(3));
    CHECK_EQ(words[1], 0xdeadbeefcafef00dull);   // the words beside it are not written
    CHECK_EQ(words[3], 0xdeadbeefcafef00dull);
    // a draw with the mode off writes nothing
    {
        Draw d = wholeDraw(3);
        d.visibility = vis.get();
        auto cb = drawOnce(r, flatProgram(), pass, d);
        CHECK(cb->status() == CommandBuffer::kCompleted);
        CHECK_EQ(words[2], uint64_t(3));
    }
    auto refusedWith = [&](Draw d, const char* want) {
        auto cb = r.queue->commandBuffer();
        CHECK(!cb->draw(flatProgram(), pass, d, Bindings{}, Bindings{}));
        expectRefusal(cb->error(), want);
    };
    Draw d = wholeDraw(3);
    d.visibilityMode = 3;
    d.visibility = vis.get();
    refusedWith(d, "visibility result mode 3: MTLVisibilityResultMode is Disabled (0), Boolean (1) or Counting (2)");
    d.visibilityMode = 1;
    d.visibility = nullptr;
    refusedWith(d, "a visibility result mode and no visibility result buffer in the pass");
    d.visibility = vis.get();
    d.visibilityOffset = 4;
    refusedWith(d, "a visibility result at offset 4: a multiple of 8 with its 8 bytes inside the 64-byte buffer");
    d.visibilityOffset = 64;
    refusedWith(d, "a visibility result at offset 64: a multiple of 8 with its 8 bytes inside the 64-byte buffer");
}

// --- multisampling: a 4x target drawn into under the pass's count, cleared as its memory, resolved by the 2D engine -------

namespace {
std::shared_ptr<Texture> msTarget(Rig& r, uint32_t samples = 4) {
    TextureDesc d;
    d.type = TextureType::k2DMultisample;
    d.samples = samples;
    d.width = d.height = 64;
    d.usage = kTextureUsageRenderTarget;
    std::string why;
    auto t = Texture::make(*r.gpu, d, &why);
    CHECK(t != nullptr);
    return t;
}
}  // namespace

TEST(a_multisample_pass_draws_under_its_count) {
    using namespace a6xx;
    Rig r;
    auto ms = msTarget(r);
    RenderPass pass;
    pass.color0 = ms.get();
    // a pipeline of one sample into it draws at the attachments' count, as an Apple GPU does without API validation
    // (SiriUICore's orb): the same MSAA state as a pipeline of four
    Encoded oneSample(r, flatProgram(), pass, wholeDraw());
    CHECK(oneSample.ok);
    Program p = flatProgram();
    p.samples = 4;
    Encoded e(r, p, pass, wholeDraw());
    CHECK(e.ok);
    if (!e.ok) std::printf("       %s\n", e.error.c_str());
    // MSAA_FOUR (2) in all three blocks, MSAA_DISABLE nowhere; the target's rows hold four samples a pixel
    CHECK_EQ(e.reg(REG_A6XX_GRAS_RAS_MSAA_CNTL), 2u);
    CHECK_EQ(e.reg(REG_A6XX_GRAS_DEST_MSAA_CNTL), 2u);
    CHECK_EQ(e.reg(REG_A6XX_RB_DEST_MSAA_CNTL), 2u);
    CHECK_EQ(e.reg(REG_A6XX_SP_TP_DEST_MSAA_CNTL), 2u);
    for (uint32_t reg : {REG_A6XX_GRAS_RAS_MSAA_CNTL, REG_A6XX_GRAS_DEST_MSAA_CNTL, REG_A6XX_RB_DEST_MSAA_CNTL, REG_A6XX_SP_TP_DEST_MSAA_CNTL}) {
        CHECK_EQ(oneSample.reg(reg), e.reg(reg));   // the one-sample pipeline under the attachments' four
    }
    CHECK_EQ(e.reg(REG_A6XX_RB_MRT_PITCH) << 6, uint32_t(ms->bytesPerRow()));
    CHECK_EQ(ms->bytesPerRow(), 64u * 4 * 4);
    auto cb = drawOnce(r, p, pass, wholeDraw());
    CHECK(cb->status() == CommandBuffer::kCompleted);
    if (cb->status() != CommandBuffer::kCompleted) std::printf("       %s | %s\n", cb->error().c_str(), r.fake->stats().lastFault.c_str());
    CHECK_EQ(r.fake->stats().lastDraw.samples, 4u);
    // a single-sample pass beside it is still one sample
    auto one = target(r);
    RenderPass flat;
    flat.color0 = one.get();
    Encoded f(r, flatProgram(), flat, wholeDraw());
    CHECK_EQ(f.reg(REG_A6XX_GRAS_DEST_MSAA_CNTL), uint32_t(A6XX_GRAS_DEST_MSAA_CNTL_MSAA_DISABLE));
    // attachments of two counts in one pass are refused
    RenderPass mixed;
    mixed.color0 = ms.get();
    mixed.more[0].texture = one.get();
    Encoded m(r, p, mixed, wholeDraw());
    CHECK(!m.ok);
    expectRefusal(m.error, "colour attachment 1 has 1 sample(s) beside another attachment's 4: a pass's attachments share one sample count");
}

TEST(a_multisample_texture_is_cleared_whole_and_resolved_to_the_mean) {
    Rig r;
    auto ms = msTarget(r);
    auto out = target(r);
    // a Clear fills every sample: resolved, every pixel is the clear colour (0.25, 0.5, 0.75, 1 -> 40 80 bf ff)
    RenderPass pass;
    pass.color0 = ms.get();
    pass.load = LoadAction::kClear;
    const double c[4] = {0.25, 0.5, 0.75, 1.0};
    for (int i = 0; i < 4; i++) pass.clearColor[i] = c[i];
    auto cb = r.queue->commandBuffer();
    CHECK(cb->clear(pass));
    CHECK(cb->blit(*ms, 0, render::BlitRect{0, 0, 64, 64}, *out, 0, render::BlitRect{0, 0, 64, 64}, false));
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kCompleted);
    if (cb->status() != CommandBuffer::kCompleted) std::printf("       %s | %s\n", cb->error().c_str(), r.fake->stats().lastFault.c_str());
    auto* px = static_cast<const uint8_t*>(out->buffer()->contents());
    uint32_t cleared = 0;
    for (uint32_t j = 0; j < 64; j++)
        for (uint32_t i = 0; i < 64; i++) cleared += memcmp(px + j * out->bytesPerRow() + i * 4, "\x40\x80\xbf\xff", 4) == 0;
    CHECK_EQ(cleared, 4096u);
    // four different samples in pixel (3, 5): its resolve is their mean, the pixels beside it the clear colour
    auto* raw = static_cast<uint8_t*>(ms->buffer()->contents()) + 5 * ms->bytesPerRow() + 3 * 16;
    const uint8_t samples[4][4] = {{0, 0, 0, 0}, {100, 0, 0, 255}, {200, 4, 0, 255}, {101, 0, 3, 255}};
    memcpy(raw, samples, 16);
    cb = r.queue->commandBuffer();
    CHECK(cb->blit(*ms, 0, render::BlitRect{0, 0, 64, 64}, *out, 0, render::BlitRect{0, 0, 64, 64}, false));
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kCompleted);
    const uint8_t* got = px + 5 * out->bytesPerRow() + 3 * 4;
    const uint8_t want[4] = {100, 1, 1, 191};   // (0+100+200+101)/4 = 100.25, (0+0+4+0)/4 = 1, (0+0+0+3)/4 = 0.75, (0+255*3)/4 = 191.25
    CHECK(memcmp(got, want, 4) == 0);
    if (memcmp(got, want, 4) != 0) std::printf("       resolved to %02x %02x %02x %02x\n", got[0], got[1], got[2], got[3]);
    CHECK(memcmp(got - 4, "\x40\x80\xbf\xff", 4) == 0);
    // a copy into a multisample texture, and a scaled resolve, are refused
    cb = r.queue->commandBuffer();
    CHECK(!cb->blit(*out, 0, render::BlitRect{0, 0, 64, 64}, *ms, 0, render::BlitRect{0, 0, 64, 64}, false));
    expectRefusal(cb->error(), "a copy into a multisample texture: its samples are drawn, cleared or resolved from, not copied into");
    cb = r.queue->commandBuffer();
    CHECK(!cb->blit(*ms, 0, render::BlitRect{0, 0, 64, 64}, *out, 0, render::BlitRect{0, 0, 32, 32}, true));
    expectRefusal(cb->error(), "a resolve that scales or filters: a multisample source is resolved pixel for pixel");
}

// A depth texture sampled (a shadow map's lookup): tri_shadow_fs compares each pixel's texel of a Depth32Float texture
// with REF through a Less sampler. The FS's table holds the tiled view (TILE6_3, TILE_ALL), which the fake reads as the
// depth layout; the same draw with TILE_ALL taken off that descriptor is refused by the fake (the twin: its rule bites).
TEST(a_draw_samples_a_depth_texture_through_a_compare_sampler) {
    using namespace a6xx;
    Rig r;
    auto t = target(r);
    auto depth = depthTarget(r, 64, 64, kTextureUsageRenderTarget | kTextureUsageRead);
    std::string why;
    auto refBuf = newBuffer(*r.gpu, 16, &why);
    CHECK(depth != nullptr && refBuf != nullptr);
    if (depth == nullptr || refBuf == nullptr) return;
    *static_cast<float*>(refBuf->contents()) = 0.5f;
    SamplerDesc sdesc;
    sdesc.compareFunction = 1;   // Less
    Sampler smp;
    CHECK(makeSampler(sdesc, &smp, &why));
    const Program p{kernels::tri_flat_vs_air, kernels::tri_shadow_fs_air, Linkage{}, "tri_shadow"};
    RenderPass pass;
    pass.color0 = t.get();
    Bindings fsb;
    fsb.buffers = {Binding{refBuf.get(), 0}};
    fsb.textures = {depth.get()};
    fsb.samplers = {&smp};
    Encoded e(r, p, pass, wholeDraw(6), render::Options{}, Bindings{}, fsb);
    CHECK(e.ok);
    if (!e.ok) std::printf("       %s\n", e.error.c_str());
    const uint32_t* texWords = e.tableWords() + render::kTableFsAt / 4;
    CHECK_EQ((texWords[0] & A6XX_TEX_CONST_0_TILE_MODE__MASK) >> A6XX_TEX_CONST_0_TILE_MODE__SHIFT, uint32_t(TILE6_3));
    CHECK((texWords[3] & A6XX_TEX_CONST_3_TILE_ALL) != 0);
    CHECK_EQ((e.tableWords()[(render::kTableFsAt + 16 * 64) / 4 + 1] & A6XX_TEX_SAMP_1_COMPARE_FUNC__MASK) >> A6XX_TEX_SAMP_1_COMPARE_FUNC__SHIFT, 1u);
    auto cb = drawOnce(r, p, pass, wholeDraw(6), render::Options{}, Bindings{}, fsb);
    CHECK(cb->status() == CommandBuffer::kCompleted);
    if (cb->status() != CommandBuffer::kCompleted) std::printf("       %s | %s\n", cb->error().c_str(), r.fake->stats().lastFault.c_str());
    CHECK_EQ(r.fake->stats().faults, 0u);
    // the twin: the encoded words run raw, as they are (the control) and then with TILE_ALL taken off the descriptor in
    // their table
    Raw raw(r);
    const uint32_t faultsBefore = r.fake->stats().faults;
    CHECK_EQ(raw.submit(e.stream.words()), 0);
    CHECK_EQ(r.fake->stats().faults, faultsBefore);
    e.tableWords()[render::kTableFsAt / 4 + 3] &= ~A6XX_TEX_CONST_3_TILE_ALL;
    CHECK_EQ(raw.submit(e.stream.words()), ETIMEDOUT);
    CHECK(has(r.fake->stats().lastFault, "tile mode 3 without TILE_ALL"));
}

// Culling: MTLCullMode as CULL_FRONT / CULL_BACK, and FRONT_CW for Metal's Clockwise front -- the phone's answer (probe
// 9cu), the opposite of what the negative y scale suggested; no cull with CounterClockwise is all three bits clear
TEST(a_draw_culls_as_its_cull_mode_and_winding_say) {
    using namespace a6xx;
    Rig r;
    auto t = target(r);
    RenderPass pass;
    pass.color0 = t.get();
    auto su = [&](uint32_t cull, uint32_t winding) {
        Draw d = wholeDraw();
        d.cullMode = cull;
        d.winding = winding;
        Encoded e(r, flatProgram(), pass, d);
        CHECK(e.ok);
        return e.reg(REG_A6XX_GRAS_SU_CNTL) & (A6XX_GRAS_SU_CNTL_CULL_FRONT | A6XX_GRAS_SU_CNTL_CULL_BACK | A6XX_GRAS_SU_CNTL_FRONT_CW);
    };
    CHECK_EQ(su(0, 1), 0u);
    CHECK_EQ(su(0, 0), A6XX_GRAS_SU_CNTL_FRONT_CW);
    CHECK_EQ(su(2, 0), A6XX_GRAS_SU_CNTL_CULL_BACK | A6XX_GRAS_SU_CNTL_FRONT_CW);
    CHECK_EQ(su(1, 1), A6XX_GRAS_SU_CNTL_CULL_FRONT);
    CHECK_EQ(su(2, 1), A6XX_GRAS_SU_CNTL_CULL_BACK);
    Draw bad = wholeDraw();
    bad.cullMode = 3;
    Encoded e(r, flatProgram(), pass, bad);
    CHECK(!e.ok);
    expectRefusal(e.error, "cull mode 3, winding 0: MTLCullMode is 0 to 2, MTLWinding 0 or 1");
}

// A slice as a render target (sokol's cubemaprt draws each face of a cube): RB_MRT_BASE the face's memory, slices
// sliceBytes apart; face 0 is the control (the texture's own address), and a face past the six is refused.
TEST(a_draw_into_a_cube_face_aims_at_that_face) {
    using namespace a6xx;
    Rig r;
    TextureDesc d;
    d.type = TextureType::kCube;
    d.width = d.height = 64;
    d.depth = 6;
    d.usage = kTextureUsageRead | kTextureUsageRenderTarget;
    std::string why;
    auto cube = Texture::make(*r.gpu, d, &why);
    CHECK(cube != nullptr);
    if (cube == nullptr) {
        std::printf("       %s\n", why.c_str());
        return;
    }
    auto base = [](const Encoded& e) { return uint64_t(e.reg(REG_A6XX_RB_MRT_BASE)) | uint64_t(e.reg(REG_A6XX_RB_MRT_BASE + 1)) << 32; };
    RenderPass pass;
    pass.color0 = cube.get();
    Encoded e0(r, flatProgram(), pass, wholeDraw());
    CHECK(e0.ok);
    CHECK_EQ(base(e0), cube->gpuAddress());
    pass.slice = 3;
    Encoded e3(r, flatProgram(), pass, wholeDraw());
    CHECK(e3.ok);
    CHECK_EQ(base(e3), cube->gpuAddress() + 3 * cube->sliceBytes());
    auto cb = drawOnce(r, flatProgram(), pass, wholeDraw());
    CHECK(cb->status() == CommandBuffer::kCompleted);
    pass.slice = 6;
    Encoded e6(r, flatProgram(), pass, wholeDraw());
    CHECK(!e6.ok);
    expectRefusal(e6.error, "slice 6 of a texture of 6");
}

// A depth texture of mip levels (sokol's miprender draws every level with depth): each level its own tiled layout, the
// RB told the level's base and pitch. Level 0 is the control: the texture's own address and pitch.
TEST(a_draw_into_a_depth_mip_level_aims_at_that_level) {
    using namespace a6xx;
    Rig r;
    TextureDesc dd;
    dd.format = PixelFormat::kDepth32Float;
    dd.width = dd.height = 256;
    dd.mipLevels = 9;
    dd.usage = kTextureUsageRenderTarget;
    TextureDesc cd;
    cd.width = cd.height = 256;
    cd.mipLevels = 9;
    cd.usage = kTextureUsageRenderTarget | kTextureUsageRead;
    std::string why;
    auto depth = Texture::make(*r.gpu, dd, &why);
    auto colour = depth ? Texture::make(*r.gpu, cd, &why) : nullptr;
    CHECK(colour != nullptr);
    if (colour == nullptr) {
        std::printf("       %s\n", why.c_str());
        return;
    }
    const TextureLevel L2 = depth->level(2);
    CHECK_EQ(L2.width, 64u);
    CHECK_EQ(L2.pitch, 256u);
    CHECK_EQ(L2.offset % 4096, 0u);
    CHECK_EQ(depth->level(1).offset, 256u * 1024);   // level 0: 256 rows of 1024 bytes
    auto base = [](const Encoded& e) { return uint64_t(e.reg(REG_A6XX_RB_DEPTH_BUFFER_BASE)) | uint64_t(e.reg(REG_A6XX_RB_DEPTH_BUFFER_BASE + 1)) << 32; };
    for (uint32_t level : {0u, 2u}) {
        RenderPass pass;
        pass.color0 = colour.get();
        pass.level = level;
        pass.depth = depth.get();
        pass.depthLevel = level;
        pass.depthLoad = LoadAction::kClear;
        pass.clearDepth = 1.0;
        Draw d = wholeDraw(3, 256 >> level, 256 >> level);
        d.depth = DepthState{1, true};
        Encoded e(r, flatProgram(), pass, d);
        CHECK(e.ok);
        if (!e.ok) std::printf("       %s\n", e.error.c_str());
        CHECK_EQ(base(e), depth->levelAddress(level));
        CHECK_EQ(e.reg(REG_A6XX_RB_DEPTH_BUFFER_PITCH) << 6, uint32_t(depth->level(level).pitch));
        auto cb = drawOnce(r, flatProgram(), pass, d);
        CHECK(cb->status() == CommandBuffer::kCompleted);
        if (cb->status() != CommandBuffer::kCompleted) std::printf("       %s | %s\n", cb->error().c_str(), r.fake->stats().lastFault.c_str());
    }
}

// A vertex stage whose corners are a module constant table (tri_arr_vs, sokol's bufferless triangle): ir3 pushes the
// table from its constant-data UBO, and the draw loads those words direct from the program's own. The pushed words
// must be the table: (-1, -1, 0, 1) first, (1, -1, 0, 1) after it, which an unwritten range (zeros) is not.
TEST(a_vertex_stage_reads_its_constant_table) {
    using namespace a6xx;
    Rig r;
    auto t = target(r);
    RenderPass pass;
    pass.color0 = t.get();
    const Program p{kernels::tri_arr_vs_air, kernels::tri_flat_fs_air, Linkage{}, "tri_arr"};
    CHECK(p.vs.k.constantDataUbo != 0);
    CHECK(p.vs.k.constantDataSize >= 96u);   // the table, padded by ir3 to its vec4 rows
    Encoded e(r, p, pass, wholeDraw(6));
    CHECK(e.ok);
    if (!e.ok) std::printf("       %s\n", e.error.c_str());
    // the direct CP_LOAD_STATE6_GEOM of the vertex constants carries the table's words
    bool found = false;
    const float first[8] = {-1, -1, 0, 1, 1, -1, 0, 1};
    for (size_t i = e.find(CP_LOAD_STATE6_GEOM); i != size_t(-1) && !found; i = e.find(CP_LOAD_STATE6_GEOM, i + 1)) {
        const uint32_t w0 = e.stream.words()[i + 1];
        if (((w0 & CP_LOAD_STATE6_0_STATE_TYPE__MASK) >> CP_LOAD_STATE6_0_STATE_TYPE__SHIFT) != ST6_CONSTANTS ||
            ((w0 & CP_LOAD_STATE6_0_STATE_SRC__MASK) >> CP_LOAD_STATE6_0_STATE_SRC__SHIFT) != SS6_DIRECT) continue;
        found = memcmp(&e.stream.words()[i + 4], first, sizeof first) == 0;
    }
    CHECK(found);
    auto cb = drawOnce(r, p, pass, wholeDraw(6));
    CHECK(cb->status() == CommandBuffer::kCompleted);
    if (cb->status() != CommandBuffer::kCompleted) std::printf("       %s | %s\n", cb->error().c_str(), r.fake->stats().lastFault.c_str());
}

// An indirect draw (-drawPrimitives:indirectBuffer:...) reads its counts and starts as the GPU runs it. The twin that
// shows it: the words change after the draw is recorded and before the commit, and the draw runs the new ones -- the
// count, the instances, and the first vertex the CP puts in VFD_INDEX_OFFSET. An offset off 4 is refused.
TEST(an_indirect_draw_reads_its_arguments_when_it_runs) {
    Rig r;
    auto t = target(r);
    RenderPass pass;
    pass.color0 = t.get();
    Program p = handProgram();
    std::string why;
    auto args = newBuffer(*r.gpu, 64, &why);
    CHECK(args != nullptr);
    if (args == nullptr) return;
    uint32_t* w = static_cast<uint32_t*>(args->contents());
    w[1] = 3;   // vertexCount, instanceCount, vertexStart, baseInstance at offset 4
    w[2] = 1;
    w[3] = 0;
    w[4] = 0;
    Draw d = wholeDraw(3);
    d.indirect = args.get();
    d.indirectOffset = 4;
    auto cb = r.queue->commandBuffer();
    CHECK(cb->draw(p, pass, d, Bindings{}, Bindings{}));
    if (!cb->error().empty()) std::printf("       %s\n", cb->error().c_str());
    w[1] = 6;
    w[2] = 2;
    w[3] = 9;
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kCompleted);
    FakeGpu::Stats s = r.fake->stats();
    CHECK_EQ(s.faults, 0u);
    if (s.faults != 0) std::printf("       %s\n", s.lastFault.c_str());
    CHECK_EQ(s.lastDraw.numIndices, 6u);
    CHECK_EQ(s.lastDraw.numInstances, 2u);
    CHECK_EQ(s.lastDraw.vertexIndexOffset, 9u);
    d.indirectOffset = 2;
    auto bad = drawOnce(r, p, pass, d);
    CHECK(bad->status() != CommandBuffer::kCompleted);
    CHECK(bad->error().find("at a multiple of 4") != std::string::npos);
}

// A parallel render encoder's sub-encoders record into command buffers of their own and are appended in the order they
// were made: append(other) takes OTHER's packets, uses and kept objects as if recorded here. The twin is the order: A
// (3 vertices) then B (6) leaves B's draw last, B then A leaves A's. An error OTHER ended in is the parent's.
TEST(append_runs_another_command_buffers_work_after_this_ones) {
    Rig r;
    auto t = target(r);
    RenderPass pass;
    pass.color0 = t.get();
    Program p = handProgram();
    for (const bool aFirst : {true, false}) {
        auto parent = r.queue->commandBuffer();
        auto a = r.queue->commandBuffer();
        auto b = r.queue->commandBuffer();
        CHECK(a->draw(p, pass, wholeDraw(3), Bindings{}, Bindings{}));
        CHECK(b->draw(p, pass, wholeDraw(6), Bindings{}, Bindings{}));
        CHECK(parent->append(aFirst ? *a : *b));
        CHECK(parent->append(aFirst ? *b : *a));
        const uint64_t before = r.fake->stats().draws;
        parent->commit();
        parent->waitUntilCompleted();
        CHECK(parent->status() == CommandBuffer::kCompleted);
        FakeGpu::Stats s = r.fake->stats();
        CHECK_EQ(s.faults, 0u);
        CHECK_EQ(s.draws - before, 2u);
        CHECK_EQ(s.lastDraw.numIndices, aFirst ? 6u : 3u);
    }
    auto parent = r.queue->commandBuffer();
    auto bad = r.queue->commandBuffer();
    Draw zero = wholeDraw(3);
    zero.vertexCount = 0;
    CHECK(!bad->draw(p, pass, zero, Bindings{}, Bindings{}));
    CHECK(!parent->append(*bad));
    CHECK(parent->error().find("a draw of 0 vertices") != std::string::npos);
}

// generateMipmaps of a cube: every face's levels from its own level 0 (a blit addresses slice 0 alone, so each
// (level, slice) goes through its one-level 2D view). Face 3 holds a checkerboard of 0x60 and 0x20, which averages to
// 0x40 at level 1; face 0 holds zeros and keeps them -- the twin that says the faces were not mixed.
TEST(generate_mipmaps_of_a_cube_makes_each_faces_own_levels) {
    Rig r;
    std::string why;
    TextureDesc d;
    d.type = TextureType::kCube;
    d.format = PixelFormat::kRGBA8Unorm;
    d.width = d.height = 16;
    d.depth = 6;
    d.mipLevels = 3;
    d.usage = kTextureUsageRead | kTextureUsageRenderTarget;
    auto cube = Texture::make(*r.gpu, d, &why);
    CHECK(cube != nullptr);
    if (cube == nullptr) return;
    std::vector<uint32_t> face(16 * 16);
    for (uint32_t y = 0; y < 16; y++)
        for (uint32_t x = 0; x < 16; x++) face[y * 16 + x] = (x + y) % 2 ? 0x60606060u : 0x20202020u;
    CHECK(cube->replaceSlices(0, 0, 0, 3, 16, 16, 1, face.data(), 64, 1024, &why));
    auto cb = r.queue->commandBuffer();
    CHECK(cb->generateMipmaps(*cube));
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kCompleted);
    if (cb->status() != CommandBuffer::kCompleted) std::printf("       %s | %s\n", cb->error().c_str(), r.fake->stats().lastFault.c_str());
    std::vector<uint32_t> l1(8 * 8, 0), z1(8 * 8, 1);
    CHECK(cube->readSlices(1, 0, 0, 3, 8, 8, 1, l1.data(), 32, 256, &why));
    CHECK(cube->readSlices(1, 0, 0, 0, 8, 8, 1, z1.data(), 32, 256, &why));
    bool all40 = true, zeros = true;
    for (uint32_t v : l1) all40 = all40 && v == 0x40404040u;
    for (uint32_t v : z1) zeros = zeros && v == 0;
    CHECK(all40);
    CHECK(zeros);
    CHECK_EQ(r.fake->stats().faults, 0u);
}

// RGB10A2Unorm, Resident Evil 4's main colour target: FMT 10_10_10_2_UNORM to the TP and 10_10_10_2_UNORM_DEST to the
// RB (fd6_format_table.c's colour column) -- a draw into it names the second in RB_MRT_BUF_INFO, and a 2D copy reads
// the first and writes the second, giving the words back as they were. The twin: RGBA8, whose two columns are one.
TEST(rgb10a2_is_drawn_through_its_own_colour_format) {
    using namespace a6xx;
    Rig r;
    std::string why;
    TextureDesc d;
    d.format = PixelFormat::kRGB10A2Unorm;
    d.width = d.height = 16;
    d.usage = kTextureUsageRead | kTextureUsageRenderTarget;
    auto t = Texture::make(*r.gpu, d, &why);
    auto u = Texture::make(*r.gpu, d, &why);
    CHECK(t != nullptr && u != nullptr);
    if (t == nullptr || u == nullptr) return;
    RenderPass pass;
    pass.color0 = t.get();
    auto cb = drawOnce(r, flatProgram(), pass, wholeDraw(6, 16, 16));
    CHECK(cb->status() == CommandBuffer::kCompleted);
    if (cb->status() != CommandBuffer::kCompleted) std::printf("       %s | %s\n", cb->error().c_str(), r.fake->stats().lastFault.c_str());
    CHECK_EQ(r.fake->stats().lastDraw.mrtFormats[0], uint32_t(FMT6_10_10_10_2_UNORM_DEST));
    std::vector<uint32_t> words(16 * 16), back(16 * 16, 0);
    for (uint32_t i = 0; i < words.size(); i++) words[i] = 0x9e3779b1u * (i + 1);
    CHECK(t->replace(0, 0, 0, 16, 16, words.data(), 64, &why));
    auto cb2 = r.queue->commandBuffer();
    CHECK(cb2->blit(*t, 0, render::BlitRect{0, 0, 16, 16}, *u, 0, render::BlitRect{0, 0, 16, 16}, false));
    cb2->commit();
    cb2->waitUntilCompleted();
    CHECK(cb2->status() == CommandBuffer::kCompleted);
    if (cb2->status() != CommandBuffer::kCompleted) std::printf("       %s | %s\n", cb2->error().c_str(), r.fake->stats().lastFault.c_str());
    CHECK(u->read(0, 0, 0, 16, 16, back.data(), 64, &why));
    CHECK(back == words);
    TextureDesc rgba = d;
    rgba.format = PixelFormat::kRGBA8Unorm;
    auto v = Texture::make(*r.gpu, rgba, &why);
    RenderPass p2;
    p2.color0 = v.get();
    auto cb3 = drawOnce(r, flatProgram(), p2, wholeDraw(6, 16, 16));
    CHECK_EQ(r.fake->stats().lastDraw.mrtFormats[0], uint32_t(FMT6_8_8_8_8_UNORM));
    CHECK_EQ(r.fake->stats().faults, 0u);
}

// A depth 2D array, a shadow map's cascades as Resident Evil 4 makes them (Depth32Float, drawn into and sampled): each
// layer a tiled plane (the rows to 16, the plane 4096-aligned), a pass drawing into layer 2 points RB_DEPTH_BUFFER_BASE
// two planes on, and the array's descriptor reads every layer TILE6_3, ARRAY_PITCH one plane, DEPTH the layers. The
// twin: layer 0 is the base itself. A stencil format in an array is still refused.
TEST(a_depth_array_is_drawn_layer_by_layer_and_sampled_whole) {
    using namespace a6xx;
    Rig r;
    std::string why;
    auto t = target(r);
    TextureDesc d;
    d.type = TextureType::k2DArray;
    d.format = PixelFormat::kDepth32Float;
    d.width = d.height = 64;
    d.depth = 4;
    d.usage = kTextureUsageRead | kTextureUsageRenderTarget;
    auto z = Texture::make(*r.gpu, d, &why);
    CHECK(z != nullptr);
    if (z == nullptr) {
        std::printf("       %s\n", why.c_str());
        return;
    }
    const uint64_t plane = z->depthPlaneBytes();
    CHECK_EQ(z->sliceBytes(), plane);
    CHECK(z->buffer()->length() >= plane * 4);
    for (uint32_t layer : {0u, 2u}) {
        RenderPass pass;
        pass.color0 = t.get();
        pass.depth = z.get();
        pass.depthSlice = layer;
        pass.depthLoad = LoadAction::kClear;
        Draw dr = wholeDraw();
        dr.depth = DepthState{1, true};
        auto cb = drawOnce(r, flatProgram(), pass, dr);
        CHECK(cb->status() == CommandBuffer::kCompleted);
        if (cb->status() != CommandBuffer::kCompleted) std::printf("       %s | %s\n", cb->error().c_str(), r.fake->stats().lastFault.c_str());
        CHECK_EQ(r.fake->stats().lastDraw.depthBase, z->gpuAddress() + layer * plane);
    }
    const TexConst s = z->sampledDescriptor();
    CHECK_EQ((s.dword[0] & A6XX_TEX_CONST_0_TILE_MODE__MASK) >> A6XX_TEX_CONST_0_TILE_MODE__SHIFT, uint32_t(TILE6_3));
    CHECK_EQ((s.dword[3] & A6XX_TEX_CONST_3_ARRAY_PITCH__MASK) >> A6XX_TEX_CONST_3_ARRAY_PITCH__SHIFT << 12, plane);
    CHECK_EQ((s.dword[5] & A6XX_TEX_CONST_5_DEPTH__MASK) >> A6XX_TEX_CONST_5_DEPTH__SHIFT, 4u);
    TextureDesc ds = d;
    ds.format = PixelFormat::kDepth32FloatStencil8;
    CHECK(Texture::make(*r.gpu, ds, &why) == nullptr);
    CHECK_EQ(r.fake->stats().faults, 0u);
}

// ...and a layer past the array's, or a layer of a depth texture that is not an array, is refused by name.
TEST(a_depth_slice_past_the_layers_is_refused) {
    Rig r;
    std::string why;
    auto t = target(r);
    auto flat = depthTarget(r);
    RenderPass pass;
    pass.color0 = t.get();
    pass.depth = flat.get();
    pass.depthSlice = 1;
    Encoded e(r, flatProgram(), pass, wholeDraw());
    CHECK(!e.ok);
    expectRefusal(e.error, "depth slice 1 of a depth texture of 1 layer(s)");
}

// A surface's texture viewed whole in another colour format of as many bytes a pixel (mediaserverd's MPS reads an
// RGBA8 one as R32Uint): the same rows, address and pitch; a format of another size, or a single level of it, refused.
TEST(a_surface_texture_views_in_a_format_of_the_same_size) {
    Rig r;
    r.fake->addSurface(7, 64, 64, 256, 0x52474241u);
    TextureDesc d;
    d.format = PixelFormat::kRGBA8Unorm;
    d.width = d.height = 64;
    d.usage = kTextureUsageRead;
    std::string why;
    auto t = Texture::wrapSurface(*r.gpu, 7, d, &why);
    CHECK(t != nullptr);
    if (t == nullptr) return;
    auto v = Texture::view(t, PixelFormat::kR32Uint, TextureType::k2D, 0, 1, 0, 1, &why);
    CHECK(v != nullptr);
    if (v != nullptr) {
        CHECK_EQ(v->gpuAddress(), t->gpuAddress());
        CHECK_EQ(v->bytesPerRow(), t->bytesPerRow());
        CHECK(v->format() == PixelFormat::kR32Uint);
    }
    CHECK(Texture::view(t, PixelFormat::kRG8Unorm, TextureType::k2D, 0, 1, 0, 1, &why) == nullptr);
}

// A surface reads in the colour formats of the size its FourCC names: 'L00h' (one half) as R16Float, not as RGBA8Unorm;
// a FourCC this list does not know is refused whatever the format.
TEST(a_surface_reads_in_the_formats_of_its_fourccs_size) {
    Rig r;
    r.fake->addSurface(8, 64, 64, 128, 0x4c303068u);   // 'L00h'
    r.fake->addSurface(9, 64, 64, 256, 0x41424344u);   // 'ABCD', not a format
    TextureDesc d;
    d.format = PixelFormat::kR16Float;
    d.width = d.height = 64;
    d.usage = kTextureUsageRead;
    std::string why;
    CHECK(Texture::wrapSurface(*r.gpu, 8, d, &why) != nullptr);
    TextureDesc four = d;
    four.format = PixelFormat::kRGBA8Unorm;
    CHECK(Texture::wrapSurface(*r.gpu, 8, four, &why) == nullptr);
    CHECK(Texture::wrapSurface(*r.gpu, 9, four, &why) == nullptr);
    CHECK(has(why, "IOSurface 9's pixel format 1094861636 is not RGBA8Unorm's"));
}

// A wider format over a surface names its bytes as fewer pixels (the live wallpaper writes a 'BGRA' surface through
// RGBA32Uint, a texel for four pixels): accepted while the texture's row fits the surface's -- 16 RGBA32Uint texels over
// 64 BGRA pixels -- and refused when it does not (17). A narrower format than the surface's is still refused.
TEST(a_wider_format_reads_a_surface_as_fewer_pixels) {
    Rig r;
    r.fake->addSurface(10, 64, 64, 256, 0x42475241u);
    TextureDesc d;
    d.format = PixelFormat::kRGBA32Uint;
    d.width = 16;
    d.height = 64;
    d.usage = kTextureUsageWrite;
    std::string why;
    auto t = Texture::wrapSurface(*r.gpu, 10, d, &why);
    CHECK(t != nullptr);
    if (t == nullptr) std::printf("       %s\n", why.c_str());
    TextureDesc wide = d;
    wide.width = 17;
    CHECK(Texture::wrapSurface(*r.gpu, 10, wide, &why) == nullptr);
    TextureDesc narrow = d;
    narrow.format = PixelFormat::kRG8Unorm;
    narrow.width = 64;
    CHECK(Texture::wrapSurface(*r.gpu, 10, narrow, &why) == nullptr);
}

// GMEM. The fake rasterizes nothing, so a tile holds what its load put there and GMEM starts each tile as 0xcd: a
// target whose every pixel is its own coordinates comes back unchanged only if every tile was loaded from and stored to
// the right rows, at the right place in GMEM, and the tiles cover it -- a store without its load, a tile in the wrong
// place or a gap all show as pixels that differ.
namespace {
void fillCoords(Texture& t, uint32_t salt = 0) {
    auto* p = static_cast<uint8_t*>(t.contents());
    const uint32_t bpp = t.info().bytesPerPixel;
    for (uint32_t y = 0; y < t.height(); y++) {
        for (uint32_t x = 0; x < t.width(); x++) {
            const uint32_t v = (y << 16 | x) ^ salt;
            for (uint32_t b = 0; b < bpp; b += 4) std::memcpy(p + y * t.bytesPerRow() + x * bpp + b, &v, 4);
        }
    }
}
uint32_t coordsWrong(const Texture& t, uint32_t salt = 0) {
    const auto* p = static_cast<const uint8_t*>(t.contents());
    const uint32_t bpp = t.info().bytesPerPixel;
    uint32_t wrong = 0;
    for (uint32_t y = 0; y < t.height(); y++) {
        for (uint32_t x = 0; x < t.width(); x++) {
            const uint32_t v = (y << 16 | x) ^ salt;
            for (uint32_t b = 0; b < bpp; b += 4) wrong += std::memcmp(p + y * t.bytesPerRow() + x * bpp + b, &v, 4) != 0;
        }
    }
    return wrong;
}
}  // namespace

TEST(the_gmem_plan_fits_the_bins_in_gmem_and_covers_the_target) {
    Rig r;
    for (const auto& [w, h, f] : {std::tuple<uint32_t, uint32_t, PixelFormat>{1125, 2436, PixelFormat::kBGRA8Unorm}, {1125, 2436, PixelFormat::kRGBA16Float},
                                  {64, 64, PixelFormat::kRGBA8Unorm}, {2048, 100, PixelFormat::kRGBA8Unorm}, {17, 3, PixelFormat::kRGBA8Unorm}}) {
        auto t = target(r, w, h, kTextureUsageRenderTarget | kTextureUsageRead, f);
        RenderPass a;
        a.color0 = t.get();
        render::GmemPlan p;
        std::string why;
        CHECK(render::gmemPlan(a, &p, &why));
        const uint32_t bpp = t->info().bytesPerPixel;
        CHECK(p.binW % 32 == 0 && p.binH % 16 == 0 && p.binW <= 1024 && p.binH <= 1008);
        CHECK(uint64_t(p.binW) * p.binH * bpp <= a6xx::kGmemCcuColorOffset);
        CHECK(p.cols * p.binW >= w && (p.cols - 1) * p.binW < w && p.rows * p.binH >= h && (p.rows - 1) * p.binH < h);
        std::printf("       %ux%u %s: %u x %u tiles of %u x %u\n", w, h, t->info().name, p.cols, p.rows, p.binW, p.binH);
    }
    // the screen at 4 bytes a pixel: two columns of 576 and twelve rows of 208, 24 tiles
    {
        auto t = target(r, 1125, 2436, kTextureUsageRenderTarget | kTextureUsageRead, PixelFormat::kBGRA8Unorm);
        RenderPass a;
        a.color0 = t.get();
        render::GmemPlan p;
        CHECK(render::gmemPlan(a, &p, nullptr));
        CHECK(p.cols == 2 && p.rows == 12 && p.binW == 576 && p.binH == 208);
    }
    // what plans in GMEM vs stays in sysmem: a second colour attachment of another size, or non-4/8-byte formats stay in
    // sysmem; 4- and 8-byte integer targets now plan GMEM
    {
        auto t = target(r), u = target(r, 32, 32);
        RenderPass a;
        a.color0 = t.get();
        a.more[0].texture = u.get();
        render::GmemPlan p;
        std::string why;
        CHECK(!render::gmemPlan(a, &p, &why) && !why.empty());
        auto i = target(r, 64, 64, kTextureUsageRenderTarget | kTextureUsageRead, PixelFormat::kR32Uint);
        RenderPass b;
        b.color0 = i.get();
        CHECK(render::gmemPlan(b, &p, &why));
        CHECK(p.cols >= 1 && p.rows >= 1);
        auto big = target(r, 64, 64, kTextureUsageRenderTarget | kTextureUsageRead, PixelFormat::kRGBA32Uint);
        RenderPass c;
        c.color0 = big.get();
        CHECK(!render::gmemPlan(c, &p, &why));
    }
}

TEST(a_pass_in_gmem_loads_and_stores_every_tile_in_place) {
    NoDeadFill noDeadFill;   // (redfin hm-int4: its identical draws are counted as recorded, none taken back)
    for (const auto& [w, h] : {std::pair<uint32_t, uint32_t>{64, 64}, {1125, 2436}, {100, 37}}) {
        for (int gmem = 0; gmem < 2; gmem++) {
            Rig r;
            auto t = target(r, w, h, kTextureUsageRenderTarget | kTextureUsageRead, PixelFormat::kBGRA8Unorm);
            fillCoords(*t);
            RenderPass a;
            a.color0 = t.get();
            render::Options o;
            o.gmem = gmem != 0;
            render::GmemPlan p;
            CHECK(render::gmemPlan(a, &p, nullptr));
            auto cb = r.queue->commandBuffer();
            CHECK(cb->draw(flatProgram(), a, wholeDraw(3, w, h), Bindings{}, Bindings{}, o));
            CHECK(cb->draw(flatProgram(), a, wholeDraw(3, w, h), Bindings{}, Bindings{}, o));
            cb->commit();
            cb->waitUntilCompleted();
            CHECK(cb->status() == CommandBuffer::kCompleted);
            const auto s = r.fake->stats();
            CHECK_EQ(s.faults, 0u);
            CHECK_EQ(coordsWrong(*t), 0u);
            if (gmem) {
                CHECK_EQ(cb->counts().gmemPasses, 1u);
                CHECK_EQ(cb->counts().tiles, p.tiles());
                CHECK_EQ(s.tiles, p.tiles());
                CHECK(s.tileLoads == p.tiles() && s.tileStores == p.tiles());
                CHECK_EQ(s.draws, 2 * p.tiles());   // every draw in every tile
                // the stores cover the target once in 16 x 4 granules
                CHECK_EQ(s.storedPixels, uint64_t((w + 15) / 16 * 16) * ((h + 3) / 4 * 4));
            } else {
                CHECK(cb->counts().gmemPasses == 0 && s.tiles == 0 && s.tileStores == 0 && s.draws == 2);
            }
        }
    }
}

// (ui90 ubwc-gmem) HM_GMEM_UBWC: a pass into a compressed target in GMEM -- off, the plan refuses it (sysmem as before);
// on, every tile loaded and stored by the event blit through the image's flags (TILE6_3, WZYX, FLAGS, its flag buffer:
// the fake judges each), the draws run in the tiles with the MRT state of sysmem, and the image then samples as one
// written in compressed form. A small target and backboardd's full screen (the rows' padding past 2436 in reach).
TEST(a_compressed_target_in_gmem_is_loaded_and_stored_through_its_flags) {
    NoDeadFill noDeadFill;
    struct Back { ~Back() { render::setGmemUbwcForTesting(-1); } } back;
    for (const auto& [w, h] : {std::pair<uint32_t, uint32_t>{64, 64}, {1125, 2436}}) {
        Rig r;
        auto u = ubwcTarget(r, w, h);
        if (u == nullptr) return;
        RenderPass a;
        a.color0 = u.get();
        render::GmemPlan p;
        std::string why;
        render::setGmemUbwcForTesting(0);
        CHECK(!render::gmemPlan(a, &p, &why));
        CHECK(why.find("compressed") != std::string::npos);
        render::setGmemUbwcForTesting(1);
        CHECK(render::gmemPlan(a, &p, &why));
        // first written in sysmem (a Clear), so that the tiles' loads read an image written in compressed form
        RenderPass first = a;
        first.load = LoadAction::kClear;
        auto cb0 = r.queue->commandBuffer();
        CHECK(cb0->draw(flatProgram(), first, wholeDraw(3, w, h), Bindings{}, Bindings{}));
        cb0->commit();
        cb0->waitUntilCompleted();
        const auto s0 = r.fake->stats();
        render::Options o;
        o.gmem = true;
        auto cb = r.queue->commandBuffer();
        CHECK(cb->draw(flatProgram(), a, wholeDraw(3, w, h), Bindings{}, Bindings{}, o));
        CHECK(cb->draw(flatProgram(), a, wholeDraw(3, w, h), Bindings{}, Bindings{}, o));
        cb->commit();
        cb->waitUntilCompleted();
        CHECK(cb->status() == CommandBuffer::kCompleted);
        const auto s1 = r.fake->stats();
        CHECK_EQ(s1.faults, 0u);
        if (s1.faults != 0) std::printf("       %s\n", s1.lastFault.c_str());
        CHECK_EQ(cb->counts().gmemPasses, 1u);
        CHECK_EQ(s1.ubwcTileLoads - s0.ubwcTileLoads, p.tiles());
        CHECK_EQ(s1.ubwcTileStores - s0.ubwcTileStores, p.tiles());
        CHECK_EQ(s1.draws - s0.draws, 2 * p.tiles());
        // sampled after: read through its flags, as an image written compressed
        auto t = target(r);
        RenderPass tp;
        tp.color0 = t.get();
        Sampler smp = nearestClamp();
        Bindings fsb;
        fsb.textures = {u.get()};
        fsb.samplers = {&smp};
        CHECK(runAll(r, [&](CommandBuffer& c) { CHECK(c.draw(texProgram(), tp, wholeDraw(6), Bindings{}, fsb)); }));
        const auto s2 = r.fake->stats();
        CHECK(s2.ubwcSamples - s1.ubwcSamples >= 1u);
        CHECK_EQ(s2.faults, 0u);
        if (s2.faults != 0) std::printf("       %s\n", s2.lastFault.c_str());
    }
}

// the twin of the test above: the same pass without its loads (gmemLoad off) stores the 0xcd GMEM held, every pixel
// wrong -- so the coordinates surviving above is the loads' doing, not the model leaving memory alone
TEST(a_gmem_store_without_its_load_shows) {
    Rig r;
    auto t = target(r, 100, 37, kTextureUsageRenderTarget | kTextureUsageRead, PixelFormat::kBGRA8Unorm);
    fillCoords(*t);
    RenderPass a;
    a.color0 = t.get();
    render::Options o;
    o.gmemLoad = false;
    auto cb = r.queue->commandBuffer();
    CHECK(cb->draw(flatProgram(), a, wholeDraw(3, 100, 37), Bindings{}, Bindings{}, o));
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kCompleted);
    CHECK_EQ(r.fake->stats().tileLoads, 0u);
    CHECK_EQ(coordsWrong(*t), 100u * 37u);
}

// a draw a tile cannot replay ends the GMEM pass: it and the draws after it are a sysmem pass of their own
TEST(a_gmem_pass_split_by_a_draw_stores_what_dontcare_would_drop) {
    for (int split = 0; split < 2; split++) {
        Rig r;
        auto t = target(r);
        fillCoords(*t);
        std::string why;
        auto vis = newBuffer(*r.gpu, 64, &why);
        RenderPass a;
        a.color0 = t.get();
        a.store = StoreAction::kDontCare;
        auto cb = r.queue->commandBuffer();
        CHECK(cb->draw(flatProgram(), a, wholeDraw(), Bindings{}, Bindings{}));
        Draw d = wholeDraw();
        if (split) {
            d.visibilityMode = 1;
            d.visibility = vis.get();
        }
        CHECK(cb->draw(flatProgram(), a, d, Bindings{}, Bindings{}));
        cb->commit();
        cb->waitUntilCompleted();
        CHECK(cb->status() == CommandBuffer::kCompleted);
        const auto s = r.fake->stats();
        CHECK_EQ(s.faults, 0u);
        CHECK_EQ(cb->counts().gmemPasses, 1u);
        CHECK_EQ(cb->counts().passes, split ? 2u : 1u);
        CHECK_EQ(s.tileStores, split ? 1u : 0u);
    }
}

TEST(a_pass_tiled_over_a_corner_is_not_binned) {
    Rig r;
    auto t = target(r, 1024, 1536);
    RenderPass a;
    a.color0 = t.get();
    render::Options o;
    o.gmemBinning = true;
    Draw d = wholeDraw();
    d.viewport = {300, 1000, 100, 50, 0, 1};
    auto cb = r.queue->commandBuffer();
    CHECK(cb->draw(flatProgram(), a, d, Bindings{}, Bindings{}, o));
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kCompleted);
    CHECK_EQ(r.fake->stats().faults, 0u);
    CHECK_EQ(cb->counts().gmemPasses, 1u);
    CHECK_EQ(cb->counts().binnedPasses, 0u);
}

TEST(a_draw_gmem_cannot_replay_sends_the_pass_to_sysmem) {
    Rig r;
    auto t = target(r);
    fillCoords(*t);
    std::string why;
    auto vis = newBuffer(*r.gpu, 64, &why);
    RenderPass a;
    a.color0 = t.get();
    auto cb = r.queue->commandBuffer();
    CHECK(cb->draw(flatProgram(), a, wholeDraw(), Bindings{}, Bindings{}));
    Draw d = wholeDraw();
    d.visibilityMode = 1;
    d.visibility = vis.get();
    CHECK(cb->draw(flatProgram(), a, d, Bindings{}, Bindings{}));
    CHECK(cb->draw(flatProgram(), a, wholeDraw(), Bindings{}, Bindings{}));
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kCompleted);
    const auto s = r.fake->stats();
    CHECK_EQ(s.faults, 0u);
    // (the first draw in a tile, then the other two in a sysmem pass that loads what the tile stored)
    CHECK(cb->counts().gmemPasses == 1 && cb->counts().passes == 2 && s.tiles == 1 && s.draws == 3);
    CHECK_EQ(coordsWrong(*t), 0u);
}

// CoreAnimation's main pass: two screen-sized attachments, the second with DontCare as its load. GMEM below the colour
// cache is shared out between them by bytes a pixel, so the tiles are half as tall as one attachment's. tri_mrt writes
// both: each tile loads and stores both, and both come back as they were (the fake draws nothing; a bin overlapping
// the other's would scramble one of them). tri_flat writes the first alone: the second is neither loaded nor stored.
TEST(a_pass_of_two_attachments_in_gmem_loads_and_stores_those_drawn) {
    const Program mrt{kernels::tri_flat_vs_air, kernels::tri_mrt_fs_air, Linkage{}, "tri_mrt"};
    for (int both = 0; both < 2; both++) {
        Rig r;
        auto t = target(r, 1125, 2436, kTextureUsageRenderTarget | kTextureUsageRead, PixelFormat::kBGRA8Unorm);
        auto u = target(r, 1125, 2436, kTextureUsageRenderTarget | kTextureUsageRead, PixelFormat::kBGRA8Unorm);
        fillCoords(*t);
        fillCoords(*u, 0x80000000u);
        RenderPass a;
        a.color0 = t.get();
        a.more[0].texture = u.get();
        a.more[0].load = LoadAction::kLoad;
        render::GmemPlan p;
        CHECK(render::gmemPlan(a, &p, nullptr));
        // (redfin) the A620's colour cache starts at 0x7c000 (one CCU), the A635's at 0x78000: the second share is 0x4000 larger
        const uint32_t room1 = a6xx::chip().numCcu == 2 ? 0x3c000u : 0x40000u;
        CHECK(p.binW == 576 && p.binH == 96 && p.base[0] == 0 && p.base[1] == 0x3c000 && p.room[0] == 0x3c000 && p.room[1] == room1);
        auto cb = r.queue->commandBuffer();
        CHECK(cb->draw(both ? mrt : flatProgram(), a, wholeDraw(3, 1125, 2436), Bindings{}, Bindings{}));
        CHECK(cb->draw(both ? mrt : flatProgram(), a, wholeDraw(3, 1125, 2436), Bindings{}, Bindings{}));
        cb->commit();
        cb->waitUntilCompleted();
        CHECK(cb->status() == CommandBuffer::kCompleted);
        const auto s = r.fake->stats();
        CHECK_EQ(s.faults, 0u);
        if (s.faults) std::printf("       %s\n", s.lastFault.c_str());
        CHECK_EQ(cb->counts().gmemPasses, 1u);
        const uint32_t per = both ? 2 : 1;
        const uint32_t tiles = both ? p.tiles() : 24u;
        CHECK_EQ(p.tiles(), 52u);
        CHECK(s.tiles == tiles && s.tileLoads == per * tiles && s.tileStores == per * tiles);
        CHECK_EQ(coordsWrong(*t), 0u);
        CHECK_EQ(coordsWrong(*u, 0x80000000u), 0u);
    }
}

// A pass whose draws touch a corner is tiled over that corner alone: tri_flat at a 100 x 50 viewport at (300, 1000)
// and another at (350, 1010) -- one tile, its loads and stores over the area's granules, the rest of the target left as
// it was (here the coordinates throughout: the fake draws nothing, so a store anywhere puts back what was loaded).
TEST(gmem_goes_to_the_attachments_the_tiles_touch) {
    render::GmemPlan p;
    const uint32_t top = a6xx::gmemCcuColorOffset(a6xx::chip()) & ~0x3fffu;
    p.bpp[0] = 4, p.bpp[1] = 8, p.bpp[2] = 4;
    p.base[0] = 0, p.base[1] = (top / 4) & ~0x3fffu, p.base[2] = (top / 4 * 3) & ~0x3fffu;
    p.room[0] = p.base[1], p.room[1] = p.base[2] - p.base[1], p.room[2] = top - p.base[2];
    render::GmemPlan q = p;
    CHECK(!render::gmemShare(&q, 7));
    CHECK(q.room[0] == p.room[0] && q.room[1] == p.room[1] && q.room[2] == p.room[2]);
    q = p;
    CHECK(render::gmemShare(&q, 1));
    CHECK(q.room[0] == top && q.bpp[1] == 0 && q.bpp[2] == 0);
    q = p;
    CHECK(render::gmemShare(&q, 3));
    CHECK(q.room[0] == p.base[1] && q.room[1] == top - p.base[1] && q.bpp[2] == 0);
    q = p;
    CHECK(render::gmemShare(&q, 5));
    CHECK(q.room[0] == p.base[2] && q.bpp[1] == 0 && q.room[2] == top - p.base[2]);
    q = p;
    q.binW = 832;
    render::gmemShare(&q, 1);
    const uint32_t area[4] = {0, 0, 827, 1791};
    CHECK(render::gmemTiles(&q, area));
    CHECK_EQ(q.rows, 13u);
    CHECK(q.rows * q.binH >= 1792 && q.binH * 832 * 4 <= top);
}

TEST(a_gmem_pass_is_tiled_over_its_render_area) {
    Rig r;
    auto t = target(r, 1125, 2436, kTextureUsageRenderTarget | kTextureUsageRead, PixelFormat::kBGRA8Unorm);
    fillCoords(*t);
    RenderPass a;
    a.color0 = t.get();
    auto cb = r.queue->commandBuffer();
    Draw d1 = wholeDraw(3), d2 = wholeDraw(3);
    d1.viewport = Viewport{300, 1000, 100, 50, 0, 1};
    d2.viewport = Viewport{350, 1010, 100, 50, 0, 1};
    CHECK(cb->draw(flatProgram(), a, d1, Bindings{}, Bindings{}));
    CHECK(cb->draw(flatProgram(), a, d2, Bindings{}, Bindings{}));
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kCompleted);
    const auto s = r.fake->stats();
    CHECK_EQ(s.faults, 0u);
    CHECK(s.tiles == 1 && s.tileLoads == 1 && s.tileStores == 1);
    // the area (300, 1000)-(449, 1059) in 16 x 4 granules: x 288 to 463, y 1000 to 1059
    CHECK_EQ(s.storedPixels, uint64_t(464 - 288) * (1060 - 1000));
    CHECK_EQ(coordsWrong(*t), 0u);
}

// A framebuffer fetch in a pass whose draws touch a corner: the fetch's descriptor was written with the plan's bin
// width before the area was known, so the tiles over the area keep that width (the fake judges the descriptor's pitch
// against the bin the tile uses). With the bins narrowed to the area the fetch read sheared rows: SpringBoard in
// stripes over two tile columns.
TEST(a_fetch_in_a_corner_reads_bins_of_the_width_its_descriptor_has) {
    Rig r;
    auto t = target(r, 1125, 2436, kTextureUsageRenderTarget | kTextureUsageRead, PixelFormat::kBGRA8Unorm);
    const Program fb{kernels::tri_flat_vs_air, kernels::tri_fb_fs_air, Linkage{}, "tri_fb"};
    RenderPass a;
    a.color0 = t.get();
    render::GmemPlan whole;
    CHECK(render::gmemPlan(a, &whole, nullptr));
    auto cb = r.queue->commandBuffer();
    Draw d = wholeDraw(6);
    d.viewport = Viewport{300, 1000, 100, 50, 0, 1};
    CHECK(cb->draw(fb, a, d, Bindings{}, Bindings{}));
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kCompleted);
    const auto s = r.fake->stats();
    CHECK_EQ(s.faults, 0u);
    if (s.faults) std::printf("       %s\n", s.lastFault.c_str());
    CHECK(cb->counts().gmemPasses == 1 && s.tiles == 1);
    const auto gd = r.fake->memory(s.lastDraw.fsTexConst, 64);
    uint32_t gw[16] = {};
    if (gd.size() == 64) memcpy(gw, gd.data(), 64);
    CHECK_EQ((gw[2] & a6xx::A6XX_TEX_CONST_2_PITCH__MASK) >> a6xx::A6XX_TEX_CONST_2_PITCH__SHIFT, whole.binW * 4);
}

// GMEM or sysmem by what such passes cost: untried sysmem first, then GMEM, then the cheaper, the other again every
// sixteenth pass -- every sixty-fourth when it is dearer by half. And a command buffer's completion feeds its passes'
// times in: after one sysmem pass into a target, the same pass of the next buffer is tried in GMEM.
TEST(the_queue_picks_gmem_or_sysmem_by_what_each_cost_a_target) {
    Rig r;
    CHECK(!r.queue->preferGmem(1));   // nothing known: sysmem tried
    r.queue->tuned(1, false, 100);
    CHECK(r.queue->preferGmem(1));    // sysmem known, GMEM not: GMEM tried
    r.queue->tuned(1, true, 110);
    uint32_t gmem = 0;
    for (int i = 0; i < 64; i++) gmem += r.queue->preferGmem(1);
    CHECK_EQ(gmem, 4u);               // sysmem the cheaper, by a little: GMEM on the sixteenth passes
    r.queue->tuned(2, true, 900);
    r.queue->tuned(2, false, 100);
    gmem = 0;
    for (int i = 0; i < 128; i++) gmem += r.queue->preferGmem(2);
    CHECK_EQ(gmem, 2u);               // by far: on the sixty-fourth
    r.queue->tuned(1, false, 5000);   // (sysmem grew dear: its average follows, GMEM taken)
    r.queue->tuned(1, false, 5000);
    gmem = 0;
    for (int i = 0; i < 64; i++) gmem += r.queue->preferGmem(1);
    CHECK_EQ(gmem, 63u);
    auto t = target(r);
    RenderPass a;
    a.color0 = t.get();
    for (int round = 0; round < 2; round++) {
        auto cb = r.queue->commandBuffer();
        cb->setGmemTuned(true);
        CHECK(cb->draw(flatProgram(), a, wholeDraw(), Bindings{}, Bindings{}));
        cb->commit();
        cb->waitUntilCompleted();
        CHECK(cb->status() == CommandBuffer::kCompleted);
        CHECK_EQ(cb->counts().gmemPasses, round == 0 ? 0u : 1u);
    }
    CHECK_EQ(r.queue->lastDraws(render::tuneKeyOf(a), 0), 1u);
    // (untuned, the default: GMEM whatever the queue knows -- what a test asking for GMEM gets)
    auto u = r.queue->commandBuffer();
    CHECK(u->draw(flatProgram(), a, wholeDraw(), Bindings{}, Bindings{}));
    u->commit();
    u->waitUntilCompleted();
    CHECK_EQ(u->counts().gmemPasses, 1u);
}

// (redfin ws-hm-ubwc) HM_GMEM=auto: with the tuner, a pass whose like had 5 draws or fewer last time stays in sysmem and
// is never tried in GMEM (turnip's fallback_use_bypass) -- the tuner alone tries GMEM on its second round, as above --
// while a pass of more draws is measured both ways as before; a plan of more tiles than the limit stays in sysmem; and a
// compressed target always does (gmemPlan refuses it)
TEST(gmem_auto_keeps_light_passes_and_compressed_targets_in_sysmem) {
    Rig r;
    auto t = target(r);
    RenderPass a;
    a.color0 = t.get();
    // (blended draws: a full-target opaque draw is a dead fill, dropped by the next one in sysmem -- HM_DEADFILL)
    Program over = texProgram();
    over.blend.enabled = true;
    over.blend.dstRgb = over.blend.dstAlpha = 5;   // OneMinusSourceAlpha: source-over
    auto tex = target(r, 4, 4, kTextureUsageRead);
    Sampler smp = nearestClamp();
    Bindings fsb;
    fsb.textures = {tex.get()};
    fsb.samplers = {&smp};
    auto rounds = [&](int draws, bool autoOn, uint32_t maxTiles, const RenderPass& pass) {
        uint32_t gmemPasses = 0;
        for (int round = 0; round < 3; round++) {
            auto cb = r.queue->commandBuffer();
            cb->setGmemTuned(true);
            cb->setGmemAuto(autoOn);
            cb->setGmemMaxTiles(maxTiles);
            for (int i = 0; i < draws; i++) CHECK(cb->draw(over, pass, wholeDraw(6), Bindings{}, fsb));
            cb->commit();
            cb->waitUntilCompleted();
            CHECK(cb->status() == CommandBuffer::kCompleted);
            gmemPasses += cb->counts().gmemPasses;
        }
        return gmemPasses;
    };
    CHECK_EQ(rounds(3, true, 8, a), 0u);   // light: sysmem every time under auto
    auto t2 = target(r, 64, 48);           // (another kind of pass: the queue's history is per target size and format)
    RenderPass b;
    b.color0 = t2.get();
    CHECK(rounds(3, false, 0, b) >= 1u);   // ...which the tuner alone tries in GMEM
    auto t3 = target(r, 64, 32);
    RenderPass c;
    c.color0 = t3.get();
    CHECK(rounds(8, true, 8, c) >= 1u);    // heavier: measured both ways under auto
    auto t4 = target(r, 1125, 2436, kTextureUsageRenderTarget | kTextureUsageRead, PixelFormat::kBGRA8Unorm);
    RenderPass full;
    full.color0 = t4.get();
    Draw fd = wholeDraw(6, 1125, 2436);
    uint32_t fullGmem = 0;
    for (int round = 0; round < 3; round++) {
        auto cb = r.queue->commandBuffer();
        cb->setGmemTuned(true);
        cb->setGmemAuto(true);
        cb->setGmemMaxTiles(8);
        for (int i = 0; i < 8; i++) CHECK(cb->draw(over, full, fd, Bindings{}, fsb));
        cb->commit();
        cb->waitUntilCompleted();
        fullGmem += cb->counts().gmemPasses;
    }
    CHECK_EQ(fullGmem, 0u);                // the full screen: 24 bins, past auto's 8
    auto u = ubwcTarget(r, 64, 64);
    if (u == nullptr) return;
    RenderPass d;
    d.color0 = u.get();
    CHECK_EQ(rounds(8, true, 8, d), 0u);   // compressed: sysmem
    CHECK_EQ(r.fake->stats().faults, 0u);
}

// (redfin ws-hm-ubwc) HM_BLEND_OPT: a blend of One and Zero with Add (colour and alpha) is a plain write, encoded with no
// BLEND bits so that the RB reads no destination; any other factor or operation keeps its blend; off, as Metal asked
TEST(blend_opt_encodes_a_replace_blend_as_a_plain_write) {
    using namespace a6xx;
    Rig r;
    auto t = target(r);
    RenderPass pass;
    pass.color0 = t.get();
    Program p = flatProgram();
    p.blend.enabled = true;   // One, Zero, Add: Metal's defaults
    auto blendBits = [&](const Program& q) {
        Encoded e(r, q, pass, wholeDraw());
        CHECK(e.ok);
        return std::make_pair(e.reg(regRbMrt(REG_A6XX_RB_MRT_CONTROL, 0)) & (A6XX_RB_MRT_CONTROL_BLEND | A6XX_RB_MRT_CONTROL_BLEND2),
                              e.reg(REG_A6XX_RB_BLEND_CNTL) & A6XX_RB_BLEND_CNTL_ENABLE_BLEND__MASK);
    };
    render::setBlendOpt(false);
    CHECK(blendBits(p).first != 0u && blendBits(p).second != 0u);
    render::setBlendOpt(true);
    const uint64_t before = render::blendsMadeWrites();
    CHECK_EQ(blendBits(p).first, 0u);
    CHECK_EQ(blendBits(p).second, 0u);
    CHECK(render::blendsMadeWrites() > before);
    Program over = p;
    over.blend.dstRgb = 5;   // OneMinusSourceAlpha: source-over reads the destination
    CHECK(blendBits(over).first != 0u);
    Program maxed = p;
    maxed.blend.rgbOp = 4;   // Max: reads it whatever the factors
    CHECK(blendBits(maxed).first != 0u);
    render::setBlendOpt(false);
}

// (redfin hm-int4) the host's encode cost of a draw, as hmbench W3 measures it on the phone (CPU only, the fake GPU):
// HM_BENCH_DRAWS=N records N passes of 40 draws with a texture and a buffer bound each and prints us a draw. Off (a
// return) without the variable, so the suite's time is not touched
TEST(host_encode_cost_of_a_draw_when_asked) {
    const char* e = getenv("HM_BENCH_DRAWS");
    if (e == nullptr) return;
    const int passes = atoi(e) > 0 ? atoi(e) : 50;
    Rig r;
    auto t = target(r, 1125, 2436);
    RenderPass a;
    a.color0 = t.get();
    render::Options o;
    o.gmem = false;
    const Program p = colorProgram();
    std::string why;
    auto vb = newBuffer(*r.gpu, 4096, &why);
    Bindings vs;
    vs.buffers.push_back(Binding{vb.get(), 0});
    NoDeadFill noDeadFill;
    double us = 0;
    uint64_t draws = 0;
    for (int k = 0; k < passes; k++) {
        auto cb = r.queue->commandBuffer();
        const auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < 40; i++) CHECK(cb->draw(p, a, wholeDraw(3 + 3 * (i % 2), 1125, 2436), vs, Bindings{}, o));
        const auto t1 = std::chrono::steady_clock::now();
        us += std::chrono::duration<double, std::micro>(t1 - t0).count();
        draws += 40;
        cb->commit();
        cb->waitUntilCompleted();
    }
    std::printf("       host encode: %.2f us a draw over %llu draws\n", us / double(draws), (unsigned long long)draws);
}

// (redfin hm-int4) the bin layout of the phone's full-screen passes on this chip (umi 05f7477's tile-planner fixes as a
// check): 1125x2436 (the display) and 1080x2340, from the origin and from an odd one, in one and two 4-byte attachments --
// no bin wider than tile_max_w (1024) or taller than tile_max_h, widths and heights on the tile alignment, the bins
// covering the area, each bin's attachments inside their share of GMEM. Printed for the record.
TEST(the_bin_layout_of_full_screen_passes_stays_inside_the_chips_limits) {
    const a6xx::ChipInfo& c = a6xx::chip();
    for (const auto& [W, H] : {std::pair<uint32_t, uint32_t>{1125, 2436}, {1080, 2340}, {1024, 1024}, {1056, 64}}) {
        for (uint32_t atts : {1u, 2u}) {
            for (uint32_t ox : {0u, 37u}) {
                render::GmemPlan p;
                uint32_t before = 0;
                for (uint32_t i = 0; i < atts; i++) {
                    p.bpp[i] = 4;
                    p.base[i] = uint32_t(uint64_t(a6xx::gmemCcuColorOffset(c)) * before / (4 * atts)) & ~0x3fffu;
                    before += 4;
                    p.room[i] = (uint32_t(uint64_t(a6xx::gmemCcuColorOffset(c)) * before / (4 * atts)) & ~0x3fffu) - p.base[i];
                }
                const uint32_t area[4] = {ox, ox / 2, W - 1, H - 1};
                CHECK(render::gmemTiles(&p, area));
                const uint32_t w = area[2] + 1 - p.x0, h = area[3] + 1 - p.y0;
                CHECK(p.binW != 0 && p.binW <= c.tileMaxW && p.binW % c.tileAlignW == 0);
                CHECK(p.binH != 0 && p.binH <= c.tileMaxH && p.binH % c.tileAlignH == 0);
                CHECK(p.x0 <= area[0] && p.x0 % c.tileAlignW == 0 && p.y0 % c.tileAlignH == 0);
                CHECK(uint64_t(p.cols) * p.binW >= w && uint64_t(p.rows) * p.binH >= h);
                for (uint32_t i = 0; i < atts; i++) CHECK(uint64_t(p.binW) * p.binH * p.bpp[i] <= p.room[i]);
                if (ox == 0) {
                    std::printf("       %s %ux%u, %u attachment(s): %u x %u bins of %ux%u (%u tiles)\n", c.name, W, H, atts, p.cols, p.rows, p.binW,
                                p.binH, p.tiles());
                }
            }
        }
    }
}

// (redfin hm-int4) the A620 row against Mesa 25.0.7's freedreno_devices.py GPUId(620) (a6xx_gen1, a6xx_base): tiles,
// VSC pipes, GMEM's CCU share, and the magic registers -- none of the A618's (tile_align_h 32, other ECO values)
TEST(the_a620_row_is_mesas_fd620) {
    const a6xx::ChipInfo& c = a6xx::kChipA620;
    CHECK(c.tileAlignW == 32 && c.tileAlignH == 16 && c.tileMaxW == 1024 && c.tileMaxH == 1008 && c.numVscPipes == 32);
    CHECK(c.gmemAlignW == 16 && c.gmemAlignH == 4 && c.gmemBytes == 512 * 1024 && c.gmemCcuColorCacheFraction == 4 && c.numCcu == 1);
    CHECK(c.fibersPerSp == 128 * 16 && c.waveGranularity == 2 && c.csSharedMemSize == 32 * 1024 && c.gen == 1);
    const a6xx::ChipMagic& m = c.magic;
    CHECK(m.pcPowerCntl == 0 && m.tpl1DbgEcoCntl == 0x01008000 && m.grasDbgEcoCntl == 0 && m.spChickenBits == 0x400);
    CHECK(m.ucheClientPf == 4 && m.pcModeCntl == 0x1f && m.spDbgEcoCntl == 0x01000000 && m.rbDbgEcoCntl == 0x04100000);
    CHECK(m.rbDbgEcoCntlBlit == 0x04100000 && m.hlsqDbgEcoCntl == 0 && m.rbUnknown8E01 == 0 && m.vpcDbgEcoCntl == 0x02000000);
    CHECK(m.ucheUnknown0E12 == 1);
}

// (redfin hm-int4) HM_DEADFILL: a draw the next draw of the same geometry overwrites opaquely is taken back -- the stream
// of [fill, fill] is the stream of [fill] word for word and one draw is counted dropped; not with HM_DEADFILL=0, not when
// the later draw blends, covers other pixels (another vertex count), or something came between them (a draw of another
// geometry); and a third identical fill takes back the second (each time only the last)
TEST(a_fill_overwritten_by_the_next_of_the_same_geometry_is_taken_back) {
    Rig r;
    auto t = target(r);
    RenderPass a;
    a.color0 = t.get();
    render::Options o;
    o.gmem = false;
    const Program fill = flatProgram();
    Program blended = flatProgram();
    blended.blend.enabled = true;
    blended.blend.srcRgb = blended.blend.srcAlpha = 1, blended.blend.dstRgb = blended.blend.dstAlpha = 1;
    auto run = [&](std::initializer_list<std::pair<const Program*, uint32_t>> draws, uint32_t* dropped, uint32_t* drawn) {
        auto cb = r.queue->commandBuffer();
        for (const auto& [p, n] : draws) CHECK(cb->draw(*p, a, wholeDraw(n), Bindings{}, Bindings{}, o));
        const size_t words = cb->streamWords();
        *dropped = cb->counts().fillsDropped;
        *drawn = cb->counts().draws;
        cb->commit();
        cb->waitUntilCompleted();
        CHECK(cb->status() == CommandBuffer::kCompleted);
        CHECK_EQ(r.fake->stats().faults, 0u);
        return words;
    };
    uint32_t dropped = 0, drawn = 0;
    const size_t one = run({{&fill, 3}}, &dropped, &drawn);
    CHECK(dropped == 0 && drawn == 1);
    const uint64_t before = fillsDropped();
    CHECK_EQ(run({{&fill, 3}, {&fill, 3}}, &dropped, &drawn), one);
    CHECK(dropped == 1 && drawn == 1);
    CHECK_EQ(fillsDropped(), before + 1);
    CHECK_EQ(run({{&fill, 3}, {&fill, 3}, {&fill, 3}}, &dropped, &drawn), one);
    CHECK(dropped == 2 && drawn == 1);
    setenv("HM_DEADFILL", "0", 1);
    render::reloadDrawEnvForTesting();
    CHECK(run({{&fill, 3}, {&fill, 3}}, &dropped, &drawn) > one);
    CHECK(dropped == 0 && drawn == 2);
    unsetenv("HM_DEADFILL");
    render::reloadDrawEnvForTesting();
    run({{&fill, 3}, {&blended, 3}}, &dropped, &drawn);
    CHECK(dropped == 0 && drawn == 2);
    run({{&fill, 3}, {&fill, 6}}, &dropped, &drawn);
    CHECK(dropped == 0 && drawn == 2);
    run({{&fill, 3}, {&fill, 6}, {&fill, 3}}, &dropped, &drawn);
    CHECK(dropped == 0 && drawn == 3);
    // (a blended draw is not taken back by a later blended one either: it does not overwrite)
    run({{&blended, 3}, {&blended, 3}}, &dropped, &drawn);
    CHECK(dropped == 0 && drawn == 2);
}

// GMEM for a pass of enough draws, decided at its end: the pass is recorded both ways and the words of one go to the
// stream -- 1 draw and 3 draws under a minimum of 2, and 2 fetching draws (whose sysmem side has a table of its own: the
// fetch reads memory there); and a pass in which a draw a tile cannot replay comes (a visibility count) goes on in
// sysmem whole, its draws not split off into a pass of their own
TEST(gmem_for_a_pass_of_enough_draws_decided_at_its_end) {
    Rig r;
    auto t = target(r);
    RenderPass a;
    a.color0 = t.get();
    const Program fb{kernels::tri_flat_vs_air, kernels::tri_fb_fs_air, Linkage{}, "tri_fb"};
    for (const auto& [draws, fetch, want, weighted] :
         {std::tuple<int, bool, uint32_t, bool>{1, false, 0, true}, {3, false, 1, true}, {1, false, 0, true}, {2, true, 1, true}, {1, true, 1, true},
          {1, true, 0, false}}) {
        auto cb = r.queue->commandBuffer();
        cb->setGmemMinDraws(2);
        cb->setGmemOff(CommandBuffer::kGmemAlwaysDual | (weighted ? 0u : CommandBuffer::kGmemFetchWeight));
        for (int i = 0; i < draws; i++) CHECK(cb->draw(fetch ? fb : flatProgram(), a, wholeDraw(6), Bindings{}, Bindings{}));
        cb->commit();
        cb->waitUntilCompleted();
        CHECK(cb->status() == CommandBuffer::kCompleted);
        CHECK_EQ(r.fake->stats().faults, 0u);
        CHECK_EQ(cb->counts().gmemPasses, want);
        CHECK_EQ(cb->counts().passes, 1u);
    }
    std::string why;
    auto vis = newBuffer(*r.gpu, 64, &why);
    auto cb = r.queue->commandBuffer();
    cb->setGmemMinDraws(2);
    cb->setGmemOff(CommandBuffer::kGmemAlwaysDual);
    CHECK(cb->draw(flatProgram(), a, wholeDraw(), Bindings{}, Bindings{}));
    Draw d = wholeDraw();
    d.visibilityMode = 1;
    d.visibility = vis.get();
    CHECK(cb->draw(flatProgram(), a, d, Bindings{}, Bindings{}));
    CHECK(cb->draw(flatProgram(), a, wholeDraw(), Bindings{}, Bindings{}));
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kCompleted);
    CHECK_EQ(r.fake->stats().faults, 0u);
    CHECK(cb->counts().gmemPasses == 0 && cb->counts().passes == 1);
}

// A pass whose like has had few draws lately (under half the bar) is recorded for sysmem only: a pass of 10 draws after
// one of 1 stays in sysmem though 10 clears a bar of 8, saying why; the next like it, after 10, is GMEM again, and so is
// one after a light one that followed a heavy one (the peak, not the last time, decides)
TEST(a_pass_whose_like_was_light_is_recorded_for_sysmem_alone) {
    NoDeadFill noDeadFill;   // (redfin hm-int4: its identical draws are counted as recorded, none taken back)
    Rig r;
    auto t = target(r);
    RenderPass a;
    a.color0 = t.get();
    for (const auto& [draws, want, light] : {std::tuple<int, uint32_t, bool>{1, 0, false}, {10, 0, true}, {10, 1, false}, {1, 0, false}, {10, 1, false}}) {
        auto cb = r.queue->commandBuffer();
        cb->setGmemMinDraws(8);
        cb->setGmemOff(CommandBuffer::kGmemAlwaysDual);
        for (int i = 0; i < draws; i++) CHECK(cb->draw(flatProgram(), a, wholeDraw(6), Bindings{}, Bindings{}));
        CHECK_EQ(cb->gmemRefusal().find("at most lately") != std::string::npos, light);
        cb->commit();
        cb->waitUntilCompleted();
        CHECK(cb->status() == CommandBuffer::kCompleted);
        CHECK_EQ(cb->counts().gmemPasses, want);
    }
    CHECK_EQ(r.fake->stats().faults, 0u);
}

// (redfin ws-hm-perf) A pass whose like had the same draws the last 4 times is decided by that as it opens and recorded
// one way: 5 draws under a bar of 8 (above half of it, so recorded both ways at first) sysmem alone from the 5th time on,
// saying why; 10 draws GMEM alone, the picture the same. HM_DUAL=upstream: both ways every time.
TEST(a_pass_whose_like_was_steady_is_recorded_one_way) {
    NoDeadFill noDeadFill;   // (redfin hm-int4: its identical draws are counted as recorded, none taken back)
    if (getenv("HM_DUAL") != nullptr) return;
    for (const auto& [draws, want] : {std::pair<int, uint32_t>{5, 0}, {10, 1}}) {
        Rig r;
        auto t = target(r);
        RenderPass a;
        a.color0 = t.get();
        for (int round = 0; round < 6; round++) {
            auto cb = r.queue->commandBuffer();
            cb->setGmemMinDraws(8);
            cb->setGmemOff(CommandBuffer::kGmemAlwaysDual);
            for (int i = 0; i < draws; i++) CHECK(cb->draw(flatProgram(), a, wholeDraw(6), Bindings{}, Bindings{}));
            CHECK_EQ(cb->gmemRefusal().find("the last 4 times") != std::string::npos, round >= 4 && want == 0);
            cb->commit();
            cb->waitUntilCompleted();
            CHECK(cb->status() == CommandBuffer::kCompleted);
            CHECK_EQ(cb->counts().gmemPasses, want);
        }
        CHECK_EQ(r.fake->stats().faults, 0u);
    }
}

// A DontCare attachment is not loaded when the granules past its edge stay in its rows: 100 x 36 (the right edge in the
// rows' padding, 36 rows a multiple of 4) -- stored, not loaded; 100 x 37 (a granule row past the last) -- loaded too
TEST(a_dontcare_attachment_is_loaded_only_when_the_granules_pass_its_last_row) {
    for (const auto& [h, loads] : {std::pair<uint32_t, uint32_t>{36, 0}, {37, 1}}) {
        Rig r;
        auto t = target(r, 100, h, kTextureUsageRenderTarget | kTextureUsageRead, PixelFormat::kBGRA8Unorm);
        RenderPass a;
        a.color0 = t.get();
        a.load = LoadAction::kDontCare;
        auto cb = r.queue->commandBuffer();
        CHECK(cb->draw(flatProgram(), a, wholeDraw(3, 100, h), Bindings{}, Bindings{}));
        cb->commit();
        cb->waitUntilCompleted();
        CHECK(cb->status() == CommandBuffer::kCompleted);
        const auto s = r.fake->stats();
        CHECK(s.tiles == 1 && s.tileLoads == loads && s.tileStores == 1);
    }
}

// A Clear in a GMEM pass is done in each tile by the event blit (RB_BLIT_CLEAR_COLOR, packed RGBA as the base format)
// rather than by the 2D engine into memory and loaded back. What the tiles store must be what the fill writes: the
// same bytes for BGRA8 (whose swap the store puts back), sRGB RGBA8 and RGBA16Float. A format gmemClearWords does not
// pack (R32Float) is filled as before and loaded.
TEST(a_clear_in_gmem_comes_out_as_the_fill_does) {
    for (const PixelFormat f : {PixelFormat::kBGRA8Unorm, PixelFormat::kRGBA8UnormSrgb, PixelFormat::kRGBA16Float, PixelFormat::kR32Float}) {
        std::vector<uint8_t> got[2];
        uint32_t clears = 0, fills = 0;
        for (int gm = 0; gm < 2; gm++) {
            Rig r;
            auto t = target(r, 100, 37, kTextureUsageRenderTarget | kTextureUsageRead, f);
            fillCoords(*t);
            RenderPass a;
            a.color0 = t.get();
            a.load = LoadAction::kClear;
            const double c[4] = {0.25, 0.5, 0.75, 0.6};
            for (int k = 0; k < 4; k++) a.clearColor[k] = c[k];
            render::Options o;
            o.gmem = gm != 0;
            // (a draw over a corner: the Clear covers the whole target all the same)
            Draw d = wholeDraw(3, 100, 37);
            d.viewport = Viewport{40, 10, 30, 12, 0, 1};
            auto cb = drawOnce(r, flatProgram(), a, d, o);
            CHECK(cb->status() == CommandBuffer::kCompleted);
            CHECK_EQ(r.fake->stats().faults, 0u);
            const uint8_t* p = static_cast<const uint8_t*>(t->contents());
            for (uint32_t y = 0; y < 37; y++) got[gm].insert(got[gm].end(), p + y * t->bytesPerRow(), p + y * t->bytesPerRow() + 100 * t->info().bytesPerPixel);
            if (gm) clears = r.fake->stats().tileClears, fills = r.fake->stats().fills;
        }
        CHECK(got[0] == got[1]);
        const bool packed = f != PixelFormat::kR32Float;
        CHECK_EQ(clears, packed ? 1u : 0u);
        CHECK_EQ(fills, packed ? 0u : 1u);
    }
}

// A binned GMEM pass: the binning pass runs every draw once (in BINNING_PASS), then each tile is given its streams
// (CP_SET_BIN_DATA5) and draws USE_VISIBILITY; the target comes back as it was through the tiles' loads and stores
TEST(a_binned_gmem_pass_bins_its_draws_then_tells_each_tile_its_streams) {
    Rig r;
    auto t = target(r, 1125, 300, kTextureUsageRenderTarget | kTextureUsageRead, PixelFormat::kBGRA8Unorm);
    fillCoords(*t);
    RenderPass a;
    a.color0 = t.get();
    render::GmemPlan p;
    CHECK(render::gmemPlan(a, &p, nullptr));
    render::Options o;
    o.gmemBinning = true;
    auto cb = r.queue->commandBuffer();
    for (int i = 0; i < 3; i++) CHECK(cb->draw(flatProgram(), a, wholeDraw(3, 1125, 300), Bindings{}, Bindings{}, o));
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kCompleted);
    const auto s = r.fake->stats();
    CHECK_EQ(s.faults, 0u);
    if (s.faults) std::printf("       %s\n", s.lastFault.c_str());
    CHECK(s.binningPasses == 1 && s.binnedDraws == 3 && s.binData == p.tiles() && s.tiles == p.tiles());
    CHECK_EQ(s.lastDraw.visCull, 1u);   // USE_VISIBILITY
    CHECK_EQ(coordsWrong(*t), 0u);
    CHECK_EQ(cb->counts().binnedPasses, 1u);
    // the twin: the tiles without RM6_BIN_END_OF_DRAWS, which on the phone hang at the third (the fake faults there)
    CHECK(p.tiles() >= 3);
    {
        render::Options twin = o;
        twin.gmemBinningStage = 9;
        auto c2 = r.queue->commandBuffer();
        for (int i = 0; i < 3; i++) CHECK(c2->draw(flatProgram(), a, wholeDraw(3, 1125, 300), Bindings{}, Bindings{}, twin));
        c2->commit();
        c2->waitUntilCompleted();
        CHECK(r.fake->stats().faults > s.faults);
    }
}

// (GPU-01) HM_GMEM_BINNING on CoreAnimation's screen: a whole 1125x2436 BGRA8 pass (dozens of tiles of the A620's
// 512 KB) is binned once and every tile draws through its streams; the target comes back exact
TEST(gpu01_a_full_screen_pass_is_binned_over_all_its_tiles) {
    Rig r;
    auto t = target(r, 1125, 2436, kTextureUsageRenderTarget | kTextureUsageRead, PixelFormat::kBGRA8Unorm);
    fillCoords(*t);
    RenderPass a;
    a.color0 = t.get();
    render::GmemPlan p;
    CHECK(render::gmemPlan(a, &p, nullptr));
    CHECK(p.tiles() > 16);
    render::Options o;
    o.gmemBinning = true;
    auto cb = r.queue->commandBuffer();
    for (int i = 0; i < 20; i++) CHECK(cb->draw(flatProgram(), a, wholeDraw(3, 1125, 2436), Bindings{}, Bindings{}, o));
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kCompleted);
    const auto s = r.fake->stats();
    CHECK_EQ(s.faults, 0u);
    if (s.faults) std::printf("       %s\n", s.lastFault.c_str());
    CHECK(s.binningPasses == 1 && s.binnedDraws == 20 && s.binData == p.tiles() && s.tiles == p.tiles());
    CHECK_EQ(cb->counts().binnedPasses, 1u);
    CHECK(r.queue->binningOk());
    CHECK_EQ(coordsWrong(*t), 0u);
}

// A pass whose streams overran their pitch turns the binning off for the queue: the command processor's compare marks
// the word (render::kVscOverflowAt), the queue reads it when the buffer completes, and the next pass draws every draw
TEST(a_visibility_stream_overflow_turns_the_binning_off) {
    Rig r;
    auto t = target(r, 1125, 300, kTextureUsageRenderTarget | kTextureUsageRead, PixelFormat::kBGRA8Unorm);
    fillCoords(*t);
    RenderPass a;
    a.color0 = t.get();
    render::Options o;
    o.gmemBinning = true;
    auto pass = [&]() {
        auto cb = r.queue->commandBuffer();
        for (int i = 0; i < 3; i++) CHECK(cb->draw(flatProgram(), a, wholeDraw(3, 1125, 300), Bindings{}, Bindings{}, o));
        cb->commit();
        cb->waitUntilCompleted();
        CHECK(cb->status() == CommandBuffer::kCompleted);
        return cb->counts().binnedPasses;
    };
    CHECK_EQ(pass(), 1u);
    CHECK(r.queue->binningOk());   // (no stream near its limit: the compare wrote nothing)
    std::string why;
    auto v = r.queue->vscBuffer(&why);
    CHECK(v != nullptr);
    if (v == nullptr) return;
    // the word as the compare writes it: the fake's VSC leaves its size registers at 0, so the overrun is put there by hand
    *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(v->contents()) + 32ull * render::kVscDrawPitch + render::kVscOverflowAt) = 2;
    CHECK_EQ(pass(), 1u);   // (binned still: the word is read once this one completes)
    CHECK(!r.queue->binningOk());
    CHECK_EQ(pass(), 0u);
    CHECK_EQ(coordsWrong(*t), 0u);
    CHECK_EQ(r.fake->stats().faults, 0u);
}

// (redfin hmv3) HM_GMEM=N,T: a pass whose whole-window plan has more tiles than the limit is drawn in sysmem and says
// why; under a limit it keeps, GMEM as before. And each profiled pass carries colour attachment 0's load and store actions.
TEST(a_pass_of_more_tiles_than_the_limit_is_drawn_in_sysmem) {
    Rig r;
    auto t = target(r, 1024, 1024);
    RenderPass a;
    a.color0 = t.get();
    a.load = LoadAction::kDontCare;
    auto run = [&](uint32_t limit, uint32_t* tiles) {
        auto cb = r.queue->commandBuffer();
        cb->setProfile(true);
        cb->setGmemMaxTiles(limit);
        CHECK(cb->draw(flatProgram(), a, wholeDraw(6), Bindings{}, Bindings{}));
        cb->commit();
        cb->waitUntilCompleted();
        CHECK(cb->status() == CommandBuffer::kCompleted);
        const auto p = cb->passTimes();
        CHECK_EQ(p.size(), 1u);
        if (p.size() != 1) return std::string("no pass");
        *tiles = p[0].tiles;
        CHECK_EQ(uint32_t(p[0].loadAction), uint32_t(LoadAction::kDontCare));
        CHECK_EQ(uint32_t(p[0].storeAction), uint32_t(StoreAction::kStore));
        return std::string(cb->passSysmemWhy(0));
    };
    uint32_t tiles = 0;
    CHECK(run(0, &tiles).empty());
    CHECK(tiles >= 1);
    // (the limit is on the whole window's plan, judged as the pass opens: 1024 x 1024 RGBA8 is 4 MiB, more than any
    // chip's GMEM holds in one tile, however few of the tiles the draws then reach)
    const std::string why = run(1, &tiles);
    CHECK_EQ(tiles, 0u);
    CHECK(why.find("more than HM_GMEM's limit of 1") != std::string::npos);
    CHECK(run(100000, &tiles).empty());
    CHECK(tiles >= 1);
    CHECK_EQ(r.fake->stats().faults, 0u);
}

// Why each profiled pass stayed in sysmem, pass by pass (CommandBuffer::passSysmemWhy): a pass with depth says so while
// the GMEM pass beside it says nothing; a pass of 1 draw under a bar of 2 names the bar; GMEM off names the boot-arg
TEST(each_profiled_pass_says_why_it_was_drawn_in_sysmem) {
    Rig r;
    auto t = target(r);
    RenderPass a;
    a.color0 = t.get();
    {
        auto cb = r.queue->commandBuffer();
        cb->setProfile(true);
        cb->setGmemMinDraws(2);
        CHECK(cb->draw(flatProgram(), a, wholeDraw(6), Bindings{}, Bindings{}));
        cb->commit();
        cb->waitUntilCompleted();
        CHECK(cb->status() == CommandBuffer::kCompleted);
        CHECK_EQ(cb->counts().gmemPasses, 0u);
        CHECK(std::string(cb->passSysmemWhy(0)).find("fewer than metal_gmem_draws=2") != std::string::npos);
        CHECK(cb->passSysmemWhy(1)[0] == 0);   // (past the passes)
    }
    {
        auto cb = r.queue->commandBuffer();
        cb->setProfile(true);
        CHECK(cb->draw(flatProgram(), a, wholeDraw(6), Bindings{}, Bindings{}));
        cb->commit();
        cb->waitUntilCompleted();
        CHECK_EQ(cb->counts().gmemPasses, 1u);
        CHECK(cb->passSysmemWhy(0)[0] == 0);
    }
    {
        auto cb = r.queue->commandBuffer();
        cb->setProfile(true);
        cb->setGmem(false);
        CHECK(cb->draw(flatProgram(), a, wholeDraw(6), Bindings{}, Bindings{}));
        cb->commit();
        cb->waitUntilCompleted();
        CHECK_EQ(cb->counts().gmemPasses, 0u);
        CHECK(std::string(cb->passSysmemWhy(0)).find("GMEM off") != std::string::npos);
    }
    CHECK_EQ(r.fake->stats().faults, 0u);
}

// (redfin hmv8) HM_XR_SYNC: an extended-range IOSurface (WebKit's 'w30r' tiles) is decoded on the processor at encode
// time; before the first such decode of a buffer the ring is drained (an empty submission's fence waited for), so that
// another process's GPU writes submitted before it have landed. Once per buffer, not per draw; none for a buffer without one.
TEST(an_extended_range_surface_is_decoded_after_a_ring_barrier_once_a_buffer) {
    CommandBuffer::setXrGpuForTesting(0);   // (redfin hmv11) the processor's decode, HM_XR_GPU=0
    struct Back { ~Back() { CommandBuffer::setXrGpuForTesting(-1); } } back;
    Rig r;
    r.fake->addSurface(31, 64, 16, 256, 0x77333072u);   // 'w30r'
    TextureDesc d;
    d.format = PixelFormat::kBGR10_XR;
    d.width = 64;
    d.height = 16;
    d.usage = kTextureUsageRead;
    std::string why;
    auto x = Texture::wrapSurface(*r.gpu, 31, d, &why);
    if (x == nullptr) { std::printf("       %s\n", why.c_str()); return; }
    auto t = target(r, 64, 16);
    Sampler smp = nearestClamp();
    RenderPass pass;
    pass.color0 = t.get();
    Bindings fsb;
    fsb.textures = {x.get()};
    fsb.samplers = {&smp};
    uint64_t s0[10], s1[10];
    CommandBuffer::xrStats(s0);
    const uint32_t submits0 = r.fake->stats().submits;
    auto cb = r.queue->commandBuffer();
    for (int i = 0; i < 3; i++) CHECK(cb->draw(texProgram(), pass, wholeDraw(6), Bindings{}, fsb));
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kCompleted);
    CommandBuffer::xrStats(s1);
    CHECK_EQ(s1[2] - s0[2], 1u);   // one barrier
    CHECK_EQ(s1[4] - s0[4], 0u);   // passed in time
    CHECK_EQ(s1[1] - s0[1], 1u);   // one decode of the surface (the copy kept for the buffer's other draws)
    CHECK_EQ(r.fake->stats().submits - submits0, 2u);   // the barrier's and the buffer's
    auto cb2 = r.queue->commandBuffer();   // nothing extended-range: no barrier
    CHECK(cb2->draw(flatProgram(), pass, wholeDraw(6), Bindings{}, Bindings{}));
    cb2->commit();
    cb2->waitUntilCompleted();
    uint64_t s2[10];
    CommandBuffer::xrStats(s2);
    CHECK_EQ(s2[2], s1[2]);
    CHECK_EQ(r.fake->stats().faults, 0u);
}

// (redfin hmv10) HM_XR_LATE (default): a surface's decoded copy is filled at the commit, after the ring barrier, not at
// the draw: rows another process's GPU writes between CoreAnimation's draw and its commit are what is drawn. And
// HM_XR_CHECK compares the rows at completion with those decoded (unchanged here: nothing counted as stale).
TEST(an_extended_range_surface_is_decoded_at_the_commit) {
    CommandBuffer::setXrGpuForTesting(0);   // (redfin hmv11) the processor's decode, HM_XR_GPU=0
    setenv("HM_XR_CHECK", "1", 1);
    struct Back { ~Back() { unsetenv("HM_XR_CHECK"); CommandBuffer::setXrGpuForTesting(-1); } } back;
    Rig r;
    r.fake->addSurface(32, 64, 16, 256, 0x77333072u);   // 'w30r'
    TextureDesc d;
    d.format = PixelFormat::kBGR10_XR;
    d.width = 64;
    d.height = 16;
    d.usage = kTextureUsageRead;
    std::string why;
    auto x = Texture::wrapSurface(*r.gpu, 32, d, &why);
    if (x == nullptr) { std::printf("       %s\n", why.c_str()); return; }
    auto* rows = static_cast<uint8_t*>(x->contents());
    CHECK(rows != nullptr);
    if (rows == nullptr) return;
    auto fill = [&](uint32_t code) {
        const uint32_t w = code | code << 10 | code << 20;
        for (uint32_t y = 0; y < 16; y++)
            for (uint32_t i = 0; i < 64; i++) memcpy(rows + 256 * y + 4 * i, &w, 4);
    };
    fill(384);   // 0.0: black
    auto t = target(r, 64, 16);
    Sampler smp = nearestClamp();
    RenderPass pass;
    pass.color0 = t.get();
    Bindings fsb;
    fsb.textures = {x.get()};
    fsb.samplers = {&smp};
    uint64_t s0[10], s1[10];
    CommandBuffer::xrStats(s0);
    auto cb = r.queue->commandBuffer();
    CHECK(cb->draw(texProgram(), pass, wholeDraw(6), Bindings{}, fsb));
    CHECK(cb->draw(texProgram(), pass, wholeDraw(6), Bindings{}, fsb));
    fill(894);   // 1.0, written after the draws (WebKit's GPU, before CoreAnimation's commit)
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kCompleted);
    CommandBuffer::xrStats(s1);
    CHECK_EQ(s1[5] - s0[5], 1u);   // one deferred decode (the second draw takes the same copy)
    CHECK_EQ(s1[1] - s0[1], 1u);
    CHECK_EQ(s1[2] - s0[2], 1u);   // one barrier, at the commit
    CHECK_EQ(s1[6] - s0[6], 1u);   // checked at completion...
    CHECK_EQ(s1[7] - s0[7], 0u);   // ...and unchanged
    cb.reset();
    // the copy the buffer drew (slot 0: the fake runs no shader, so the copy is read, not the target), taken back
    // without a decode once its buffer let go of it: the next copy is slot 1's, the one after slot 0's again
    CHECK(x->xrDecode(*r.gpu, &why, false) != nullptr);
    auto copy = x->xrDecode(*r.gpu, &why, false);
    CHECK(copy != nullptr && copy->contents() != nullptr);
    if (copy != nullptr && copy->contents() != nullptr) {
        uint16_t texel[4];
        memcpy(texel, copy->contents(), 8);
        CHECK_EQ(texel[0], 0x3c00u);   // 1.0: the rows as they were at the commit
        CHECK_EQ(texel[1], 0x3c00u);
        CHECK_EQ(texel[2], 0x3c00u);
    }
    CHECK_EQ(r.fake->stats().faults, 0u);
}

// (redfin hmv11) HM_XR_GPU (default): the deferred decode goes to the GPU in a buffer of its own, sent just before the
// one that draws: no ring barrier, nothing decoded on the processor. Without a compiler (a host build without Mesa) the
// surface falls back to the processor's decode after the barrier, counted.
TEST(an_extended_range_surface_is_decoded_on_the_gpu_before_the_buffer) {
    CommandBuffer::setXrGpuForTesting(1);
    struct Back { ~Back() { CommandBuffer::setXrGpuForTesting(-1); } } back;
    Rig r;
    r.fake->addSurface(33, 64, 16, 256, 0x77333072u);   // 'w30r'
    TextureDesc d;
    d.format = PixelFormat::kBGR10_XR;
    d.width = 64;
    d.height = 16;
    d.usage = kTextureUsageRead;
    std::string why;
    auto x = Texture::wrapSurface(*r.gpu, 33, d, &why);
    if (x == nullptr) { std::printf("       %s\n", why.c_str()); return; }
    auto t = target(r, 64, 16);
    Sampler smp = nearestClamp();
    RenderPass pass;
    pass.color0 = t.get();
    Bindings fsb;
    fsb.textures = {x.get()};
    fsb.samplers = {&smp};
    uint64_t s0[10], s1[10], g0[6], g1[6];
    CommandBuffer::xrStats(s0);
    CommandBuffer::xrGpuStats(g0);
    const uint32_t submits0 = r.fake->stats().submits;
    auto cb = r.queue->commandBuffer();
    CHECK(cb->draw(texProgram(), pass, wholeDraw(6), Bindings{}, fsb));
    CHECK(cb->draw(texProgram(), pass, wholeDraw(6), Bindings{}, fsb));
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kCompleted);
    CommandBuffer::xrStats(s1);
    CommandBuffer::xrGpuStats(g1);
    CHECK_EQ(s1[5] - s0[5], 1u);   // one deferred decode either way
    if (hasCompiler()) {
        CHECK_EQ(g1[0] - g0[0], 1u);   // on the GPU
        CHECK_EQ(g1[1] - g0[1], 1u);   // in one buffer of its own
        CHECK_EQ(g1[2] - g0[2], 0u);
        CHECK_EQ(s1[2] - s0[2], 0u);   // no ring barrier
        CHECK_EQ(s1[1] - s0[1], 0u);   // no processor decode
        CHECK_EQ(r.fake->stats().submits - submits0, 1u);   // (GPU-37) HM_CHAIN_PRE: decode chained into parent CB's single submit
    } else {
        CHECK_EQ(g1[0] - g0[0], 0u);
        CHECK_EQ(g1[2] - g0[2], 1u);   // fell back
        CHECK_EQ(s1[1] - s0[1], 1u);   // to the processor
    }
    CHECK_EQ(r.fake->stats().faults, 0u);
}

// (redfin hmv11) the GPU decode's tables are the processor's: code 384 is 0.0, 894 1.0, alpha clamped
TEST(the_gpu_decode_tables_match_the_processor_decode) {
    const std::vector<uint32_t>& t = Texture::xrGpuTable();
    CHECK_EQ(t.size(), 3328u);
    CHECK_EQ(t[384], 0u);
    CHECK_EQ(t[894], 0x3c00u);
    CHECK_EQ(t[1024 + 384], 0u);
    CHECK_EQ(t[1024 + 894], 0x3c00u);
    CHECK_EQ(t[2048 + 0], 0u);
    CHECK_EQ(t[2048 + 1023], 0x3c00u);
    CHECK_EQ(t[3072 + 0], 0u);
    CHECK_EQ(t[3072 + 255], 0x3c00u);
}

// (redfin hmv10) HM_XR_WB_SYNC (default): the write-back is done when the buffer's completion is: the rows hold the XR
// codes by the time waitUntilCompleted returns (and the buffer's completed handlers run), with no worker to wait for
TEST(an_extended_range_targets_write_back_is_done_at_completion) {
    Rig r;
    auto t = target(r, 64, 32, kTextureUsageRenderTarget | kTextureUsageRead, PixelFormat::kBGR10_XR);
    if (t == nullptr) return;
    seed(*t);
    uint64_t s0[10], s1[10];
    CommandBuffer::xrStats(s0);
    auto cb = clearOnce(r, clearPass(t.get(), 0.25, 0.5, 1.0, 1.0));
    CHECK(cb->status() == CommandBuffer::kCompleted);
    CHECK(t->xrLive() == nullptr);
    const uint32_t word = 894u | 639u << 10 | 512u << 20;
    uint8_t want[4];
    memcpy(want, &word, 4);
    CHECK(allPixels(*t, want, 4));
    CommandBuffer::xrStats(s1);
    CHECK_EQ(s1[8] - s0[8], 1u);
}

// (ws-hm-alib) a 'b3a8' surface (CoreAnimation's deep snapshot: an XR10 colour plane and an A8 plane, Metal's
// RGB10A8_2P_XR10) is served as BGR10_XR over its colour plane: drawn into through the companion and written back as XR
// codes, then sampled (decoded). An XR format over a two-plane surface of another FourCC is still refused.
TEST(a_b3a8_two_plane_surface_is_drawn_and_read_as_bgr10_xr) {
    CommandBuffer::setXrGpuForTesting(0);
    struct Back { ~Back() { CommandBuffer::setXrGpuForTesting(-1); } } back;
    Rig r;
    r.fake->addSurface(41, 64, 16, 256, 0x62336138u, 0, 2);   // 'b3a8', two planes
    TextureDesc d;
    d.format = PixelFormat::kBGR10_XR;
    d.width = 64;
    d.height = 16;
    d.usage = kTextureUsageRead | kTextureUsageRenderTarget;
    std::string why;
    auto x = Texture::wrapSurface(*r.gpu, 41, d, &why);
    CHECK(x != nullptr);
    if (x == nullptr) { std::printf("       %s\n", why.c_str()); return; }
    auto cb = clearOnce(r, clearPass(x.get(), 0.25, 0.5, 1.0, 1.0));
    CHECK(cb->status() == CommandBuffer::kCompleted);
    const uint32_t word = 894u | 639u << 10 | 512u << 20;
    uint8_t want[4];
    memcpy(want, &word, 4);
    CHECK(allPixels(*x, want, 4));
    auto t = target(r, 64, 16);
    Sampler smp = nearestClamp();
    RenderPass pass;
    pass.color0 = t.get();
    Bindings fsb;
    fsb.textures = {x.get()};
    fsb.samplers = {&smp};
    uint64_t s0[10], s1[10];
    CommandBuffer::xrStats(s0);
    auto cb2 = r.queue->commandBuffer();
    CHECK(cb2->draw(texProgram(), pass, wholeDraw(6), Bindings{}, fsb));
    cb2->commit();
    cb2->waitUntilCompleted();
    CHECK(cb2->status() == CommandBuffer::kCompleted);
    CommandBuffer::xrStats(s1);
    CHECK_EQ(s1[1] - s0[1], 1u);   // the colour plane decoded once for the draw
    r.fake->addSurface(42, 64, 16, 256, 0x34323066u, 0, 2);   // '420f': two planes, not 'b3a8'
    CHECK(Texture::wrapSurface(*r.gpu, 42, d, &why) == nullptr);
    CHECK_EQ(r.fake->stats().faults, 0u);
}

// Two-plane 'b3a8' as native RGB10A8_2P_XR10 (550/551): clear writes plane 0 XR10 codes and plane 1 A8 alpha, and decode
// reads plane 1 back into RGBA16Float alpha bit-for-bit across all 256 alpha bytes
TEST(a_b3a8_two_plane_surface_preserves_alpha_as_rgb10a8_2p_xr10) {
    CommandBuffer::setXrGpuForTesting(0);
    struct Back { ~Back() { CommandBuffer::setXrGpuForTesting(-1); } } back;
    Rig r;
    r.fake->addSurface(43, 64, 16, 256, 0x62336138u, 0, 2);   // 'b3a8', two planes (8192 bytes)
    TextureDesc d;
    d.format = PixelFormat::kRGB10A8_2P_XR10;
    d.width = 64;
    d.height = 16;
    d.usage = kTextureUsageRead | kTextureUsageRenderTarget;
    const Texture::SurfacePlane alphaPlane{4099, 64};   // intentionally unaligned start offset (% 4 != 0)
    std::string why;
    auto x = Texture::wrapSurface(*r.gpu, 43, d, &why, &alphaPlane);
    CHECK(x != nullptr);
    if (x == nullptr) { std::printf("       %s\n", why.c_str()); return; }
    // Clear with non-opaque alpha (~0.5 -> 128 in A8)
    auto cb = clearOnce(r, clearPass(x.get(), 0.25, 0.5, 1.0, 128.0 / 255.0));
    CHECK(cb->status() == CommandBuffer::kCompleted);
    const uint32_t word = 894u | 639u << 10 | 512u << 20;
    uint8_t want[4];
    memcpy(want, &word, 4);
    CHECK(allPixels(*x, want, 4));
    const uint8_t* arows = static_cast<const uint8_t*>(x->buffer()->contents()) + alphaPlane.offset;
    for (uint32_t y = 0; y < 16; y++) {
        for (uint32_t px = 0; px < 64; px++) {
            CHECK_EQ(arows[y * alphaPlane.rowBytes + px], 128u);
        }
    }
    // Round-trip all 256 alpha values through xrDecode -> xrTarget -> xrWriteBack
    r.fake->addSurface(44, 256, 2, 1024, 0x62336138u, 0, 2);
    d.width = 256;
    d.height = 2;
    const Texture::SurfacePlane ap2{2048, 256};
    auto u = Texture::wrapSurface(*r.gpu, 44, d, &why, &ap2);
    CHECK(u != nullptr);
    if (u != nullptr) {
        uint8_t* base = static_cast<uint8_t*>(u->buffer()->contents());
        for (uint32_t px = 0; px < 256; px++) {
            const uint32_t c0 = 384u | 512u << 10 | 894u << 20;
            memcpy(base + 4 * px, &c0, 4);
            base[ap2.offset + px] = uint8_t(px);
        }
        auto xt = u->xrTarget(*r.gpu, true, &why);
        CHECK(xt != nullptr);
        if (xt != nullptr) {
            std::vector<uint8_t> before(base + ap2.offset, base + ap2.offset + 256);
            memset(base + ap2.offset, 0, 256);
            u->xrWriteBack(*xt);
            CHECK(memcmp(before.data(), base + ap2.offset, 256) == 0);
        }
    }
    // Must refuse when no plane 1 is provided for 550
    CHECK(Texture::wrapSurface(*r.gpu, 43, d, &why, nullptr) == nullptr);
    CHECK_EQ(r.fake->stats().faults, 0u);
}

// (redfin hm-int5) HM_XR_WB=gpu: xr_encode's table is the processor write-back's codes (round(v * 510 + 384), clamped;
// the sRGB twin's half beside it, plus A8 alpha at 131072), and the kernel compiles
TEST(the_gpu_encode_table_is_the_processor_write_backs) {
    const std::vector<uint32_t>& t = Texture::xrEncodeTable();
    CHECK_EQ(t.size(), 196608u);
    CHECK_EQ(t[0x0000], 384u);            // +0.0
    CHECK_EQ(t[0x8000], 384u);            // -0.0
    CHECK_EQ(t[0x3c00], 894u);            // 1.0
    CHECK_EQ(t[0x3800], 639u);            // 0.5
    CHECK_EQ(t[0xb800], 129u);            // -0.5
    CHECK_EQ(t[0x7c00], 1023u);           // +inf, clamped
    CHECK_EQ(t[65536 + 0x0000], 384u);    // the sRGB curve's 0 and 1
    CHECK_EQ(t[65536 + 0x3c00], 894u);
    CHECK(t[65536 + 0x3800] != t[0x3800]);   // 0.5 linear is not 0.5 encoded
    CHECK_EQ(t[131072 + 0x0000], 0u);
    CHECK_EQ(t[131072 + 0x3800], 128u);
    CHECK_EQ(t[131072 + 0x3c00], 255u);
    if (!hasCompiler()) return;
    std::string why;
    auto k = compileAir(kernels::xr_encode_bc, sizeof kernels::xr_encode_bc, &why);
    CHECK(k != nullptr);
    if (k == nullptr) {
        std::printf("       %s\n", why.c_str());
        return;
    }
    CHECK(k->resources.size() >= 4u);
    CHECK(k->kernel.numWords > 0);
}

// (redfin hm-int5) HM_XR_WB=gpu: the companion's write-back is a dispatch at the end of the buffer that drew it (one
// submission, no buffer of its own, no processor write-back at completion), and the companion is settled (no longer
// live) when that buffer completes. The fake runs no shader, so the rows are not judged here (HM_XR_VERIFY does that on
// the phone); without a compiler it falls back to the processor
TEST(an_extended_range_target_is_written_back_by_the_gpu_in_the_same_buffer) {
    Texture::setXrWriteBackModeForTesting(2);
    struct Back { ~Back() { Texture::setXrWriteBackModeForTesting(-1); } } back;
    Rig r;
    auto t = target(r, 64, 32, kTextureUsageRenderTarget | kTextureUsageRead, PixelFormat::kBGR10_XR);
    if (t == nullptr) return;
    seed(*t);
    uint64_t s0[10], s1[10], e0[5], e1[5];
    CommandBuffer::xrStats(s0);
    CommandBuffer::xrEncodeStats(e0);
    const uint32_t submits0 = r.fake->stats().submits, dispatches0 = r.fake->stats().dispatches;
    auto cb = clearOnce(r, clearPass(t.get(), 0.25, 0.5, 1.0, 1.0));
    CHECK(cb->status() == CommandBuffer::kCompleted);
    CHECK(t->xrLive() == nullptr);
    CommandBuffer::xrStats(s1);
    CommandBuffer::xrEncodeStats(e1);
    CHECK_EQ(r.fake->stats().faults, 0u);
    CHECK_EQ(r.fake->stats().submits - submits0, 1u);
    if (hasCompiler()) {
        CHECK_EQ(e1[0] - e0[0], 1u);
        CHECK_EQ(e1[1] - e0[1], 1u);
        CHECK_EQ(e1[2] - e0[2], 0u);
        CHECK_EQ(s1[8] - s0[8], 0u);   // no processor write-back
        CHECK_EQ(r.fake->stats().dispatches - dispatches0, 1u);
    } else {
        CHECK_EQ(e1[2] - e0[2], 1u);
        CHECK_EQ(s1[8] - s0[8], 1u);
    }
}

// (ui90 xrenc v3) a 'b3a8' target whose alpha rows are neither 4-aligned nor a multiple of 4 long (WebKit's 1125-wide
// tiles) is written back by the GPU too (one dispatch, 4 pixels a thread, no processor write-back, no fault); the fake
// runs no shaders, so the codes themselves are checked on the phone (HM_XR_VERIFY's "encode verify" lines)
TEST(a_b3a8_two_plane_surface_of_an_odd_alpha_pitch_is_written_back_by_the_gpu) {
    Texture::setXrWriteBackModeForTesting(2);
    struct Back { ~Back() { Texture::setXrWriteBackModeForTesting(-1); } } back;
    Rig r;
    r.fake->addSurface(45, 37, 8, 192, 0x62336138u, 0, 2);   // 'b3a8', two planes
    TextureDesc d;
    d.format = PixelFormat::kRGB10A8_2P_XR10;
    d.width = 37;
    d.height = 8;
    d.usage = kTextureUsageRead | kTextureUsageRenderTarget;
    const Texture::SurfacePlane ap{1539, 41};   // start 3 mod 4, pitch 1 mod 4: every row a different phase
    std::string why;
    auto x = Texture::wrapSurface(*r.gpu, 45, d, &why, &ap);
    CHECK(x != nullptr);
    if (x == nullptr) { std::printf("       %s\n", why.c_str()); return; }
    uint64_t s0[10], s1[10], e0[5], e1[5];
    CommandBuffer::xrStats(s0);
    CommandBuffer::xrEncodeStats(e0);
    const uint32_t dispatches0 = r.fake->stats().dispatches;
    auto cb = clearOnce(r, clearPass(x.get(), 0.25, 0.5, 1.0, 128.0 / 255.0));
    CHECK(cb->status() == CommandBuffer::kCompleted);
    CHECK(x->xrLive() == nullptr);
    CommandBuffer::xrStats(s1);
    CommandBuffer::xrEncodeStats(e1);
    CHECK_EQ(r.fake->stats().faults, 0u);
    if (hasCompiler()) {
        CHECK_EQ(e1[0] - e0[0], 1u);
        CHECK_EQ(e1[2] - e0[2], 0u);
        CHECK_EQ(s1[8] - s0[8], 0u);   // no processor write-back
        CHECK_EQ(r.fake->stats().dispatches - dispatches0, 1u);
    }
}

// (redfin hm-int5) HM_XR_SURFACE_SIZE: two textures of different sizes over one 'w30r' surface draw into one companion
// of the surface's size (the smaller one through a view of its region), and a write-back writes the region drawn: a
// Clear through the 32 x 8 texture changes those texels of the rows and no other (hm-int4: a companion each, the
// second replacing the first in the surface's entry)
TEST(textures_of_two_sizes_over_one_xr_iosurface_share_its_companion_and_write_back_their_region) {
    Texture::setXrWriteBackModeForTesting(1);
    struct Back { ~Back() { Texture::setXrWriteBackModeForTesting(-1); } } back;
    Rig r;
    r.fake->addSurface(41, 64, 16, 256, 0x77333072u);   // 'w30r'
    TextureDesc d;
    d.format = PixelFormat::kBGR10_XR;
    d.width = 64;
    d.height = 16;
    d.usage = kTextureUsageRead | kTextureUsageRenderTarget;
    std::string why;
    auto whole = Texture::wrapSurface(*r.gpu, 41, d, &why);
    d.width = 32;
    d.height = 8;
    auto part = Texture::wrapSurface(*r.gpu, 41, d, &why);
    if (whole == nullptr || part == nullptr) {   // (e2e: the transport's service has no such surface, as the other XR tests)
        std::printf("       %s\n", why.c_str());
        return;
    }
    const uint32_t old = 384u | 384u << 10 | 384u << 20;   // 0.0 everywhere
    auto* rows = static_cast<uint8_t*>(const_cast<void*>(static_cast<const void*>(whole->contents())));
    for (uint32_t y = 0; y < 16; y++)
        for (uint32_t x = 0; x < 64; x++) memcpy(rows + 256u * y + 4u * x, &old, 4);
    auto a = part->xrTarget(*r.gpu, false, &why);
    auto b = whole->xrTarget(*r.gpu, false, &why);
    CHECK(a != nullptr && a == b);
    if (a == nullptr || a != b) return;
    CHECK_EQ(a->tex->width(), 64u);
    CHECK_EQ(a->tex->height(), 16u);
    CHECK_EQ(part->xrRenderView(*a)->width(), 32u);
    CHECK(whole->xrRenderView(*a) == a->tex.get());
    auto cb = clearOnce(r, clearPass(part.get(), 0.25, 0.5, 1.0, 1.0));
    CHECK(cb->status() == CommandBuffer::kCompleted);
    CHECK_EQ(r.fake->stats().faults, 0u);
    const uint32_t word = 894u | 639u << 10 | 512u << 20;
    uint32_t inside = 0, outside = 0, wrong = 0;
    for (uint32_t y = 0; y < 16; y++) {
        for (uint32_t x = 0; x < 64; x++) {
            uint32_t v;
            memcpy(&v, rows + 256u * y + 4u * x, 4);
            const bool in = x < 32 && y < 8;
            if (in && v == word) inside++;
            else if (!in && v == old) outside++;
            else wrong++;
        }
    }
    CHECK_EQ(inside, 32u * 8u);
    CHECK_EQ(outside, 64u * 16u - 32u * 8u);
    CHECK_EQ(wrong, 0u);
}

// (redfin hmv4) HM_XR_RT: a pass into an extended-range target is drawn into its RGBA16Float companion and, at the
// buffer's completion, written back into the rows as XR codes; a texture over the rows samples the companion while it
// is live. And decode then write-back gives every code back as it was (both twins, both layouts).
TEST(an_extended_range_target_is_drawn_through_its_companion_and_written_back) {
    Rig r;
    auto t = target(r, 64, 32, kTextureUsageRenderTarget | kTextureUsageRead, PixelFormat::kBGR10_XR);
    if (t == nullptr) return;
    seed(*t);
    auto cb = clearOnce(r, clearPass(t.get(), 0.25, 0.5, 1.0, 1.0));
    CHECK(cb->status() == CommandBuffer::kCompleted);
    CHECK_EQ(r.fake->stats().faults, 0u);
    // the write-back runs on a worker of its own after the completion: until the companion is no longer live
    for (int i = 0; i < 400 && t->xrLive() != nullptr; i++) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    CHECK(t->xrLive() == nullptr);
    // codes round(v * 510 + 384): r 0.25 -> 512 (511.5 up), g 0.5 -> 639, b 1.0 -> 894; blue in bits 0-9
    const uint32_t word = 894u | 639u << 10 | 512u << 20;
    uint8_t want[4];
    memcpy(want, &word, 4);
    CHECK(allPixels(*t, want, 4));
    {   // a draw into it is drawn (into the companion), not refused, and leaves it live until its write-back
        RenderPass a;
        a.color0 = t.get();
        a.load = LoadAction::kLoad;
        auto cb2 = r.queue->commandBuffer();
        CHECK(cb2->draw(flatProgram(), a, wholeDraw(6), Bindings{}, Bindings{}));
        CHECK(t->xrLive() != nullptr);
        cb2->commit();
        cb2->waitUntilCompleted();
        CHECK(cb2->status() == CommandBuffer::kCompleted);
        for (int i = 0; i < 400 && t->xrLive() != nullptr; i++) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        CHECK(t->xrLive() == nullptr);
        CHECK_EQ(r.fake->stats().faults, 0u);
    }
    for (PixelFormat f : {PixelFormat::kBGR10_XR, PixelFormat::kBGR10_XR_sRGB, PixelFormat::kBGRA10_XR, PixelFormat::kBGRA10_XR_sRGB}) {
        auto u = target(r, 1024, 2, kTextureUsageRenderTarget | kTextureUsageRead, f);
        if (u == nullptr) continue;
        const bool wide = u->info().bytesPerPixel == 8;
        auto* rows = static_cast<uint8_t*>(u->contents());
        for (uint32_t x = 0; x < 1024; x++) {
            const uint32_t c = x, a = 1023 - x;
            if (wide) {
                const uint16_t w[4] = {uint16_t(c << 6), uint16_t(((c * 7) & 1023) << 6), uint16_t(((c * 13) & 1023) << 6), uint16_t((a < 384 ? 384 : a > 894 ? 894 : a) << 6)};
                memcpy(rows + 8 * x, w, 8);
            } else {
                const uint32_t w = c | ((c * 7) & 1023) << 10 | ((c * 13) & 1023) << 20;
                memcpy(rows + 4 * x, &w, 4);
            }
        }
        std::vector<uint8_t> before(rows, rows + u->bytesPerRow());
        std::string why;
        auto x = u->xrTarget(*r.gpu, true, &why);
        CHECK(x != nullptr);
        if (x == nullptr) continue;
        memset(rows, 0, u->bytesPerRow());
        u->xrWriteBack(*x);
        const bool same = memcmp(before.data(), rows, before.size()) == 0;
        CHECK(same);
        if (!same) std::fprintf(stderr, "  %s: decode then write-back changed the codes\n", u->info().name);
    }
}

// (redfin hmyc) HM_YCBCR=native: the processor's conversion (the GPU kernel's integers, ycbcr_decode.ll) against a
// floating-point reference over every (Y, Cb, Cr) of each matrix and range: within 1 LSB, alpha 255; 540 the planes
TEST(the_ycbcr_conversion_is_within_one_lsb_of_the_reference) {
    for (int mode = 0; mode < 4; mode++) {
        const int matrix = 1 + (mode & 1);
        const bool full = (mode & 2) != 0;
        const double kr = matrix == 2 ? 0.2126 : 0.299, kb = matrix == 2 ? 0.0722 : 0.114, kg = 1 - kr - kb;
        int worst = 0;
        uint64_t over = 0;
        uint8_t luma[2], chroma[2], out[8];
        for (int y = 0; y < 256; y++) {
            for (int cb = 0; cb < 256; cb++) {
                for (int cr = 0; cr < 256; cr++) {
                    luma[0] = uint8_t(y), luma[1] = uint8_t(255 - y), chroma[0] = uint8_t(cb), chroma[1] = uint8_t(cr);
                    Texture::ycbcrConvertRows(luma, 2, chroma, 2, 1, 1, matrix, full, false, out, 8);
                    const double yy = full ? y : (y - 16) * 255.0 / 219.0, s = full ? 1.0 : 255.0 / 224.0;
                    const double R = yy + 2 * (1 - kr) * (cr - 128) * s, B = yy + 2 * (1 - kb) * (cb - 128) * s, G = (yy - kr * R - kb * B) / kg;
                    const double want[3] = {R, G, B};
                    for (int c = 0; c < 3; c++) {
                        const double v = std::floor(want[c] + 0.5);
                        const int e = v < 0 ? 0 : v > 255 ? 255 : int(v);
                        const int d = std::abs(int(out[c]) - e);
                        worst = std::max(worst, d);
                        if (d > 1) over++;
                    }
                    if (out[3] != 255) over++;
                }
            }
        }
        CHECK(worst <= 1);
        CHECK_EQ(over, 0u);
    }
    // 540: R Cr, G Y, B Cb; a 2x2 block shares its chroma pair (4:2:0), the next pair the next block
    const uint8_t l[8] = {10, 20, 30, 40, 50, 60, 70, 80}, c[4] = {100, 200, 101, 201};
    uint8_t o[32];
    Texture::ycbcrConvertRows(l, 4, c, 4, 4, 2, 1, true, true, o, 16);
    CHECK_EQ(o[0], 200u);
    CHECK_EQ(o[1], 10u);
    CHECK_EQ(o[2], 100u);
    CHECK_EQ(o[4 + 1], 20u);
    CHECK_EQ(o[4 + 0], 200u);
    CHECK_EQ(o[8 + 0], 201u);
    CHECK_EQ(o[8 + 2], 101u);
    CHECK_EQ(o[16 + 4 + 1], 60u);   // row 1 takes row 0's chroma
    CHECK_EQ(o[16 + 4 + 0], 200u);
    CHECK_EQ(o[3], 255u);
    // the coefficients are BT.601 full range's familiar ones in 16.16 (1.402, 0.344136, 0.714136, 1.772)
    int32_t k[6];
    Texture::ycbcrCoefficients(1, true, k);
    CHECK_EQ(k[0], 65536);
    CHECK_EQ(k[1], 91881);
    CHECK_EQ(k[4], 116130);
    CHECK_EQ(k[5], 0);
    Texture::ycbcrCoefficients(2, false, k);
    CHECK_EQ(k[0], 76309);
    CHECK_EQ(k[5], 16);
}

// (redfin hmyc) a known NV12 picture through both paths: a draw samples the RGBA8 copy in the two-plane texture's place,
// decoded once on the GPU in a buffer of its own sent first (or, without a compiler, on the processor -- the same
// bytes); a second buffer takes the copy as it is until the surface's generation moves
static void ycSampledThroughCopy(int sync) {
    CommandBuffer::setYcbcrGpuForTesting(1);
    Texture::setYcbcrSyncForTesting(sync);
    struct Back { ~Back() { CommandBuffer::setYcbcrGpuForTesting(-1); Texture::setYcbcrSyncForTesting(-1); } } back;
    uint64_t c0[4];
    Texture::ycbcrCopyStats(c0);
    Rig r;
    const uint32_t k420v = 0x34323076u, W = 36, H = 10, row = 64;
    r.fake->addSurface(41, W, H, row, k420v, 0, 2);
    Texture::Ycbcr yc;
    yc.matrix = 1;
    yc.full = false;
    yc.lumaOffset = 0;
    yc.lumaRow = row;
    yc.chromaOffset = uint64_t(row) * H;
    yc.chromaRow = row;
    std::string why;
    auto x = Texture::wrapSurfaceYcbcr(*r.gpu, 41, W, H, yc, &why);
    CHECK(x != nullptr);
    if (x == nullptr) {
        std::printf("       %s\n", why.c_str());
        return;
    }
    CHECK(x->ycbcrDecoded());
    CHECK(x->format() == PixelFormat::kYCbCr8_420_2P);
    // the pattern: a luma ramp, and chroma pairs walking both axes
    uint8_t* m = static_cast<uint8_t*>(x->buffer()->contents());
    CHECK(m != nullptr);
    if (m == nullptr) return;
    for (uint32_t y = 0; y < H; y++)
        for (uint32_t i = 0; i < W; i++) m[y * row + i] = uint8_t(16 + (i * 7 + y * 13) % 220);
    for (uint32_t y = 0; y < H / 2; y++)
        for (uint32_t i = 0; i < W; i += 2) m[yc.chromaOffset + y * row + i] = uint8_t(16 + i * 6 + y), m[yc.chromaOffset + y * row + i + 1] = uint8_t(240 - i * 5 - y * 3);
    std::vector<uint8_t> want(W * H * 4);
    Texture::ycbcrConvertRows(m, row, m + yc.chromaOffset, row, W, H, 1, false, false, want.data(), W * 4);
    auto t = target(r, W, H);
    Sampler smp = nearestClamp();
    RenderPass pass;
    pass.color0 = t.get();
    Bindings fsb;
    fsb.textures = {x.get()};
    fsb.samplers = {&smp};
    uint64_t y0[8], y1[8], y2[8];
    CommandBuffer::ycbcrStats(y0);
    const uint32_t submits0 = r.fake->stats().submits;
    auto cb = r.queue->commandBuffer();
    CHECK(cb->draw(texProgram(), pass, wholeDraw(6), Bindings{}, fsb));
    CHECK(cb->draw(texProgram(), pass, wholeDraw(6), Bindings{}, fsb));
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kCompleted);
    CHECK_EQ(cb->queuedNanoseconds() + cb->runningNanoseconds(), cb->gpuNanoseconds());
    // (redfin hm-int8) the kernel submit call's times, in order after the commit
    CHECK(cb->kernelInNs() >= cb->committedNs() && cb->kernelOutNs() >= cb->kernelInNs() && cb->kernelOutNs() != 0);
    CommandBuffer::ycbcrStats(y1);
    bool decode = true;
    uint64_t gen = 7;
    auto copy = x->ycbcrCopyFor(*r.gpu, &decode, &gen, &why);
    CHECK(copy != nullptr && !decode && gen == 0);   // the copy decoded, taken as it is
    if (hasCompiler()) {
        CHECK_EQ(y1[0] - y0[0], 1u);   // one GPU decode for the two draws
        CHECK_EQ(y1[1] - y0[1], 1u);   // in one buffer of its own
        CHECK_EQ(y1[2] - y0[2], 0u);   // nothing on the processor
        CHECK_EQ(r.fake->stats().submits - submits0, 1u);   // (GPU-37) HM_CHAIN_PRE: chained into parent CB
        // (hm-int3) the decode buffer's time is the frame's running time, not its queue (the HANG split): never apart
        CHECK(cb->decodeRunningNanoseconds() >= 0 && cb->decodeRunningNanoseconds() <= cb->runningNanoseconds());
    } else {
        CHECK_EQ(cb->decodeRunningNanoseconds(), 0);
        CHECK_EQ(y1[0] - y0[0], 0u);
        CHECK_EQ(y1[2] - y0[2], 1u);   // the processor's conversion
        // (the fake runs no shader: only the processor's copy has bytes to compare)
        if (copy != nullptr && copy->contents() != nullptr) {
            uint64_t bad = 0;
            for (uint32_t y = 0; y < H; y++)
                bad += memcmp(static_cast<const uint8_t*>(copy->contents()) + y * copy->bytesPerRow(), want.data() + y * W * 4, W * 4) != 0;
            CHECK_EQ(bad, 0u);
        }
    }
    copy.reset();
    // a second buffer: the same copy, no decode
    auto cb2 = r.queue->commandBuffer();
    CHECK(cb2->draw(texProgram(), pass, wholeDraw(6), Bindings{}, fsb));
    cb2->commit();
    cb2->waitUntilCompleted();
    CommandBuffer::ycbcrStats(y2);
    CHECK_EQ(y2[0] + y2[2], y1[0] + y1[2]);
    CHECK_EQ(y2[6] - y1[6], 1u);
    // the surface changed: decoded again, into the other copy
    x->ycbcrTouch(1);
    auto cb3 = r.queue->commandBuffer();
    CHECK(cb3->draw(texProgram(), pass, wholeDraw(6), Bindings{}, fsb));
    cb3->commit();
    cb3->waitUntilCompleted();
    uint64_t y3[8];
    CommandBuffer::ycbcrStats(y3);
    CHECK_EQ((y3[0] + y3[2]) - (y2[0] + y2[2]), 1u);
    CHECK_EQ(y3[7], y0[7]);
    if (sync != 0) {
        // (redfin hm-ycsync) twice more: the copies, their buffers done, decoded again in place by turns
        x->ycbcrTouch(5);
        auto cb5 = r.queue->commandBuffer();
        CHECK(cb5->draw(texProgram(), pass, wholeDraw(6), Bindings{}, fsb));
        cb5->commit();
        cb5->waitUntilCompleted();
        x->ycbcrTouch(2);
        auto cb4 = r.queue->commandBuffer();
        CHECK(cb4->draw(texProgram(), pass, wholeDraw(6), Bindings{}, fsb));
        cb4->commit();
        cb4->waitUntilCompleted();
        uint64_t c1[4];
        Texture::ycbcrCopyStats(c1);
        CHECK_EQ(c1[0] - c0[0], 2u);   // two copies made, each into an empty slot (the buffers done and let go: the
        CHECK_EQ(c1[1] - c0[1], 2u);   // copies they drew from free again, finished buffers still held by the test)
        CHECK_EQ(c1[2] - c0[2], 2u);   // the third and fourth decodes into those, in place
        // published once its decode buffer was sent: the next buffer takes it undecoded
        bool decode = true;
        uint64_t g = 0;
        auto again = x->ycbcrCopyFor(*r.gpu, &decode, &g, &why);
        CHECK(again != nullptr && !decode && g == 2);
    }
    CHECK_EQ(r.fake->stats().faults, 0u);
}
TEST(a_two_plane_surface_is_sampled_through_its_gpu_decoded_copy) { ycSampledThroughCopy(0); }
// (redfin hm-ycsync) HM_YCBCR_SYNC=1: the same, with recycled copies and the decode published after its buffer is sent
TEST(a_two_plane_surface_is_sampled_through_its_gpu_decoded_copy_ycsync) { ycSampledThroughCopy(3); }

// (redfin hmyc) the GPU fallback: HM_YCBCR_GPU=0 converts on the processor, the same bytes as the reference
TEST(a_two_plane_surface_falls_back_to_the_processor_decode) {
    CommandBuffer::setYcbcrGpuForTesting(0);
    struct Back { ~Back() { CommandBuffer::setYcbcrGpuForTesting(-1); } } back;
    Rig r;
    const uint32_t k420f = 0x34323066u, W = 20, H = 6, row = 64;
    r.fake->addSurface(42, W, H, row, k420f, 0, 2);
    Texture::Ycbcr yc;
    yc.matrix = 2;
    yc.lumaRow = row;
    yc.chromaOffset = uint64_t(row) * H;
    yc.chromaRow = row;
    yc.planes = true;
    std::string why;
    auto x = Texture::wrapSurfaceYcbcr(*r.gpu, 42, W, H, yc, &why);
    CHECK(x != nullptr);
    if (x == nullptr) return;
    uint8_t* m = static_cast<uint8_t*>(x->buffer()->contents());
    for (uint32_t i = 0; i < row * H * 3 / 2; i++) m[i] = uint8_t(i * 29 + 3);
    auto t = target(r, W, H);
    Sampler smp = nearestClamp();
    RenderPass pass;
    pass.color0 = t.get();
    Bindings fsb;
    fsb.textures = {x.get()};
    fsb.samplers = {&smp};
    uint64_t y0[8], y1[8];
    CommandBuffer::ycbcrStats(y0);
    auto cb = r.queue->commandBuffer();
    CHECK(cb->draw(texProgram(), pass, wholeDraw(6), Bindings{}, fsb));
    cb->commit();
    cb->waitUntilCompleted();
    CommandBuffer::ycbcrStats(y1);
    CHECK_EQ(y1[0] - y0[0], 0u);
    CHECK_EQ(y1[2] - y0[2], 1u);
    bool decode = true;
    uint64_t gen = 0;
    auto copy = x->ycbcrCopyFor(*r.gpu, &decode, &gen, &why);
    CHECK(copy != nullptr && !decode);
    if (copy != nullptr && copy->contents() != nullptr) {
        const uint8_t* o = static_cast<const uint8_t*>(copy->contents());
        CHECK_EQ(o[0], m[yc.chromaOffset + 1]);   // R Cr
        CHECK_EQ(o[1], m[0]);                     // G Y
        CHECK_EQ(o[2], m[yc.chromaOffset]);       // B Cb
        CHECK_EQ(o[3], 255u);
    }
}

// (redfin hmyc) what wrapSurfaceYcbcr refuses: rows or starts not a multiple of 4, a plane off the end, a one-plane
// surface, no matrix
TEST(a_two_plane_surface_ycbcr_texture_refuses_unreadable_planes) {
    Rig r;
    r.fake->addSurface(43, 32, 8, 64, 0x34323066u, 0, 2);
    r.fake->addSurface(44, 32, 8, 128, 0x42475241u);
    Texture::Ycbcr yc;
    yc.matrix = 1;
    yc.lumaRow = 64;
    yc.chromaOffset = 64 * 8;
    yc.chromaRow = 64;
    std::string why;
    CHECK(Texture::wrapSurfaceYcbcr(*r.gpu, 43, 32, 8, yc, &why) != nullptr);
    auto refused = [&](uint32_t id, const Texture::Ycbcr& y, const char* want) {
        std::string w;
        CHECK(Texture::wrapSurfaceYcbcr(*r.gpu, id, 32, 8, y, &w) == nullptr);
        CHECK(has(w, want));
        if (!has(w, want)) std::fprintf(stderr, "  got \"%s\"\n", w.c_str());
    };
    Texture::Ycbcr odd = yc;
    odd.lumaRow = 66;
    refused(43, odd, "multiples of 4 bytes");
    Texture::Ycbcr off = yc;
    off.chromaOffset = 1 << 20;
    refused(43, off, "inside the surface");
    refused(44, yc, "two-plane '420f' or '420v' surface");
    Texture::Ycbcr none = yc;
    none.matrix = 0;
    refused(43, none, "BT.601 (1) or BT.709 (2)");
}

// --- (ws-hm-perf2) pass tails left out, heads that go on, passes merged across store actions --------------------------

namespace {
struct PassModes {
    PassModes(int lazy, int carry, int merge) { CommandBuffer::setPassModesForTesting(lazy, carry, merge); }
    ~PassModes() { CommandBuffer::setPassModesForTesting(-1, -1, -1); }
};
struct PassStep {
    Texture* target;
    Texture* sampled;      // the FS's texture 0 (tri_tex), or none (tri_flat)
    bool gmem = false;     // render::Options::gmem for its draw
    LoadAction load = LoadAction::kLoad;
    uint32_t draws = 1;
};
struct PassRun {
    CommandBuffer::Counts counts;
    render::SyncCensus census;
    uint32_t stale, faults;
    CommandBuffer::Status status;
    double encodeUs;
};
PassRun runPasses(Rig& r, std::initializer_list<PassStep> steps, bool profile = true) {
    NoDeadFill noDeadFill;   // (every draw recorded: a later draw of the same geometry would take the earlier back)
    Sampler smp = nearestClamp();
    const uint32_t stale = r.fake->stats().staleSamples, faults = r.fake->stats().faults;
    auto cb = r.queue->commandBuffer();
    cb->setProfile(profile);
    cb->setCensus(true);
    const auto t0 = std::chrono::steady_clock::now();
    for (const PassStep& s : steps) {
        RenderPass p;
        p.color0 = s.target;
        p.load = s.load;
        p.clearColor[0] = 0.5;
        render::Options o;
        o.gmem = s.gmem;
        Bindings fsb;
        if (s.sampled != nullptr) {
            fsb.textures = {s.sampled};
            fsb.samplers = {&smp};
        }
        for (uint32_t i = 0; i < s.draws; i++) {
            // (each draw another vertex count: none the dead fill takes back)
            CHECK(cb->draw(s.sampled != nullptr ? texProgram() : flatProgram(), p, wholeDraw(3 + 3 * (i % 7), s.target->width(), s.target->height()), Bindings{},
                           fsb, o));
            p.load = LoadAction::kLoad;
        }
    }
    const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count();
    cb->commit();
    cb->waitUntilCompleted();
    return PassRun{cb->counts(), cb->syncCensus(), r.fake->stats().staleSamples - stale, r.fake->stats().faults - faults, cb->status(), us};
}
}  // namespace

// The coherence model the tests below stand on: a draw sampling the target its own pass is drawing (no framebuffer
// fetch, no barrier) reads what is still in the CCU -- counted stale -- while a later pass's read after hm-int5's tail
// and the next batch start's CACHE_INVALIDATE is not
TEST(the_fakes_coherence_model_sees_a_read_of_colour_still_in_the_ccu) {
    PassModes m(0, 0, 0);
    Rig r;
    auto a = target(r), b = target(r);
    const PassRun self = runPasses(r, {{a.get(), nullptr}, {a.get(), a.get()}});
    CHECK(self.stale >= 1);
    CHECK_EQ(self.faults, 0u);
    const PassRun later = runPasses(r, {{a.get(), nullptr}, {b.get(), a.get()}});
    CHECK_EQ(later.stale, 0u);
    CHECK_EQ(later.faults, 0u);
}

// HM_PASS_FLUSH=lazy: pass A draws, pass B samples A -- B gets the barrier (the CCU flushed, waited for, the caches
// dropped) and A no tail of its own; hm-int5's way (always) the tail after A and none between. Neither reads stale.
TEST(a_pass_that_samples_the_pass_before_gets_the_flush_lazily) {
    Rig r;
    auto a = target(r), b = target(r);
    {
        PassModes m(1, 1, 1);
        const PassRun x = runPasses(r, {{a.get(), nullptr}, {b.get(), a.get()}});
        CHECK(x.status == CommandBuffer::kCompleted);
        CHECK_EQ(x.faults, 0u);
        CHECK_EQ(x.stale, 0u);
        CHECK_EQ(x.counts.tailsSkipped, 1u);
        CHECK_EQ(x.counts.barriers, 1u);
        CHECK_EQ(x.census.ccuColorFlushes, 2u);   // the barrier's, the buffer's last tail
        CHECK_EQ(x.census.cacheFlushes, 1u);      // the last tail's alone
    }
    {
        PassModes m(0, 0, 0);
        const PassRun x = runPasses(r, {{a.get(), nullptr}, {b.get(), a.get()}});
        CHECK_EQ(x.faults, 0u);
        CHECK_EQ(x.stale, 0u);
        CHECK_EQ(x.counts.tailsSkipped, 0u);
        CHECK_EQ(x.counts.barriers, 0u);
        CHECK_EQ(x.census.ccuColorFlushes, 2u);   // a tail each
        CHECK_EQ(x.census.cacheFlushes, 2u);
    }
}

// ...and pass B into another target that does not read A: nothing between them, one tail at the end of the buffer (the
// fake faults a buffer that ends with colour in the CCU); B's head goes on from A's (no batch start, no CCU set-up)
TEST(an_unrelated_pass_after_another_gets_no_flush_between_and_one_at_the_end) {
    Rig r;
    auto a = target(r), b = target(r), c = target(r, 32, 32);
    PassRun lazy, always;
    {
        PassModes m(1, 1, 1);
        lazy = runPasses(r, {{a.get(), nullptr}, {b.get(), nullptr}, {c.get(), nullptr}});
    }
    {
        PassModes m(0, 0, 0);
        always = runPasses(r, {{a.get(), nullptr}, {b.get(), nullptr}, {c.get(), nullptr}});
    }
    for (const PassRun* x : {&lazy, &always}) {
        CHECK(x->status == CommandBuffer::kCompleted);
        CHECK_EQ(x->faults, 0u);
        CHECK_EQ(x->stale, 0u);
        CHECK_EQ(x->counts.passes, 3u);
    }
    CHECK_EQ(lazy.counts.tailsSkipped, 2u);
    CHECK_EQ(lazy.counts.barriers, 0u);
    CHECK_EQ(lazy.counts.headsCarried, 2u);
    CHECK_EQ(lazy.census.ccuColorFlushes, 1u);
    CHECK_EQ(lazy.census.cacheFlushes, 1u);
    CHECK_EQ(always.census.ccuColorFlushes, 3u);
    CHECK_EQ(always.census.cacheFlushes, 3u);
    CHECK_EQ(always.counts.headsCarried, 0u);
    CHECK(lazy.census.wfis < always.census.wfis);
    CHECK(lazy.census.words < always.census.words);
    CHECK(lazy.census.cacheInvalidates < always.census.cacheInvalidates);
    std::printf("       three unrelated passes: lazy %u words, %u WFIs, %u waits, %u invalidates; always %u words, %u WFIs, %u waits, %u invalidates\n",
                lazy.census.words, lazy.census.wfis, lazy.census.waits, lazy.census.cacheInvalidates, always.census.words, always.census.wfis,
                always.census.waits, always.census.cacheInvalidates);
}

// The pass into the display's IOSurface (CoreAnimation's last): icons drawn first into a texture of their own, the
// surface's pass sampling them -- the barrier before it, the full tail at the end of the buffer (what the display scans
// out is in memory when the fence passes), nothing stale
TEST(the_display_surface_pass_sees_the_icons_drawn_before_it_and_ends_flushed) {
    PassModes m(1, 1, 1);
    Rig r;
    const uint32_t kBGRA = 0x42475241u;
    r.fake->addSurface(9, 64, 64, 256, kBGRA);
    TextureDesc d;
    d.format = PixelFormat::kBGRA8Unorm;
    d.width = d.height = 64;
    d.usage = kTextureUsageRenderTarget | kTextureUsageRead;
    std::string why;
    std::shared_ptr<Texture> screen = Texture::wrapSurface(*r.gpu, 9, d, &why);
    if (screen == nullptr) {
        // (a transport without surfaces -- the e2e run's NativeAdreno fake: a plain BGRA8 target stands in for it)
        std::printf("       (no IOSurface here: %s; a plain target stands in)\n", why.c_str());
        screen = target(r, 64, 64, kTextureUsageRenderTarget | kTextureUsageRead, PixelFormat::kBGRA8Unorm);
    }
    auto icon = target(r, 16, 16);
    const PassRun x = runPasses(r, {{screen.get(), nullptr}, {icon.get(), nullptr, false, LoadAction::kClear, 3}, {screen.get(), icon.get(), false, LoadAction::kLoad, 2}});
    CHECK(x.status == CommandBuffer::kCompleted);
    CHECK_EQ(x.faults, 0u);
    CHECK_EQ(x.stale, 0u);
    CHECK_EQ(x.counts.barriers, 1u);
    CHECK_EQ(x.counts.tailsSkipped, 2u);
    CHECK_EQ(x.census.cacheFlushes, 1u);   // the end's
    // the surface read back afterwards by a blit (a snapshot): the copy finds the colour in memory -- the open pass's
    // full tail first, as hm-int5's
    auto cb = r.queue->commandBuffer();
    RenderPass p;
    p.color0 = screen.get();
    render::Options o;
    o.gmem = false;
    CHECK(cb->draw(flatProgram(), p, wholeDraw(3, 64, 64), Bindings{}, Bindings{}, o));
    auto snap = target(r, 64, 64, kTextureUsageRenderTarget | kTextureUsageRead, PixelFormat::kBGRA8Unorm);
    const bool blitted = cb->blit(*screen, 0, render::BlitRect{0, 0, 64, 64}, *snap, 0, render::BlitRect{0, 0, 64, 64}, false);
    CHECK(blitted);
    if (!blitted) std::printf("       blit: %s / %s\n", cb->error().c_str(), cb->lastSkipped().c_str());
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kCompleted);
    CHECK_EQ(cb->counts().tailsSkipped, 0u);
}

// A draw that joins the open pass and samples what an earlier, lazily ended pass drew: the barrier inside the pass,
// before that draw (a blur chain's later draws reading the pass before)
TEST(a_draw_inside_a_pass_that_reads_an_earlier_pass_gets_the_barrier_there) {
    PassModes m(1, 1, 1);
    Rig r;
    auto a = target(r), b = target(r);
    Sampler smp = nearestClamp();
    auto cb = r.queue->commandBuffer();
    render::Options o;
    o.gmem = false;
    RenderPass pa, pb;
    pa.color0 = a.get();
    pb.color0 = b.get();
    Bindings fsb;
    fsb.textures = {a.get()};
    fsb.samplers = {&smp};
    const uint32_t stale = r.fake->stats().staleSamples;
    CHECK(cb->draw(flatProgram(), pa, wholeDraw(3), Bindings{}, Bindings{}, o));
    CHECK(cb->draw(flatProgram(), pb, wholeDraw(3), Bindings{}, Bindings{}, o));
    CHECK_EQ(cb->counts().barriers, 0u);
    CHECK(cb->draw(texProgram(), pb, wholeDraw(6), Bindings{}, fsb, o));
    CHECK_EQ(cb->counts().passes, 2u);
    CHECK_EQ(cb->counts().barriers, 1u);
    CHECK(cb->draw(texProgram(), pb, wholeDraw(9), Bindings{}, fsb, o));   // (flushed and dropped already: no second)
    CHECK_EQ(cb->counts().barriers, 1u);
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kCompleted);
    CHECK_EQ(r.fake->stats().staleSamples - stale, 0u);
}

// HM_PASS_STATIC without HM_PASS_FLUSH=lazy (always's tails): a pass that goes on from the last and reads what that
// one drew drops the texture caches first (the batch start it leaves out did); one that reads nothing of it does not
TEST(a_carried_head_after_a_full_tail_drops_the_texture_caches_before_a_read) {
    PassModes m(0, 1, 1);
    Rig r;
    auto a = target(r), b = target(r), c = target(r);
    const PassRun x = runPasses(r, {{a.get(), nullptr}, {b.get(), a.get()}, {c.get(), nullptr}});
    CHECK(x.status == CommandBuffer::kCompleted);
    CHECK_EQ(x.faults, 0u);
    CHECK_EQ(x.stale, 0u);
    CHECK_EQ(x.counts.headsCarried, 2u);
    CHECK_EQ(x.counts.invalidates, 1u);
    CHECK_EQ(x.counts.barriers, 0u);
}

// A GMEM pass after a lazily ended sysmem pass it samples: the full barrier before the GMEM pass (its tiles load through
// the caches), its own tail as before
TEST(a_gmem_pass_after_a_lazily_ended_pass_gets_the_barrier_first) {
    PassModes m(1, 1, 1);
    Rig r;
    auto a = target(r), b = target(r);
    const PassRun x = runPasses(r, {{a.get(), nullptr}, {b.get(), a.get(), true}});
    CHECK(x.status == CommandBuffer::kCompleted);
    CHECK_EQ(x.faults, 0u);
    if (x.counts.gmemPasses == 1) {
        CHECK_EQ(x.counts.barriers, 1u);
        CHECK_EQ(x.counts.headsCarried, 0u);
    } else {
        std::printf("       (the second pass went to sysmem here: the GMEM half not exercised)\n");
    }
}

// HM_PASS_MERGE: a pass into the open sysmem pass's attachments that differs only by its store action goes on in it
// (Store kept); without the switch it opens a pass of its own; a GMEM-capable pass is never merged so
TEST(a_pass_differing_only_by_its_store_action_joins_the_open_sysmem_pass) {
    Rig r;
    auto a = target(r);
    auto run = [&]() {
        auto cb = r.queue->commandBuffer();
        render::Options o;
        o.gmem = false;
        RenderPass p;
        p.color0 = a.get();
        p.store = StoreAction::kStore;
        CHECK(cb->draw(flatProgram(), p, wholeDraw(3), Bindings{}, Bindings{}, o));
        p.store = StoreAction::kDontCare;
        CHECK(cb->draw(flatProgram(), p, wholeDraw(6), Bindings{}, Bindings{}, o));
        cb->commit();
        cb->waitUntilCompleted();
        CHECK(cb->status() == CommandBuffer::kCompleted);
        return cb->counts();
    };
    {
        PassModes m(1, 1, 1);
        const auto c = run();
        CHECK_EQ(c.passes, 1u);
        CHECK_EQ(c.storeMerges, 1u);
    }
    {
        PassModes m(1, 1, 0);
        const auto c = run();
        CHECK_EQ(c.passes, 2u);
        CHECK_EQ(c.storeMerges, 0u);
    }
}

// A frame as CoreAnimation draws the home screen (perf-g1115's HM_PROF classes, scaled to the fake): the display
// 1125x2436 Load with 26 draws, the blur's 637x413 Clear sampling it (4), its 101x67 Clear sampling that (3), two 64x64
// icon passes (Clear, 3 each), the display again Load sampling the blur and the icons (30): 69 draws, 6 passes. The
// census of each mode printed for the record (and HM_BENCH_CA=N: N frames each way, the host's encode time a draw).
TEST(a_coreanimation_like_frame_census_and_encode_cost) {
    NoDeadFill noDeadFill;
    Rig r;
    auto screen = target(r, 1125, 2436), blur = target(r, 637, 413), small = target(r, 101, 67), i1 = target(r, 64, 64), i2 = target(r, 64, 64);
    auto frame = [&](bool profile) {
        return runPasses(r,
                         {{screen.get(), nullptr, false, LoadAction::kLoad, 26},
                          {blur.get(), screen.get(), false, LoadAction::kClear, 4},
                          {small.get(), blur.get(), false, LoadAction::kClear, 3},
                          {i1.get(), nullptr, false, LoadAction::kClear, 3},
                          {i2.get(), nullptr, false, LoadAction::kClear, 3},
                          {screen.get(), small.get(), false, LoadAction::kLoad, 15},
                          {screen.get(), i1.get(), false, LoadAction::kLoad, 15}},
                         profile);
    };
    const char* e = getenv("HM_BENCH_CA");
    const int n = e != nullptr && atoi(e) > 0 ? atoi(e) : 0;
    for (const auto& [name, lazy, carry] : {std::tuple<const char*, int, int>{"always (hm-int5)", 0, 0}, {"lazy", 1, 0}, {"lazy+static", 1, 1}}) {
        PassModes m(lazy, carry, 1);
        const PassRun x = frame(false);   // (unprofiled: no stamps, no stamp WFIs -- the stream as the phone runs it without HM_PROF)
        CHECK(x.status == CommandBuffer::kCompleted);
        CHECK_EQ(x.faults, 0u);
        CHECK_EQ(x.stale, 0u);
        const render::SyncCensus& c = x.census;
        std::printf("       %-17s %u passes: %5u words (%u register), %2u WFIs, %u CCU flushes, %u cache flushes, %2u waits, %u invalidates "
                    "(+%u CCU), tails left out %u, barriers %u+%u, heads carried %u\n",
                    name, x.counts.passes, c.words, c.registerWords, c.wfis, c.ccuColorFlushes, c.cacheFlushes, c.waits, c.cacheInvalidates,
                    c.ccuInvalidates, x.counts.tailsSkipped, x.counts.barriers, x.counts.invalidates, x.counts.headsCarried);
        if (n > 0) {
            double us = 0;
            for (int i = 0; i < n; i++) us += frame(false).encodeUs;
            std::printf("       %-17s host encode %.2f us a draw (%d frames of 69 draws)\n", name, us / (69.0 * n), n);
        }
    }
}

// ---- (ws-hm-int6) ws-hm-perf2's lazy pass flushes, carried heads and store merges over ws-hm-ubwc's compressed targets

// HM_PASS_FLUSH=lazy: a compressed target drawn in pass A and sampled in pass B (into a linear and into a compressed
// target): A ends without its tail, B's draw gets the full barrier first (the target's range, its flag buffer with it),
// and the fake's coherence model, which now also judges a UBWC texture's flags, sees no stale read. Without the
// barrier (sampled inside the pass that draws it) the model does see one.
TEST(int6_a_compressed_target_drawn_then_sampled_gets_the_lazy_barrier) {
    Rig r;
    auto a = ubwcTarget(r, 64, 64), c = ubwcTarget(r, 64, 64);
    if (a == nullptr || c == nullptr) return;
    auto b = target(r);
    {
        PassModes m(1, 1, 1);
        const auto before = r.fake->stats();
        const PassRun x = runPasses(r, {{a.get(), nullptr}, {b.get(), a.get()}});
        CHECK(x.status == CommandBuffer::kCompleted);
        CHECK_EQ(x.faults, 0u);
        CHECK_EQ(x.stale, 0u);
        CHECK_EQ(x.counts.tailsSkipped, 1u);
        CHECK_EQ(x.counts.barriers, 1u);
        CHECK_EQ(x.counts.ubwcPasses, 1u);
        CHECK_EQ(x.counts.ubwcSwitches, 1u);
        CHECK(r.fake->stats().ubwcSamples > before.ubwcSamples);
        const PassRun y = runPasses(r, {{a.get(), nullptr}, {c.get(), a.get()}});   // compressed into compressed
        CHECK(y.status == CommandBuffer::kCompleted);
        CHECK_EQ(y.faults, 0u);
        CHECK_EQ(y.stale, 0u);
        CHECK_EQ(y.counts.barriers, 1u);
        CHECK_EQ(y.counts.ubwcPasses, 2u);
        CHECK_EQ(y.counts.ubwcSwitches, 0u);
        if (x.stale != 0 || y.stale != 0) std::printf("       %s\n", r.fake->stats().lastStale.c_str());
    }
    {
        PassModes m(0, 0, 0);
        const PassRun self = runPasses(r, {{a.get(), nullptr}, {a.get(), a.get()}});
        CHECK(self.stale >= 1);
        CHECK_EQ(self.faults, 0u);
    }
}

// A backdrop capture as CoreAnimation makes one: a compressed target drawn, copied at once into another compressed
// target (UBWC -> UBWC 2D copy) and into linear rows (resolve), the capture sampled by the next pass. The copy is a
// read: the lazily ended pass gets its full tail before it (lazyTails), the 2D engine's source -- blocks and flags --
// reads nothing stale (Stats::staleBlitReads), and the capture, written through the CCU by the 2D engine and flushed
// by the copy's own tail, samples clean.
TEST(int6_a_backdrop_ubwc_to_ubwc_copy_right_after_a_draw_pass_reads_flushed_memory) {
    Rig r;
    auto full = ubwcTarget(r, 128, 64), capture = ubwcTarget(r, 128, 64);
    if (full == nullptr || capture == nullptr) return;
    auto rows = target(r, 128, 64, kTextureUsageRenderTarget | kTextureUsageRead, PixelFormat::kBGRA8Unorm);
    auto out = target(r, 128, 64);
    auto other = target(r, 128, 64);
    Sampler smp = nearestClamp();
    for (int lazy = 1; lazy >= 0; lazy--) {
        PassModes m(lazy, lazy, lazy);
        const auto before = r.fake->stats();
        auto cb = r.queue->commandBuffer();
        cb->setCensus(true);
        RenderPass fp, op, xp;
        fp.color0 = full.get();
        fp.load = LoadAction::kClear;
        xp.color0 = other.get();
        xp.load = LoadAction::kClear;
        op.color0 = out.get();
        op.load = LoadAction::kDontCare;
        Bindings fromCapture;
        fromCapture.textures = {capture.get()};
        fromCapture.samplers = {&smp};
        CHECK(cb->draw(flatProgram(), fp, wholeDraw(6, 128, 64), Bindings{}, Bindings{}));
        CHECK(cb->draw(flatProgram(), xp, wholeDraw(6, 128, 64), Bindings{}, Bindings{}));   // (full: ended lazily by this one)
        CHECK(cb->blit(*full, 0, render::BlitRect{0, 0, 128, 64}, *capture, 0, render::BlitRect{0, 0, 128, 64}, false));
        CHECK(cb->blit(*full, 0, render::BlitRect{0, 0, 128, 64}, *rows, 0, render::BlitRect{0, 0, 128, 64}, false));
        CHECK(cb->draw(texProgram(), op, wholeDraw(6, 128, 64), Bindings{}, fromCapture));
        cb->commit();
        cb->waitUntilCompleted();
        CHECK(cb->status() == CommandBuffer::kCompleted);
        const auto after = r.fake->stats();
        CHECK_EQ(after.faults, before.faults);
        CHECK_EQ(after.staleSamples, before.staleSamples);
        CHECK_EQ(after.staleBlitReads, before.staleBlitReads);
        if (after.staleSamples != before.staleSamples) std::printf("       lazy %d: %s\n", lazy, after.lastStale.c_str());
        CHECK_EQ(after.ubwcToUbwcCopies - before.ubwcToUbwcCopies, 1u);
        CHECK_EQ(after.ubwcResolves - before.ubwcResolves, 1u);
        CHECK_EQ(cb->counts().ubwcCopies, 2u);
        if (lazy) {
            CHECK_EQ(cb->counts().tailsSkipped, 1u);   // full's, ended lazily by other's pass; the copy closes other's with
                                                       // its full tail, which flushes full's colour and flags with it
        } else {
            CHECK_EQ(cb->counts().tailsSkipped, 0u);
        }
    }
}

// The fake's coherence model for the 2D engine: a copy whose source is still in the CCU is a stale read. Made by
// hand (the core never encodes one): a draw into a compressed target, then the 2D copy's packets with no flush between.
TEST(int6_the_fakes_coherence_model_sees_a_2d_read_of_colour_still_in_the_ccu) {
    Rig r;
    auto full = ubwcTarget(r, 64, 64), capture = ubwcTarget(r, 64, 64);
    if (full == nullptr || capture == nullptr) return;
    PassModes m(1, 1, 1);
    auto cb = r.queue->commandBuffer();
    RenderPass fp;
    fp.color0 = full.get();
    fp.load = LoadAction::kClear;
    render::Options so;
    so.gmem = false;
    CHECK(cb->draw(flatProgram(), fp, wholeDraw(6, 64, 64), Bindings{}, Bindings{}, so));
    // (the open pass's colour is in the CCU: a raw 2D copy appended now reads it before any tail)
    std::string why;
    auto tableBuf = newBuffer(*r.gpu, render::kTableBytes, &why);
    pm4::Stream raw;
    const bool encoded = tableBuf != nullptr &&
                         render::encodeBlit(raw, *full, 0, render::BlitRect{0, 0, 64, 64}, *capture, 0, render::BlitRect{0, 0, 64, 64}, false,
                                            tableBuf->gpuAddress(), static_cast<uint8_t*>(tableBuf->contents()), &why);
    CHECK(encoded);
    const uint32_t stale = r.fake->stats().staleBlitReads;
    if (encoded) CHECK(cb->appendRawForTesting(raw));
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(r.fake->stats().staleBlitReads > stale);
}

// HM_PASS_STATIC: a linear pass right after a compressed one, and a compressed one after that, carry their heads from
// the pass before -- whose RB_MRT_FLAG_BUFFER words and RB_RENDER_CNTL.FLAG_MRTS differ. Every such register is in the
// carried shadow (the head's plain type-4 writes), so each is written again where it differs: the fake faults on a
// FLAG_MRTS bit for a linear target and on a compressed target without its flag buffer, and sees neither.
TEST(int6_carried_heads_rewrite_the_flag_registers_between_compressed_and_linear_passes) {
    Rig r;
    auto u = ubwcTarget(r, 64, 64), u2 = ubwcTarget(r, 64, 64);
    if (u == nullptr || u2 == nullptr) return;
    auto l = target(r), l2 = target(r);
    PassModes m(1, 1, 1);
    const PassRun x = runPasses(r, {{u.get(), nullptr}, {l.get(), nullptr}, {u2.get(), nullptr}, {l2.get(), nullptr}, {u.get(), nullptr}});
    CHECK(x.status == CommandBuffer::kCompleted);
    CHECK_EQ(x.faults, 0u);
    CHECK_EQ(x.counts.headsCarried, 4u);
    CHECK_EQ(x.counts.ubwcPasses, 3u);
    CHECK_EQ(x.counts.ubwcSwitches, 4u);
    CHECK_EQ(x.stale, 0u);
    if (x.faults != 0) std::printf("       %s\n", r.fake->stats().lastFault.c_str());
    // the reverse order too, starting linear
    const PassRun y = runPasses(r, {{l.get(), nullptr}, {u.get(), nullptr}, {l2.get(), nullptr}});
    CHECK(y.status == CommandBuffer::kCompleted);
    CHECK_EQ(y.faults, 0u);
    CHECK_EQ(y.counts.headsCarried, 2u);
}

// HM_PASS_MERGE over a compressed target: a draw differing only by its store action joins the open sysmem pass (one
// pass, Store kept), the flags and blocks it wrote are tracked as the pass's, and the pass that samples it after gets
// the barrier with no stale read; without the switch it is two passes, the first ending lazily.
TEST(int6_a_compressed_pass_merges_across_store_actions_and_is_read_clean_after) {
    Rig r;
    auto u = ubwcTarget(r, 64, 64);
    if (u == nullptr) return;
    auto b = target(r);
    Sampler smp = nearestClamp();
    auto run = [&]() {
        const auto before = r.fake->stats();
        auto cb = r.queue->commandBuffer();
        render::Options o;
        o.gmem = false;
        RenderPass p;
        p.color0 = u.get();
        p.load = LoadAction::kClear;
        p.store = StoreAction::kStore;
        CHECK(cb->draw(flatProgram(), p, wholeDraw(3), Bindings{}, Bindings{}, o));
        p.load = LoadAction::kLoad;
        p.store = StoreAction::kDontCare;
        CHECK(cb->draw(flatProgram(), p, wholeDraw(6), Bindings{}, Bindings{}, o));
        RenderPass q;
        q.color0 = b.get();
        Bindings fsb;
        fsb.textures = {u.get()};
        fsb.samplers = {&smp};
        CHECK(cb->draw(texProgram(), q, wholeDraw(6), Bindings{}, fsb, o));
        cb->commit();
        cb->waitUntilCompleted();
        CHECK(cb->status() == CommandBuffer::kCompleted);
        const auto after = r.fake->stats();
        CHECK_EQ(after.faults, before.faults);
        CHECK_EQ(after.staleSamples, before.staleSamples);
        CHECK_EQ(after.ubwcDraws - before.ubwcDraws, 2u);
        return cb->counts();
    };
    {
        PassModes m(1, 1, 1);
        const auto c = run();
        CHECK_EQ(c.passes, 2u);
        CHECK_EQ(c.storeMerges, 1u);
        CHECK_EQ(c.ubwcPasses, 1u);
        CHECK_EQ(c.barriers, 1u);
    }
    {
        PassModes m(1, 1, 0);
        const auto c = run();
        CHECK_EQ(c.passes, 3u);
        CHECK_EQ(c.storeMerges, 0u);
        CHECK_EQ(c.ubwcPasses, 2u);
        CHECK_EQ(c.barriers, 1u);
    }
}

// HM_GMEM=auto after a lazily ended compressed pass: the tuner's GMEM pass (recorded both ways, dual) gets the full
// barrier before it begins -- its tiles load through the caches -- and ends with its full tail (never left out: a GMEM
// pass is not lazily ended), so the sysmem pass sampling it after needs no barrier and reads nothing stale.
TEST(int6_a_gmem_auto_pass_after_a_lazy_compressed_pass_is_fenced_on_both_sides) {
    PassModes m(1, 1, 1);
    Rig r;
    auto u = ubwcTarget(r, 64, 32);
    if (u == nullptr) return;
    auto t = target(r, 64, 32), out = target(r, 64, 32);
    Sampler smp = nearestClamp();
    Bindings fromU, fromT;
    fromU.textures = {u.get()};
    fromU.samplers = {&smp};
    fromT.textures = {t.get()};
    fromT.samplers = {&smp};
    uint32_t gmemRounds = 0;
    for (int round = 0; round < 4; round++) {
        const auto before = r.fake->stats();
        auto cb = r.queue->commandBuffer();
        cb->setGmemTuned(true);
        cb->setGmemAuto(true);
        cb->setGmemMaxTiles(8);
        RenderPass up, tp, op;
        up.color0 = u.get();
        up.load = LoadAction::kClear;
        tp.color0 = t.get();
        tp.load = LoadAction::kClear;
        op.color0 = out.get();
        op.load = LoadAction::kDontCare;
        CHECK(cb->draw(flatProgram(), up, wholeDraw(6, 64, 32), Bindings{}, Bindings{}));
        for (int i = 0; i < 8; i++) {
            CHECK(cb->draw(texProgram(), tp, wholeDraw(3 + 3 * i, 64, 32), Bindings{}, fromU));
            tp.load = LoadAction::kLoad;   // (one pass of 8 draws)
        }
        CHECK(cb->draw(texProgram(), op, wholeDraw(6, 64, 32), Bindings{}, fromT));
        cb->commit();
        cb->waitUntilCompleted();
        CHECK(cb->status() == CommandBuffer::kCompleted);
        const auto after = r.fake->stats();
        CHECK_EQ(after.faults, before.faults);
        CHECK_EQ(after.staleSamples, before.staleSamples);
        if (after.staleSamples != before.staleSamples) std::printf("       round %d: %s\n", round, after.lastStale.c_str());
        const auto c = cb->counts();
        CHECK_EQ(c.tailsSkipped, c.gmemPasses == 1 ? 1u : 2u);   // the compressed pass's; the GMEM pass's never
        CHECK(c.barriers >= 1u);
        if (c.gmemPasses == 1) {
            gmemRounds++;
            CHECK_EQ(c.barriers, 1u);       // before the GMEM pass; none before the pass reading its stored colour
            CHECK_EQ(c.ubwcGmemPasses, 0u);
        }
    }
    if (gmemRounds == 0) std::printf("       (auto kept every round in sysmem here: the GMEM half not exercised)\n");
}

// (redfin hm-trace) HM_TRACE=2: mode 1 names each draw and changes nothing the GPU runs (the same words as untraced);
// mode 2 adds one CP_EVENT_WRITE RB_DONE_TS with the TIMESTAMP bit after each sysmem draw, no wait for idle, and the
// GPU time each draw added is read back from the stamps (the fake's timestamps step with its packets)
TEST(a_traced_command_buffer_names_and_stamps_its_draws) {
    Rig r;
    auto t = target(r), u = target(r);
    RenderPass a, b;
    a.color0 = t.get();
    b.color0 = u.get();
    size_t plainWords = 0, namedWords = 0;
    {
        auto cb = r.queue->commandBuffer();
        cb->setProfile(true);
        CHECK(cb->draw(flatProgram(), a, wholeDraw(), Bindings{}, Bindings{}));
        CHECK(cb->draw(flatProgram(), a, wholeDraw(), Bindings{}, Bindings{}));
        plainWords = cb->streamWords();
    }
    {
        auto cb = r.queue->commandBuffer();
        cb->setProfile(true);
        cb->setTraceDraws(1);
        CHECK(cb->draw(flatProgram(), a, wholeDraw(), Bindings{}, Bindings{}));
        CHECK(cb->draw(flatProgram(), a, wholeDraw(), Bindings{}, Bindings{}));
        namedWords = cb->streamWords();
        cb->commit();
        cb->waitUntilCompleted();
        const auto d = cb->traceDraws();
        CHECK_EQ(d.size(), size_t(2));
        for (const auto& x : d) CHECK(!x.stamped && x.gpuUs < 0 && x.pass == 0 && !x.name.empty() && x.area[2] > 0);
    }
    CHECK_EQ(namedWords, plainWords);
    auto cb = r.queue->commandBuffer();
    cb->setProfile(true);
    cb->setGmem(false);   // (stamps in sysmem passes alone)
    cb->setTraceDraws(2);
    CHECK(cb->draw(flatProgram(), a, wholeDraw(), Bindings{}, Bindings{}));
    CHECK(cb->draw(flatProgram(), a, wholeDraw(), Bindings{}, Bindings{}));
    CHECK(cb->draw(flatProgram(), b, wholeDraw(), Bindings{}, Bindings{}));
    CHECK(cb->streamWords() > plainWords);
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kCompleted);
    const auto d = cb->traceDraws();
    CHECK_EQ(d.size(), size_t(3));
    if (d.size() == 3) {
        CHECK(d[0].stamped && d[1].stamped && d[2].stamped);
        CHECK_EQ(d[0].pass, 0u);
        CHECK_EQ(d[1].pass, 0u);
        CHECK_EQ(d[2].pass, 1u);
        CHECK(d[1].gpuUs > 0);   // (the second draw's stamp after the first's)
        CHECK(d[0].gpuUs >= 0 && d[2].gpuUs >= 0);
    }
    CHECK_EQ(r.fake->stats().faults, 0u);
}

// --- (ws-hm-cull) HM_CULL=1..3 and HM_DEADFILL=2 --------------------------------------------------------------------------

namespace {
// CoreAnimation's opaque rectangle as cullNote knows it: the vertex function named fixed_vert_lph_spc, attribute 0 a
// Float2 position at [[buffer(0)]] (tri_attr's 12-byte vertices), the transform the 64 bytes at [[buffer(1)]]
struct CullRig {
    Rig r;
    std::shared_ptr<Texture> t = target(r), t1 = target(r);
    RenderPass pass;
    render::Options o;
    std::vector<std::shared_ptr<Buffer>> keep;
    uint64_t base[8] = {};
    uint32_t drawsBefore = 0;
    CullRig() {
        pass.color0 = t.get();
        o.gmem = false;
        cullStats(base);
    }
    static Program lph(const char* label = "cover") {
        Program p = attrProgram();
        p.vs.k.name = "fixed_vert_lph_spc";
        p.name = label;
        return p;
    }
    // a rectangle in clip space (X0 Y0 X1 Y1) as two triangles sharing a diagonal, through the identity transform
    Bindings rect(float x0, float y0, float x1, float y1, uint32_t colour = 0xff0000ffu) {
        std::string why;
        auto vb = newBuffer(*r.gpu, 6 * 12, &why);
        auto mb = newBuffer(*r.gpu, 64, &why);
        CHECK(vb != nullptr && mb != nullptr);
        const float xy[6][2] = {{x0, y0}, {x1, y0}, {x0, y1}, {x1, y0}, {x1, y1}, {x0, y1}};
        uint8_t* v = static_cast<uint8_t*>(vb->contents());
        for (int i = 0; i < 6; i++) {
            memcpy(v + 12 * i, xy[i], 8);
            memcpy(v + 12 * i + 8, &colour, 4);
        }
        const float m[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        memcpy(mb->contents(), m, 64);
        keep.push_back(vb);
        keep.push_back(mb);
        Bindings b;
        b.buffers = {Binding{vb.get(), 0}, Binding{mb.get(), 0}};
        return b;
    }
    struct D {
        const Program* p;
        Bindings vs;
        Draw d;
        const RenderPass* pass = nullptr;
    };
    // the draws in one command buffer; the draws the fake ran
    uint32_t run(const std::vector<D>& draws) {
        drawsBefore = r.fake->stats().draws;
        auto cb = r.queue->commandBuffer();
        for (const D& x : draws) CHECK(cb->draw(*x.p, x.pass != nullptr ? *x.pass : pass, x.d, x.vs, Bindings{}, o));
        cb->commit();
        cb->waitUntilCompleted();
        CHECK(cb->status() == CommandBuffer::kCompleted);
        if (cb->status() != CommandBuffer::kCompleted) std::printf("       %s | %s\n", cb->error().c_str(), r.fake->stats().lastFault.c_str());
        CHECK_EQ(r.fake->stats().faults, 0u);
        return r.fake->stats().draws - drawsBefore;
    }
    uint64_t delta(int i) {
        uint64_t now[8];
        cullStats(now);
        const uint64_t d = now[i] - base[i];
        base[i] = now[i];
        return d;
    }
    void reset() { cullStats(base); }
};
struct CullEnv {
    explicit CullEnv(const char* level, const char* deadfill = nullptr) {
        setenv("HM_CULL", level, 1);
        if (deadfill != nullptr) setenv("HM_DEADFILL", deadfill, 1);
        render::reloadDrawEnvForTesting();
    }
    ~CullEnv() {
        unsetenv("HM_CULL");
        unsetenv("HM_DEADFILL");
        render::reloadDrawEnvForTesting();
    }
};
Draw scissored(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t n = 3) {
    Draw d = wholeDraw(n);
    d.scissor = Scissor{x, y, w, h};
    return d;
}
}  // namespace

// Off by default: a draw under a full-target opaque cover is drawn (HM_CULL unset, and 0)
TEST(cull_is_off_by_default) {
    CullRig c;
    const Program flat = flatProgram(), cover = CullRig::lph();
    CHECK_EQ(c.run({{&flat, {}, wholeDraw(3)}, {&cover, c.rect(-1, -1, 1, 1), wholeDraw(6)}}), 2u);
    CHECK_EQ(c.delta(0), 0u);
    CullEnv e("0");
    CHECK_EQ(c.run({{&flat, {}, wholeDraw(3)}, {&cover, c.rect(-1, -1, 1, 1), wholeDraw(6)}}), 2u);
    CHECK_EQ(c.delta(0), 0u);
}

// HM_CULL=1: a draw (any vertex function, its area the whole target) under a later full-target opaque rectangle is a
// CP_NOP: the fake runs one draw of two, no fault; counted as culled under a full cover with its 64x64 pixels. A draw
// after the cover, and the cover itself, stay. Two covers: the first cover and the draw under it both go.
TEST(cull1_drops_a_draw_under_a_later_full_target_cover) {
    CullRig c;
    CullEnv e("1");
    const Program flat = flatProgram(), cover = CullRig::lph();
    CHECK_EQ(c.run({{&flat, {}, wholeDraw(3)}, {&cover, c.rect(-1, -1, 1, 1), wholeDraw(6)}}), 1u);
    CHECK_EQ(c.delta(0), 1u);
    CHECK_EQ(c.delta(1), 64u * 64u);
    CHECK_EQ(c.delta(3), 1u);
    CHECK_EQ(c.run({{&cover, c.rect(-1, -1, 1, 1), wholeDraw(6)}, {&flat, {}, wholeDraw(3)}}), 2u);   // (after the cover: drawn)
    CHECK_EQ(c.delta(0), 0u);
    CHECK_EQ(c.run({{&flat, {}, wholeDraw(3)}, {&cover, c.rect(-1, -1, 1, 1), wholeDraw(6)}, {&cover, c.rect(-1, -1, 1, 1, 0xff00ff00u), wholeDraw(6)}}), 1u);
    CHECK_EQ(c.delta(0), 2u);
}

// Covers that must not cull: blended, a part of the target at level 1, a discarding fragment stage, a framebuffer
// fetch, a write mask short of all four channels, a cull mode, a second instance, a vertex function that is not fixed_vert_lph_spc (its pixels unknown), a transform that is not an axis-aligned 2D map, a
// rectangle that is not one (three vertices), and a cover of a pass with a depth attachment
TEST(cull_never_takes_a_cover_it_cannot_prove_opaque_and_whole) {
    CullRig c;
    CullEnv e("1");
    const Program flat = flatProgram();
    auto none = [&](const Program& cover, Bindings vs, Draw d, const char* what) {
        const uint32_t ran = c.run({{&flat, {}, wholeDraw(3)}, {&cover, vs, d}});
        CHECK_EQ(ran, 2u);
        const uint64_t culled = c.delta(0);
        CHECK_EQ(culled, 0u);
        if (ran != 2 || culled != 0) std::printf("       culled under: %s\n", what);
    };
    Program blended = CullRig::lph();
    blended.blend.enabled = true;
    blended.blend.srcRgb = blended.blend.srcAlpha = 4, blended.blend.dstRgb = blended.blend.dstAlpha = 5;
    none(blended, c.rect(-1, -1, 1, 1), wholeDraw(6), "a blended cover");
    none(CullRig::lph(), c.rect(-1, -1, 0, 1), wholeDraw(6), "half the target at level 1");
    Program kill = CullRig::lph();
    kill.fs.hasKill = 1;
    none(kill, c.rect(-1, -1, 1, 1), wholeDraw(6), "a discarding cover");
    // (a sample mask written: refused by the encoder, "no multisampling is served"; opaqueWrites refuses it too)
    Program fetch = CullRig::lph();
    fetch.fs.fbRead = 1;
    none(fetch, c.rect(-1, -1, 1, 1), wholeDraw(6), "a fetching cover");
    Program mask = CullRig::lph();
    mask.blend.writeMask = 0xe;
    none(mask, c.rect(-1, -1, 1, 1), wholeDraw(6), "a partial write mask");
    Draw culled = wholeDraw(6);
    culled.cullMode = 2;
    none(CullRig::lph(), c.rect(-1, -1, 1, 1), culled, "a cull mode");
    Draw twice = wholeDraw(6);
    twice.instanceCount = 2;
    none(CullRig::lph(), c.rect(-1, -1, 1, 1), twice, "two instances");
    Program other = CullRig::lph();
    other.vs.k.name = "fixed_vert_lph_gen";
    none(other, c.rect(-1, -1, 1, 1), wholeDraw(6), "another vertex function");
    Bindings skew = c.rect(-1, -1, 1, 1);
    float m[16] = {1, 0.5f, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    memcpy(skew.buffers[1].buffer->contents(), m, 64);
    none(CullRig::lph(), skew, wholeDraw(6), "a skewed transform");
    none(CullRig::lph(), c.rect(-1, -1, 1, 1), wholeDraw(3), "three vertices");
    Bindings far = c.rect(-1, -1, 1, 1);
    float mz[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 2, 1};   // (z 2: outside the clip volume)
    memcpy(far.buffers[1].buffer->contents(), mz, 64);
    none(CullRig::lph(), far, wholeDraw(6), "a cover outside the clip volume");
    // a pass with a depth attachment: never culled
    auto z = target(c.r, 64, 64, kTextureUsageRenderTarget, PixelFormat::kDepth32Float);
    RenderPass withDepth = c.pass;
    withDepth.depth = z.get();
    const Program cover = CullRig::lph();
    CHECK_EQ(c.run({{&flat, {}, wholeDraw(3), &withDepth}, {&cover, c.rect(-1, -1, 1, 1), wholeDraw(6), &withDepth}}), 2u);
    CHECK_EQ(c.delta(0), 0u);
}

// Draws that must not be culled under a full cover: one that writes an attachment the cover does not (tri_mrt into
// colours 0 and 1, the cover writes colour 0), one of another pass (another target), one counted into a visibility
// result, and one before the cover's pass opened (the cover's pass is another: the first closed with its tail)
TEST(cull_never_drops_a_draw_with_effects_the_cover_leaves) {
    CullRig c;
    CullEnv e("3");
    const Program flat = flatProgram(), cover = CullRig::lph();
    const Program mrt{kernels::tri_flat_vs_air, kernels::tri_mrt_fs_air, Linkage{}, "tri_mrt"};
    RenderPass two = c.pass;
    two.more[0].texture = c.t1.get();
    CHECK_EQ(c.run({{&mrt, {}, wholeDraw(3), &two}, {&cover, c.rect(-1, -1, 1, 1), wholeDraw(6), &two}}), 2u);
    CHECK_EQ(c.delta(0), 0u);
    // (and the flat one in the same two-attachment pass writes colour 0 alone: culled)
    CHECK_EQ(c.run({{&flat, {}, wholeDraw(3), &two}, {&cover, c.rect(-1, -1, 1, 1), wholeDraw(6), &two}}), 1u);
    CHECK_EQ(c.delta(0), 1u);
    RenderPass other;
    other.color0 = c.t1.get();
    CHECK_EQ(c.run({{&flat, {}, wholeDraw(3), &other}, {&cover, c.rect(-1, -1, 1, 1), wholeDraw(6)}}), 2u);
    CHECK_EQ(c.delta(0), 0u);
    std::string why;
    auto vis = newBuffer(*c.r.gpu, 64, &why);
    Draw counted = wholeDraw(3);
    counted.visibility = vis.get();
    counted.visibilityMode = 1;
    counted.visibilityReset = true;
    CHECK_EQ(c.run({{&flat, {}, counted}, {&cover, c.rect(-1, -1, 1, 1), wholeDraw(6)}}), 2u);
    CHECK_EQ(c.delta(0), 0u);
}

// HM_CULL=2: a cover of part of the target hides a draw whose pixels lie inside it -- known from its scissor (any
// vertex function) or from fixed_vert_lph_spc's vertices -- but not one that reaches past it (the whole target, a
// scissor one pixel wider, a rectangle one pixel past the cover's edge)
TEST(cull2_drops_a_draw_inside_a_part_cover_and_no_other) {
    CullRig c;
    CullEnv e("2");
    const Program flat = flatProgram(), cover = CullRig::lph(), small = CullRig::lph("small");
    // the cover: x -1..0 = pixels 0..31, the whole height
    CHECK_EQ(c.run({{&flat, {}, scissored(0, 0, 32, 64)}, {&cover, c.rect(-1, -1, 0, 1), wholeDraw(6)}}), 1u);
    CHECK_EQ(c.delta(0), 1u);
    CHECK_EQ(c.delta(4), 1u);
    CHECK_EQ(c.delta(1), 32u * 64u);
    CHECK_EQ(c.run({{&flat, {}, scissored(0, 0, 33, 64)}, {&cover, c.rect(-1, -1, 0, 1), wholeDraw(6)}}), 2u);
    CHECK_EQ(c.delta(0), 0u);
    CHECK_EQ(c.run({{&flat, {}, wholeDraw(3)}, {&cover, c.rect(-1, -1, 0, 1), wholeDraw(6)}}), 2u);
    CHECK_EQ(c.delta(0), 0u);
    // a small rectangle (pixels 8..15 x 8..15) inside the cover: culled
    CHECK_EQ(c.run({{&small, c.rect(-0.75f, -0.75f, -0.5f, -0.5f), wholeDraw(6)}, {&cover, c.rect(-1, -1, 0, 1), wholeDraw(6)}}), 1u);
    CHECK_EQ(c.delta(0), 1u);
    // (GPU-03) one that ends exactly on the cover's edge (pixels 24..31): culled (was kept: a pixel to spare each side)
    CHECK_EQ(c.run({{&small, c.rect(-0.25f, -0.75f, 0.0f, -0.5f), wholeDraw(6)}, {&cover, c.rect(-1, -1, 0, 1), wholeDraw(6)}}), 1u);
    CHECK_EQ(c.delta(0), 1u);
    // one whose edge is past the cover's by a sliver that reaches pixel 32's centre (x 0 + 17/32 pixel): drawn
    CHECK_EQ(c.run({{&small, c.rect(-0.25f, -0.75f, 17.0f / 32.0f / 32.0f, -0.5f), wholeDraw(6)}, {&cover, c.rect(-1, -1, 0, 1), wholeDraw(6)}}), 2u);
    CHECK_EQ(c.delta(0), 0u);
    // one past it by less than half a pixel (no pixel centre beyond the cover's edge): culled
    CHECK_EQ(c.run({{&small, c.rect(-0.25f, -0.75f, 0.25f / 32.0f, -0.5f), wholeDraw(6)}, {&cover, c.rect(-1, -1, 0, 1), wholeDraw(6)}}), 1u);
    CHECK_EQ(c.delta(0), 1u);
}

// (GPU-03) CoreAnimation's dirty-rectangle pass on the home screen (gpu03-prefix-live.log): four opaque fills of the
// dirty rectangle, then the wallpaper's first fill, a rectangle far larger than the target, scissored to that same
// rectangle. The wallpaper fill covers all four (exact pixel edges): three culled by the fourth fill, the fourth by it.
TEST(cull2_drops_dirty_rect_fills_under_a_scissored_whole_cover) {
    CullRig c;
    CullEnv e("2");
    const Program fill = CullRig::lph("fill"), wall = CullRig::lph("wallpaper");
    // the dirty rectangle: pixels 16..39 x 24..39 (x -0.5..0.25, y -0.25..0.25 in clip space: the same rows flipped or not)
    std::vector<CullRig::D> v;
    for (int i = 0; i < 4; i++) v.push_back({&fill, c.rect(-0.5f, -0.25f, 0.25f, 0.25f, 0xff000000u + uint32_t(i)), wholeDraw(6)});
    v.push_back({&wall, c.rect(-1.3f, -1.3f, 1.3f, 1.3f), scissored(16, 24, 24, 16, 6)});
    CHECK_EQ(c.run(v), 1u);
    CHECK_EQ(c.delta(0), 4u);
}

// (GPU-03) HM_GMEM_COVERED=1: a pass whose first draw is an opaque cover of the whole target is drawn in tiles even with
// GMEM off for the command buffer (HM_GMEM=0), and its target is not loaded into them (stored once a tile); the pass's
// later blended draws are tiled too. Not for a blended first draw, a cover of part of the target, or with the switch off.
TEST(gmem_covered_tiles_a_pass_whose_first_draw_covers_it_without_loading) {
    struct Env {
        explicit Env(const char* v) { setenv("HM_GMEM_COVERED", v, 1); }
        ~Env() { unsetenv("HM_GMEM_COVERED"); }
    };
    auto run = [](int firstKind, uint32_t* gmemPasses, FakeGpu::Stats* st) {
        CullRig c;
        c.o.gmem = true;
        Program cover = CullRig::lph("cover"), blend = CullRig::lph("layer");
        blend.blend.enabled = true;
        blend.blend.srcRgb = blend.blend.srcAlpha = 1;   // one, one-minus-source-alpha: CoreAnimation's source-over
        blend.blend.dstRgb = blend.blend.dstAlpha = 5;
        const uint64_t before = coveredPasses();
        auto cb = c.r.queue->commandBuffer();
        cb->setGmem(false);   // HM_GMEM=0
        const Program& first = firstKind == 1 ? blend : cover;
        const Bindings fb = firstKind == 2 ? c.rect(-1, -1, 0, 1) : c.rect(-1, -1, 1, 1);
        CHECK(cb->draw(first, c.pass, wholeDraw(6), fb, Bindings{}, c.o));
        CHECK(cb->draw(blend, c.pass, wholeDraw(6), c.rect(-0.5f, -0.5f, 0.5f, 0.5f), Bindings{}, c.o));
        CHECK(cb->draw(blend, c.pass, wholeDraw(6), c.rect(-1, -1, 1, 1), Bindings{}, c.o));
        cb->commit();
        cb->waitUntilCompleted();
        CHECK(cb->status() == CommandBuffer::kCompleted);
        *gmemPasses = cb->counts().gmemPasses;
        *st = c.r.fake->stats();
        CHECK_EQ(st->faults, 0u);
        return coveredPasses() - before;
    };
    uint32_t gp = 0;
    FakeGpu::Stats st;
    {
        Env e("1");
        render::reloadDrawEnvForTesting();
        CHECK(gmemCoveredOn());
        CHECK_EQ(run(0, &gp, &st), 1u);
        CHECK_EQ(gp, 1u);
        CHECK(st.tiles > 0);
        CHECK_EQ(st.tileLoads, 0u);            // the cover's attachment is not loaded
        CHECK_EQ(st.tileStores, st.tiles);     // and stored once a tile
        CHECK_EQ(st.draws, 3 * st.tiles);      // every draw replayed in every tile
        CHECK_EQ(run(1, &gp, &st), 0u);  // a blended first draw: sysmem
        CHECK_EQ(gp, 0u);
        CHECK_EQ(run(2, &gp, &st), 0u);  // a cover of half the target: sysmem
        CHECK_EQ(gp, 0u);
    }
    render::reloadDrawEnvForTesting();
    CHECK(!gmemCoveredOn());
    CHECK_EQ(run(0, &gp, &st), 0u);   // the switch off: sysmem, as HM_GMEM=0 says
    CHECK_EQ(gp, 0u);
}

// A reader between the victim and the cover that writes an attachment the cover leaves keeps the victim: tri_mrt into
// colours 0 and 1 with a framebuffer fetch (every level), or blending into colour 1 (levels 1-2; at 3 blending reads
// only colour 1, which the victim never wrote, so the victim goes). A fetching reader that writes only what the cover
// overwrites keeps nothing.
TEST(cull_keeps_a_draw_a_reader_in_between_may_carry_forward) {
    CullRig c;
    const Program flat = flatProgram(), cover = CullRig::lph();
    Program fetch{kernels::tri_flat_vs_air, kernels::tri_mrt_fs_air, Linkage{}, "tri_mrt_fetch"};
    fetch.fs.fbRead = 1;
    Program blend1{kernels::tri_flat_vs_air, kernels::tri_mrt_fs_air, Linkage{}, "tri_mrt_blend1"};
    blend1.moreBlend[0].enabled = true;
    blend1.moreBlend[0].srcRgb = blend1.moreBlend[0].srcAlpha = 4, blend1.moreBlend[0].dstRgb = blend1.moreBlend[0].dstAlpha = 5;
    RenderPass two = c.pass;
    two.more[0].texture = c.t1.get();
    for (const char* level : {"1", "2", "3"}) {
        CullEnv e(level);
        // (the cover goes over colour 0 only; the reader writes colour 1 too: the reader is never culled, the victim kept)
        CHECK_EQ(c.run({{&flat, {}, wholeDraw(3), &two}, {&fetch, {}, wholeDraw(3), &two}, {&cover, c.rect(-1, -1, 1, 1), wholeDraw(6), &two}}), 3u);
        CHECK_EQ(c.delta(0), 0u);
        CHECK(c.delta(5) >= 1u);
        const uint32_t ran = c.run({{&flat, {}, wholeDraw(3), &two}, {&blend1, {}, wholeDraw(3), &two}, {&cover, c.rect(-1, -1, 1, 1), wholeDraw(6), &two}});
        CHECK_EQ(ran, level[0] == '3' ? 2u : 3u);
        CHECK_EQ(c.delta(0), level[0] == '3' ? 1u : 0u);
        // a reader whose area does not meet the victim's (levels 2-3): the victim goes
        if (level[0] != '1') {
            CHECK_EQ(c.run({{&flat, {}, scissored(0, 0, 16, 64), &two}, {&fetch, {}, scissored(32, 0, 32, 64), &two}, {&cover, c.rect(-1, -1, 1, 1), wholeDraw(6), &two}}), 2u);
            CHECK_EQ(c.delta(0), 1u);
        }
    }
    // a fetching reader that writes colour 0 alone (the cover overwrites it): the victim and the reader both go
    CullEnv e("1");
    Program fetch0 = flatProgram();
    fetch0.fs.fbRead = 1;
    CHECK_EQ(c.run({{&flat, {}, wholeDraw(3)}, {&fetch0, {}, wholeDraw(3)}, {&cover, c.rect(-1, -1, 1, 1), wholeDraw(6)}}), 1u);
    CHECK_EQ(c.delta(0), 2u);
}

// HM_DEADFILL=2: CoreAnimation's full-screen fills differ in their colour, which is in their vertex bytes, so the old
// rule (HM_DEADFILL=1: the same geometry key) never took one back -- shown here -- while =2 takes the earlier back under
// the later full-target cover (the stream ends as one fill's), counted in fillsDropped and cullStats [6] [7]. Not for a
// cover of part of the target, nor a blended one.
TEST(deadfill2_takes_back_a_fill_under_a_full_target_cover_of_another_colour) {
    CullRig c;
    const Program fill = CullRig::lph("fill");
    auto run = [&](std::vector<CullRig::D> draws, uint32_t* dropped) {
        auto cb = c.r.queue->commandBuffer();
        for (const auto& x : draws) CHECK(cb->draw(*x.p, c.pass, x.d, x.vs, Bindings{}, c.o));
        *dropped = cb->counts().fillsDropped;
        const size_t words = cb->streamWords();
        cb->commit();
        cb->waitUntilCompleted();
        CHECK(cb->status() == CommandBuffer::kCompleted);
        CHECK_EQ(c.r.fake->stats().faults, 0u);
        return words;
    };
    uint32_t dropped = 0;
    const size_t one = run({{&fill, c.rect(-1, -1, 1, 1, 0xff000000u), wholeDraw(6)}}, &dropped);
    run({{&fill, c.rect(-1, -1, 1, 1, 0xff000000u), wholeDraw(6)}, {&fill, c.rect(-1, -1, 1, 1, 0xff383838u), wholeDraw(6)}}, &dropped);
    CHECK_EQ(dropped, 0u);   // (HM_DEADFILL=1, the default: the colours differ, the keys differ)
    {
        CullEnv e("0", "2");
        c.reset();
        const uint64_t before = fillsDropped();
        CHECK_EQ(run({{&fill, c.rect(-1, -1, 1, 1, 0xff000000u), wholeDraw(6)}, {&fill, c.rect(-1, -1, 1, 1, 0xff383838u), wholeDraw(6)}}, &dropped), one);
        CHECK_EQ(dropped, 1u);
        CHECK_EQ(fillsDropped(), before + 1);
        CHECK_EQ(c.delta(6), 1u);
        CHECK_EQ(c.delta(7), 64u * 64u);
        run({{&fill, c.rect(-1, -1, 1, 1, 0xff000000u), wholeDraw(6)}, {&fill, c.rect(-1, -1, 0, 1, 0xff383838u), wholeDraw(6)}}, &dropped);
        CHECK_EQ(dropped, 0u);
        Program blended = CullRig::lph("blended");
        blended.blend.enabled = true;
        blended.blend.srcRgb = blended.blend.srcAlpha = 4, blended.blend.dstRgb = blended.blend.dstAlpha = 5;
        run({{&fill, c.rect(-1, -1, 1, 1, 0xff000000u), wholeDraw(6)}, {&blended, c.rect(-1, -1, 1, 1, 0xff383838u), wholeDraw(6)}}, &dropped);
        CHECK_EQ(dropped, 0u);
    }
    // with HM_CULL=1 and HM_DEADFILL=2 together: the take-back happens first, and its cull note goes with it
    CullEnv e("1", "2");
    c.reset();
    const Program flat = flatProgram();
    CHECK_EQ(c.run({{&flat, {}, wholeDraw(3)}, {&fill, c.rect(-1, -1, 1, 1, 0xff000000u), wholeDraw(6)}, {&fill, c.rect(-1, -1, 1, 1, 0xff383838u), wholeDraw(6)}}), 1u);
    CHECK_EQ(c.delta(6), 2u);   // (the flat draw is the held one when the first fill comes: taken back too)
    CHECK_EQ(c.delta(0), 0u);
}


TEST(a_pass_of_fetching_draws_weighs_more_toward_gmem) {
    Rig r;
    auto t = target(r);
    RenderPass a;
    a.color0 = t.get();
    const Program fb{kernels::tri_flat_vs_air, kernels::tri_fb_fs_air, Linkage{}, "tri_fb"};
    for (const auto& [plain, fetching, off, want] :
         {std::tuple<int, int, bool, uint32_t>{35, 12, false, 1}, {35, 0, false, 0}, {35, 12, true, 0}, {7, 2, false, 1}, {7, 2, true, 0}, {9, 0, false, 0}}) {
        auto cb = r.queue->commandBuffer();
        cb->setGmemMinDraws(56);
        cb->setGmemOff(CommandBuffer::kGmemAlwaysDual | (off ? CommandBuffer::kGmemFetchWeight : 0u));
        for (int i = 0; i < plain + fetching; i++) CHECK(cb->draw(i >= plain ? fb : flatProgram(), a, wholeDraw(6), Bindings{}, Bindings{}));
        cb->commit();
        cb->waitUntilCompleted();
        CHECK(cb->status() == CommandBuffer::kCompleted);
        CHECK_EQ(cb->counts().gmemPasses, want);
    }
    CHECK_EQ(r.fake->stats().faults, 0u);
}

TEST(a_pass_whose_like_was_heavy_is_recorded_for_tiles_alone) {
    for (const bool off : {false, true}) {
        Rig r;
        auto t = target(r);
        RenderPass a;
        a.color0 = t.get();
        for (const auto& [draws, straight, want] :
             {std::tuple<int, bool, uint32_t>{10, false, 1}, {10, true, 1}, {3, true, 1}, {3, false, 0}}) {
            auto cb = r.queue->commandBuffer();
            cb->setGmemMinDraws(8);
            if (off) cb->setGmemOff(CommandBuffer::kGmemAlwaysDual);
            CHECK(cb->draw(flatProgram(), a, wholeDraw(6), Bindings{}, Bindings{}));
            CHECK_EQ(cb->streamWords() != 0, straight && !off);
            for (int i = 1; i < draws; i++) CHECK(cb->draw(flatProgram(), a, wholeDraw(6), Bindings{}, Bindings{}));
            cb->commit();
            cb->waitUntilCompleted();
            CHECK(cb->status() == CommandBuffer::kCompleted);
            CHECK_EQ(cb->counts().gmemPasses, off && draws < 8 ? 0u : want);
        }
        CHECK_EQ(r.fake->stats().faults, 0u);
    }
}

TEST(gmem_is_shared_among_the_attachments_a_passs_like_touched) {
    Rig r;
    const Program mrt{kernels::tri_flat_vs_air, kernels::tri_mrt_fs_air, Linkage{}, "tri_mrt"};
    const Program flat = flatProgram();
    {
        auto t = target(r, 828, 1792, kTextureUsageRenderTarget | kTextureUsageRead, PixelFormat::kBGRA8Unorm);
        auto u = target(r, 828, 1792, kTextureUsageRenderTarget | kTextureUsageRead, PixelFormat::kRGBA16Float);
        auto w = target(r, 828, 1792, kTextureUsageRenderTarget | kTextureUsageRead, PixelFormat::kR32Float);
        RenderPass a;
        a.color0 = t.get();
        a.more[0].texture = u.get();
        a.more[1].texture = w.get();
        const uint32_t whole[4] = {0, 0, 827, 1791};
        render::GmemPlan all, two;
        CHECK(render::gmemPlan(a, &all, nullptr) && render::gmemPlan(a, &two, nullptr, 3));
        CHECK(all.unplanned == 0 && two.unplanned == 4);
        render::gmemShare(&all, 3);
        render::gmemShare(&two, 3);
        CHECK(render::gmemTiles(&all, whole) && render::gmemTiles(&two, whole));
        CHECK(all.tiles() == 56 && all.binH == 32);
        CHECK(two.tiles() == 38 && two.binH == 48);
        CHECK(two.room[0] >= two.binW * two.binH * 4 && two.room[1] >= two.binW * two.binH * 8 && two.base[0] + two.room[0] <= two.base[1]);
    }
    auto t = target(r, 1125, 2436, kTextureUsageRenderTarget | kTextureUsageRead, PixelFormat::kBGRA8Unorm);
    auto u = target(r, 1125, 2436, kTextureUsageRenderTarget | kTextureUsageRead, PixelFormat::kRGBA16Float);
    auto w = target(r, 1125, 2436, kTextureUsageRenderTarget | kTextureUsageRead, PixelFormat::kR32Float);
    fillCoords(*t);
    fillCoords(*u, 0x80000000u);
    fillCoords(*w, 0x40000000u);
    RenderPass a;
    a.color0 = t.get();
    a.more[0].texture = u.get();
    a.more[0].load = LoadAction::kLoad;
    a.more[1].texture = w.get();
    a.more[1].load = LoadAction::kLoad;
    uint32_t tilesBefore = 0;
    auto frame = [&](std::initializer_list<const Program*> draws, uint32_t gmemOff) {
        auto cb = r.queue->commandBuffer();
        cb->setGmemMinDraws(1);
        cb->setGmemOff(gmemOff);
        for (const Program* p : draws) CHECK(cb->draw(*p, a, wholeDraw(3, 1125, 2436), Bindings{}, Bindings{}));
        cb->commit();
        cb->waitUntilCompleted();
        CHECK(cb->status() == CommandBuffer::kCompleted);
        const auto s = r.fake->stats();
        CHECK_EQ(s.faults, 0u);
        const uint32_t tiles = s.tiles - tilesBefore;
        tilesBefore = s.tiles;
        return std::make_pair(cb->counts(), tiles);
    };
    auto [c1, tiles1] = frame({&mrt, &mrt}, 0);
    auto [c2, tiles2] = frame({&mrt, &mrt}, 0);
    CHECK(c1.gmemPasses == 1 && c2.gmemPasses == 1 && c2.passes == 1);
    CHECK_EQ(tiles1, 102u);
    CHECK_EQ(tiles2, 78u);
    auto [c3, tiles3] = frame({&mrt, &mrt}, CommandBuffer::kGmemNoLikely);
    CHECK_EQ(tiles3, 102u);
    for (uint32_t i = 0; i < CommandQueue::kLikelyTimes; i++) frame({&flat, &flat}, 0);
    auto [c4, tiles4] = frame({&flat, &mrt, &mrt}, 0);
    CHECK_EQ(c4.passes, 2u);
    CHECK_EQ(c4.gmemPasses, 2u);
    auto [c5, tiles5] = frame({&flat, &mrt, &mrt}, 0);
    CHECK_EQ(c5.passes, 1u);
    CHECK_EQ(tiles5, 78u);
    CHECK_EQ(coordsWrong(*t), 0u);
    CHECK_EQ(coordsWrong(*u, 0x80000000u), 0u);
    CHECK_EQ(coordsWrong(*w, 0x40000000u), 0u);
    (void)tiles4;
}


TEST(a_pass_on_a_recycled_record_starts_as_a_new_one) {
    Rig r;
    auto t = target(r), u = target(r);
    RenderPass a, b;
    a.color0 = t.get();
    b.color0 = u.get();
    size_t fresh[2] = {}, after[2] = {};
    for (int dedup = 0; dedup < 2; dedup++) {
        render::Options o;
        o.dedupRegs = dedup != 0;
        o.gmem = false;
        {
            auto cb = r.queue->commandBuffer();
            const size_t at0 = cb->streamWords();
            CHECK(cb->draw(flatProgram(), a, wholeDraw(), Bindings{}, Bindings{}, o));
            fresh[dedup] = cb->streamWords() - at0;
            cb->commit();
            cb->waitUntilCompleted();
            CHECK(cb->status() == CommandBuffer::kCompleted);
        }
        {
            auto cb = r.queue->commandBuffer();
            CHECK_EQ(cb->streamWords(), 0u);
            CHECK(cb->draw(flatProgram(), b, wholeDraw(), Bindings{}, Bindings{}, o));
            RenderPass clr = b;
            clr.load = LoadAction::kClear;
            CHECK(cb->clear(clr, o));
            const size_t at1 = cb->streamWords();
            CHECK(cb->draw(flatProgram(), a, wholeDraw(), Bindings{}, Bindings{}, o));
            after[dedup] = cb->streamWords() - at1;
            cb->commit();
            cb->waitUntilCompleted();
            CHECK(cb->status() == CommandBuffer::kCompleted);
        }
    }
    CHECK(fresh[1] < fresh[0]);
    CHECK_EQ(after[0] - after[1], fresh[0] - fresh[1]);
    CHECK_EQ(r.fake->stats().faults, 0u);
}


TEST(a_gmem_pass_of_more_draw_words_than_one_ib2_counts_runs_every_draw) {
    Rig r;
    auto t = target(r);
    RenderPass a;
    a.color0 = t.get();
    constexpr uint32_t kDraws = 48000;
    const uint32_t before = r.fake->stats().draws;
    auto cb = r.queue->commandBuffer();
    bool recorded = true;
    for (uint32_t i = 0; i < kDraws; i++) recorded = cb->draw(flatProgram(), a, wholeDraw(), Bindings{}, Bindings{}) && recorded;
    CHECK(recorded);
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kCompleted);
    const auto s = r.fake->stats();
    CHECK_EQ(s.faults, 0u);
    CHECK(cb->counts().gmemPasses == 1 && s.tiles == 1);
    CHECK_EQ(s.draws - before, kDraws);
}

// (redfin memless) HM_MEMLESS: a memoryless attachment in a GMEM pass. CoreAnimation's composite draws into the screen
// and a memoryless second target; the plug-in gives the first draw the descriptor's load (DontCare) and the later draws
// a Load, and an Unknown store action is a Store. HM_MEMLESS=0: the memoryless one is stored like any other (its
// memory written every tile); 1: once its encoder has ended, it is neither loaded nor stored -- the screen alone is.
namespace {
struct MemlessEnv {
    explicit MemlessEnv(const char* v) {
        if (v != nullptr) setenv("HM_MEMLESS", v, 1); else unsetenv("HM_MEMLESS");
        render::reloadMemlessForTesting();
    }
    ~MemlessEnv() {
        unsetenv("HM_MEMLESS");
        render::reloadMemlessForTesting();
    }
};
}  // namespace

TEST(memless_a_memoryless_attachment_lives_in_the_tiles_alone) {
    const Program mrt{kernels::tri_flat_vs_air, kernels::tri_mrt_fs_air, Linkage{}, "tri_mrt"};
    for (int mode = 0; mode < 2; mode++) {
        MemlessEnv env(mode ? "1" : "0");
        Rig r;
        auto t = target(r, 1125, 2436, kTextureUsageRenderTarget | kTextureUsageRead, PixelFormat::kBGRA8Unorm);
        auto u = target(r, 1125, 2436, kTextureUsageRenderTarget | kTextureUsageRead, PixelFormat::kBGRA8Unorm);
        u->setMemoryless(true);
        fillCoords(*t);
        fillCoords(*u, 0x80000000u);
        RenderPass a;
        a.color0 = t.get();
        a.more[0].texture = u.get();
        a.more[0].load = LoadAction::kDontCare;
        a.more[0].store = StoreAction::kStore;
        render::GmemPlan p;
        CHECK(render::gmemPlan(a, &p, nullptr));
        auto cb = r.queue->commandBuffer();
        CHECK(cb->draw(mrt, a, wholeDraw(3, 1125, 2436), Bindings{}, Bindings{}));
        a.more[0].load = LoadAction::kLoad;   // (the plug-in's: the later draws load what the first left)
        CHECK(cb->draw(mrt, a, wholeDraw(3, 1125, 2436), Bindings{}, Bindings{}));
        cb->encoderEnd();
        cb->commit();
        cb->waitUntilCompleted();
        CHECK(cb->status() == CommandBuffer::kCompleted);
        const auto s = r.fake->stats();
        CHECK_EQ(s.faults, 0u);
        CHECK_EQ(cb->counts().gmemPasses, 1u);
        CHECK_EQ(s.tiles, p.tiles());
        CHECK_EQ(s.tileLoads, p.tiles());                     // the screen alone, in either mode (the first draw's DontCare)
        CHECK_EQ(s.tileStores, (mode ? 1u : 2u) * p.tiles());  // the memoryless one's stores gone with HM_MEMLESS=1
        CHECK_EQ(coordsWrong(*t), 0u);
        if (mode) CHECK_EQ(coordsWrong(*u, 0x80000000u), 0u);   // (its memory untouched)
    }
}

// A pass split inside its encoder (here a copy between its draws closes the GMEM pass) keeps what the memoryless
// attachment holds for the draws after the split: the first part stores it, the second loads it back (the plug-in's
// Load), and only the end of the encoder lets it go. Without the encoder's end (a pass closed by the commit of a buffer
// whose encoder never said so) it is stored as before.
TEST(memless_a_pass_split_inside_its_encoder_keeps_the_memoryless_attachment) {
    const Program mrt{kernels::tri_flat_vs_air, kernels::tri_mrt_fs_air, Linkage{}, "tri_mrt"};
    MemlessEnv env("1");
    for (int ended = 0; ended < 2; ended++) {
        Rig r;
        auto t = target(r, 1125, 2436, kTextureUsageRenderTarget | kTextureUsageRead, PixelFormat::kBGRA8Unorm);
        auto u = target(r, 1125, 2436, kTextureUsageRenderTarget | kTextureUsageRead, PixelFormat::kBGRA8Unorm);
        auto x = target(r, 64, 64, kTextureUsageRenderTarget | kTextureUsageRead, PixelFormat::kBGRA8Unorm);
        auto y = target(r, 64, 64, kTextureUsageRenderTarget | kTextureUsageRead, PixelFormat::kBGRA8Unorm);
        u->setMemoryless(true);
        fillCoords(*t);
        RenderPass a;
        a.color0 = t.get();
        a.more[0].texture = u.get();
        a.more[0].load = LoadAction::kDontCare;
        a.more[0].store = StoreAction::kDontCare;
        render::GmemPlan p;
        CHECK(render::gmemPlan(a, &p, nullptr));
        auto cb = r.queue->commandBuffer();
        CHECK(cb->draw(mrt, a, wholeDraw(3, 1125, 2436), Bindings{}, Bindings{}));
        CHECK(cb->blit(*x, 0, render::BlitRect{0, 0, 16, 16}, *y, 0, render::BlitRect{0, 0, 16, 16}, false));   // (the split)
        a.more[0].load = LoadAction::kLoad;
        CHECK(cb->draw(mrt, a, wholeDraw(3, 1125, 2436), Bindings{}, Bindings{}));
        if (ended) cb->encoderEnd();
        cb->commit();
        cb->waitUntilCompleted();
        CHECK(cb->status() == CommandBuffer::kCompleted);
        const auto s = r.fake->stats();
        CHECK_EQ(s.faults, 0u);
        CHECK_EQ(cb->counts().gmemPasses, 2u);
        CHECK_EQ(s.tiles, 2 * p.tiles());
        // part 1: the screen loaded, both stored (the split); part 2: both loaded, the screen stored, and the memoryless
        // one too unless the encoder ended
        CHECK_EQ(s.tileLoads, 3 * p.tiles());
        CHECK_EQ(s.tileStores, (ended ? 3u : 4u) * p.tiles());
        CHECK_EQ(coordsWrong(*t), 0u);
    }
}

// HM_MEMLESS's mask: memoryless single-sampled one-level 2D colour attachments alone
TEST(memless_attachments_are_the_single_sampled_2d_ones_said_memoryless) {
    Rig r;
    auto t = target(r, 64, 64);
    auto u = target(r, 64, 64);
    RenderPass a;
    a.color0 = t.get();
    a.more[2].texture = u.get();
    CHECK_EQ(render::memlessAttachments(a), 0u);
    u->setMemoryless(true);
    CHECK_EQ(render::memlessAttachments(a), 8u);
    t->setMemoryless(true);
    CHECK_EQ(render::memlessAttachments(a), 9u);
}

// HM_MEMLESS's bins: a memoryless attachment the pass at that place did not touch last time is left out of them (half
// the bytes a pixel for CoreAnimation's two screens: fewer, taller bins). The first time (nothing known) the core's
// own rule leaves it out as well (upstream 0461aebe1: an attachment the pass's draws do not touch has no bin), so every
// frame is lean until a draw writes it; that draw ends the lean pass, and the part after has it in its bins.
TEST(memless_an_untouched_memoryless_attachment_takes_no_bins) {
    const Program mrt{kernels::tri_flat_vs_air, kernels::tri_mrt_fs_air, Linkage{}, "tri_mrt"};
    MemlessEnv env("1");
    Rig r;
    auto t = target(r, 1125, 2436, kTextureUsageRenderTarget | kTextureUsageRead, PixelFormat::kBGRA8Unorm);
    auto u = target(r, 1125, 2436, kTextureUsageRenderTarget | kTextureUsageRead, PixelFormat::kBGRA8Unorm);
    u->setMemoryless(true);
    fillCoords(*t);
    RenderPass a;
    a.color0 = t.get();
    a.more[0].texture = u.get();
    a.more[0].load = LoadAction::kDontCare;
    render::GmemPlan full, lean;
    CHECK(render::gmemPlan(a, &full, nullptr));
    CHECK(render::gmemPlan(a, &lean, nullptr, ~0u, 2));
    CHECK(lean.skip == 2 && lean.bpp[1] == 0 && lean.tiles() < full.tiles());
    uint32_t tiles = 0;
    for (int frame = 0; frame < 3; frame++) {
        auto cb = r.queue->commandBuffer();
        RenderPass b = a;
        CHECK(cb->draw(flatProgram(), b, wholeDraw(3, 1125, 2436), Bindings{}, Bindings{}));
        b.more[0].load = LoadAction::kLoad;
        CHECK(cb->draw(flatProgram(), b, wholeDraw(3, 1125, 2436), Bindings{}, Bindings{}));
        if (frame == 2) CHECK(cb->draw(mrt, b, wholeDraw(3, 1125, 2436), Bindings{}, Bindings{}));   // (writes it after all)
        cb->encoderEnd();
        cb->commit();
        cb->waitUntilCompleted();
        CHECK(cb->status() == CommandBuffer::kCompleted);
        CHECK_EQ(r.fake->stats().faults, 0u);
        const uint32_t now = r.fake->stats().tiles - tiles;
        tiles = r.fake->stats().tiles;
        if (frame == 0) CHECK(cb->counts().gmemPasses == 1 && now == lean.tiles());
        if (frame == 1) CHECK(cb->counts().gmemPasses == 1 && now == lean.tiles());
        if (frame == 2) CHECK(cb->counts().gmemPasses == 2 && now == lean.tiles() + full.tiles());
    }
    CHECK_EQ(coordsWrong(*t), 0u);
}

// A memoryless texture read as one (here a copy's source) is memory from then on: its passes store it again
TEST(memless_a_memoryless_texture_read_as_a_texture_is_kept_in_memory) {
    MemlessEnv env("1");
    Rig r;
    auto u = target(r, 64, 64);
    auto v = target(r, 64, 64);
    u->setMemoryless(true);
    auto cb = r.queue->commandBuffer();
    CHECK(cb->blit(*u, 0, render::BlitRect{0, 0, 16, 16}, *v, 0, render::BlitRect{0, 0, 16, 16}, false));
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(!u->memoryless());
}

// (GPU-01) binning with HM_MEMLESS's lean bins: the untouched memoryless attachment takes no bin, the pass is binned
// over the lean plan's tiles, and a draw that writes it after all splits the pass into a binned lean part and a binned
// full part
TEST(gpu01_a_binned_pass_keeps_the_lean_memoryless_bins) {
    const Program mrt{kernels::tri_flat_vs_air, kernels::tri_mrt_fs_air, Linkage{}, "tri_mrt"};
    MemlessEnv env("1");
    Rig r;
    auto t = target(r, 1125, 2436, kTextureUsageRenderTarget | kTextureUsageRead, PixelFormat::kBGRA8Unorm);
    auto u = target(r, 1125, 2436, kTextureUsageRenderTarget | kTextureUsageRead, PixelFormat::kBGRA8Unorm);
    u->setMemoryless(true);
    fillCoords(*t);
    RenderPass a;
    a.color0 = t.get();
    a.more[0].texture = u.get();
    a.more[0].load = LoadAction::kDontCare;
    render::GmemPlan full, lean;
    CHECK(render::gmemPlan(a, &full, nullptr));
    CHECK(render::gmemPlan(a, &lean, nullptr, ~0u, 2));
    render::Options o;
    o.gmemBinning = true;
    for (int frame = 0; frame < 2; frame++) {
        const auto before = r.fake->stats();
        auto cb = r.queue->commandBuffer();
        for (int i = 0; i < 4; i++) CHECK(cb->draw(flatProgram(), a, wholeDraw(3, 1125, 2436), Bindings{}, Bindings{}, o));
        if (frame == 1) CHECK(cb->draw(mrt, a, wholeDraw(3, 1125, 2436), Bindings{}, Bindings{}, o));
        cb->encoderEnd();
        cb->commit();
        cb->waitUntilCompleted();
        CHECK(cb->status() == CommandBuffer::kCompleted);
        const auto s = r.fake->stats();
        CHECK_EQ(s.faults, 0u);
        if (s.faults) std::printf("       %s\n", s.lastFault.c_str());
        const uint32_t tiles = s.tiles - before.tiles, bins = s.binData - before.binData;
        if (frame == 0) CHECK(cb->counts().binnedPasses == 1 && tiles == lean.tiles() && bins == lean.tiles());
        if (frame == 1) CHECK(cb->counts().binnedPasses == 2 && tiles == lean.tiles() + full.tiles() && bins == tiles);
    }
    CHECK_EQ(coordsWrong(*t), 0u);
}

// (DSP-14) Rotated 'b3a8' (RGB10A8_2P_XR10) framebuffer blit: drawn (RGBA16Float 64x16) -> upright ('b3a8' 16x64,
// rotation 3) writes plane 0 XR10 codes and plane 1 A8 alpha via companion + xrWriteBack, and the reverse blit reads
// them back cleanly.
TEST(dsp14_b3a8_two_plane_surface_rotated_blit_writes_and_reads_xr_and_alpha) {
    CommandBuffer::setXrGpuForTesting(0);
    struct Back { ~Back() { CommandBuffer::setXrGpuForTesting(-1); } } back;
    Rig r;
    r.fake->addSurface(71, 16, 64, 64, 0x62336138u, 0, 2);   // 'b3a8' 16x64 (plane 0: 64*64=4096, plane 1 at +4096)
    TextureDesc du;
    du.format = PixelFormat::kRGB10A8_2P_XR10;
    du.width = 16;
    du.height = 64;
    du.usage = kTextureUsageRead | kTextureUsageRenderTarget;
    const Texture::SurfacePlane alphaPlane{4096, 64};
    std::string why;
    auto upright = Texture::wrapSurface(*r.gpu, 71, du, &why, &alphaPlane);
    CHECK(upright != nullptr);
    if (upright == nullptr) { std::printf("       %s\n", why.c_str()); return; }

    auto drawn = target(r, 64, 16, kTextureUsageRead | kTextureUsageRenderTarget, PixelFormat::kRGBA16Float);
    auto cb0 = clearOnce(r, clearPass(drawn.get(), 0.25, 0.5, 1.0, 0.5));
    CHECK(cb0->status() == CommandBuffer::kCompleted);

    render::Options rot3;
    rot3.rotate2d = 3;
    auto cb1 = r.queue->commandBuffer();
    CHECK(cb1->blit(*drawn, 0, render::BlitRect{0, 0, 64, 16}, *upright, 0, render::BlitRect{0, 0, 16, 64}, false, rot3));
    cb1->commit();
    cb1->waitUntilCompleted();
    CHECK(cb1->status() == CommandBuffer::kCompleted);

    // Plane 0: R=0.25->512, G=0.5->639, B=1.0->894; Plane 1: A=0.5->128
    const uint32_t word = 894u | (639u << 10) | (512u << 20);
    uint8_t want[4];
    memcpy(want, &word, 4);
    CHECK(allPixels(*upright, want, 4));
    const uint8_t* aPlane = static_cast<const uint8_t*>(upright->buffer()->contents()) + alphaPlane.offset;
    uint32_t badA = 0;
    for (uint32_t y = 0; y < 64; y++) {
        for (uint32_t x = 0; x < 16; x++) {
            const int diff = int(aPlane[y * alphaPlane.rowBytes + x]) - 128;
            if (diff < -1 || diff > 1) badA++;
        }
    }
    CHECK_EQ(badA, 0u);

    // Reverse rotated blit: upright ('b3a8' 16x64) -> drawn2 (RGBA16Float 64x16, rotation 1)
    auto drawn2 = target(r, 64, 16, kTextureUsageRead | kTextureUsageRenderTarget, PixelFormat::kRGBA16Float);
    render::Options rot1;
    rot1.rotate2d = 1;
    auto cb2 = r.queue->commandBuffer();
    CHECK(cb2->blit(*upright, 0, render::BlitRect{0, 0, 16, 64}, *drawn2, 0, render::BlitRect{0, 0, 64, 16}, false, rot1));
    cb2->commit();
    cb2->waitUntilCompleted();
    CHECK(cb2->status() == CommandBuffer::kCompleted);
    const uint16_t* px = static_cast<const uint16_t*>(drawn2->contents());
    // Quantized round-trip: (512-384)/510=0.25098 (0x3404), (639-384)/510=0.5 (0x3800), (894-384)/510=1.0 (0x3c00), 128/255=0.50196 (0x3804)
    CHECK_EQ(px[0], 0x3404u);
    CHECK_EQ(px[1], 0x3800u);
    CHECK_EQ(px[2], 0x3c00u);
    CHECK_EQ(px[3], 0x3804u);
    CHECK_EQ(r.fake->stats().faults, 0u);
}

// (DSP-14) Per-Gpu YCbCr decoded copy pool reuses the same RGBA16Unorm BO across distinct P010 wrapper textures
// (HDRProcessing creates a fresh MTLTexture per frame).
TEST(dsp14_p010_two_plane_surface_ycbcr_copy_pool_reuses_bo) {
    Rig r;
    r.fake->addSurface(72, 64, 16, 128, 0x78343230u, 0, 2);   // 'x420' 64x16 P010 (Y: 2048 B, UV at 2048: 1024 B)
    Texture::Ycbcr yc;
    yc.lumaOffset = 0;
    yc.lumaRow = 128;
    yc.chromaOffset = 2048;
    yc.chromaRow = 128;
    yc.matrix = 2;
    yc.full = false;
    yc.planes = 2;

    uint64_t addr1 = 0;
    {
        std::string why;
        auto t1 = Texture::wrapSurfaceYcbcr(*r.gpu, 72, 64, 16, yc, &why);
        CHECK(t1 != nullptr);
        if (t1 == nullptr) return;
        bool dec = false;
        uint64_t gen = 0;
        auto c1 = t1->ycbcrCopyFor(*r.gpu, &dec, &gen, &why);
        CHECK(c1 != nullptr && dec);
        if (c1 == nullptr) return;
        addr1 = c1->gpuAddress();
        CHECK(addr1 != 0);
    }
    // t1 and c1 dropped -> c1 recycled into gYcPool
    std::string why;
    auto t2 = Texture::wrapSurfaceYcbcr(*r.gpu, 72, 64, 16, yc, &why);
    CHECK(t2 != nullptr);
    if (t2 == nullptr) return;
    bool dec2 = false;
    uint64_t gen2 = 0;
    auto c2 = t2->ycbcrCopyFor(*r.gpu, &dec2, &gen2, &why);
    CHECK(c2 != nullptr && dec2);
    if (c2 == nullptr) return;
    CHECK_EQ(c2->gpuAddress(), addr1);
}

// (DSP-14) RB-accelerated P010 -> RGBA16Unorm unpack (TP L1 R16Unorm+RG16Unorm reads + RB CCU draw at THREAD128):
// verifies compilation, linkage, TP/RB PM4 emission on FakeGpu with 0 faults, and that ycbcrDecodeDeferred uses the
// RB draw path (not compute dispatch) for even-sized 64-byte-aligned P010 surfaces.
TEST(dsp14_p010_two_plane_surface_rb_draw_encodes_cleanly) {
    if (!hasCompiler()) return;
    Rig r;
    const uint32_t W = 64, H = 16;
    r.fake->addSurface(73, W, H, 128, 0x78343230u, 0, 2);   // 'x420' 64x16 P010: Y=2048 B at 0, UV=1024 B at 2048
    Texture::Ycbcr yc;
    yc.lumaOffset = 0;
    yc.lumaRow = 128;
    yc.chromaOffset = 2048;
    yc.chromaRow = 128;
    yc.matrix = 2;
    yc.full = false;
    yc.planes = 2;
    std::string why;
    auto t = Texture::wrapSurfaceYcbcr(*r.gpu, 73, W, H, yc, &why);
    CHECK(t != nullptr);
    if (t == nullptr) { std::printf("       %s\n", why.c_str()); return; }

    auto out = target(r, W, H, kTextureUsageRead | kTextureUsageRenderTarget, PixelFormat::kRGBA8Unorm);
    const Program prog{kernels::tri_color_vs_air, kernels::tri_tex_fs_air, Linkage{}, "tri_tex"};
    Bindings fsb;
    fsb.textures = {t.get()};
    const auto before = r.fake->stats();
    auto cb = r.queue->commandBuffer();
    CHECK(cb->draw(prog, clearPass(out.get(), 0, 0, 0, 1), wholeDraw(6, W, H), Bindings{}, fsb));
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kCompleted);
    const auto after = r.fake->stats();
    CHECK_EQ(after.faults, 0u);
    if (after.faults) std::printf("       %s\n", after.lastFault.c_str());
    CHECK_EQ(after.draws - before.draws, 2u);         // 1 RB P010 decode draw in pre + 1 sampling draw in cb
    CHECK_EQ(after.dispatches - before.dispatches, 0u); // took RB path, not compute fallback

    bool dec = true;
    uint64_t gen = 0;
    auto gpuCopy = t->ycbcrCopyFor(*r.gpu, &dec, &gen, &why);
    CHECK(gpuCopy != nullptr && !dec);
}

TEST(dsp14_gamma_lut_draw_binds_buffer_as_256x256_r16uint_texture) {
    if (!hasCompiler()) return;
    Rig r;
    std::string why;
    std::shared_ptr<CompiledStage> vs = compileStage(kernels::tri_color_vs_bc, sizeof kernels::tri_color_vs_bc, &why);
    std::shared_ptr<CompiledStage> fs = compileStage(kernels::tri_lut_fs_bc, sizeof kernels::tri_lut_fs_bc, &why, {}, 2u);
    CHECK(vs != nullptr && fs != nullptr);
    if (vs == nullptr || fs == nullptr) return;
    auto prog = linkProgram(vs, fs, PixelFormat::kRGBA8Unorm, &why);
    CHECK(prog != nullptr);
    if (prog == nullptr) { std::printf("       %s\n", why.c_str()); return; }
    auto src = target(r, 8, 8, kTextureUsageRead | kTextureUsageRenderTarget, PixelFormat::kRGBA8Unorm);
    auto out = target(r, 8, 8, kTextureUsageRead | kTextureUsageRenderTarget, PixelFormat::kRGBA8Unorm);
    auto lut = newBuffer(*r.gpu, 131072, &why);
    CHECK(lut != nullptr);
    if (lut == nullptr) return;
    Bindings fsb;
    fsb.textures = {src.get()};
    fsb.buffers.resize(8);
    fsb.buffers[7] = Binding{lut.get(), 0};
    const auto before = r.fake->stats();
    auto cb = r.queue->commandBuffer();
    CHECK(cb->draw(prog->program, clearPass(out.get(), 0, 0, 0, 1), wholeDraw(3, 8, 8), Bindings{}, fsb));
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kCompleted);
    const auto after = r.fake->stats();
    CHECK_EQ(after.faults, 0u);
    if (after.faults) std::printf("       %s\n", after.lastFault.c_str());
    CHECK_EQ(after.draws - before.draws, 1u);
}

TEST(dsp14_xr_rb_decode_and_copy_pool_reuse) {
    if (!hasCompiler()) return;
    Rig r;
    const uint32_t W = 64, H = 16;
    r.fake->addSurface(88, W, H, 256, 0x77333072u);   // 'w30r' 64x16 BGR10_XR
    TextureDesc xd;
    xd.format = PixelFormat::kBGR10_XR;
    xd.width = W;
    xd.height = H;
    xd.usage = kTextureUsageRead;
    std::string why;
    uint64_t copyAddr1 = 0;
    CommandBuffer::setXrGpuForTesting(1);
    {
        auto t1 = Texture::wrapSurface(*r.gpu, 88, xd, &why);
        CHECK(t1 != nullptr);
        if (t1 == nullptr) { CommandBuffer::setXrGpuForTesting(-1); return; }
        auto c1 = t1->xrDecode(*r.gpu, &why, false);
        CHECK(c1 != nullptr);
        if (c1 == nullptr) { CommandBuffer::setXrGpuForTesting(-1); return; }
        copyAddr1 = c1->gpuAddress();
        auto out = target(r, W, H, kTextureUsageRead | kTextureUsageRenderTarget, PixelFormat::kRGBA8Unorm);
        const Program prog{kernels::tri_color_vs_air, kernels::tri_tex_fs_air, Linkage{}, "tri_tex"};
        Bindings fsb;
        fsb.textures = {t1.get()};
        const auto before = r.fake->stats();
        auto cb = r.queue->commandBuffer();
        CHECK(cb->draw(prog, clearPass(out.get(), 0, 0, 0, 1), wholeDraw(6, W, H), Bindings{}, fsb));
        cb->commit();
        cb->waitUntilCompleted();
        CHECK(cb->status() == CommandBuffer::kCompleted);
        const auto after = r.fake->stats();
        CHECK_EQ(after.faults, 0u);
        if (after.faults) std::printf("       %s\n", after.lastFault.c_str());
        CHECK_EQ(after.draws - before.draws, 2u);          // 1 RB XR decode draw in pre + 1 sampling draw in cb
        CHECK_EQ(after.dispatches - before.dispatches, 0u); // took RB path, not compute fallback
    }
    {
        auto t2 = Texture::wrapSurface(*r.gpu, 88, xd, &why);
        CHECK(t2 != nullptr);
        if (t2 != nullptr) {
            auto c2 = t2->xrDecode(*r.gpu, &why, false);
            CHECK(c2 != nullptr);
            if (c2 != nullptr) CHECK_EQ(c2->gpuAddress(), copyAddr1); // recycled RGBA16Float BO!
        }
    }
    CommandBuffer::setXrGpuForTesting(-1);
}

// (GPU-20) Integer framebuffer fetch (Rive PLS shape: BGRA8Unorm + memoryless R32Uint/BGRA8Unorm scratch) in GMEM
// with hardware binning and DontCare memoryless stores: GMEM executes cleanly with 0 fake-GPU faults, clears R32Uint in
// tiles, never loads/stores the memoryless scratch attachments to DRAM, and matches sysmem clear/gmemClearWords packing.
TEST(gpu20_int_fbfetch_gmem_with_memless_and_binning) {
    MemlessEnv memless("1");
    NoDeadFill noDeadFill;
    Rig r;
    auto c0 = target(r, 420, 420, kTextureUsageRenderTarget | kTextureUsageRead, PixelFormat::kBGRA8Unorm);
    auto a1 = target(r, 420, 420, kTextureUsageRenderTarget, PixelFormat::kR32Uint);
    auto a2 = target(r, 420, 420, kTextureUsageRenderTarget, PixelFormat::kBGRA8Unorm);
    auto a3 = target(r, 420, 420, kTextureUsageRenderTarget, PixelFormat::kR32Uint);
    a1->setMemoryless(true);
    a2->setMemoryless(true);
    a3->setMemoryless(true);
    Stage fs = handFs();
    fs.k.name = "gpu20_fb_int_fs";
    fs.outputs[1] = StageOutput{kFragData0 + 1, uint8_t(regid(0, 4)), 0, kElemUint};
    fs.numOutputs = 2;
    fs.colorRegid[1] = regid(0, 4);
    fs.numColorOutputs = 2;
    fs.fbRead = 1;
    fs.k.maxReg = 1;
    fs.k.numTextureSlots = 2;
    fs.k.numSamp = 2;
    fs.k.textures[0] = KernelTexture{kTexSampled, kTexDim2D, 0, kElemFloat, 0, 1, 0, 0, 1, 0};
    fs.k.textures[1] = KernelTexture{kTexSampled, kTexDim2D, 0, kElemUint, 0, 1, 0, 0, 2, 0};
    const Program fbInt{handVs(), fs, Linkage{}, "hand_vs+gpu20_fb_int_fs"};

    RenderPass rp;
    rp.color0 = c0.get();
    rp.load = LoadAction::kClear;
    rp.store = StoreAction::kStore;
    rp.more[0].texture = a1.get();
    rp.more[0].load = LoadAction::kClear;
    rp.more[0].store = StoreAction::kDontCare;
    rp.more[0].clearColor[0] = 7.0;
    rp.more[1].texture = a2.get();
    rp.more[1].load = LoadAction::kDontCare;
    rp.more[1].store = StoreAction::kDontCare;
    rp.more[2].texture = a3.get();
    rp.more[2].load = LoadAction::kClear;
    rp.more[2].store = StoreAction::kDontCare;
    rp.more[2].clearColor[0] = 9.0;

    render::GmemPlan plan;
    std::string why;
    CHECK(render::gmemPlan(rp, &plan, &why));
    if (!why.empty()) std::printf("       plan: %s\n", why.c_str());

    render::Options o;
    o.gmem = true;
    o.gmemBinning = true;
    const auto before = r.fake->stats();
    auto cb = r.queue->commandBuffer();
    RenderPass next = rp;
    next.load = LoadAction::kLoad;
    next.more[0].load = LoadAction::kLoad;
    next.more[1].load = LoadAction::kLoad;
    next.more[2].load = LoadAction::kLoad;
    for (int i = 0; i < 4; i++) CHECK(cb->draw(fbInt, i == 0 ? rp : next, wholeDraw(3, 420, 420), Bindings{}, Bindings{}, o));
    cb->encoderEnd();
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kCompleted);
    const auto after = r.fake->stats();
    CHECK_EQ(after.faults, 0u);
    if (after.faults) std::printf("       %s\n", after.lastFault.c_str());
    CHECK_EQ(cb->counts().gmemPasses, 1u);
    CHECK_EQ(cb->counts().binnedPasses, 1u);
    CHECK_EQ(after.tileLoads - before.tileLoads, 0u);
    CHECK_EQ(after.tileStores - before.tileStores, plan.tiles());   // color0 alone resolved; memoryless a1..a3 never stored
    CHECK_EQ(after.tileClears - before.tileClears, 3u * plan.tiles());

    // Clear words for 4- and 8-byte signed and unsigned integer formats
    for (PixelFormat pf : {PixelFormat::kR32Uint, PixelFormat::kR32Sint, PixelFormat::kRG16Uint, PixelFormat::kRG16Sint,
                           PixelFormat::kRGBA8Uint, PixelFormat::kRGBA8Sint, PixelFormat::kRG32Uint, PixelFormat::kRG32Sint,
                           PixelFormat::kRGBA16Uint, PixelFormat::kRGBA16Sint}) {
        auto it = target(r, 64, 64, kTextureUsageRenderTarget | kTextureUsageRead, pf);
        const FormatInfo& fi = it->info();
        const double cc[4] = {fi.element == kElemInt ? -3.0 : 3.0, 5.0, fi.element == kElemInt ? -7.0 : 7.0, 9.0};
        uint32_t gw[4] = {};
        CHECK(render::gmemClearWords(fi, cc, gw));
        RenderPass cp;
        cp.color0 = it.get();
        cp.load = LoadAction::kClear;
        cp.store = StoreAction::kStore;
        memcpy(cp.clearColor, cc, sizeof cp.clearColor);
        RenderPass sys = cp;
        auto scb = r.queue->commandBuffer();
        CHECK(scb->clear(sys));
        scb->commit();
        scb->waitUntilCompleted();
        CHECK_EQ(r.fake->stats().faults, 0u);
    }

    // Sparse integer fb-fetch passes enter GMEM auto-tuner when last >= 2, whereas small non-int float passes <= 5 stay sysmem
    {
        for (int frame = 0; frame < 3; frame++) {
            auto fcb = r.queue->commandBuffer();
            fcb->setGmem(true);
            fcb->setGmemAuto(true);
            fcb->setGmemMaxTiles(8);
            fcb->setGmemTuned(true);
            for (int i = 0; i < 2; i++) CHECK(fcb->draw(fbInt, i == 0 ? rp : next, wholeDraw(3, 420, 420), Bindings{}, Bindings{}));
            fcb->encoderEnd();
            fcb->commit();
            fcb->waitUntilCompleted();
            CHECK_EQ(r.fake->stats().faults, 0u);
            if (frame == 2) CHECK_EQ(fcb->counts().gmemPasses, 1u);
        }
    }
}

// (DSP-15) Direct rotated rasterization: FakeGpu 2D rotation model, logical->surface viewport/scissor/drawArea mapping,
// FS driver params upload for frag_coord un-rotation, and pass-merge rotation isolation.
TEST(dsp15_rotated_pass_viewport_scissor_and_fs_driver_params) {
    using namespace a6xx;
    Rig r;
    // 1. Verify FakeGpu::execCopy models a6xx_rotation 1 (90 CCW), 2 (180), 3 (90 CW) pixel-for-pixel
    {
        const uint32_t W = 16, H = 8;
        auto src = target(r, W, H, kTextureUsageRead | kTextureUsageRenderTarget, PixelFormat::kRGBA8Unorm);
        auto dstSame = target(r, W, H, kTextureUsageRead | kTextureUsageRenderTarget, PixelFormat::kRGBA8Unorm);
        auto dstTurn = target(r, H, W, kTextureUsageRead | kTextureUsageRenderTarget, PixelFormat::kRGBA8Unorm);
        std::vector<uint32_t> px(W * H);
        for (uint32_t y = 0; y < H; y++)
            for (uint32_t x = 0; x < W; x++) px[y * W + x] = 0xff000000u | (y << 8) | x;
        std::string why;
        CHECK(src->replace(0, 0, 0, W, H, px.data(), W * 4, &why));
        for (uint8_t rot : {uint8_t(1), uint8_t(2), uint8_t(3)}) {
            const bool q = rot != 2;
            Texture& dst = q ? *dstTurn : *dstSame;
            const uint32_t dw = q ? H : W, dh = q ? W : H;
            render::Options o;
            o.rotate2d = rot;
            auto cb = r.queue->commandBuffer();
            CHECK(cb->blit(*src, 0, render::BlitRect{0, 0, W, H}, dst, 0, render::BlitRect{0, 0, dw, dh}, false, o));
            cb->commit();
            cb->waitUntilCompleted();
            CHECK(cb->status() == CommandBuffer::kCompleted);
            std::vector<uint32_t> got(dw * dh);
            CHECK(dst.read(0, 0, 0, dw, dh, got.data(), dw * 4, &why));
            uint32_t bad = 0;
            for (uint32_t y = 0; y < dh; y++) {
                for (uint32_t x = 0; x < dw; x++) {
                    const uint32_t want = rot == 1 ? px[(H - 1 - x) * W + y]
                                        : rot == 2 ? px[(H - 1 - y) * W + (W - 1 - x)]
                                                   : px[x * W + (W - 1 - y)];
                    if (got[y * dw + x] != want) bad++;
                }
            }
            CHECK_EQ(bad, 0u);
        }
    }

    // 2. Upright 32x64 surface with rotated passes (rot 1, 2, 3): partial viewport & scissor map cleanly into surface space
    auto surf = target(r, 32, 64, kTextureUsageRead | kTextureUsageRenderTarget, PixelFormat::kRGBA8Unorm);
    auto lastReg = [](const pm4::Stream& st, uint32_t reg) {
        uint32_t v = 0xdeadbeef;
        const auto& w = st.words();
        for (size_t i = 0; i < w.size();) {
            pm4::Header h = pm4::decode(w[i]);
            if (h.kind == pm4::Header::kRegisters && reg >= h.reg && reg < h.reg + h.count) v = w[i + 1 + (reg - h.reg)];
            i += 1 + h.count;
        }
        return v;
    };
    auto fbits = [](float f) { uint32_t u; std::memcpy(&u, &f, 4); return u; };

    for (uint8_t rot : {uint8_t(1), uint8_t(2), uint8_t(3)}) {
        const bool q = rot != 2;
        const uint32_t LW = q ? 64u : 32u, LH = q ? 32u : 64u;
        RenderPass rp;
        rp.color0 = surf.get();
        rp.load = LoadAction::kClear;
        rp.store = StoreAction::kStore;
        rp.rotation = rot;

        Draw d = wholeDraw(3, LW, LH);
        // Partial logical viewport & scissor: (4, 6, 20, 10) and scissor (8, 8, 12, 6)
        d.viewport = Viewport{4.0, 6.0, 20.0, 10.0, 0.0, 1.0};
        d.scissor = Scissor{8, 8, 12, 6};

        // Expected surface-space viewport & scissor (a6xx_rotation: 1 = 90 CW, 2 = 180, 3 = 90 CCW)
        const double svx = rot == 1 ? 32.0 - 16.0 : rot == 2 ? 32.0 - 24.0 : 6.0;
        const double svy = rot == 1 ? 4.0 : rot == 2 ? 64.0 - 16.0 : 64.0 - 24.0;
        const double svw = q ? 10.0 : 20.0;
        const double svh = q ? 20.0 : 10.0;
        const uint32_t scx = rot == 1 ? 32u - 14u : rot == 2 ? 32u - 20u : 8u;
        const uint32_t scy = rot == 1 ? 8u : rot == 2 ? 64u - 14u : 64u - 20u;
        const uint32_t scw = q ? 6u : 12u;
        const uint32_t sch = q ? 12u : 6u;

        uint32_t area[4] = {};
        CHECK(render::drawArea(rp, d, area));
        CHECK_EQ(area[0], scx);
        CHECK_EQ(area[1], scy);
        CHECK_EQ(area[2], scx + scw - 1);
        CHECK_EQ(area[3], scy + sch - 1);

        Program p = flatProgram();
        // Exercise FS driver params (IR3_DP_FS frag_size) under rotated pass
        p.fs.k.driverParamsOffsetVec4 = 0;
        p.fs.k.constlen = 4;
        Encoded e(r, p, rp, d);
        CHECK(e.ok);
        CHECK_EQ(lastReg(e.stream, regGrasClVport(REG_A6XX_GRAS_CL_VPORT_XOFFSET, 0)), fbits(float(svx + svw / 2.0)));
        CHECK_EQ(lastReg(e.stream, regGrasClVport(REG_A6XX_GRAS_CL_VPORT_XOFFSET, 0) + 1), fbits(float(svw / 2.0)));
        CHECK_EQ(lastReg(e.stream, regGrasClVport(REG_A6XX_GRAS_CL_VPORT_XOFFSET, 0) + 2), fbits(float(svy + svh / 2.0)));
        CHECK_EQ(lastReg(e.stream, regGrasClVport(REG_A6XX_GRAS_CL_VPORT_XOFFSET, 0) + 3), fbits(float(-svh / 2.0)));
        CHECK_EQ(lastReg(e.stream, regGrasScScreenScissor(REG_A6XX_GRAS_SC_SCREEN_SCISSOR_TL, 0)), (scy << 16) | scx);
        CHECK_EQ(lastReg(e.stream, regGrasScScreenScissor(REG_A6XX_GRAS_SC_SCREEN_SCISSOR_TL, 0) + 1), ((scy + sch - 1) << 16) | (scx + scw - 1));

        // Execute on FakeGpu to verify 0 register/scissor/viewport faults
        auto cb = r.queue->commandBuffer();
        CHECK(cb->draw(p, rp, d, Bindings{}, Bindings{}));
        cb->commit();
        cb->waitUntilCompleted();
        CHECK(cb->status() == CommandBuffer::kCompleted);
        CHECK_EQ(r.fake->stats().faults, 0u);
    }

    // 3. Invalid rotation (> 3) refused; pass-merge separates different rotations and merges equal ones
    {
        Rig rb;
        auto sb = target(rb, 32, 64, kTextureUsageRead | kTextureUsageRenderTarget, PixelFormat::kRGBA8Unorm);
        RenderPass bad;
        bad.color0 = sb.get();
        bad.rotation = 4;
        refused(rb, flatProgram(), bad, wholeDraw(3, 32, 64), "pass rotation 4: only 0..3 are served");

        RenderPass r1;
        r1.color0 = surf.get();
        r1.load = LoadAction::kLoad;
        r1.store = StoreAction::kStore;
        r1.rotation = 1;
        RenderPass r3 = r1;
        r3.rotation = 3;

        auto cb = r.queue->commandBuffer();
        CHECK(cb->draw(flatProgram(), r1, wholeDraw(3, 64, 32), Bindings{}, Bindings{}));
        CHECK(cb->draw(flatProgram(), r1, wholeDraw(3, 64, 32), Bindings{}, Bindings{}));
        CHECK(cb->draw(flatProgram(), r3, wholeDraw(3, 64, 32), Bindings{}, Bindings{}));
        cb->commit();
        cb->waitUntilCompleted();
        CHECK(cb->status() == CommandBuffer::kCompleted);
        CHECK_EQ(cb->counts().passes, 2u);
        CHECK_EQ(r.fake->stats().faults, 0u);
    }

    // 4. Quarter-turn direct pass with transposed companion color1 (more[0]) and depth/stencil attachments:
    //    windowOf(pass) stays (W x H) = (32 x 64) so logical (64 x 32) full-screen scissor/viewport succeeds.
    {
        auto c1 = target(r, 32, 64, kTextureUsageRenderTarget, PixelFormat::kRGBA8Unorm);
        auto ds = target(r, 32, 64, kTextureUsageRenderTarget, PixelFormat::kDepth32FloatStencil8);
        RenderPass rp;
        rp.color0 = surf.get();
        rp.load = LoadAction::kClear;
        rp.store = StoreAction::kStore;
        rp.more[0].texture = c1.get();
        rp.more[0].load = LoadAction::kClear;
        rp.more[0].store = StoreAction::kDontCare;
        rp.depth = ds.get();
        rp.depthLoad = LoadAction::kClear;
        rp.depthStore = StoreAction::kDontCare;
        rp.stencil = ds.get();
        rp.stencilLoad = LoadAction::kClear;
        rp.stencilStore = StoreAction::kDontCare;
        rp.rotation = 3;

        Draw d = wholeDraw(3, 64, 32);
        d.scissor = Scissor{0, 0, 64, 32};
        auto cb = r.queue->commandBuffer();
        CHECK(cb->draw(flatProgram(), rp, d, Bindings{}, Bindings{}));
        cb->commit();
        cb->waitUntilCompleted();
        CHECK(cb->status() == CommandBuffer::kCompleted);
        CHECK_EQ(r.fake->stats().faults, 0u);
    }
}

// (GPU-27) Per Metal spec, stencil/depth tests without the corresponding attachment act as disabled and notice once per pipeline.
TEST(stencil_and_depth_without_attachment_match_disabled_draws) {
    using namespace a6xx;
    Rig r;
    auto c = target(r);
    auto d = depthTarget(r);
    // Dedicated heap Program instance so noticeOnce(&*prog, ...) starts unseen regardless of earlier tests' stack frames
    auto progPtr = std::make_unique<Program>(flatProgram());
    const Program& prog = *progPtr;

    static std::vector<std::string> notices;
    notices.clear();
    render::setNotice([](const char* msg) { notices.emplace_back(msg); });

    // 1. Stencil enabled with depth attachment only (pass.stencil == nullptr) must match stencil disabled word-for-word
    RenderPass depthOnly;
    depthOnly.color0 = c.get();
    depthOnly.depth = d.get();
    Draw off = wholeDraw();
    off.depth = DepthState{1, true};
    Draw withSt = off;
    withSt.stencil.enabled = true;
    withSt.stencil.front = StencilFace{3, 0, 0, 2, 0xff, 0xff};
    withSt.stencil.back = withSt.stencil.front;
    withSt.stencil.frontReference = 7;
    withSt.stencil.backReference = 7;

    Encoded refSt(r, prog, depthOnly, off);
    Encoded runSt(r, prog, depthOnly, withSt);
    Encoded runSt2(r, prog, depthOnly, withSt);
    CHECK(refSt.ok && runSt.ok && runSt2.ok);
    CHECK_EQ(runSt.reg(REG_A6XX_RB_STENCIL_CONTROL), 0u);
    CHECK_EQ(runSt.reg(REG_A6XX_GRAS_SU_STENCIL_CNTL), 0u);
    CHECK_EQ(runSt.reg(REG_A6XX_RB_DEPTH_PLANE_CNTL), refSt.reg(REG_A6XX_RB_DEPTH_PLANE_CNTL));
    CHECK_EQ(runSt.reg(REG_A6XX_RB_DEPTH_CNTL), refSt.reg(REG_A6XX_RB_DEPTH_CNTL));
    CHECK_EQ(notices.size(), size_t(1));
    if (!notices.empty()) CHECK(has(notices[0], "stencil test enabled with no stencil attachment"));
    auto cbSt = drawOnce(r, prog, depthOnly, withSt);
    CHECK(cbSt->status() == CommandBuffer::kCompleted);

    // 2. Both depth and stencil enabled with colour-only pass (no depth, no stencil) must match both disabled
    RenderPass colorOnly;
    colorOnly.color0 = c.get();
    Draw bothOff = wholeDraw();
    Draw bothOn = withSt;
    Encoded refCol(r, prog, colorOnly, bothOff);
    Encoded runCol(r, prog, colorOnly, bothOn);
    Encoded runCol2(r, prog, colorOnly, bothOn);
    CHECK(refCol.ok && runCol.ok && runCol2.ok);
    CHECK_EQ(runCol.reg(REG_A6XX_RB_DEPTH_CNTL), 0u);
    CHECK_EQ(runCol.reg(REG_A6XX_GRAS_SU_DEPTH_CNTL), 0u);
    CHECK_EQ(runCol.reg(REG_A6XX_RB_STENCIL_CONTROL), 0u);
    CHECK_EQ(runCol.reg(REG_A6XX_GRAS_SU_STENCIL_CNTL), 0u);
    CHECK_EQ(runCol.reg(REG_A6XX_RB_DEPTH_PLANE_CNTL), refCol.reg(REG_A6XX_RB_DEPTH_PLANE_CNTL));
    // Stencil already noticed for prog; depth noticed once now -> 2 total
    CHECK_EQ(notices.size(), size_t(2));
    if (notices.size() >= 2) CHECK(has(notices[1], "depth test enabled with no depth attachment"));
    auto cbCol = drawOnce(r, prog, colorOnly, bothOn);
    CHECK(cbCol->status() == CommandBuffer::kCompleted);
    CHECK_EQ(r.fake->stats().faults, 0u);

    // 3. Invalid stencil/depth enum values are still refused even without an attachment
    Rig r2;
    auto c2 = target(r2);
    RenderPass colorOnly2;
    colorOnly2.color0 = c2.get();
    Draw badSt = withSt;
    badSt.stencil.front.compare = 9;
    refused(r2, prog, colorOnly2, badSt,
            "a stencil face of compare 9 and operations 0 / 0 / 2: MTLCompareFunction and MTLStencilOperation run 0 to 7");
    render::setNotice(nullptr);
}


// --- (GPU-33) HM_PASS_HOIST=1 & HM_CLEAR_DCE=1 ---------------------------------------------------------------------------

namespace {
struct HoistDceEnv {
    HoistDceEnv(int hoist, int dce, const char* cull = nullptr) {
        CommandBuffer::setPassModesForTesting(1, 1, 1);
        CommandBuffer::setPassHoistForTesting(hoist);
        CommandBuffer::setClearDceForTesting(dce);
        if (cull != nullptr) {
            setenv("HM_CULL", cull, 1);
            render::reloadDrawEnvForTesting();
        }
    }
    ~HoistDceEnv() {
        CommandBuffer::setPassHoistForTesting(-1);
        CommandBuffer::setClearDceForTesting(-1);
        CommandBuffer::setPassModesForTesting(-1, -1, -1);
        unsetenv("HM_CULL");
        render::reloadDrawEnvForTesting();
    }
};
}  // namespace

TEST(gpu33_pass_hoist_independent_offscreen_fuses_main) {
    HoistDceEnv env(1, 0);
    NoDeadFill noDeadFill;
    Rig r;
    auto mainTex = target(r, 128, 128, kTextureUsageRenderTarget | kTextureUsageRead);
    auto offTex = target(r, 64, 64, kTextureUsageRenderTarget | kTextureUsageRead);
    const Program flat = flatProgram();
    const Program samp = texProgram();
    Sampler smp = nearestClamp();

    RenderPass pMain;
    pMain.color0 = mainTex.get();
    pMain.load = LoadAction::kClear;
    pMain.store = StoreAction::kStore;

    RenderPass pOff;
    pOff.color0 = offTex.get();
    pOff.load = LoadAction::kClear;
    pOff.store = StoreAction::kStore;

    RenderPass pMain2 = pMain;
    pMain2.load = LoadAction::kLoad;

    render::Options o;
    o.gmem = false;
    Bindings readOff;
    readOff.textures = {offTex.get()};
    readOff.samplers = {&smp};

    const uint32_t passes0 = r.fake->stats().passes;
    auto cb = r.queue->commandBuffer();
    CHECK(cb->draw(flat, pMain, wholeDraw(3, 128, 128), Bindings{}, Bindings{}, o));
    cb->encoderEnd();
    // Independent offscreen pass: reads nothing from mainTex, writes distinct offTex
    CHECK(cb->draw(flat, pOff, wholeDraw(3, 64, 64), Bindings{}, Bindings{}, o));
    cb->encoderEnd();
    // Main pass resumes and samples offTex -> offTex hoisted ahead of pMain, pMain2 fuses into pMain,
    // and one lazy barrier flushes offTex before pMain2 samples it
    CHECK(cb->draw(samp, pMain2, wholeDraw(3, 128, 128), Bindings{}, readOff, o));
    cb->encoderEnd();
    cb->commit();
    cb->waitUntilCompleted();

    CHECK(cb->status() == CommandBuffer::kCompleted);
    CHECK_EQ(r.fake->stats().faults, 0u);
    CHECK_EQ(r.fake->stats().staleSamples, 0u);
    CHECK_EQ(r.fake->stats().loadsDropped, 0u);
    CHECK_EQ(r.fake->stats().passes - passes0, 2u);   // pOff + fused pMain (down from 3)
    CHECK_EQ(cb->counts().passesHoisted, 1u);
    CHECK_EQ(cb->counts().passesFused, 1u);
    CHECK(cb->counts().barriers >= 1u);
    CHECK_EQ(cb->counts().draws, 3u);
    CHECK_EQ(r.fake->stats().draws, 3u);
}

TEST(gpu33_pass_hoist_chained_offscreen_passes) {
    HoistDceEnv env(1, 0);
    NoDeadFill noDeadFill;
    Rig r;
    auto mainTex = target(r, 128, 128, kTextureUsageRenderTarget | kTextureUsageRead);
    auto offA = target(r, 64, 64, kTextureUsageRenderTarget | kTextureUsageRead);
    auto offB = target(r, 64, 64, kTextureUsageRenderTarget | kTextureUsageRead);
    const Program flat = flatProgram();
    const Program samp = texProgram();
    Sampler smp = nearestClamp();

    RenderPass pMain;
    pMain.color0 = mainTex.get();
    pMain.load = LoadAction::kClear;
    pMain.store = StoreAction::kStore;
    RenderPass pMain2 = pMain;
    pMain2.load = LoadAction::kLoad;

    RenderPass pA;
    pA.color0 = offA.get();
    pA.load = LoadAction::kClear;
    pA.store = StoreAction::kStore;

    RenderPass pB;
    pB.color0 = offB.get();
    pB.load = LoadAction::kClear;
    pB.store = StoreAction::kStore;

    render::Options o;
    o.gmem = false;
    Bindings readA, readB;
    readA.textures = {offA.get()};
    readA.samplers = {&smp};
    readB.textures = {offB.get()};
    readB.samplers = {&smp};

    const uint32_t passes0 = r.fake->stats().passes;
    auto cb = r.queue->commandBuffer();
    CHECK(cb->draw(flat, pMain, wholeDraw(3, 128, 128), Bindings{}, Bindings{}, o));
    cb->encoderEnd();
    CHECK(cb->draw(flat, pA, wholeDraw(3, 64, 64), Bindings{}, Bindings{}, o));
    cb->encoderEnd();
    // Second offscreen pass reads first offscreen pass (offA), still independent of pMain
    CHECK(cb->draw(samp, pB, wholeDraw(3, 64, 64), Bindings{}, readA, o));
    cb->encoderEnd();
    CHECK(cb->draw(samp, pMain2, wholeDraw(3, 128, 128), Bindings{}, readB, o));
    cb->encoderEnd();
    cb->commit();
    cb->waitUntilCompleted();

    CHECK(cb->status() == CommandBuffer::kCompleted);
    CHECK_EQ(r.fake->stats().faults, 0u);
    CHECK_EQ(r.fake->stats().staleSamples, 0u);
    CHECK_EQ(r.fake->stats().passes - passes0, 3u);   // pA + pB + fused pMain (down from 4)
    CHECK_EQ(cb->counts().passesHoisted, 2u);
    CHECK_EQ(cb->counts().passesFused, 1u);
    CHECK(cb->counts().barriers >= 2u);
    CHECK_EQ(r.fake->stats().draws, 4u);
}

TEST(gpu33_pass_hoist_blocks_raw_waw_war_and_aborts_late_hazard) {
    HoistDceEnv env(1, 0);
    NoDeadFill noDeadFill;
    Rig r;
    std::string padWhy;
    auto mainTex = target(r, 128, 128, kTextureUsageRenderTarget | kTextureUsageRead);
    auto iovaPad = newBuffer(*r.gpu, 16384, &padWhy);
    CHECK(iovaPad != nullptr);
    auto offTex = target(r, 64, 64, kTextureUsageRenderTarget | kTextureUsageRead);
    const Program flat = flatProgram();
    const Program samp = texProgram();
    Sampler smp = nearestClamp();
    render::Options o;
    o.gmem = false;

    RenderPass pMain;
    pMain.color0 = mainTex.get();
    pMain.load = LoadAction::kClear;
    pMain.store = StoreAction::kStore;
    RenderPass pMain2 = pMain;
    pMain2.load = LoadAction::kLoad;
    RenderPass pOff;
    pOff.color0 = offTex.get();
    pOff.load = LoadAction::kClear;
    pOff.store = StoreAction::kStore;

    Bindings readMain, readOff;
    readMain.textures = {mainTex.get()};
    readMain.samplers = {&smp};
    readOff.textures = {offTex.get()};
    readOff.samplers = {&smp};

    // 1. Immediate RAW hazard (backdrop pass samples mainTex on draw 1): MUST NOT hoist
    {
        auto cb = r.queue->commandBuffer();
        CHECK(cb->draw(flat, pMain, wholeDraw(3, 128, 128), Bindings{}, Bindings{}, o));
        cb->encoderEnd();
        CHECK(cb->draw(samp, pOff, wholeDraw(3, 64, 64), Bindings{}, readMain, o));
        cb->encoderEnd();
        CHECK(cb->draw(samp, pMain2, wholeDraw(3, 128, 128), Bindings{}, readOff, o));
        cb->commit();
        cb->waitUntilCompleted();
        CHECK(cb->status() == CommandBuffer::kCompleted);
        CHECK_EQ(r.fake->stats().faults, 0u);
        CHECK_EQ(r.fake->stats().staleSamples, 0u);
        CHECK_EQ(cb->counts().passesHoisted, 0u);
        CHECK_EQ(cb->counts().passesFused, 0u);
    }

    // 2. Late RAW hazard (draw 1 of pOff independent, draw 2 samples mainTex): abortHoist() in place, 0 faults / 0 stale
    {
        uint64_t s0[6], s1[6];
        hoistDceStats(s0);
        auto cb = r.queue->commandBuffer();
        CHECK(cb->draw(flat, pMain, wholeDraw(3, 128, 128), Bindings{}, Bindings{}, o));
        cb->encoderEnd();
        CHECK(cb->draw(flat, pOff, wholeDraw(3, 64, 64), Bindings{}, Bindings{}, o));
        RenderPass pOffLoad = pOff;
        pOffLoad.load = LoadAction::kLoad;
        CHECK(cb->draw(samp, pOffLoad, wholeDraw(6, 64, 64), Bindings{}, readMain, o));
        cb->encoderEnd();
        CHECK(cb->draw(samp, pMain2, wholeDraw(3, 128, 128), Bindings{}, readOff, o));
        cb->commit();
        cb->waitUntilCompleted();
        hoistDceStats(s1);
        CHECK(cb->status() == CommandBuffer::kCompleted);
        CHECK_EQ(r.fake->stats().faults, 0u);
        CHECK_EQ(r.fake->stats().staleSamples, 0u);
        CHECK_EQ(cb->counts().passesHoisted, 0u);
        CHECK_EQ(s1[2] - s0[2], 1u);   // late-hazard abort counted
    }

    // 3. WAR hazard (pMain reads offTex, then pOff writes offTex): MUST NOT hoist
    {
        auto cb = r.queue->commandBuffer();
        CHECK(cb->draw(samp, pMain, wholeDraw(3, 128, 128), Bindings{}, readOff, o));
        cb->encoderEnd();
        CHECK(cb->draw(flat, pOff, wholeDraw(3, 64, 64), Bindings{}, Bindings{}, o));
        cb->encoderEnd();
        CHECK(cb->draw(flat, pMain2, wholeDraw(3, 128, 128), Bindings{}, Bindings{}, o));
        cb->commit();
        cb->waitUntilCompleted();
        CHECK(cb->status() == CommandBuffer::kCompleted);
        CHECK_EQ(r.fake->stats().faults, 0u);
        if (r.fake->stats().staleSamples != 0u) std::printf("       lastStale: %s\n", r.fake->stats().lastStale.c_str());
        CHECK_EQ(r.fake->stats().staleSamples, 0u);
        CHECK_EQ(cb->counts().passesHoisted, 0u);
    }

    // 4. WAW hazard (same BO aliased by a view on pOff): MUST NOT hoist
    {
        std::string why;
        auto aliasView = Texture::view(mainTex, PixelFormat::kRGBA8Unorm, TextureType::k2D, 0, 1, 0, 1, &why);
        CHECK(aliasView != nullptr);
        RenderPass pAlias;
        pAlias.color0 = aliasView.get();
        pAlias.load = LoadAction::kClear;
        pAlias.store = StoreAction::kStore;
        auto cb = r.queue->commandBuffer();
        CHECK(cb->draw(flat, pMain, wholeDraw(3, 128, 128), Bindings{}, Bindings{}, o));
        cb->encoderEnd();
        CHECK(cb->draw(flat, pAlias, wholeDraw(3, 128, 128), Bindings{}, Bindings{}, o));
        cb->encoderEnd();
        CHECK(cb->draw(flat, pMain2, wholeDraw(3, 128, 128), Bindings{}, Bindings{}, o));
        cb->commit();
        cb->waitUntilCompleted();
        CHECK(cb->status() == CommandBuffer::kCompleted);
        CHECK_EQ(r.fake->stats().faults, 0u);
        CHECK_EQ(cb->counts().passesHoisted, 0u);
    }
}

TEST(gpu33_pass_hoist_preserves_cull2_across_fused_pass) {
    HoistDceEnv env(1, 0, "2");
    NoDeadFill noDeadFill;
    CullRig c;
    auto offTex = target(c.r, 32, 32, kTextureUsageRenderTarget | kTextureUsageRead);
    const Program flat = flatProgram(), cover = CullRig::lph();

    RenderPass pMain;
    pMain.color0 = c.t.get();
    pMain.load = LoadAction::kClear;
    pMain.store = StoreAction::kStore;
    RenderPass pMain2 = pMain;
    pMain2.load = LoadAction::kLoad;
    RenderPass pOff;
    pOff.color0 = offTex.get();
    pOff.load = LoadAction::kClear;
    pOff.store = StoreAction::kStore;

    const uint32_t before = c.r.fake->stats().draws;
    auto cb = c.r.queue->commandBuffer();
    // Victim draw in pMain inside [8..24, 8..24]
    CHECK(cb->draw(flat, pMain, scissored(8, 8, 16, 16), Bindings{}, Bindings{}, c.o));
    cb->encoderEnd();
    // Independent offscreen pass hoists ahead of pMain
    CHECK(cb->draw(flat, pOff, wholeDraw(3, 32, 32), Bindings{}, Bindings{}, c.o));
    cb->encoderEnd();
    // Full-target opaque cover in pMain2 fuses with pMain and culls the victim from pMain
    CHECK(cb->draw(cover, pMain2, wholeDraw(6), c.rect(-1, -1, 1, 1), Bindings{}, c.o));
    cb->encoderEnd();
    cb->commit();
    cb->waitUntilCompleted();

    CHECK(cb->status() == CommandBuffer::kCompleted);
    CHECK_EQ(c.r.fake->stats().faults, 0u);
    CHECK_EQ(cb->counts().passesHoisted, 1u);
    CHECK_EQ(cb->counts().passesFused, 1u);
    // 3 draws encoded, 1 culled across the hoisted split -> 2 executed by fake GPU
    CHECK_EQ(c.r.fake->stats().draws - before, 2u);
}

TEST(gpu33_clear_dce_shrinks_and_nops_memoryless_color1) {
    HoistDceEnv env(0, 1);
    NoDeadFill noDeadFill;
    Rig r;
    auto c0 = target(r, 128, 128, kTextureUsageRenderTarget | kTextureUsageRead);
    auto c1 = target(r, 128, 128, kTextureUsageRenderTarget | kTextureUsageRead);
    c1->setMemoryless(true);
    Sampler smp = nearestClamp();
    render::Options o;
    o.gmem = false;

    // Color1-only writer program (like attachment_clear_frag_lph with path_blit_vert_lph)
    Program c1Clear{kernels::tri_flat_vs_air, kernels::tri_mrt_fs_air, Linkage{}, "c1_clear"};
    c1Clear.blend.writeMask = 0x0;
    c1Clear.moreBlend[0].writeMask = 0xf;
    c1Clear.vs.k.name = "path_blit_vert_lph";

    // Reader program: writes color0 and fbReads color1 ([[color(1)]])
    Program c1Read{kernels::tri_flat_vs_air, kernels::tri_fb_fs_air, Linkage{}, "c1_read"};
    c1Read.fs.k.textures[0].fbTarget = 2;   // color attachment 1 (n + 1)

    // path_blit_vert_lph geometry buffers: full 128x128 rect through pixel-to-NDC transform
    std::string why;
    auto rb = newBuffer(*r.gpu, 16, &why);
    auto mb = newBuffer(*r.gpu, 64, &why);
    CHECK(rb != nullptr && mb != nullptr);
    const float r4[4] = {0.0f, 0.0f, 128.0f, 128.0f};
    const float m[16] = {2.0f / 128.0f, 0, 0, 0, 0, -2.0f / 128.0f, 0, 0, 0, 0, 1, 0, -1.0f, 1.0f, 0, 1};
    memcpy(rb->contents(), r4, sizeof r4);
    memcpy(mb->contents(), m, sizeof m);
    Bindings pbVs;
    pbVs.buffers = {Binding{rb.get(), 0}, Binding{rb.get(), 0}, Binding{mb.get(), 0}};

    Draw clearDraw = wholeDraw(4, 128, 128);
    clearDraw.primitive = Primitive::kTriangleStrip;
    clearDraw.scissor = Scissor{0, 0, 128, 128};

    // 1. Full-screen color1 clear before small [20..52, 30..62] fbRead -> scissor shrunk in-place
    {
        uint64_t s0[6], s1[6];
        hoistDceStats(s0);
        RenderPass rp;
        rp.color0 = c0.get();
        rp.load = LoadAction::kClear;
        rp.store = StoreAction::kStore;
        rp.more[0].texture = c1.get();
        rp.more[0].load = LoadAction::kDontCare;
        rp.more[0].store = StoreAction::kDontCare;

        Draw readDraw = wholeDraw(3, 128, 128);
        readDraw.scissor = Scissor{20, 30, 32, 32};

        RenderPass rpLoad = rp;
        rpLoad.load = LoadAction::kLoad;
        auto cb = r.queue->commandBuffer();
        CHECK(cb->draw(c1Clear, rp, clearDraw, pbVs, Bindings{}, o));
        CHECK(cb->draw(c1Read, rpLoad, readDraw, Bindings{}, Bindings{}, o));
        cb->encoderEnd();
        cb->commit();
        cb->waitUntilCompleted();
        hoistDceStats(s1);

        if (r.fake->stats().faults != 0u) std::printf("       lastFault1: %s\n", r.fake->stats().lastFault.c_str());
        CHECK(cb->status() == CommandBuffer::kCompleted);
        CHECK_EQ(r.fake->stats().faults, 0u);
        CHECK_EQ(r.fake->stats().loadsDropped, 0u);
        CHECK_EQ(cb->counts().clearsShrunk, 1u);
        CHECK_EQ(cb->counts().clearsNoped, 0u);
        // Saved pixels = 128*128 - 32*32 = 15360
        CHECK_EQ(s1[5] - s0[5], uint64_t(128 * 128 - 32 * 32));
        // Final draw's scissor is still [20, 30, 51, 61]
        CHECK_EQ(r.fake->stats().lastDraw.screenScissor[0], 20u);
        CHECK_EQ(r.fake->stats().lastDraw.screenScissor[1], 30u);
        CHECK_EQ(r.fake->stats().lastDraw.screenScissor[2], 51u);
        CHECK_EQ(r.fake->stats().lastDraw.screenScissor[3], 61u);
    }

    // 2. Unread color1 clear + unread initial LoadAction::kClear on memoryless color1 -> both CP_NOP'd
    {
        RenderPass rp;
        rp.color0 = c0.get();
        rp.load = LoadAction::kClear;
        rp.store = StoreAction::kStore;
        rp.more[0].texture = c1.get();
        rp.more[0].load = LoadAction::kClear;
        rp.more[0].store = StoreAction::kDontCare;

        const uint32_t beforeDraws = r.fake->stats().draws;
        const uint32_t beforeFills = r.fake->stats().fills;
        RenderPass rpLoad = rp;
        rpLoad.load = LoadAction::kLoad;
        rpLoad.more[0].load = LoadAction::kLoad;
        auto cb = r.queue->commandBuffer();
        CHECK(cb->draw(c1Clear, rp, clearDraw, pbVs, Bindings{}, o));
        CHECK(cb->draw(flatProgram(), rpLoad, wholeDraw(3, 128, 128), Bindings{}, Bindings{}, o));
        cb->encoderEnd();
        cb->commit();
        cb->waitUntilCompleted();

        CHECK(cb->status() == CommandBuffer::kCompleted);
        CHECK_EQ(r.fake->stats().faults, 0u);
        CHECK_EQ(cb->counts().clearsShrunk, 0u);
        CHECK_EQ(cb->counts().clearsNoped, 2u);            // 1 draw + 1 initial LoadAction::kClear blit
        CHECK_EQ(r.fake->stats().draws - beforeDraws, 1u);  // only flatProgram drew
        CHECK_EQ(r.fake->stats().fills - beforeFills, 1u);  // only c0 clear ran, c1 clear CP_NOP'd
    }

    // 3. color1 bound as a sampled texture (readsFull): NOT shrunk or CP_NOP'd even if sampler draw is scissored
    {
        RenderPass rp;
        rp.color0 = c0.get();
        rp.load = LoadAction::kClear;
        rp.store = StoreAction::kStore;
        rp.more[0].texture = c1.get();
        rp.more[0].load = LoadAction::kDontCare;
        rp.more[0].store = StoreAction::kDontCare;

        Draw sampDraw = wholeDraw(3, 128, 128);
        sampDraw.scissor = Scissor{20, 30, 32, 32};
        Bindings fsReadC1;
        fsReadC1.textures = {c1.get()};
        fsReadC1.samplers = {&smp};

        RenderPass rpLoad = rp;
        rpLoad.load = LoadAction::kLoad;
        auto cb = r.queue->commandBuffer();
        CHECK(cb->draw(c1Clear, rp, clearDraw, pbVs, Bindings{}, o));
        CHECK(cb->draw(texProgram(), rpLoad, sampDraw, Bindings{}, fsReadC1, o));
        cb->encoderEnd();
        cb->commit();
        cb->waitUntilCompleted();

        CHECK(cb->status() == CommandBuffer::kCompleted);
        CHECK_EQ(r.fake->stats().faults, 0u);
        CHECK_EQ(cb->counts().clearsShrunk, 0u);
        CHECK_EQ(cb->counts().clearsNoped, 0u);
    }
}

TEST(gpu35_fetch_barrier_and_c0_clear_dce) {
    struct EnvGuard {
        const char* keys[6] = {"HM_FETCH_LIGHT", "HM_FETCH_ORDER", "HM_BARRIER_LIGHT", "HM_CLEAR_DCE", "HM_CULL", "HM_GMEM"};
        std::string prev[6];
        bool had[6] = {};
        EnvGuard() {
            for (int i = 0; i < 6; i++) {
                if (const char* e = getenv(keys[i]); e != nullptr) { had[i] = true; prev[i] = e; }
            }
        }
        ~EnvGuard() {
            for (int i = 0; i < 6; i++) {
                if (had[i]) setenv(keys[i], prev[i].c_str(), 1);
                else unsetenv(keys[i]);
            }
            render::reloadDrawEnvForTesting();
        }
    } guard;

    NoDeadFill noDeadFill;
    setenv("HM_GMEM", "0", 1);
    setenv("HM_CULL", "2", 1);
    setenv("HM_CLEAR_DCE", "2", 1);
    setenv("HM_FETCH_LIGHT", "1", 1);
    setenv("HM_FETCH_ORDER", "3", 1);
    setenv("HM_BARRIER_LIGHT", "1", 1);
    render::reloadDrawEnvForTesting();

    // 1. HM_BARRIER_LIGHT=1 drops CP_WAIT_REG_MEM from encodeBarrier()
    {
        pm4::Stream sLight, sFull;
        render::encodeBarrier(sLight, 0x1000, true, false);
        setenv("HM_BARRIER_LIGHT", "0", 1);
        render::reloadDrawEnvForTesting();
        render::encodeBarrier(sFull, 0x1000, true, false);
        setenv("HM_BARRIER_LIGHT", "1", 1);
        render::reloadDrawEnvForTesting();

        auto countWaitRegMem = [](const pm4::Stream& st) {
            uint32_t n = 0;
            const auto& w = st.words();
            for (size_t i = 0; i < w.size();) {
                const pm4::Header h = pm4::decode(w[i]);
                if (h.kind == pm4::Header::kBad) break;
                if (h.kind == pm4::Header::kCommand && h.opcode == a6xx::CP_WAIT_REG_MEM) n++;
                i += 1 + h.count;
            }
            return n;
        };
        CHECK_EQ(countWaitRegMem(sLight), 0u);
        CHECK(countWaitRegMem(sFull) >= 1u);
    }

    // 2. HM_FETCH_LIGHT=1 + HM_FETCH_ORDER=3 on UBWC target: disjoint scissored fbRead elides barrier, overlapping emits barrier
    {
        Rig r;
        auto c0 = target(r, 256, 256, kTextureUsageRenderTarget | kTextureUsageRead);
        CHECK(c0 != nullptr);
        if (c0 != nullptr) {
            Program fbProg{kernels::tri_flat_vs_air, kernels::tri_fb_fs_air, Linkage{}, "fb_read"};
            Program wrProg = flatProgram();
            wrProg.fs.k.constlen = fbProg.fs.k.constlen;

            RenderPass rp{};
            rp.color0 = c0.get();
            rp.load = LoadAction::kClear;
            rp.store = StoreAction::kStore;
            RenderPass rpLoad = rp;
            rpLoad.load = LoadAction::kLoad;

            uint64_t fc0[3] = {}, fc1[3] = {};
            render::fetchCounts(fc0);

            Draw dWrite = wholeDraw(3, 256, 256);
            dWrite.scissor = Scissor{0, 0, 32, 32};
            Draw dDisjoint = wholeDraw(3, 256, 256);
            dDisjoint.scissor = Scissor{192, 192, 32, 32};
            Draw dOverlap = wholeDraw(3, 256, 256);
            dOverlap.scissor = Scissor{0, 0, 32, 32};

            render::Options o;
            o.gmem = false;
            auto cb = r.queue->commandBuffer();
            CHECK(cb->draw(fbProg, rp, dDisjoint, Bindings{}, Bindings{}, o));
            CHECK(cb->draw(wrProg, rpLoad, dWrite, Bindings{}, Bindings{}, o));
            CHECK(cb->draw(fbProg, rpLoad, dDisjoint, Bindings{}, Bindings{}, o));
            CHECK(cb->draw(fbProg, rpLoad, dOverlap, Bindings{}, Bindings{}, o));
            cb->encoderEnd();
            cb->commit();
            cb->waitUntilCompleted();
            render::fetchCounts(fc1);

            if (r.fake->stats().faults != 0u) std::printf("       gpu35_fetch lastFault: %s\n", r.fake->stats().lastFault.c_str());
            CHECK(cb->status() == CommandBuffer::kCompleted);
            CHECK_EQ(r.fake->stats().faults, 0u);
            // 1st fbRead (after clear): barrier; 2nd fbRead (disjoint from [0..32]): elided; 3rd fbRead (overlaps [0..32]): barrier
            CHECK_EQ(fc1[0] - fc0[0], 2u);
            CHECK_EQ(fc1[1] - fc0[1], 1u);
        }
    }

    // 3. HM_CLEAR_DCE=2: full-target opaque fixed_vert_lph_spc cover CP_NOPs color0 LoadAction::kClear,
    //    while a surviving blended draw keeps LoadAction::kClear intact.
    {
        Rig r;
        auto c0 = target(r, 128, 128, kTextureUsageRenderTarget | kTextureUsageRead);
        CHECK(c0 != nullptr);

        Program cov = flatProgram();
        cov.vs.k.name = "fixed_vert_lph_spc";
        cov.vertexDescriptor.attributes[0].format = VertexFormat::kFloat4;
        cov.vertexDescriptor.attributes[0].offset = 0;
        cov.vertexDescriptor.attributes[0].bufferIndex = 0;
        cov.vertexDescriptor.layouts[0].stride = 16;

        const float verts[16] = {
            0.0f, 0.0f, 0.0f, 1.0f,
            128.0f, 0.0f, 0.0f, 1.0f,
            0.0f, 128.0f, 0.0f, 1.0f,
            128.0f, 128.0f, 0.0f, 1.0f,
        };
        const float mat[16] = {
            2.0f / 128.0f, 0, 0, 0,
            0, -2.0f / 128.0f, 0, 0,
            0, 0, 1, 0,
            -1.0f, 1.0f, 0, 1.0f,
        };
        std::string why;
        auto vb = newBuffer(*r.gpu, sizeof(verts), &why);
        auto mb = newBuffer(*r.gpu, sizeof(mat), &why);
        CHECK(vb != nullptr && mb != nullptr);
        memcpy(vb->contents(), verts, sizeof(verts));
        memcpy(mb->contents(), mat, sizeof(mat));
        Bindings vsB;
        vsB.buffers = {Binding{vb.get(), 0}, Binding{mb.get(), 0}};

        Draw covDraw = wholeDraw(4, 128, 128);
        covDraw.primitive = Primitive::kTriangleStrip;

        RenderPass rp{};
        rp.color0 = c0.get();
        rp.load = LoadAction::kClear;
        rp.store = StoreAction::kStore;

        const uint32_t fillsBefore = r.fake->stats().fills;
        render::Options o;
        o.gmem = false;
        auto cb = r.queue->commandBuffer();
        CHECK(cb->draw(cov, rp, covDraw, vsB, Bindings{}, o));
        cb->encoderEnd();
        cb->commit();
        cb->waitUntilCompleted();

        CHECK(cb->status() == CommandBuffer::kCompleted);
        CHECK_EQ(r.fake->stats().faults, 0u);
        CHECK_EQ(cb->counts().clearsNoped, 1u);
        CHECK_EQ(r.fake->stats().fills - fillsBefore, 0u);

        // Negative case: surviving blended draw (partial scissor cover does not hide it) -> color0 clear NOT CP_NOP'd
        Program blendProg = flatProgram();
        blendProg.blend.enabled = true;
        blendProg.blend.srcRgb = 4;   // MTLBlendFactorSourceAlpha
        blendProg.blend.dstRgb = 5;   // MTLBlendFactorOneMinusSourceAlpha

        Draw partCov = covDraw;
        partCov.scissor = Scissor{0, 0, 64, 64};

        RenderPass rpLoad = rp;
        rpLoad.load = LoadAction::kLoad;
        const uint32_t fillsBefore2 = r.fake->stats().fills;
        auto cb2 = r.queue->commandBuffer();
        CHECK(cb2->draw(blendProg, rp, wholeDraw(3, 128, 128), Bindings{}, Bindings{}, o));
        CHECK(cb2->draw(cov, rpLoad, partCov, vsB, Bindings{}, o));
        cb2->encoderEnd();
        cb2->commit();
        cb2->waitUntilCompleted();

        CHECK(cb2->status() == CommandBuffer::kCompleted);
        CHECK_EQ(r.fake->stats().faults, 0u);
        CHECK_EQ(cb2->counts().clearsNoped, 0u);
        CHECK_EQ(r.fake->stats().fills - fillsBefore2, 1u);
    }
}
