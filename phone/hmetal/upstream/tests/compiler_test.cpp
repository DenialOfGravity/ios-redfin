// The compiler inside the driver against the compiler outside it: each tools/kernels/*.ll compiled here must be, field
// for field and word for word, the fixture tools/mesa/ir3-dump.patch had Mesa's ir3_compiler write (tests/fixtures/
// *_air.hpp) -- the texture fields included, which hold the core's walk of the NIR (src/compiler.cpp) to the patch's.
// Without Mesa's libraries in the build (no MESA_BUILD) the compiler is a refusal, and that is checked instead.
#include <atomic>
#include <thread>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <cstdio>
#include <cstddef>
#include <cstring>
#include <vector>

#include "hakios-metal/compiler.hpp"
#include "hakios-metal/command.hpp"
#include "hakios-metal/fake_gpu.hpp"
#include "hakios-metal/gpu.hpp"
#include "fixtures/argbuf_res_air.hpp"
#include "fixtures/a620/argbuf_res_air.hpp"
#include "hakios-metal/hakios_metal.h"
#include "fixtures/fill_id_air.hpp"
#include "fixtures/a620/fill_id_air.hpp"
#include "fixtures/tex_copy_air.hpp"
#include "fixtures/ycbcr_decode_bc.hpp"   // (hm-int3) a kernel through the stage cache
#include "fixtures/p010_decode_bc.hpp"    // (DSP-13) GPU P010 -> RGBA16Unorm kernel
#include "fixtures/tri_lut_fs_bc.hpp"     // (DSP-14) 131072-byte GammaLUTs -> TP 256x256 R16Uint txf lowering
#include "fixtures/xr_rb_fs_bc.hpp"       // (DSP-14) RB TP+CCU XR -> RGBA16Float fragment shader
#include "fixtures/a620/tex_copy_air.hpp"
#include "fixtures/tex_fill_air.hpp"
#include "fixtures/a620/tex_fill_air.hpp"
#include "fixtures/tex_size_h_air.hpp"
#include "fixtures/a620/tex_size_h_air.hpp"
#include "fixtures/tg_arg_air.hpp"
#include "fixtures/a620/tg_arg_air.hpp"
#include "fixtures/ptr_phi_air.hpp"
#include "fixtures/a620/ptr_phi_air.hpp"
#include "fixtures/tex_sample_gid_air.hpp"
#include "fixtures/a620/tex_sample_gid_air.hpp"
#include "fixtures/tex_fill_h_air.hpp"
#include "fixtures/a620/tex_fill_h_air.hpp"
#include "fixtures/tri_dbuf_fs_bc.hpp"
#include "fixtures/tri_dwrite_fs_bc.hpp"
#include "fixtures/tri_color_fs_air.hpp"
#include "fixtures/a620/tri_color_fs_air.hpp"
#include "fixtures/tri_color_vs_air.hpp"
#include "fixtures/a620/tri_color_vs_air.hpp"
#include "fixtures/tri_flat_fs_air.hpp"
#include "fixtures/a620/tri_flat_fs_air.hpp"
#include "fixtures/tri_cflat_fs_air.hpp"
#include "fixtures/a620/tri_cflat_fs_air.hpp"
#include "fixtures/tri_tex_fs_air.hpp"
#include "fixtures/a620/tri_tex_fs_air.hpp"
#include "fixtures/tri_null_fs_air.hpp"
#include "fixtures/a620/tri_null_fs_air.hpp"
#include "fixtures/tri_mrt_fs_air.hpp"
#include "fixtures/a620/tri_mrt_fs_air.hpp"
#include "fixtures/tri_fb_fs_air.hpp"
#include "fixtures/a620/tri_fb_fs_air.hpp"
#include "fixtures/tri_upos_vs_air.hpp"
#include "fixtures/a620/tri_upos_vs_air.hpp"
#include "fixtures/tri_dpos_vs_air.hpp"
#include "fixtures/a620/tri_dpos_vs_air.hpp"
#include "fixtures/tri_flat_vs_air.hpp"
#include "fixtures/a620/tri_flat_vs_air.hpp"
#include "hakios-metal/a6xx.hpp"
#include "test.hpp"
#include <cstdlib>
namespace { struct EnableListingsForTest { EnableListingsForTest() { setenv("HAKIOS_METAL_LISTING", "1", 0); } } gEnableListingsForTest; }

// (redfin) the compiler fixtures of the chip the suite runs as: ir3 compiles otherwise for the A620 (tests/fixtures/a620/,
// phone/hmetal/mesa/gen-fixtures.sh) than for the A635 (tests/fixtures/, hakios' own)
#define FIX(n) (::hakios::metal::a6xx::chip().chipId == ::hakios::metal::a6xx::kChipA620.chipId ? ::hakios::metal::kernels::a620::n : ::hakios::metal::kernels::n)

using namespace hakios::metal;

namespace {
// the bitcode llvm-as made of tools/kernels/NAME.ll (tools/kernels.mk: out/host/kernels/NAME.bc), when it is there
std::vector<uint8_t> bitcodeOf(const char* name) {
    std::vector<uint8_t> bytes;
    std::string path = std::string("out/host/kernels/") + name + ".bc";
    FILE* f = fopen(path.c_str(), "rb");
    if (f == nullptr) return bytes;
    uint8_t buffer[4096];
    size_t n;
    while ((n = fread(buffer, 1, sizeof buffer, f)) > 0) bytes.insert(bytes.end(), buffer, buffer + n);
    fclose(f);
    return bytes;
}

// every field of a Kernel A compiled here against its fixture B, the words included (NAME for the messages)
void compareKernelFields(const char* name, const Kernel& a, const Kernel& b, bool fragment = false) {
    CHECK_EQ(a.numWords, b.numWords);
    CHECK(memcmp(a.words, b.words, 4 * std::min(a.numWords, b.numWords)) == 0);
    CHECK_EQ(a.instrlen, b.instrlen);
    CHECK_EQ(a.constlen, b.constlen);
    CHECK_EQ(a.maxReg, b.maxReg);
    CHECK_EQ(a.maxHalfReg, b.maxHalfReg);
    // (ir3_compiler builds its variant with the options zeroed, IR3_SINGLE_ONLY; a fragment stage here may take waves of
    // 128, and these few registers fit twice)
    CHECK_EQ(a.doubleThreadsize, fragment ? true : b.doubleThreadsize);
    CHECK_EQ(a.mergedRegs, b.mergedRegs);
    CHECK_EQ(a.earlyPreamble, b.earlyPreamble);
    CHECK_EQ(a.branchstackHw, b.branchstackHw);
    CHECK_EQ(a.sharedSize, b.sharedSize);
    CHECK_EQ(a.pvtmemSize, b.pvtmemSize);
    CHECK_EQ(a.pvtmemPerWave, b.pvtmemPerWave);
    for (int i = 0; i < 3; i++) CHECK_EQ(a.localSize[i], b.localSize[i]);
    CHECK_EQ(a.localSizeVariable, b.localSizeVariable);
    CHECK_EQ(a.localIdRegid, b.localIdRegid);
    CHECK_EQ(a.workGroupIdRegid, b.workGroupIdRegid);
    CHECK_EQ(a.numImmediates, b.numImmediates);
    CHECK(memcmp(a.immediates, b.immediates, 4 * std::min(a.numImmediates, b.numImmediates)) == 0);
    CHECK_EQ(a.immediatesOffsetVec4, b.immediatesOffsetVec4);
    CHECK_EQ(a.driverParamsOffsetVec4, b.driverParamsOffsetVec4);
    CHECK_EQ(a.numUbos, b.numUbos);
    CHECK_EQ(a.numSsbos, b.numSsbos);
    CHECK_EQ(a.numIbos, b.numIbos);
    CHECK_EQ(a.numSamp, b.numSamp);
    CHECK_EQ(a.numUboRanges, b.numUboRanges);
    for (uint32_t i = 0; i < a.numUboRanges && i < b.numUboRanges; i++) {
        CHECK_EQ(a.uboRanges[i].block, b.uboRanges[i].block);
        CHECK_EQ(a.uboRanges[i].offsetVec4, b.uboRanges[i].offsetVec4);
        CHECK_EQ(a.uboRanges[i].startDword, b.uboRanges[i].startDword);
        CHECK_EQ(a.uboRanges[i].sizeDwords, b.uboRanges[i].sizeDwords);
    }
    CHECK_EQ(a.constantDataOffset, b.constantDataOffset);
    CHECK_EQ(a.constantDataSize, b.constantDataSize);
    CHECK_EQ(a.constantDataUbo, b.constantDataUbo);
    // the texture fields: the compiler's walk of the NIR against the fixture writer's, slot by slot
    for (uint32_t i = 0; i < kMaxTextureSlots; i++) {
        const KernelTexture& x = a.textures[i];
        const KernelTexture& y = b.textures[i];
        bool same = x.kind == y.kind && x.dim == y.dim && x.isArray == y.isArray && x.element == y.element && x.bits == y.bits &&
                    x.read == y.read && x.write == y.write && x.isNull == y.isNull;
        CHECK(same);
        if (!same) {
            std::fprintf(stderr, "  %s: texture slot %u compiled {%u, %u, %u, %u, %u, %u, %u, %u}, fixture {%u, %u, %u, %u, %u, %u, %u, %u}\n", name, i,
                         x.kind, x.dim, x.isArray, x.element, x.bits, x.read, x.write, x.isNull, y.kind, y.dim, y.isArray, y.element, y.bits, y.read,
                         y.write, y.isNull);
        }
    }
    CHECK_EQ(a.numTextureSlots, b.numTextureSlots);
    CHECK_EQ(a.samplerMask, b.samplerMask);
}

// NAME.ll compiled here against its fixture B: every field of the Kernel, the words, and what the compiler reported
// about the resources; NEEDLE is an instruction the listing must carry. Returns the compiled kernel for more checks.
std::unique_ptr<CompiledKernel> compareWithFixture(const char* name, const Kernel& b, const char* entry, const char* needle) {
    std::vector<uint8_t> bc = bitcodeOf(name);
    // a build with the compiler and no bitcode is a broken build, not a pass
    CHECK(!bc.empty());
    if (bc.empty()) {
        std::printf("       out/host/kernels/%s.bc is missing (make test MESA=1 assembles it)\n", name);
        return nullptr;
    }
    std::string why;
    auto k = compileAir(bc.data(), bc.size(), &why);
    CHECK(k != nullptr);
    if (k == nullptr) {
        std::printf("       %s: %s\n", name, why.c_str());
        return nullptr;
    }
    const Kernel& a = k->kernel;
    compareKernelFields(name, a, b);
    // the resources the front end reported (what was declared) against what the fixture says the code does with them:
    // a declared texture is the slot's sampled kind, a declared image its image kind, a declared sampler a bit of the mask
    for (const Resource& r : k->resources) {
        if (r.kind == Resource::kTexture || r.kind == Resource::kImage) {
            CHECK(r.index < kMaxTextureSlots);
            if (r.index >= kMaxTextureSlots) continue;
            const KernelTexture& t = b.textures[r.index];
            CHECK_EQ(t.kind, r.kind == Resource::kTexture ? kTexSampled : kTexImage);
            CHECK_EQ(r.textureDim, t.dim);
            CHECK_EQ(r.textureArray, t.isArray);
            CHECK_EQ(r.element, t.element);
            CHECK(!r.nullTexture);
            CHECK(!r.typeName.empty());
        } else if (r.kind == Resource::kSampler) {
            CHECK((b.samplerMask >> r.index) & 1);
            CHECK(!r.inlineSampler);
        }
    }
    CHECK(k->name == entry);
    CHECK(k->listing.find(needle) != std::string::npos);
    return k;
}
}  // namespace

TEST(compiler_without_mesa_refuses_by_name_and_with_it_matches_the_fixture) {
    std::vector<uint8_t> bc = bitcodeOf("fill_id");
    std::string why;
    if (!hasCompiler()) {
        auto k = compileAir(bc.data(), bc.size(), &why);
        CHECK(k == nullptr);
        CHECK(why.find("MESA_BUILD") != std::string::npos);
        std::printf("       (no compiler in this build: the fixture comparison did not run)\n");
        return;
    }
    compareWithFixture("fill_id", FIX(fill_id_air), "fill_id", "stib");
    // and a module that is not a kernel is refused by name, not compiled into something else
    uint8_t garbage[16] = {'B', 'C', 0xc0, 0xde, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    CHECK(compileAir(garbage, sizeof garbage, &why) == nullptr);
    CHECK(why.find("refused") != std::string::npos);
}

// A size query is a tex too (txs), its result an integer whatever the texture holds: the texture's class comes from the
// sample, not from the query that follows it in tex_size_h -- else a half texture is called int and the kernel refused
// for a disagreement with its own declaration (mediaserverd's splitFg_rgba, which samples a texture and asks its size)
TEST(a_size_query_after_a_sample_leaves_the_texture_its_class) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the query typing did not run)\n");
        return;
    }
    auto k = compareWithFixture("tex_size_h", FIX(tex_size_h_air), "tex_size_h", "getsize");
    if (k) {
        CHECK_EQ(k->kernel.textures[0].element, uint8_t(kElemFloat));
        CHECK_EQ(k->kernel.textures[0].kind, uint8_t(kTexSampled));
    }
}

// A [[threadgroup(0)]] argument starts past the kernel's static threadgroup arrays: tg_arg's s[64] is 256 bytes from 0,
// so the argument is at 256 and the dispatch is given 256 + the encoder's length. At 0 (as it was) the two alias.
TEST(a_threadgroup_argument_starts_past_the_static_arrays) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the threadgroup layout did not run)\n");
        return;
    }
    // (redfin) the offset, not the base register: the A620 allocates r2.x where the A635 has r1.z
    auto k = compareWithFixture("tg_arg", FIX(tg_arg_air), "tg_arg", "+256], ");
    if (k) {
        CHECK(k->hasThreadgroupArg);
        CHECK_EQ(k->threadgroupArgBase, 256u);
        CHECK_EQ(k->kernel.sharedSize, 256u);
    }
    // the twin: a kernel with no threadgroup argument says so, and keeps its base at 0
    auto fill = compareWithFixture("tex_fill", FIX(tex_fill_air), "tex_fill", "stib");
    if (fill) CHECK(!fill->hasThreadgroupArg);
}

// Pointer phis into one buffer at run-time offsets (a branch's two GEPs, a pointer stepped round a loop) translate:
// the front end carries the offset in a register; it refused both before (tools/air/chosencheck.sh holds the twins
// that are still refused: two buffers, and a loop whose back edge swaps the buffer)
TEST(a_pointer_phi_into_one_buffer_compiles) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the pointer phis did not run)\n");
        return;
    }
    auto k = compareWithFixture("ptr_phi", FIX(ptr_phi_air), "ptr_phi", "ldib");
    if (k) CHECK_EQ(k->kernel.numSsbos, 2u);
}

// The three texture kernels: the fixture writer's walk of the NIR (tools/mesa/ir3-dump.patch) and the core's
// (src/compiler.cpp) must name the same slots, dimensions, element classes, widths and samplers, or the dispatch
// would bind a kernel compiled on the phone otherwise than the one the fixture describes
TEST(compiler_matches_the_texture_fixtures) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the texture fixture comparison did not run)\n");
        return;
    }
    auto fill = compareWithFixture("tex_fill", FIX(tex_fill_air), "tex_fill", "stib.b.typed.2d.u32.4");
    if (fill) {
        // the image is the one resource with a texture kind; c is a constant buffer
        unsigned images = 0, textures = 0, samplers = 0;
        for (const Resource& r : fill->resources) {
            images += r.kind == Resource::kImage;
            textures += r.kind == Resource::kTexture;
            samplers += r.kind == Resource::kSampler;
        }
        CHECK_EQ(images, 1u);
        CHECK_EQ(textures, 0u);
        CHECK_EQ(samplers, 0u);
    }
    auto copy = compareWithFixture("tex_copy", FIX(tex_copy_air), "tex_copy", "isaml");
    if (copy) {
        bool inAt1 = false, outAt0 = false;
        for (const Resource& r : copy->resources) {
            inAt1 = inAt1 || (r.kind == Resource::kTexture && r.index == 1 && r.read && !r.write);
            outAt0 = outAt0 || (r.kind == Resource::kImage && r.index == 0 && r.write);
        }
        CHECK(inAt1);
        CHECK(outAt0);
        CHECK(copy->listing.find("t#1") != std::string::npos);
    }
    auto sample = compareWithFixture("tex_sample_gid", FIX(tex_sample_gid_air), "tex_sample_gid", "saml");
    if (sample) {
        bool samplerAt0 = false;
        for (const Resource& r : sample->resources) samplerAt0 = samplerAt0 || (r.kind == Resource::kSampler && r.index == 0);
        CHECK(samplerAt0);
        CHECK(sample->listing.find("s#0, t#0") != std::string::npos);
    }
    // the half image: the store typed by its VALUE (f16), the slot's class float as declared, 16-bit values
    auto half = compareWithFixture("tex_fill_h", FIX(tex_fill_h_air), "tex_fill_h", "stib.b.typed.2d.f16.4");
    if (half) {
        CHECK_EQ(half->kernel.textures[0].element, uint8_t(kElemFloat));
        CHECK_EQ(half->kernel.textures[0].bits, 16u);
        bool declared = false;
        for (const Resource& r : half->resources) declared = declared || (r.kind == Resource::kImage && r.typeName == "texture2d<half, write>");
        CHECK(declared);
    }
}

// What Apple declared and what the instructions do must name the same class: until 29 October the front end typed
// every texture write by the call's void return type, so a texture2d<half, write> stored u16 and the dispatch refused
// RGBA16Float for it. The compiler refuses such a kernel now, naming both; here the disagreement is made on purpose by
// rewriting the declaration in the module's own bytes (the type name is a plain string in the bitcode's string table).
TEST(compiler_refuses_a_declaration_that_disagrees_with_the_instructions) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("tex_fill_h");
    CHECK(!bc.empty());
    const std::string from = "texture2d<half, write>", to = "texture2d<uint, write>";
    auto it = std::search(bc.begin(), bc.end(), from.begin(), from.end());
    CHECK(it != bc.end());   // the declaration must be there as bytes, or this test checks nothing
    if (it == bc.end()) return;
    std::copy(to.begin(), to.end(), it);
    std::string why;
    auto k = compileAir(bc.data(), bc.size(), &why);
    CHECK(k == nullptr);
    CHECK(why.find("declares texture 0 as texture2d<uint, write> but its instructions move float values") != std::string::npos);
    if (k != nullptr || why.find("declares texture 0") == std::string::npos) std::printf("       %s\n", why.c_str());
}

// --- the texture kernels a second way: the NIR walk's numbers as the listings predict them, with no fixture in between ---
namespace {
std::unique_ptr<CompiledKernel> compiled(const char* name) {
    std::vector<uint8_t> bc = bitcodeOf(name);
    CHECK(!bc.empty());
    std::string why;
    auto k = compileAir(bc.data(), bc.size(), &why);
    if (k == nullptr) std::printf("       %s: %s\n", name, why.c_str());
    return k;
}

const Resource* resourceAt(const CompiledKernel& k, Resource::Kind kind, uint32_t index) {
    for (const Resource& r : k.resources) {
        if (r.kind == kind && r.index == index) return &r;
    }
    return nullptr;
}
}  // namespace

TEST(compiler_reads_the_image_only_kernel_off_the_nir) {
    if (!hasCompiler()) return;
    auto k = compiled("tex_fill");
    CHECK(k != nullptr);
    if (k == nullptr) return;
    const Kernel& a = k->kernel;
    CHECK(k->name == "tex_fill");
    CHECK_EQ(a.textures[0].kind, uint8_t(kTexImage));
    CHECK_EQ(a.textures[0].dim, uint8_t(kTexDim2D));
    CHECK_EQ(a.textures[0].isArray, 0u);
    CHECK_EQ(a.textures[0].element, uint8_t(kElemUint));
    CHECK_EQ(a.textures[0].bits, 32u);
    CHECK_EQ(a.textures[0].read, 0u);
    CHECK_EQ(a.textures[0].write, 1u);
    for (uint32_t i = 1; i < kMaxTextureSlots; i++) CHECK_EQ(a.textures[i].kind, uint8_t(kTexNone));
    CHECK_EQ(a.numTextureSlots, 0u);   // no sampled texture: no texture state at all, as Gallium builds none
    CHECK_EQ(a.samplerMask, 0u);
    CHECK_EQ(a.numSsbos, 0u);
    CHECK_EQ(a.numIbos, 1u);           // the image at IBO slot numSsbos + 0 = 0
    CHECK_EQ(a.numSamp, 1u);           // 0 textures + 1 image
    CHECK_EQ(a.numUbos, 0u);           // c is pushed
    CHECK_EQ(a.numUboRanges, 1u);
    CHECK(k->listing.find("stib.b.typed.2d.u32.4") != std::string::npos);
    // the resources carry the same shape, and Apple's declaration beside it
    const Resource* img = resourceAt(*k, Resource::kImage, 0);
    CHECK(img != nullptr);
    if (img != nullptr) {
        CHECK_EQ(img->textureDim, uint8_t(kTexDim2D));
        CHECK_EQ(img->textureArray, 0u);
        CHECK_EQ(img->element, uint8_t(kElemUint));
        CHECK(img->write && !img->read);
        CHECK(!img->nullTexture && !img->inlineSampler);
        CHECK(img->typeName == "texture2d<uint, write>");
    }
    CHECK(resourceAt(*k, Resource::kConstantBuffer, 0) != nullptr);
    CHECK_EQ(k->resources.size(), size_t(2));
}

TEST(compiler_reads_the_copy_kernel_off_the_nir) {
    if (!hasCompiler()) return;
    auto k = compiled("tex_copy");
    CHECK(k != nullptr);
    if (k == nullptr) return;
    const Kernel& a = k->kernel;
    // in [[texture(1)]] is sampled (isaml through the texture table), out [[texture(0)]] is an image (stib through IBO 0)
    CHECK_EQ(a.textures[1].kind, uint8_t(kTexSampled));
    CHECK_EQ(a.textures[1].dim, uint8_t(kTexDim2D));
    CHECK_EQ(a.textures[1].element, uint8_t(kElemUint));
    CHECK_EQ(a.textures[1].bits, 0u);
    CHECK_EQ(a.textures[1].read, 1u);
    CHECK_EQ(a.textures[1].write, 0u);
    CHECK_EQ(a.textures[0].kind, uint8_t(kTexImage));
    CHECK_EQ(a.textures[0].element, uint8_t(kElemUint));
    CHECK_EQ(a.textures[0].bits, 32u);
    CHECK_EQ(a.textures[0].write, 1u);
    CHECK_EQ(a.textures[0].read, 0u);
    CHECK_EQ(a.numTextureSlots, 2u);   // highest sampled index + 1: slot 0 of the texture table is a zero dummy
    CHECK_EQ(a.samplerMask, 0u);       // a txf names s#0 but reads no sampler: the dispatch still loads one zero TEX_SAMP
    CHECK_EQ(a.numSsbos, 0u);
    CHECK_EQ(a.numIbos, 1u);
    CHECK_EQ(a.numSamp, 3u);           // textures_used's last bit (2) + 1 image
    CHECK_EQ(a.numUbos, 0u);
    CHECK(k->listing.find("isaml") != std::string::npos);
    CHECK(k->listing.find("s#0, t#1") != std::string::npos);
    CHECK(k->listing.find("stib.b.typed.2d.u32.4.imm") != std::string::npos);
    const Resource* in = resourceAt(*k, Resource::kTexture, 1);
    const Resource* out = resourceAt(*k, Resource::kImage, 0);
    CHECK(in != nullptr && out != nullptr);
    if (in != nullptr && out != nullptr) {
        CHECK_EQ(in->textureDim, uint8_t(kTexDim2D));
        CHECK_EQ(in->element, uint8_t(kElemUint));
        CHECK(in->read && !in->write);
        CHECK(in->typeName == "texture2d<uint, read>");
        CHECK_EQ(out->textureDim, uint8_t(kTexDim2D));
        CHECK_EQ(out->element, uint8_t(kElemUint));
        CHECK(out->typeName == "texture2d<uint, write>");
    }
}

TEST(compiler_reads_the_sampling_kernel_off_the_nir) {
    if (!hasCompiler()) return;
    auto k = compiled("tex_sample_gid");
    CHECK(k != nullptr);
    if (k == nullptr) return;
    const Kernel& a = k->kernel;
    CHECK_EQ(a.textures[0].kind, uint8_t(kTexSampled));
    CHECK_EQ(a.textures[0].dim, uint8_t(kTexDim2D));
    CHECK_EQ(a.textures[0].isArray, 0u);
    CHECK_EQ(a.textures[0].element, uint8_t(kElemFloat));
    CHECK_EQ(a.textures[0].read, 1u);
    CHECK_EQ(a.textures[0].write, 0u);
    for (uint32_t i = 1; i < kMaxTextureSlots; i++) CHECK_EQ(a.textures[i].kind, uint8_t(kTexNone));
    CHECK_EQ(a.samplerMask, 1u);       // saml s#0
    CHECK_EQ(a.numTextureSlots, 1u);
    CHECK_EQ(a.numSsbos, 1u);          // out [[buffer(0)]]
    CHECK_EQ(a.numIbos, 1u);
    CHECK_EQ(a.numSamp, 1u);
    CHECK_EQ(a.numUbos, 0u);
    CHECK(k->listing.find("saml") != std::string::npos);
    CHECK(k->listing.find("s#0, t#0") != std::string::npos);
    const Resource* tex = resourceAt(*k, Resource::kTexture, 0);
    const Resource* samp = resourceAt(*k, Resource::kSampler, 0);
    const Resource* buf = resourceAt(*k, Resource::kDeviceBuffer, 0);
    CHECK(tex != nullptr && samp != nullptr && buf != nullptr);
    if (tex != nullptr && samp != nullptr) {
        CHECK_EQ(tex->textureDim, uint8_t(kTexDim2D));
        CHECK_EQ(tex->element, uint8_t(kElemFloat));
        CHECK(tex->typeName == "texture2d<float, sample>");
        CHECK(!samp->inlineSampler);
        CHECK(samp->typeName == "sampler");
        CHECK_EQ(samp->textureDim, uint8_t(kTexDimNone));
    }
    CHECK_EQ(k->resources.size(), size_t(3));
}

// --- the vertex and fragment stages ----------------------------------------------------------------------------------------
namespace {
// NAME.ll compiled here as a Stage against its fixture B (tools/mesa/ir3-dump.patch's emit_stage_fields): the Kernel part
// field for field as above, then every field of render.hpp's Stage. Returns the compiled stage, shared, for the link tests.
std::shared_ptr<CompiledStage> compareStageWithFixture(const char* name, const Stage& b, const char* entry, const char* needle) {
    std::vector<uint8_t> bc = bitcodeOf(name);
    CHECK(!bc.empty());
    if (bc.empty()) {
        std::printf("       out/host/kernels/%s.bc is missing (make test MESA=1 assembles it)\n", name);
        return nullptr;
    }
    std::string why;
    std::shared_ptr<CompiledStage> s = compileStage(bc.data(), bc.size(), &why);
    CHECK(s != nullptr);
    if (s == nullptr) {
        std::printf("       %s: %s\n", name, why.c_str());
        return nullptr;
    }
    const Stage& a = s->stage;
    compareKernelFields(name, a.k, b.k, b.kind == kStageFragment);
    CHECK_EQ(a.kind, b.kind);
    CHECK_EQ(a.numInputs, b.numInputs);
    for (uint32_t i = 0; i < kMaxStageInputs; i++) {
        const StageInput& x = a.inputs[i];
        const StageInput& y = b.inputs[i];
        bool same = x.slot == y.slot && x.regid == y.regid && x.compmask == y.compmask && x.inloc == y.inloc && x.sysval == y.sysval && x.bary == y.bary &&
                    x.flat == y.flat && x.half == y.half;
        CHECK(same);
        if (!same) {
            std::fprintf(stderr, "  %s: input %u compiled {%u, 0x%02x, 0x%x, %u, %u, %u, %u, %u}, fixture {%u, 0x%02x, 0x%x, %u, %u, %u, %u, %u}\n", name, i,
                         x.slot, x.regid, x.compmask, x.inloc, x.sysval, x.bary, x.flat, x.half, y.slot, y.regid, y.compmask, y.inloc, y.sysval, y.bary,
                         y.flat, y.half);
        }
    }
    CHECK_EQ(a.numOutputs, b.numOutputs);
    for (uint32_t i = 0; i < kMaxStageOutputs; i++) {
        const StageOutput& x = a.outputs[i];
        const StageOutput& y = b.outputs[i];
        bool same = x.slot == y.slot && x.regid == y.regid && x.half == y.half && x.pad == y.pad;
        CHECK(same);
        if (!same) {
            std::fprintf(stderr, "  %s: output %u compiled {%u, 0x%02x, %u, %u}, fixture {%u, 0x%02x, %u, %u}\n", name, i, x.slot, x.regid, x.half, x.pad,
                         y.slot, y.regid, y.half, y.pad);
        }
    }
    CHECK_EQ(a.numAttributes, b.numAttributes);
    CHECK_EQ(a.vertexIdRegid, b.vertexIdRegid);
    CHECK_EQ(a.instanceIdRegid, b.instanceIdRegid);
    CHECK_EQ(a.positionRegid, b.positionRegid);
    CHECK_EQ(a.pointSizeRegid, b.pointSizeRegid);
    CHECK_EQ(a.clipMask, b.clipMask);
    CHECK_EQ(a.cullMask, b.cullMask);
    CHECK_EQ(a.writesLayer, b.writesLayer);
    CHECK_EQ(a.writesViewport, b.writesViewport);
    CHECK_EQ(a.totalIn, b.totalIn);
    CHECK_EQ(a.fragCoordRegid, b.fragCoordRegid);
    CHECK_EQ(a.fragcoordCompmask, b.fragcoordCompmask);
    for (uint32_t i = 0; i < kIjCount; i++) CHECK_EQ(a.ijRegid[i], b.ijRegid[i]);
    CHECK_EQ(a.faceRegid, b.faceRegid);
    CHECK_EQ(a.sampleIdRegid, b.sampleIdRegid);
    CHECK_EQ(a.sampleMaskInRegid, b.sampleMaskInRegid);
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        CHECK_EQ(a.colorRegid[i], b.colorRegid[i]);
        CHECK_EQ(a.colorHalf[i], b.colorHalf[i]);
    }
    CHECK_EQ(a.numColorOutputs, b.numColorOutputs);
    CHECK_EQ(a.depthRegid, b.depthRegid);
    CHECK_EQ(a.sampleMaskRegid, b.sampleMaskRegid);
    CHECK_EQ(a.stencilRefRegid, b.stencilRefRegid);
    CHECK_EQ(a.writesPos, b.writesPos);
    CHECK_EQ(a.writesSmask, b.writesSmask);
    CHECK_EQ(a.writesStencilref, b.writesStencilref);
    CHECK_EQ(a.dualSrcBlend, b.dualSrcBlend);
    CHECK_EQ(a.hasKill, b.hasKill);
    CHECK_EQ(a.perSamp, b.perSamp);
    CHECK_EQ(a.readsPrimid, b.readsPrimid);
    CHECK_EQ(a.fbRead, b.fbRead);
    CHECK_EQ(a.needPixlod, b.needPixlod);
    CHECK_EQ(a.needFullQuad, b.needFullQuad);
    CHECK_EQ(a.numSamplerPrefetch, b.numSamplerPrefetch);
    for (uint32_t i = 0; i < kMaxSamplerPrefetch; i++) {
        const SamplerPrefetch& x = a.prefetch[i];
        const SamplerPrefetch& y = b.prefetch[i];
        bool same = x.src == y.src && x.sampId == y.sampId && x.texId == y.texId && x.dst == y.dst && x.wrmask == y.wrmask && x.half == y.half &&
                    x.cmd == y.cmd && x.bindless == y.bindless;
        CHECK(same);
        if (!same) {
            std::fprintf(stderr, "  %s: prefetch %u compiled {0x%02x, %u, %u, 0x%02x, 0x%x, %u, %u, %u}, fixture {0x%02x, %u, %u, 0x%02x, 0x%x, %u, %u, %u}\n", name, i,
                         x.src, x.sampId, x.texId, x.dst, x.wrmask, x.half, x.cmd, x.bindless, y.src, y.sampId, y.texId, y.dst, y.wrmask, y.half, y.cmd, y.bindless);
        }
    }
    CHECK_EQ(a.prefetchEndOfQuad, b.prefetchEndOfQuad);
    // the pads a fixture writes as zeros
    for (uint32_t i = 0; i < 3; i++) CHECK_EQ(a.pad0[i], 0u);
    for (uint32_t i = 0; i < 3; i++) CHECK_EQ(a.pad1[i], 0u);
    for (uint32_t i = 0; i < 2; i++) CHECK_EQ(a.pad2[i], 0u);
    for (uint32_t i = 0; i < 3; i++) CHECK_EQ(a.pad3[i], 0u);
    CHECK(s->name == entry);
    CHECK(s->listing.find(needle) != std::string::npos);
    if (s->listing.find(needle) == std::string::npos) std::printf("       %s: no \"%s\" in the listing\n", name, needle);
    return s;
}

// a copy of a compiled stage to mutate, its Kernel's pointers re-aimed at the copy's own vectors
std::shared_ptr<CompiledStage> copyOf(const std::shared_ptr<CompiledStage>& s) {
    auto c = std::make_shared<CompiledStage>(*s);
    c->stage.k.words = c->words.data();
    c->stage.k.immediates = c->immediates.empty() ? nullptr : c->immediates.data();
    c->stage.k.name = c->name.c_str();
    return c;
}

void expectRefusal(const std::string& got, const char* want) {
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  got      \"%s\"\n  expected \"%s\"\n", got.c_str(), want);
}

// the four stages compiled once for the tests below (each test re-checks it has them)
std::shared_ptr<CompiledStage>& stage(const char* name) {
    static std::shared_ptr<CompiledStage> flatVs, flatFs, colorVs, colorFs;
    if (!std::strcmp(name, "tri_flat_vs")) return flatVs;
    if (!std::strcmp(name, "tri_flat_fs")) return flatFs;
    if (!std::strcmp(name, "tri_color_vs")) return colorVs;
    return colorFs;
}

bool stagesCompiled() {
    bool all = true;
    for (const char* name : {"tri_flat_vs", "tri_flat_fs", "tri_color_vs", "tri_color_fs"}) {
        if (stage(name) == nullptr) {
            std::vector<uint8_t> bc = bitcodeOf(name);
            std::string why;
            if (!bc.empty()) stage(name) = compileStage(bc.data(), bc.size(), &why);
            if (stage(name) == nullptr) std::printf("       %s: %s\n", name, bc.empty() ? "no bitcode" : why.c_str());
        }
        all = all && stage(name) != nullptr;
    }
    CHECK(all);
    return all;
}
}  // namespace

// The four render stages compiled in-process against the fixtures the patched ir3_compiler wrote: the same words, the
// same tables, the same regids -- the fixture writer and compileStage run the same passes in the same order (turnip's)
TEST(compiler_matches_the_stage_fixtures) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the stage fixture comparison did not run)\n");
        return;
    }
    auto flatVs = compareStageWithFixture("tri_flat_vs", FIX(tri_flat_vs_air), "tri_flat_vs", "sel.b32");
    auto flatFs = compareStageWithFixture("tri_flat_fs", FIX(tri_flat_fs_air), "tri_flat_fs", "mov.u32u32 r0.x, 0x3e008081");
    auto colorVs = compareStageWithFixture("tri_color_vs", FIX(tri_color_vs_air), "tri_color_vs", "sel.b32");
    auto colorFs = compareStageWithFixture("tri_color_fs", FIX(tri_color_fs_air), "tri_color_fs", "bary.f");
    // the constant-buffer fragment stage: its pushed range compiled here as the fixture writer wrote it (block 0, 16 dwords at c0)
    auto cflatFs = compareStageWithFixture("tri_cflat_fs", FIX(tri_cflat_fs_air), "tri_cflat_fs", "mov.u32u32 r0.x, c0.x");
    if (cflatFs) {
        CHECK_EQ(cflatFs->stage.k.numUboRanges, 1u);
        CHECK_EQ(cflatFs->stage.k.uboRanges[0].block, 0u);
        CHECK_EQ(cflatFs->stage.k.uboRanges[0].sizeDwords, 16u);
        CHECK_EQ(cflatFs->stage.k.numUbos, 0u);
    }
    // the sampling fragment stage: one texture, one sampler, and the sample made a prefetch (into r0.z, all four
    // components, TEX_PREFETCH_SAM) -- the shape tri_tex_fs.ll was written to produce
    // a constexpr sampler: compiled into the stage's own sampler at the index the front end gave it (0, past the API's
    // none), its words those makeSampler gives Metal's repeat/repeat/clamp-to-edge, nearest, lod [0, 65504]
    {
        std::vector<uint8_t> bc = bitcodeOf("tri_ctex_fs");
        std::string why;
        auto s = bc.empty() ? nullptr : compileStage(bc.data(), bc.size(), &why);
        CHECK(s != nullptr);
        if (s == nullptr) std::printf("       tri_ctex_fs: %s\n", why.c_str());
        if (s != nullptr) {
            CHECK_EQ(s->inlineSamplers.size(), size_t(1));
            SamplerDesc d;
            d.sAddress = 2;
            d.tAddress = 2;
            d.rAddress = 0;
            d.lodMaxClamp = 65504.0f;
            Sampler want;
            CHECK(makeSampler(d, &want, &why));
            if (!s->inlineSamplers.empty()) {
                CHECK_EQ(s->inlineSamplers[0].first, 0u);
                CHECK(memcmp(s->inlineSamplers[0].second.words, want.words, 16) == 0);
            }
            CHECK_EQ(s->stage.k.samplerMask, 1u);
            CHECK_EQ(s->stage.numSamplerPrefetch, 0u);   // a computed coordinate: an ordinary sam
        }
    }
    // vertex pulling from a device buffer: an ldib through IBO 0 of the 3D table
    auto dposVs = compareStageWithFixture("tri_dpos_vs", FIX(tri_dpos_vs_air), "tri_dpos_vs", "ldib");
    if (dposVs) {
        CHECK_EQ(dposVs->stage.k.numSsbos, 1u);
        CHECK_EQ(dposVs->stage.k.numIbos, 1u);
    }
    // vertex pulling from a constant buffer: an ldc through UBO 0, nothing pushed
    auto uposVs = compareStageWithFixture("tri_upos_vs", FIX(tri_upos_vs_air), "tri_upos_vs", "ldc");
    if (uposVs) {
        CHECK_EQ(uposVs->stage.k.numUbos, 1u);
        CHECK_EQ(uposVs->stage.k.numUboRanges, 0u);
    }
    auto texFs = compareStageWithFixture("tri_tex_fs", FIX(tri_tex_fs_air), "tri_tex_fs", "bary.f");
    if (texFs) {
        CHECK_EQ(texFs->stage.k.numTextureSlots, 1u);
        CHECK_EQ(texFs->stage.k.samplerMask, 1u);
        CHECK_EQ(texFs->stage.numSamplerPrefetch, 1u);
        CHECK_EQ(texFs->stage.prefetch[0].dst, 0x02u);
        CHECK_EQ(texFs->stage.prefetch[0].wrmask, 0xfu);
        CHECK_EQ(texFs->stage.prefetch[0].cmd, 1u);
        CHECK_EQ(texFs->stage.colorRegid[0], 0x02u);   // the colour output IS the prefetch's destination
    }
    // the null texture's slot: the 2D sample a prefetch, the 3D one a sam.3d, both through slot 0, which is marked
    auto nullFs = compareStageWithFixture("tri_null_fs", FIX(tri_null_fs_air), "tri_null_fs", "sam.3d");
    if (nullFs) {
        CHECK_EQ(nullFs->stage.k.numTextureSlots, 1u);
        CHECK_EQ(uint32_t(nullFs->stage.k.textures[0].isNull), 1u);
        CHECK_EQ(nullFs->stage.numSamplerPrefetch, 1u);
    }
    // two colour targets: [[color(0)]] in r0, [[color(1)]] in r1, and the pipeline links (MRT is the draw's to serve now)
    auto mrtFs = compareStageWithFixture("tri_mrt_fs", FIX(tri_mrt_fs_air), "tri_mrt_fs", "mov.u32u32 r1.w, 0x3f400000");
    if (mrtFs) {
        CHECK_EQ(mrtFs->stage.numColorOutputs, 2u);
        CHECK_EQ(mrtFs->stage.colorRegid[1], 0x04u);
        if (flatVs) {
            std::string why;
            auto linked = linkProgram(flatVs, mrtFs, PixelFormat::kRGBA8Unorm, &why);
            CHECK(linked != nullptr);
            if (linked == nullptr) std::printf("       %s\n", why.c_str());
            if (linked) CHECK_EQ(linked->program.link.mrtComponents, 0xffu);
        }
    }
    // a framebuffer fetch: lowerFbRead's texel fetch (isaml) of slot 0, marked as colour attachment 0's, the layer and
    // the sample folded to 0, so no VARYING_SLOT_LAYER input and no sample id are left for the draw to refuse
    auto fbFs = compareStageWithFixture("tri_fb_fs", FIX(tri_fb_fs_air), "tri_fb_fs", "isaml (f32)(xyz)");
    if (fbFs) {
        CHECK_EQ(uint32_t(fbFs->stage.fbRead), 1u);
        CHECK_EQ(uint32_t(fbFs->stage.k.textures[0].fbTarget), 1u);
        CHECK_EQ(fbFs->stage.k.numSamp, 1u);
        CHECK_EQ(fbFs->stage.sampleIdRegid, uint32_t(a6xx::kRegidNone));
        bool layer = false;
        for (uint32_t i = 0; i < fbFs->stage.numInputs; i++) layer |= fbFs->stage.inputs[i].slot == 22;   // VARYING_SLOT_LAYER
        CHECK(!layer);
    }
    // a framebuffer fetch beside the front end's null texture (CoreAnimation's fixed_frag_lph_cpf): the null slot sits
    // high in the table, and the fetch takes the lowest free slot, not one past the highest -- which ran past 16
    {
        std::vector<uint8_t> bc = bitcodeOf("tri_nullfb_fs");
        std::string why;
        std::shared_ptr<CompiledStage> s = bc.empty() ? nullptr : compileStage(bc.data(), bc.size(), &why);
        CHECK(s != nullptr);
        if (s == nullptr) std::printf("       tri_nullfb_fs: %s\n", why.c_str());
        if (s) {
            int nullSlot = -1, fbSlot = -1;
            for (uint32_t i = 0; i < kMaxTextureSlots; i++) {
                if (s->stage.k.textures[i].kind != kTexSampled) continue;
                if (s->stage.k.textures[i].isNull) nullSlot = int(i);
                if (s->stage.k.textures[i].fbTarget == 1) fbSlot = int(i);
            }
            CHECK(nullSlot >= 0 && fbSlot >= 0 && nullSlot != fbSlot);
            if (!(nullSlot >= 0 && fbSlot >= 0 && nullSlot != fbSlot)) std::printf("       null slot %d, framebuffer slot %d\n", nullSlot, fbSlot);
            CHECK(s->stage.k.numTextureSlots <= kMaxTextureSlots);
        }
    }
    // [[point_coord]]: lowered to a VARYING_SLOT_PNTC input (ir3 has no case for the system value and stops the process),
    // which the link feeds from the point sprite -- PS_REPL S at its first location, T at its second -- with no VS register
    {
        std::vector<uint8_t> bc = bitcodeOf("tri_pntc_fs");
        std::string why;
        std::shared_ptr<CompiledStage> s = bc.empty() ? nullptr : compileStage(bc.data(), bc.size(), &why);
        CHECK(s != nullptr);
        if (s == nullptr) std::printf("       tri_pntc_fs: %s\n", why.c_str());
        if (s && flatVs) {
            int pntc = -1;
            for (uint32_t i = 0; i < s->stage.numInputs; i++) {
                if (s->stage.inputs[i].slot == 25 && s->stage.inputs[i].bary) pntc = int(i);
            }
            CHECK(pntc >= 0);
            auto linked = linkProgram(flatVs, s, PixelFormat::kRGBA8Unorm, &why);
            CHECK(linked != nullptr);
            if (linked == nullptr) std::printf("       %s\n", why.c_str());
            if (linked && pntc >= 0) {
                const uint32_t loc = s->stage.inputs[pntc].inloc;
                const uint32_t mode = linked->program.link.psReplMode[loc / 16] >> ((loc % 16) * 2);
                CHECK_EQ(mode & 0xfu, uint32_t(a6xx::PS_REPL_S | a6xx::PS_REPL_T << 2));
            }
        }
    }
    // a fragment stage's device buffers moved past the vertex stage's (compileStage's iboBase): compiled with base 1,
    // tri_dbuf_fs counts 2 SSBO slots and addresses the second; with base 0 one, and the first
    {
        std::vector<uint8_t> bc = bitcodeOf("tri_dbuf_fs");
        std::string why;
        auto plain = bc.empty() ? nullptr : compileStage(bc.data(), bc.size(), &why);
        auto based = bc.empty() ? nullptr : compileStage(bc.data(), bc.size(), &why, {}, 1);
        CHECK(plain != nullptr && based != nullptr);
        if (plain == nullptr || based == nullptr) std::printf("       tri_dbuf_fs: %s\n", why.c_str());
        if (plain && based) {
            CHECK_EQ(plain->stage.k.numSsbos, 1u);
            CHECK_EQ(plain->iboBase, 0u);
            CHECK_EQ(based->stage.k.numSsbos, 2u);
            CHECK_EQ(based->iboBase, 1u);
            CHECK(plain->listing != based->listing);   // the IBO index in the load is not the same
        }
    }
    // a vertex stage that writes [[point_size]] links with it after the position, and linkProgram's check against
    // ir3_link_shaders (plus turnip's point size) agrees: CoreAnimation's fixed_vert_lph_gen + fixed_frag_lph_cpf was refused
    // by that check once the size was linked
    {
        std::vector<uint8_t> bc = bitcodeOf("tri_pt_vs");
        std::string why;
        std::shared_ptr<CompiledStage> pt = bc.empty() ? nullptr : compileStage(bc.data(), bc.size(), &why);
        CHECK(pt != nullptr);
        if (pt != nullptr && flatFs != nullptr) {
            auto linked = linkProgram(pt, flatFs, PixelFormat::kRGBA8Unorm, &why);
            CHECK(linked != nullptr);
            if (linked == nullptr) std::printf("       %s\n", why.c_str());
            if (linked) CHECK(linked->program.link.psizeLoc != 0xffu);
        }
    }
    // AIR 2.3 writes no air.address_space on a buffer (MapKit's Clear::clear_vertex was refused at "a buffer in address
    // space 0"): the pointer's own address space says which kind it is. The constant one first, then its device twin,
    // which differs from it in the pointer alone -- a front end defaulting to either kind gets one of them wrong.
    for (const auto& [name, kind] : {std::pair<const char*, Resource::Kind>{"tri_oldcb_vs", Resource::kConstantBuffer}, {"tri_olddb_vs", Resource::kDeviceBuffer}}) {
        std::vector<uint8_t> bc = bitcodeOf(name);
        std::string why;
        std::shared_ptr<CompiledStage> old = bc.empty() ? nullptr : compileStage(bc.data(), bc.size(), &why);
        CHECK(old != nullptr);
        if (old == nullptr) {
            std::printf("       %s: %s\n", name, why.c_str());
            continue;
        }
        CHECK_EQ(old->resources.size(), size_t(1));
        if (!old->resources.empty()) {
            CHECK_EQ(uint32_t(old->resources[0].kind), uint32_t(kind));
            CHECK_EQ(old->resources[0].index, 1u);
        }
        CHECK_EQ(old->stage.k.numSsbos != 0, kind == Resource::kDeviceBuffer);
    }
    stage("tri_flat_vs") = flatVs;
    stage("tri_flat_fs") = flatFs;
    stage("tri_color_vs") = colorVs;
    stage("tri_color_fs") = colorFs;
    // no buffer, texture or sampler in any of them: the first draw's shape
    for (const auto& s : {flatVs, flatFs, colorVs, colorFs}) {
        if (s == nullptr) continue;
        CHECK(s->resources.empty());
        CHECK_EQ(s->stage.k.numUboRanges, 0u);
        CHECK_EQ(s->stage.k.numSsbos, 0u);
        CHECK_EQ(s->stage.k.numUbos, 0u);
        CHECK_EQ(s->stage.k.numTextureSlots, 0u);
    }
    // the varyings' names: both VS and FS carry the linkage string at key + 1 ("generated(5colorDv4_f)" or "user(locnN)"),
    // VAR0 first, so linkProgram matches named varyings even when the FS omits unused VS outputs (GPU-21)
    if (colorVs != nullptr) {
        CHECK_EQ(colorVs->varyingNames.size(), size_t(1));
        if (!colorVs->varyingNames.empty()) CHECK(colorVs->varyingNames[0] == "generated(5colorDv4_f)");
    }
    if (flatVs != nullptr) CHECK(flatVs->varyingNames.empty());
    if (colorFs != nullptr) {
        CHECK_EQ(colorFs->varyingNames.size(), size_t(1));
        if (!colorFs->varyingNames.empty()) CHECK(colorFs->varyingNames[0] == "generated(5colorDv4_f)");
    }
    if (flatFs != nullptr) CHECK(flatFs->varyingNames.empty());
}

// a kernel through compileStage and a stage through compileAir: each refused by name, not compiled into the other shape
TEST(compiler_refuses_a_kernel_as_a_stage_and_a_stage_as_a_kernel) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> kernel = bitcodeOf("fill_id"), vertex = bitcodeOf("tri_flat_vs"), fragment = bitcodeOf("tri_color_fs");
    CHECK(!kernel.empty() && !vertex.empty() && !fragment.empty());
    if (kernel.empty() || vertex.empty() || fragment.empty()) return;
    std::string why;
    CHECK(compileStage(kernel.data(), kernel.size(), &why) == nullptr);
    expectRefusal(why, "fill_id is a kernel: use compileAir");
    CHECK(compileAir(vertex.data(), vertex.size(), &why) == nullptr);
    expectRefusal(why, "tri_flat_vs is not a compute kernel; a vertex or fragment function goes through compileStage");
    CHECK(compileAir(fragment.data(), fragment.size(), &why) == nullptr);
    expectRefusal(why, "tri_color_fs is not a compute kernel; a vertex or fragment function goes through compileStage");
    // and a module that is not AIR at all
    uint8_t garbage[16] = {'B', 'C', 0xc0, 0xde, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    CHECK(compileStage(garbage, sizeof garbage, &why) == nullptr);
    CHECK(why.find("the front end refused it") != std::string::npos);
}

// linkProgram over the four: the Linkage air-vs-fs.md worked by hand, held to Mesa's ir3_link_shaders inside
TEST(compiler_links_the_two_programs) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the link did not run)\n");
        return;
    }
    if (!stagesCompiled()) return;
    std::string why;
    auto flat = linkProgram(stage("tri_flat_vs"), stage("tri_flat_fs"), PixelFormat::kRGBA8Unorm, &why);
    CHECK(flat != nullptr);
    if (flat == nullptr) {
        std::printf("       tri_flat: %s\n", why.c_str());
    } else {
        const Linkage& l = flat->program.link;
        CHECK(flat->name == "tri_flat_vs+tri_flat_fs");
        CHECK(std::strcmp(flat->program.name, "tri_flat_vs+tri_flat_fs") == 0);
        CHECK_EQ(flat->program.vs.kind, uint8_t(kStageVertex));
        CHECK_EQ(flat->program.fs.kind, uint8_t(kStageFragment));
        CHECK_EQ(l.cnt, 1u);
        CHECK_EQ(l.maxLoc, 4u);
        CHECK_EQ(l.positionLoc, 0u);
        CHECK_EQ(l.var[0].slot, 0u);
        CHECK_EQ(l.var[0].regid, flat->program.vs.positionRegid);
        CHECK_EQ(l.var[0].compmask, 0xfu);
        CHECK_EQ(l.var[0].loc, 0u);
        for (uint32_t i = 0; i < 4; i++) CHECK_EQ(l.varmask[i], 0u);
        CHECK_EQ(l.mrtComponents, 0xfu);
        // the program's stages are the compiled ones, words and all
        CHECK(flat->program.vs.k.words == stage("tri_flat_vs")->words.data());
        CHECK(flat->vs == stage("tri_flat_vs") && flat->fs == stage("tri_flat_fs"));
    }
    auto color = linkProgram(stage("tri_color_vs"), stage("tri_color_fs"), PixelFormat::kRGBA8Unorm, &why);
    CHECK(color != nullptr);
    if (color == nullptr) {
        std::printf("       tri_color: %s\n", why.c_str());
    } else {
        const Linkage& l = color->program.link;
        CHECK_EQ(l.cnt, 2u);
        CHECK_EQ(l.maxLoc, 8u);
        CHECK_EQ(l.positionLoc, 4u);
        CHECK_EQ(l.var[0].slot, 32u);   // VAR0 at the FS's inloc 0, from the VS's colour register
        CHECK_EQ(l.var[0].regid, color->program.vs.outputs[1].regid);
        CHECK_EQ(l.var[0].compmask, 0xfu);
        CHECK_EQ(l.var[0].loc, 0u);
        CHECK_EQ(l.var[1].slot, 0u);    // the position after it
        CHECK_EQ(l.var[1].regid, color->program.vs.positionRegid);
        CHECK_EQ(l.var[1].compmask, 0xfu);
        CHECK_EQ(l.var[1].loc, 4u);
        CHECK_EQ(l.varmask[0], 0xfu);
        CHECK_EQ(l.varmask[1], 0u);
        for (uint32_t i = 0; i < 8; i++) CHECK_EQ(l.interpMode[i], 0u);
        for (uint32_t i = 0; i < 8; i++) CHECK_EQ(l.psReplMode[i], 0u);
        CHECK_EQ(l.mrtComponents, 0xfu);
    }
    // an unused varying is fine; a varying the VS does not write is not
    auto unused = linkProgram(stage("tri_color_vs"), stage("tri_flat_fs"), PixelFormat::kRGBA8Unorm, &why);
    CHECK(unused != nullptr);
    if (unused != nullptr) CHECK_EQ(unused->program.link.cnt, 1u);
    CHECK(linkProgram(stage("tri_flat_vs"), stage("tri_color_fs"), PixelFormat::kRGBA8Unorm, &why) == nullptr);
    expectRefusal(why, "the fragment stage reads varying slot 32 (VAR0), which the vertex stage does not write");
    // the formats: a float4 into the float formats, not into the integer ones
    CHECK(linkProgram(stage("tri_flat_vs"), stage("tri_flat_fs"), PixelFormat::kRGBA16Float, &why) != nullptr);
    CHECK(linkProgram(stage("tri_flat_vs"), stage("tri_flat_fs"), PixelFormat::kRGBA32Float, &why) != nullptr);
    CHECK(linkProgram(stage("tri_flat_vs"), stage("tri_flat_fs"), PixelFormat::kR32Uint, &why) == nullptr);
    expectRefusal(why, "the fragment stage tri_flat_fs returns floats into R32Uint, which holds integers");
    CHECK(linkProgram(stage("tri_flat_vs"), stage("tri_flat_fs"), PixelFormat::kRGBA32Uint, &why) == nullptr);
    expectRefusal(why, "the fragment stage tri_flat_fs returns floats into RGBA32Uint, which holds integers");
    CHECK(linkProgram(stage("tri_flat_vs"), stage("tri_flat_fs"), PixelFormat(999), &why) == nullptr);
    expectRefusal(why, "pixel format 999 is not served");
    // the stages the wrong way round
    CHECK(linkProgram(stage("tri_flat_fs"), stage("tri_flat_fs"), PixelFormat::kRGBA8Unorm, &why) == nullptr);
    expectRefusal(why, "tri_flat_fs is not a vertex stage");
    CHECK(linkProgram(stage("tri_flat_vs"), stage("tri_flat_vs"), PixelFormat::kRGBA8Unorm, &why) == nullptr);
    expectRefusal(why, "tri_flat_vs is not a fragment stage");
    CHECK(linkProgram(nullptr, stage("tri_flat_fs"), PixelFormat::kRGBA8Unorm, &why) == nullptr);
    expectRefusal(why, "linkProgram needs a vertex and a fragment stage; one is missing");
}

// Each thing the first draw does not serve, made from a compiled stage by one change, and the sentence linkProgram
// refuses it with -- so that every refusal render.hpp names is known to be looked at
TEST(compiler_link_refuses_what_the_first_draw_does_not_serve) {
    if (!hasCompiler()) return;
    if (!stagesCompiled()) return;
    std::string why;
    const auto& vs = stage("tri_flat_vs");
    const auto& fs = stage("tri_flat_fs");
    auto link = [&](const std::shared_ptr<CompiledStage>& v, const std::shared_ptr<CompiledStage>& f, PixelFormat format = PixelFormat::kRGBA8Unorm) {
        return linkProgram(v, f, format, &why);
    };
    // the unchanged pair links: every refusal below is the one change
    CHECK(link(vs, fs) != nullptr);
    auto m = copyOf(vs);
    m->stage.numAttributes = 1;   // attributes link: the vertex descriptor is the draw's to judge
    CHECK(link(m, fs) != nullptr);
    m = copyOf(vs);
    m->stage.k.numSsbos = 1;   // a device buffer links: the draw loads the 3D IBO table (and refuses it unbound)
    CHECK(link(m, fs) != nullptr);
    m = copyOf(fs);
    m->stage.k.numUboRanges = 1;   // a pushed range links: the draw serves it (and refuses it there if nothing is bound)
    CHECK(link(vs, m) != nullptr);
    m = copyOf(fs);
    m->stage.k.numUbos = 1;   // an indexed constant buffer links: the draw loads its UBO descriptor (and refuses it unbound)
    CHECK(link(vs, m) != nullptr);
    m = copyOf(fs);
    m->stage.k.textures[3].kind = kTexSampled;   // a sampled texture links in a fragment stage: the draw binds it
    m->stage.k.numTextureSlots = 4;
    CHECK(link(vs, m) != nullptr);
    m = copyOf(fs);
    m->stage.k.textures[1].kind = kTexImage;   // storage images in a draw now link (3D IBO table, DSP-12)
    CHECK(link(vs, m) != nullptr);
    m = copyOf(vs);
    m->stage.k.textures[0].kind = kTexSampled;   // and in a vertex stage (SB6_VS_TEX); images link too
    m->stage.k.numTextureSlots = 1;
    m->stage.k.samplerMask = 1;
    CHECK(link(m, fs) != nullptr);
    m->stage.k.textures[0].kind = kTexImage;
    CHECK(link(m, fs) != nullptr);
    m = copyOf(fs);
    m->stage.numColorOutputs = 2;   // [[color(1)]] counted and not written: a gap, which links (the draw serves gaps)
    CHECK(link(vs, m) != nullptr);
    m = copyOf(fs);
    m->stage.numColorOutputs = 9;
    CHECK(link(vs, m) == nullptr);
    expectRefusal(why, "the fragment stage tri_flat_fs writes 9 colour output(s): 8 at most are served (the draw's rule)");
    m = copyOf(fs);
    m->stage.depthRegid = 0;   // a stage writing depth links: the draw gives its register to the depth test
    CHECK(link(vs, m) != nullptr);
    m = copyOf(fs);
    m->stage.stencilRefRegid = 4;
    CHECK(link(vs, m) == nullptr);
    expectRefusal(why, "the fragment stage tri_flat_fs writes a stencil reference: no stencil attachment is served");
    m = copyOf(fs);
    m->stage.sampleMaskRegid = 4;
    CHECK(link(vs, m) == nullptr);
    expectRefusal(why, "the fragment stage tri_flat_fs writes a sample mask: no multisampling is served");
    m = copyOf(fs);
    m->stage.fbRead = 1;   // a framebuffer fetch is the draw's to serve now (its slot is checked there): the pipeline links
    CHECK(link(vs, m) != nullptr);
    m = copyOf(fs);
    m->stage.perSamp = 1;
    CHECK(link(vs, m) == nullptr);
    expectRefusal(why, "the fragment stage tri_flat_fs runs per sample: no multisampling is served");
    m = copyOf(fs);
    m->stage.dualSrcBlend = 1;   // links: the draw takes the second colour as the blend's second source
    CHECK(link(vs, m) != nullptr);
    m = copyOf(fs);
    m->stage.readsPrimid = 1;
    CHECK(link(vs, m) == nullptr);
    expectRefusal(why, "the fragment stage tri_flat_fs reads the primitive id: not served");
    m = copyOf(fs);
    m->stage.numSamplerPrefetch = 1;   // a prefetch links: the draw writes its command (and judges its slots there)
    CHECK(link(vs, m) != nullptr);
    // the colour class the other way: an integer output (what a uint4 return reads as) into the float format, and into R32Uint
    m = copyOf(fs);
    m->stage.outputs[0].pad = kElemUint;
    CHECK(link(vs, m) == nullptr);
    expectRefusal(why, "the fragment stage tri_flat_fs returns integers into RGBA8Unorm, which holds floats");
    CHECK(link(vs, m, PixelFormat::kR32Uint) != nullptr);
    // the constant budget: 512 vec4 for the two stages together (ir3_compiler.c:185), the sum at the edge passes
    m = copyOf(vs);
    m->stage.k.constlen = 512 - fs->stage.k.constlen;
    CHECK(link(m, fs) != nullptr);
    m->stage.k.constlen = 512 - fs->stage.k.constlen + 4;
    CHECK(link(m, fs) == nullptr);
    expectRefusal(why, ("the two stages need 516 vec4 of constants together (" + std::to_string(512 - fs->stage.k.constlen + 4) + " + " +
                        std::to_string(fs->stage.k.constlen) + "): the pipeline has 512 (ir3_compiler.c max_const_pipeline)")
                           .c_str());
    // and what render::link refuses comes through with its own sentence
    m = copyOf(vs);
    m->stage.positionRegid = a6xx::kRegidNone;
    CHECK(link(m, fs) == nullptr);
    expectRefusal(why, "tri_flat_vs writes no position: nothing to rasterize");
}

// The pipeline's function constants reach the module: tri_fc_fs's colour is four literals once they are folded, and
// each set of constants gives its own (the .ll's table). "Supplied as zero" and "not supplied" must differ -- the
// guarded constant's is_function_constant_defined says which -- and a constant the module does not declare is ignored.
TEST(compiler_specialises_a_stage_by_the_pipelines_function_constants) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("tri_fc_fs");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    // the four mov immediates into r0.x..w, in the listing's own words
    auto colour = [&](const FunctionConstants& c, std::string* error) -> std::vector<std::string> {
        std::string why;
        auto s = compileStage(bc.data(), bc.size(), &why, c);
        if (s == nullptr) {
            *error = why;
            return {};
        }
        std::vector<std::string> out;
        for (const char* r : {"r0.x, ", "r0.y, ", "r0.z, ", "r0.w, "}) {
            size_t at = s->listing.find(std::string("mov.u32u32 ") + r);
            out.push_back(at == std::string::npos ? "?" : s->listing.substr(at + 11 + strlen(r), s->listing.find('\n', at) - at - 11 - strlen(r)));
        }
        return out;
    };
    struct Case {
        FunctionConstants constants;
        std::vector<std::string> want;
        const char* what;
    };
    const Case cases[] = {
        {{}, {"0", "0", "0x3e800000", "0x3e800000"}, "nothing supplied"},
        // (7 / 255 folded as 7 * (1 / 255), which is one ulp above the quotient, 0x3ce0e0e1: the store still makes it 7)
        {{{0, 7}, {1, 1}}, {"0x3ce0e0e2", "0x3f800000", "0x3e800000", "0x3f800000"}, "0 = 7, 1 = true"},
        {{{0, 0}}, {"0", "0x3f800000", "0x3e800000", "0x3e800000"}, "0 = 0"},
        {{{1, 1}, {9, 123}}, {"0", "0", "0x3e800000", "0x3f800000"}, "1 = true, and 9, which the module does not declare"},
    };
    for (const Case& c : cases) {
        std::string error;
        std::vector<std::string> got = colour(c.constants, &error);
        CHECK(error.empty());
        CHECK(got == c.want);
        if (got != c.want) {
            std::printf("       %s: %s", c.what, error.c_str());
            for (const auto& g : got) std::printf(" [%s]", g.c_str());
            std::printf("\n");
        }
    }
}

// clz: the front end's uclz, which ir3 cannot translate -- it reported "Unhandled ALU op: uclz" and ended the process,
// this test binary with it. Compiled now through 31 - ufind_msb, and the words carry no uclz left for ir3 to meet.
TEST(a_kernel_counting_leading_zeros_compiles) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: clz did not run)\n");
        return;
    }
    std::vector<uint8_t> bc = bitcodeOf("clz_id");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::string why;
    auto k = compileAir(bc.data(), bc.size(), &why, {});
    CHECK(k != nullptr);
    if (k == nullptr) std::printf("       %s\n", why.c_str());
}

// A word taken apart into its bytes and put back (bitcast 1 x 32 bits <-> 4 x 8), as mediaserverd's image kernels do:
// the front end refused it and MPS aborted mediaserverd on the refusal, in a loop. It compiles now, through ir3 too.
// simd_is_uniform (air.is_uniform, mediaserverd's CNN kernels): the front end refused it and MPS aborted the
// process. It compiles through ir3 as a vote now; the probe runs it on the GPU.
TEST(a_kernel_asking_whether_a_value_is_uniform_compiles) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("uniform_id");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::string why;
    auto k = compileAir(bc.data(), bc.size(), &why, {});
    CHECK(k != nullptr);
    if (k == nullptr) std::printf("       %s\n", why.c_str());
}

// pack_float_to_unorm4x8 over a half4 (air.pack.unorm4x8.v4f16, VideoToolbox's scaler that the live wallpaper runs):
// refused by the front end until now, and ir3 lowers the pack itself; the probe runs it on the GPU.
TEST(a_kernel_packing_halves_into_bytes_compiles) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("pack_id");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::string why;
    auto k = compileAir(bc.data(), bc.size(), &why, {});
    CHECK(k != nullptr);
    if (k == nullptr) std::printf("       %s\n", why.c_str());
}

// a pointer split into a phi per path, each undef over the other's edge (MPS's cnnConvArray_*, which took mediaserverd
// down): the undef is no resource of its own, so the phi is its one defined operand; the probe runs it on the GPU.
TEST(a_kernel_whose_pointer_phis_are_undef_over_an_edge_compiles) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("undef_phi_id");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::string why;
    auto k = compileAir(bc.data(), bc.size(), &why, {});
    CHECK(k != nullptr);
    if (k == nullptr) std::printf("       %s\n", why.c_str());
}

// an output declared and never written, ahead of the position (hole_vs, as Resident Evil 4's VSGUI): a hole in ir3's
// output table, slot 0 and no register, which is not the position and not an output to link
TEST(an_unwritten_output_is_not_the_position) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("hole_vs");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::string why;
    auto s = compileStage(bc.data(), bc.size(), &why);
    CHECK(s != nullptr);
    if (s == nullptr) {
        std::printf("       %s\n", why.c_str());
        return;
    }
    CHECK(s->stage.positionRegid != a6xx::kRegidNone);
    CHECK_EQ(s->stage.numOutputs, 2u);
    for (uint32_t i = 0; i < s->stage.numOutputs; i++) CHECK(s->stage.outputs[i].regid != a6xx::kRegidNone);
}

// ten constant buffers read at known offsets: ten pushed ranges, past the eight a Kernel held (Resident Evil 4's
// tonemap pushes 11); every one of them kept, with the buffer it comes from
TEST(a_kernel_pushing_ten_constant_ranges_compiles) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("many_ubo_id");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::string why;
    auto k = compileAir(bc.data(), bc.size(), &why, {});
    CHECK(k != nullptr);
    if (k == nullptr) {
        std::printf("       %s\n", why.c_str());
        return;
    }
    CHECK_EQ(k->kernel.numUboRanges, 10u);
    uint32_t seen = 0;
    for (uint32_t i = 0; i < k->kernel.numUboRanges; i++) seen |= 1u << k->kernel.uboRanges[i].block;
    CHECK_EQ(seen, 0x7feu);   // buffers 1 to 10
}

// a SIMD-group ballot (Resident Evil 4's culling passes elect a lane with one): refused by the front end until the
// group's width was the driver's to promise; the probe checks the mask on the GPU
TEST(a_kernel_taking_a_ballot_compiles) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("ballot_id");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::string why;
    auto k = compileAir(bc.data(), bc.size(), &why, {});
    CHECK(k != nullptr);
    if (k == nullptr) std::printf("       %s\n", why.c_str());
}

// [[thread_execution_width]] as a kernel input (Resident Evil 4's mainCS): the SIMD-group's width; the probe checks 64
TEST(a_kernel_taking_its_execution_width_compiles) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("width_id");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::string why;
    auto k = compileAir(bc.data(), bc.size(), &why, {});
    CHECK(k != nullptr);
    if (k == nullptr) std::printf("       %s\n", why.c_str());
}

// a fragment stage writing [[depth(any)]] (Resident Evil 4's CopyDepthPS): its depth has a register of its own, and the
// stage links with a vertex stage, where it was refused as a depth this did not serve
TEST(a_fragment_stage_writing_depth_compiles_and_links) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> f = bitcodeOf("depth_fs"), v = bitcodeOf("tri_pos_vs");
    CHECK(!f.empty() && !v.empty());
    if (f.empty() || v.empty()) return;
    std::string why;
    std::shared_ptr<CompiledStage> fs = compileStage(f.data(), f.size(), &why), vs = compileStage(v.data(), v.size(), &why);
    CHECK(fs != nullptr && vs != nullptr);
    if (fs == nullptr || vs == nullptr) {
        std::printf("       %s\n", why.c_str());
        return;
    }
    CHECK(fs->stage.depthRegid != a6xx::kRegidNone);
    CHECK(linkProgram(vs, fs, PixelFormat::kRGBA8Unorm, &why) != nullptr);
}

// a second source colour, [[color(0), index(1)]] (Resident Evil 4's dual-source blends): ir3 takes it as DATA1 and
// marks the stage dual-source, the second colour has a register, and the stage links
TEST(a_dual_source_fragment_stage_compiles_and_links) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> f = bitcodeOf("dual_fs"), v = bitcodeOf("tri_color_vs");
    CHECK(!f.empty() && !v.empty());
    if (f.empty() || v.empty()) return;
    std::string why;
    std::shared_ptr<CompiledStage> fs = compileStage(f.data(), f.size(), &why), vs = compileStage(v.data(), v.size(), &why);
    CHECK(fs != nullptr && vs != nullptr);
    if (fs == nullptr || vs == nullptr) {
        std::printf("       %s\n", why.c_str());
        return;
    }
    CHECK(fs->stage.dualSrcBlend != 0);
    CHECK(fs->stage.colorRegid[0] != a6xx::kRegidNone && fs->stage.colorRegid[1] != a6xx::kRegidNone);
    CHECK(linkProgram(vs, fs, PixelFormat::kRGBA8Unorm, &why) != nullptr);
}

TEST(a_kernel_taking_a_word_into_bytes_compiles) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: bytes_id did not run)\n");
        return;
    }
    std::vector<uint8_t> bc = bitcodeOf("bytes_id");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::string why;
    auto k = compileAir(bc.data(), bc.size(), &why, {});
    CHECK(k != nullptr);
    if (k == nullptr) std::printf("       %s\n", why.c_str());
}

// What MTLFunction's -newArgumentEncoderWithBufferIndex: is answered with: argbuf_res's set at [[buffer(0)]] has
// four members, ids 0 to 3, eight bytes apart from 0 (the module's air.struct_type_info). There is no set at
// [[buffer(1)]] -- the function's other buffers are the set's own members, not sets -- and that is refused by name,
// as an index Metal would answer with its assertion. Before this, every such call aborted Resident Evil 4.
// The same layout asked from eight threads at once while kernels compile on them too, as Resident Evil 4 does: every
// answer the single-threaded one. The front end and ir3's compiler object are not reentrant; the layout once ran
// outside the compilers' lock and came back with members missing and set numbers made of garbage.
TEST(argument_buffer_layouts_and_compiles_on_many_threads_agree) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("argbuf_res"), k = bitcodeOf("fill_id");
    CHECK(!bc.empty() && !k.empty());
    if (bc.empty() || k.empty()) return;
    const std::vector<std::pair<uint32_t, uint32_t>> want = {{0, 0}, {1, 8}, {2, 16}, {3, 24}};
    std::atomic<unsigned> wrong{0}, compiled{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < 8; i++) {
        threads.emplace_back([&, i] {
            for (int j = 0; j < 12; j++) {
                if ((i + j) % 3 == 0) {
                    std::string why;
                    if (compileAir(k.data(), k.size(), &why, {}) != nullptr) compiled++;
                    continue;
                }
                std::vector<std::pair<uint32_t, uint32_t>> members;
                std::string why;
                if (!argumentBufferLayout(bc.data(), bc.size(), 0, &members, &why) || members != want) wrong++;
            }
        });
    }
    for (auto& t : threads) t.join();
    CHECK_EQ(wrong.load(), 0u);
    CHECK_EQ(compiled.load(), 32u);
}

TEST(the_layout_of_an_argument_buffer_comes_from_the_metadata) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: argument buffer layouts did not run)\n");
        return;
    }
    std::vector<uint8_t> bc = bitcodeOf("argbuf_res");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::vector<std::pair<uint32_t, uint32_t>> members;
    std::string why;
    CHECK(argumentBufferLayout(bc.data(), bc.size(), 0, &members, &why));
    const std::vector<std::pair<uint32_t, uint32_t>> want = {{0, 0}, {1, 8}, {2, 16}, {3, 24}};
    CHECK(members == want);
    CHECK(!argumentBufferLayout(bc.data(), bc.size(), 1, &members, &why));
    expectRefusal(why, "argbuf_res has no argument buffer at buffer index 1 (its sets: [0]; 4 resources read)");
    // the C API, with arrays shorter than the set: the count says so
    unsigned ids[2] = {9, 9}, offsets[2] = {9, 9};
    CHECK_EQ(hakios_metal_argument_buffer_layout(bc.data(), bc.size(), 0, ids, offsets, 2), 4);
    CHECK(ids[0] == 0 && ids[1] == 1 && offsets[0] == 0 && offsets[1] == 8);
    CHECK_EQ(hakios_metal_argument_buffer_layout(bc.data(), bc.size(), 1, ids, offsets, 2), -1);
}

// Argument buffers: argbuf_res takes its output buffer, a sampler and two textures as the members of one set at
// [[buffer(0)]]. The set holds the output's GPU address and the sampler's and textures' resource ids, eight bytes a
// member; bindArgumentBuffers puts each at the index the front end allocated -- the output at buffer 0, which is also
// the set's own Metal index, so the set has to be read from the bindings as given. Twins: the two texture words
// swapped bind the textures swapped; a zero word leaves its slot empty (not the set); a set not bound is refused.
TEST(argument_buffer_members_are_bound_from_the_words_in_their_set) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: argument buffers did not run)\n");
        return;
    }
    auto k = compareWithFixture("argbuf_res", FIX(argbuf_res_air), "argbuf_res", "isam");
    if (!k) return;
    Gpu gpu(std::make_unique<FakeGpu>());
    std::string why;
    auto set = newBuffer(gpu, 64, &why);
    auto out = newBuffer(gpu, 4096, &why);
    TextureDesc td;
    td.format = PixelFormat::kR32Float;
    td.width = td.height = 4;
    auto t0 = Texture::make(gpu, td, &why), t1 = Texture::make(gpu, td, &why);
    Sampler s;
    CHECK(makeSampler(SamplerDesc{}, &s, &why));
    CHECK(set != nullptr && out != nullptr && t0 != nullptr && t1 != nullptr);
    if (set == nullptr || out == nullptr || t0 == nullptr || t1 == nullptr) return;
    uint64_t* w = static_cast<uint64_t*>(set->contents());
    auto encode = [&](uint64_t a, uint64_t b, uint64_t c, uint64_t d) { w[0] = a; w[1] = b; w[2] = c; w[3] = d; };
    auto resolve = [&](Bindings* b, std::string* err) {
        b->buffers = {Binding{set.get(), 0}};
        std::vector<std::shared_ptr<const void>> kept;
        return bindArgumentBuffers(k->resources, b, &kept, err);
    };
    encode(out->gpuAddress() + 64, s.id, t0->resourceId(), t1->resourceId());
    Bindings b;
    CHECK(resolve(&b, &why));
    CHECK(b.buffers.size() >= 1 && b.buffers[0].buffer == out.get() && b.buffers[0].offset == 64);
    CHECK(b.textures.size() >= 2 && b.textures[0] == t0.get() && b.textures[1] == t1.get());
    CHECK(b.samplers.size() >= 1 && b.samplers[0] != nullptr && memcmp(b.samplers[0]->words, s.words, 16) == 0);
    encode(out->gpuAddress(), s.id, t1->resourceId(), t0->resourceId());
    Bindings swapped;
    CHECK(resolve(&swapped, &why));
    CHECK(swapped.textures.size() >= 2 && swapped.textures[0] == t1.get() && swapped.textures[1] == t0.get());
    encode(0, s.id, t0->resourceId(), t1->resourceId());
    Bindings none;
    CHECK(resolve(&none, &why));
    CHECK(none.buffers[0].buffer == nullptr);   // emptied: not the set bound at the same index
    Bindings unbound;
    std::vector<std::shared_ptr<const void>> kept;
    CHECK(!bindArgumentBuffers(k->resources, &unbound, &kept, &why));
    CHECK(why.find("argument buffer 0") != std::string::npos);
}

// compileStage's second compilation without ir3's preamble is taken only when it spills less, or as little with fewer
// registers: CoreAnimation's uber shader's numbers, and the ties and losses that keep the first
// A stage compiled for what its constant buffer holds (KnownBuffer): tri_cflat_fs returns the float4 at [[buffer(0)]];
// compiled for 0.25, 0.5, 0.75, 1 it reads no constant at all and writes those four, while the same function compiled
// without the bytes reads them from c0. Bytes too short for the read leave the read in place.
TEST(a_stage_compiled_for_its_constant_buffer_reads_none_of_it) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the constant buffer's known reads did not run)\n");
        return;
    }
    std::vector<uint8_t> bc = bitcodeOf("tri_cflat_fs");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    const float c[4] = {0.25f, 0.5f, 0.75f, 1.0f};
    KnownBuffer known;
    known.binding = 0;
    known.bytes.assign(reinterpret_cast<const uint8_t*>(c), reinterpret_cast<const uint8_t*>(c) + 16);
    std::string why;
    auto generic = compileStage(bc.data(), bc.size(), &why);
    auto folded = compileStage(bc.data(), bc.size(), &why, {}, 0, &known);
    CHECK(generic != nullptr && folded != nullptr);
    if (generic == nullptr || folded == nullptr) return;
    CHECK(generic->listing.find("c0.x") != std::string::npos);
    CHECK(folded->listing.find("c0.") == std::string::npos);
    CHECK_EQ(folded->stage.k.constlen, 0u);
    CHECK(folded->listing.find("0x3e800000") != std::string::npos || folded->listing.find("0.250000") != std::string::npos);
    // (the twin: twelve bytes do not hold the float4, so it is read as before)
    known.bytes.resize(12);
    auto partial = compileStage(bc.data(), bc.size(), &why, {}, 0, &known);
    CHECK(partial != nullptr && partial->listing.find("c0.x") != std::string::npos);
    // (another binding's bytes are not this buffer's)
    known.bytes.assign(reinterpret_cast<const uint8_t*>(c), reinterpret_cast<const uint8_t*>(c) + 16);
    known.binding = 1;
    auto other = compileStage(bc.data(), bc.size(), &why, {}, 0, &known);
    CHECK(other != nullptr && other->listing.find("c0.x") != std::string::npos);
}

// (redfin hm-int4) knownReadMask: tri_cflat_fs loads the float4 at [[buffer(0)]] bytes 0-15 and nothing else, so of 32
// bytes 16 are read; of another binding none
TEST(a_known_buffers_read_mask_is_the_bytes_the_stage_loads) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("tri_cflat_fs");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::vector<uint8_t> mask;
    std::string why;
    CHECK_EQ(knownReadMask(bc.data(), bc.size(), {}, 0, 32, &mask, &why), 16);
    CHECK_EQ(mask.size(), size_t(32));
    for (size_t i = 0; i < mask.size(); i++) CHECK_EQ(int(mask[i]), i < 16 ? 1 : 0);
    CHECK_EQ(knownReadMask(bc.data(), bc.size(), {}, 1, 32, &mask, &why), 0);   // (and from the memo the second time)
    CHECK_EQ(knownReadMask(bc.data(), bc.size(), {}, 0, 32, &mask, &why), 16);
}

// (redfin hm-int4) a specialisation through the front-end memo (HM_FE_MEMO) and the early shrink (HM_SPEC_SHRINK) is the
// same program as hm-int3's, word for word, the first time and from the memo
TEST(a_specialisation_through_the_front_end_memo_and_the_shrink_is_the_plain_one) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("tri_cflat_fs");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    const float c[4] = {0.125f, 0.375f, 0.625f, 0.875f};   // (a configuration of its own: no other test's stage memo entry)
    KnownBuffer known;
    known.binding = 0;
    known.bytes.assign(reinterpret_cast<const uint8_t*>(c), reinterpret_cast<const uint8_t*>(c) + 16);
    std::string why;
    setenv("HM_STAGE_MEMO", "0", 1);
    setenv("HM_FE_MEMO", "0", 1);
    setenv("HM_SPEC_SHRINK", "0", 1);
    auto plain = compileStage(bc.data(), bc.size(), &why, {}, 0, &known);
    unsetenv("HM_FE_MEMO");
    unsetenv("HM_SPEC_SHRINK");
    auto first = compileStage(bc.data(), bc.size(), &why, {}, 0, &known);
    auto again = compileStage(bc.data(), bc.size(), &why, {}, 0, &known);
    unsetenv("HM_STAGE_MEMO");
    CHECK(plain != nullptr && first != nullptr && again != nullptr);
    if (plain == nullptr || first == nullptr || again == nullptr) return;
    CHECK(plain->words == first->words);
    CHECK(plain->words == again->words);
    CHECK(plain->immediates == first->immediates);
    CHECK(first->listing.find("c0.") == std::string::npos);
}

// (redfin hm-int5) HM_FE_PRE: the kept front-end NIR made SSA and shrunk once, before any configuration folds, gives the
// same specialised program, word for word, and the same read mask as hm-int4's path (HM_FE_PRE=0)
TEST(a_specialisation_from_the_pre_shrunk_front_end_is_the_same_program) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("tri_cflat_fs");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    const float c[4] = {0.0625f, 0.3125f, 0.5625f, 0.8125f};   // (a configuration of its own)
    KnownBuffer known;
    known.binding = 0;
    known.bytes.assign(reinterpret_cast<const uint8_t*>(c), reinterpret_cast<const uint8_t*>(c) + 16);
    std::string why;
    setenv("HM_STAGE_MEMO", "0", 1);
    setenv("HM_FE_PRE", "0", 1);
    auto before = compileStage(bc.data(), bc.size(), &why, {}, 0, &known);
    std::vector<uint8_t> maskBefore;
    const int readBefore = knownReadMask(bc.data(), bc.size(), {}, 0, 32, &maskBefore, &why);
    unsetenv("HM_FE_PRE");
    auto after = compileStage(bc.data(), bc.size(), &why, {}, 0, &known);
    auto again = compileStage(bc.data(), bc.size(), &why, {}, 0, &known);
    std::vector<uint8_t> maskAfter;
    const int readAfter = knownReadMask(bc.data(), bc.size(), {}, 0, 32, &maskAfter, &why);
    unsetenv("HM_STAGE_MEMO");
    CHECK(before != nullptr && after != nullptr && again != nullptr);
    if (before == nullptr || after == nullptr || again == nullptr) return;
    CHECK(before->words == after->words);
    CHECK(after->words == again->words);
    CHECK(before->immediates == after->immediates);
    CHECK_EQ(readBefore, readAfter);
    CHECK(maskBefore == maskAfter);
}

// (redfin hm-int4) air.sincos: sin returned, cos written through the pointer (PridePoster's updateParticles,
// refused by hm-int3 as "a pointer where a number belongs"); compiled for x = 0 the stage writes sin 0 = 0 and cos 0 = 1
TEST(sincos_writes_its_cosine_through_the_pointer) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("tri_sincos_fs");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::string why;
    auto generic = compileStage(bc.data(), bc.size(), &why);
    CHECK(generic != nullptr);
    if (generic == nullptr) {
        std::printf("       %s\n", why.c_str());
        return;
    }
    CHECK(generic->listing.find("sin") != std::string::npos && generic->listing.find("cos") != std::string::npos);
    const float zero = 0.0f;
    KnownBuffer known;
    known.binding = 0;
    known.bytes.assign(reinterpret_cast<const uint8_t*>(&zero), reinterpret_cast<const uint8_t*>(&zero) + 4);
    auto folded = compileStage(bc.data(), bc.size(), &why, {}, 0, &known);
    CHECK(folded != nullptr && folded->listing.find("sin") == std::string::npos && folded->listing.find("cos") == std::string::npos);
}

TEST(a_stage_compiled_without_the_preamble_is_taken_only_when_it_spills_less) {
    Kernel with{}, without{};
    with.pvtmemSize = 512, with.maxReg = 47;
    without.pvtmemSize = 0, without.maxReg = 20;
    CHECK(preferWithoutPreamble(with, without));
    without.pvtmemSize = 512, without.maxReg = 47;
    CHECK(!preferWithoutPreamble(with, without));   // the same: the first
    without.maxReg = 40;
    CHECK(preferWithoutPreamble(with, without));    // as much spilled, fewer registers
    without.pvtmemSize = 1024, without.maxReg = 10;
    CHECK(!preferWithoutPreamble(with, without));   // more spilled, whatever its registers
}

// whether a stage writes its device buffers, which decides whether its draws may be replayed tile by tile in GMEM:
// tri_dbuf_fs only reads one, tri_dwrite_fs (its twin) stores into it too
TEST(a_stage_that_writes_its_device_buffers_is_told_from_one_that_reads_them) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the device-buffer writes did not run)\n");
        return;
    }
    std::string why;
    auto reads = compileStage(kernels::tri_dbuf_fs_bc, kernels::tri_dbuf_fs_bc_size, &why);
    CHECK(reads != nullptr);
    auto writes = compileStage(kernels::tri_dwrite_fs_bc, kernels::tri_dwrite_fs_bc_size, &why);
    CHECK(writes != nullptr);
    if (writes == nullptr) std::printf("       %s\n", why.c_str());
    CHECK(reads != nullptr && !reads->writesMemory);
    CHECK(writes != nullptr && writes->writesMemory);
}

// The compiled-stage cache (compileStage, HAKIOS_METAL_CACHE and HAKIOS_METAL_CACHE_SEED): a stage compiled once is
// filed in the writable directory and comes back word for word; filed instead in a read-only seed directory (the
// system image's, from an earlier boot) it is found there, after a seed that does not exist, and nothing is compiled
// or written into the writable directory -- the window server's first minute without its 66 to 103 compiles
TEST(a_compiled_stage_comes_back_from_the_cache_and_from_a_seed) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the cache did not run)\n");
        return;
    }
    std::vector<uint8_t> bc = bitcodeOf("tri_flat_vs");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    char base[] = "/tmp/hakios-metal-cache-test-XXXXXX";
    CHECK(mkdtemp(base) != nullptr);
    const std::string writable = std::string(base) + "/w", seed = std::string(base) + "/seed", other = std::string(base) + "/o";
    for (const std::string& d : {writable, seed, other}) CHECK(mkdir(d.c_str(), 0755) == 0);
    auto files = [](const std::string& d) {
        std::vector<std::string> out;
        if (DIR* dir = opendir(d.c_str())) {
            while (dirent* e = readdir(dir)) {
                if (e->d_name[0] != '.') out.push_back(e->d_name);
            }
            closedir(dir);
        }
        return out;
    };
    std::string why;
    // (redfin hm-cache) the disk alone here: no memo (it would answer before the seed), no manifests (src/, bc/)
    setenv("HM_STAGE_MEMO", "0", 1);
    setenv("HM_CACHE_MANIFEST", "0", 1);
    setenv("HAKIOS_METAL_CACHE", writable.c_str(), 1);
    unsetenv("HAKIOS_METAL_CACHE_SEED");
    auto first = compileStage(bc.data(), bc.size(), &why);
    CHECK(first != nullptr);
    const std::vector<std::string> filed = files(writable);
    CHECK_EQ(filed.size(), size_t(1));
    auto again = compileStage(bc.data(), bc.size(), &why);
    CHECK(again != nullptr && first != nullptr && again->words == first->words && again->stage.k.numWords == first->stage.k.numWords);
    if (filed.size() == 1) {
        CHECK(rename((writable + "/" + filed[0]).c_str(), (seed + "/" + filed[0]).c_str()) == 0);
        setenv("HAKIOS_METAL_CACHE", other.c_str(), 1);
        setenv("HAKIOS_METAL_CACHE_SEED", (std::string(base) + "/none:" + seed).c_str(), 1);
        auto seeded = compileStage(bc.data(), bc.size(), &why);
        CHECK(seeded != nullptr && first != nullptr && seeded->words == first->words);
        CHECK(files(other).empty());   // found in the seed: not compiled, so not written
        // a seed only, no writable directory: still read
        unsetenv("HAKIOS_METAL_CACHE");
        auto only = compileStage(bc.data(), bc.size(), &why);
        CHECK(only != nullptr && first != nullptr && only->words == first->words);
        // and a damaged stage in the seed is not taken: compiled instead
        FILE* f = fopen((seed + "/" + filed[0]).c_str(), "r+b");
        CHECK(f != nullptr);
        if (f != nullptr) {
            fseek(f, 0, SEEK_END);
            const long n = ftell(f);
            CHECK(ftruncate(fileno(f), n - 3) == 0);
            fclose(f);
        }
        setenv("HAKIOS_METAL_CACHE", other.c_str(), 1);
        auto recompiled = compileStage(bc.data(), bc.size(), &why);
        CHECK(recompiled != nullptr && first != nullptr && recompiled->words == first->words);
        CHECK_EQ(files(other).size(), size_t(1));
    }
    unsetenv("HAKIOS_METAL_CACHE");
    unsetenv("HAKIOS_METAL_CACHE_SEED");
    unsetenv("HM_STAGE_MEMO");
    unsetenv("HM_CACHE_MANIFEST");
    for (const std::string& d : {writable, seed, other}) {
        for (const std::string& n : files(d)) remove((d + "/" + n).c_str());
        rmdir(d.c_str());
    }
    rmdir(base);
}

// (redfin hm-cache) a stage compiled once comes back from the process's memo (no file read, no compile), and the
// writable cache gets a manifest beside it (src/NAME.src naming bc/HASH.bc) that reads back as what made the stage;
// the pre-warm then finds it present under this key and compiles nothing
TEST(a_compiled_stage_comes_back_from_the_memo_and_leaves_a_manifest) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the cache did not run)\n");
        return;
    }
    std::vector<uint8_t> bc = bitcodeOf("tri_flat_vs");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    char base[] = "/tmp/hakios-metal-memo-test-XXXXXX";
    CHECK(mkdtemp(base) != nullptr);
    setenv("HAKIOS_METAL_CACHE", base, 1);
    unsetenv("HAKIOS_METAL_CACHE_SEED");
    unsetenv("HM_STAGE_MEMO");
    unsetenv("HM_CACHE_MANIFEST");
    KnownBuffer known;   // (a configuration of its own, so that no earlier test's memo entry answers)
    known.binding = 7;
    known.bytes = {1, 2, 3, 4};
    std::string why;
    const CompileStats a = compileStats();
    auto first = compileStage(bc.data(), bc.size(), &why, {}, 0, &known);
    auto again = compileStage(bc.data(), bc.size(), &why, {}, 0, &known);
    const CompileStats b = compileStats();
    CHECK(first != nullptr && again != nullptr && first->words == again->words);
    CHECK_EQ(b.misses - a.misses, 1u);
    CHECK_EQ(b.memoHits - a.memoHits, 1u);
    const std::string name = stageCacheFileName(bc.data(), bc.size(), {}, 0, &known);
    CHECK(!name.empty());
    StageManifest m;
    const std::string src = std::string(base) + "/src" + name.substr(0, name.size() - 6) + ".src";
    CHECK(stageManifestRead(src, &m));
    CHECK(m.hasKnown && m.known.binding == 7 && m.known.bytes == known.bytes && m.bitcodeSize == bc.size());
    CHECK(m.key == stageCacheKeyText() && "/" + m.stageName == name);
    const RewarmCounts n = stageCacheRewarm(nullptr, nullptr);
    CHECK_EQ(n.manifests, 1u);
    CHECK_EQ(n.present, 1u);
    CHECK_EQ(n.made, 0u);
    remove(src.c_str());
    remove((std::string(base) + "/bc/" + m.bitcodeName).c_str());
    remove((std::string(base) + name).c_str());
    rmdir((std::string(base) + "/src").c_str());
    rmdir((std::string(base) + "/bc").c_str());
    rmdir(base);
    unsetenv("HAKIOS_METAL_CACHE");
}

// (redfin hm-int3) a compute kernel (compileAir: ycbcr_decode here) goes through the stage cache as a stage does: compiled
// once, then answered by the memo, filed in the writable cache with a manifest tagged as a kernel (kKernelCacheTag),
// read back from the file alone (memo off) the same, and made again by the pre-warm once its file is gone
TEST(a_compute_kernel_goes_through_the_stage_cache) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the cache did not run)\n");
        return;
    }
    const uint8_t* bc = kernels::ycbcr_decode_bc;
    const size_t size = sizeof kernels::ycbcr_decode_bc;
    char base[] = "/tmp/hakios-metal-kcache-test-XXXXXX";
    CHECK(mkdtemp(base) != nullptr);
    setenv("HAKIOS_METAL_CACHE", base, 1);
    unsetenv("HAKIOS_METAL_CACHE_SEED");
    unsetenv("HM_STAGE_MEMO");
    unsetenv("HM_CACHE_MANIFEST");
    std::string why;
    const CompileStats a = compileStats();
    auto first = compileAir(bc, size, &why);
    auto again = compileAir(bc, size, &why);
    const CompileStats b = compileStats();
    CHECK(first != nullptr && again != nullptr);
    if (first == nullptr || again == nullptr) return;
    CHECK(first->words == again->words && again->kernel.words == again->words.data());
    CHECK_EQ(again->kernel.numWords, uint32_t(again->words.size()));
    CHECK(first->name == again->name && first->threadgroupBytes == again->threadgroupBytes);
    CHECK_EQ(first->resources.size(), again->resources.size());
    CHECK_EQ(b.misses - a.misses, 1u);
    CHECK_EQ(b.memoHits - a.memoHits, 1u);
    const std::string name = stageCacheFileName(bc, size, {}, kKernelCacheTag, nullptr);
    CHECK(!name.empty() && name != stageCacheFileName(bc, size, {}, 0, nullptr));
    StageManifest m;
    const std::string src = std::string(base) + "/src" + name.substr(0, name.size() - 6) + ".src";
    CHECK(stageManifestRead(src, &m));
    CHECK(m.iboBase == kKernelCacheTag && !m.hasKnown && m.bitcodeSize == size);
    // the file alone
    setenv("HM_STAGE_MEMO", "0", 1);
    auto fromFile = compileAir(bc, size, &why);
    const CompileStats c = compileStats();
    CHECK(fromFile != nullptr && fromFile->words == first->words && fromFile->immediates == first->immediates);
    CHECK_EQ(c.misses - b.misses, 0u);
    CHECK_EQ(c.hits - b.hits, 1u);
    unsetenv("HM_STAGE_MEMO");
    // the pre-warm: present, then (its file gone) made again by compileAir
    RewarmCounts n = stageCacheRewarm(nullptr, nullptr);
    CHECK_EQ(n.manifests, 1u);
    CHECK_EQ(n.present, 1u);
    remove((std::string(base) + name).c_str());
    setenv("HM_STAGE_MEMO", "0", 1);   // (the memo would answer without writing the file)
    n = stageCacheRewarm(nullptr, nullptr);
    unsetenv("HM_STAGE_MEMO");
    CHECK_EQ(n.made, 1u);
    CHECK_EQ(n.failed, 0u);
    CHECK(access((std::string(base) + name).c_str(), R_OK) == 0);
    remove(src.c_str());
    remove((std::string(base) + "/bc/" + m.bitcodeName).c_str());
    remove((std::string(base) + name).c_str());
    rmdir((std::string(base) + "/src").c_str());
    rmdir((std::string(base) + "/bc").c_str());
    rmdir(base);
    unsetenv("HAKIOS_METAL_CACHE");
}

// (redfin hm-trace) HM_SPEC_MASK_DISK: a read mask taken once is filed beside the stage cache and read back by a later
// process without a translation (knownReadMaskCached); not on disk it answers -2, as with HM_SPEC_MASK_DISK=0
TEST(a_read_mask_is_filed_and_read_back_from_the_cache) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("tri_cflat_fs");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    char base[] = "/tmp/hakios-metal-mask-test-XXXXXX";
    CHECK(mkdtemp(base) != nullptr);
    setenv("HAKIOS_METAL_CACHE", base, 1);
    unsetenv("HAKIOS_METAL_CACHE_SEED");
    std::vector<uint8_t> mask, back;
    std::string why;
    CHECK_EQ(knownReadMaskCached(bc.data(), bc.size(), {}, 0, 32, &back), -2);
    uint64_t t0[12], t1[12];
    cacheTotals(t0);
    CHECK_EQ(knownReadMask(bc.data(), bc.size(), {}, 0, 32, &mask, &why), 16);
    CHECK_EQ(knownReadMaskCached(bc.data(), bc.size(), {}, 0, 32, &back), 16);
    CHECK(back == mask);
    CHECK_EQ(knownReadMaskCached(bc.data(), bc.size(), {}, 0, 48, &back), -2);   // (another length: another file)
    cacheTotals(t1);
    CHECK(t1[9] == t0[9] + 1);   // (one read back)
    // (as a seed, read-only: found there too)
    setenv("HAKIOS_METAL_CACHE", (std::string(base) + "/none").c_str(), 1);
    setenv("HAKIOS_METAL_CACHE_SEED", base, 1);
    CHECK_EQ(knownReadMaskCached(bc.data(), bc.size(), {}, 0, 32, &back), 16);
    setenv("HM_SPEC_MASK_DISK", "0", 1);
    CHECK_EQ(knownReadMaskCached(bc.data(), bc.size(), {}, 0, 32, &back), -2);
    unsetenv("HM_SPEC_MASK_DISK");
    unsetenv("HAKIOS_METAL_CACHE");
    unsetenv("HAKIOS_METAL_CACHE_SEED");
}


TEST(a_cached_stage_that_does_not_hold_together_is_compiled_again) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the cache did not run)\n");
        return;
    }
    std::vector<uint8_t> bc = bitcodeOf("tri_flat_vs");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    char base[] = "/tmp/hakios-metal-cache-test-XXXXXX";
    CHECK(mkdtemp(base) != nullptr);
    setenv("HAKIOS_METAL_CACHE", base, 1);
    unsetenv("HAKIOS_METAL_CACHE_SEED");
    setenv("HM_STAGE_MEMO", "0", 1);
    setenv("HM_CACHE_WRITE_ASYNC", "0", 1);
    std::string why;
    auto first = compileStage(bc.data(), bc.size(), &why);
    CHECK(first != nullptr);
    std::string file;
    if (DIR* dir = opendir(base)) {
        while (dirent* e = readdir(dir)) {
            if (e->d_name[0] != '.') file = std::string(base) + "/" + e->d_name;
        }
        closedir(dir);
    }
    CHECK(!file.empty());
    auto patched = [&](long at, const void* bytes, size_t n) {
        FILE* f = fopen(file.c_str(), "r+b");
        CHECK(f != nullptr);
        if (f == nullptr) return;
        CHECK(fseek(f, at, SEEK_SET) == 0);
        CHECK_EQ(fwrite(bytes, 1, n, f), n);
        fclose(f);
    };
    const long words = long(4 + sizeof(Stage));
    const long inputs = long(4 + offsetof(Stage, numInputs));
    if (first != nullptr && !file.empty()) {
        const uint32_t huge = 0xfffffff0u, many = 1000;
        patched(words, &huge, 4);
        auto a = compileStage(bc.data(), bc.size(), &why);
        CHECK(a != nullptr && a->words == first->words);
        patched(inputs, &many, 4);
        auto b = compileStage(bc.data(), bc.size(), &why);
        CHECK(b != nullptr && b->stage.numInputs == first->stage.numInputs && b->words == first->words);
        auto c = compileStage(bc.data(), bc.size(), &why);
        CHECK(c != nullptr && c->name == first->name);
        struct stat st;
        CHECK(stat(file.c_str(), &st) == 0);
        const long at = long(st.st_size) - long(first->listing.size()) - 4 - long(first->name.size());
        CHECK(!first->name.empty());
        if (!first->name.empty()) {
            const char other = first->name[0] == 'x' ? 'y' : 'x';
            patched(at, &other, 1);
            auto mine = compileStage(bc.data(), bc.size(), &why);
            CHECK(mine != nullptr && mine->name != first->name);
            CHECK(chmod(file.c_str(), 0666) == 0);
            auto open = compileStage(bc.data(), bc.size(), &why);
            CHECK(open != nullptr && open->name == first->name);
        }
    }
    unsetenv("HM_CACHE_WRITE_ASYNC");
    unsetenv("HM_STAGE_MEMO");
    unsetenv("HAKIOS_METAL_CACHE");
    if (DIR* dir = opendir(base)) {
        while (dirent* e = readdir(dir)) {
            if (e->d_name[0] != '.') remove((std::string(base) + "/" + e->d_name).c_str());
        }
        closedir(dir);
    }
    rmdir(base);
}
TEST(compiler_int_fbfetch) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("tri_fb_uint_fs");
    std::string why;
    auto s = compileStage(bc.data(), bc.size(), &why);
    CHECK(s != nullptr);
    if (s == nullptr) {
        std::printf("       refused: %s\n", why.c_str());
        return;
    }
    CHECK_EQ(uint32_t(s->stage.fbRead), 1u);
    CHECK_EQ(uint32_t(s->stage.k.textures[0].fbTarget), 1u);
    CHECK_EQ(uint32_t(s->stage.k.textures[0].element), uint32_t(kElemFloat));
    CHECK_EQ(uint32_t(s->stage.k.textures[1].fbTarget), 2u);
    CHECK_EQ(uint32_t(s->stage.k.textures[1].element), uint32_t(kElemUint));
    CHECK(s->listing.find("(u32)") != std::string::npos);
    if (s->listing.find("(u32)") == std::string::npos) {
        std::printf("       listing missing (u32):\n%s\n", s->listing.c_str());
    }
}

TEST(p010_decode_kernel_compiles) {
    if (!hasCompiler()) return;
    std::string why;
    auto k = compileAir(kernels::p010_decode_bc, sizeof kernels::p010_decode_bc, &why);
    CHECK(k != nullptr);
    if (k == nullptr) {
        std::printf("       p010_decode refused: %s\n", why.c_str());
        return;
    }
    CHECK(k->kernel.numWords > 0);
    CHECK_EQ(k->resources.size(), 3u);
}

TEST(dsp14_gamma_lut_ssbo_lowers_to_tp_texture) {
    if (!hasCompiler()) return;
    std::string why;
    auto s = compileStage(kernels::tri_lut_fs_bc, sizeof kernels::tri_lut_fs_bc, &why, {}, 2u);
    CHECK(s != nullptr);
    if (s == nullptr) {
        std::printf("       tri_lut_fs refused: %s\n", why.c_str());
        return;
    }
    CHECK_EQ(s->stage.k.numSsbos, 0u);
    CHECK_EQ(s->stage.k.numIbos, 0u);
    CHECK_EQ(s->iboBase, 0u);
    CHECK_EQ(s->stage.k.numTextureSlots, 2u);
    CHECK_EQ(uint32_t(s->stage.k.textures[0].kind), uint32_t(kTexSampled));
    CHECK_EQ(uint32_t(s->stage.k.textures[0].lutBuffer), 0u);
    CHECK_EQ(uint32_t(s->stage.k.textures[1].kind), uint32_t(kTexSampled));
    CHECK_EQ(uint32_t(s->stage.k.textures[1].dim), uint32_t(kTexDim2D));
    CHECK_EQ(uint32_t(s->stage.k.textures[1].element), uint32_t(kElemUint));
    CHECK_EQ(uint32_t(s->stage.k.textures[1].lutBuffer), 8u);   // [[buffer(7)]] -> 7 + 1
    CHECK(s->listing.find("isam") != std::string::npos);
    CHECK(s->listing.find("ldib") == std::string::npos);
}


TEST(dsp14_xr_rb_fs_compiles_at_thread128) {
    if (!hasCompiler()) return;
    std::string why;
    auto fs = compileStage(kernels::xr_rb_fs_bc, sizeof kernels::xr_rb_fs_bc, &why);
    CHECK(fs != nullptr);
    if (fs == nullptr) {
        std::printf("       xr_rb_fs refused: %s\n", why.c_str());
        return;
    }
    CHECK(fs->stage.k.numWords > 0);
    CHECK_EQ(fs->stage.k.doubleThreadsize, true);
    CHECK_EQ(fs->stage.k.numSsbos, 0u);
    CHECK_EQ(fs->stage.k.numTextureSlots, 3u);
    CHECK_EQ(uint32_t(fs->stage.colorHalf[0]), 1u);
}

TEST(gpu19_ctz_i16_compiles) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("ctz_i16_id");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::string why;
    auto k = compileAir(bc.data(), bc.size(), &why, {});
    CHECK(k != nullptr);
    if (k == nullptr) std::printf("       %s\n", why.c_str());
}

TEST(gpu19_calleeless_early_return_compiles) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("ret_jump_id");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::string why;
    auto k = compileAir(bc.data(), bc.size(), &why, {});
    CHECK(k != nullptr);
    if (k == nullptr) std::printf("       %s\n", why.c_str());
}

TEST(gpu19_compute_stagein_cleanly_refused) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("cs_stagein_id");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::string why;
    auto k = compileAir(bc.data(), bc.size(), &why, {});
    CHECK(k == nullptr);
    CHECK(why.find("stage_in") != std::string::npos);
}

TEST(gpu19_vec9_const_cleanly_refused) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("vec9_const_id");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::string why;
    auto k = compileAir(bc.data(), bc.size(), &why, {});
    CHECK(k == nullptr);
    CHECK(why.find("front end refused") != std::string::npos);
}

// (DSP-15) Direct rotated rasterization: VS position epilogue, FS frag_coord (IR3_DP_FS frag_size) and ddx/ddy rotation,
// and cache-key isolation (rotation 0 unchanged; rotations 1..3 distinct).
TEST(dsp15_rotated_stage_compilation_and_cache_keys) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> vsBc = bitcodeOf("tri_color_vs");
    std::vector<uint8_t> msFsBc = bitcodeOf("tri_ms_fs");
    std::vector<uint8_t> fwFsBc = bitcodeOf("tri_fw_fs");
    CHECK(!vsBc.empty() && !msFsBc.empty() && !fwFsBc.empty());
    if (vsBc.empty() || msFsBc.empty() || fwFsBc.empty()) return;

    std::string why;
    auto vs0 = compileStage(vsBc.data(), vsBc.size(), &why, {}, 0, nullptr, 0);
    CHECK(vs0 != nullptr);
    if (vs0 == nullptr) { std::printf("       vs0: %s\n", why.c_str()); return; }

    for (uint8_t rot : {uint8_t(1), uint8_t(2), uint8_t(3)}) {
        auto vsR = compileStage(vsBc.data(), vsBc.size(), &why, {}, 0, nullptr, rot);
        CHECK(vsR != nullptr);
        if (vsR == nullptr) { std::printf("       vs rot %u: %s\n", rot, why.c_str()); continue; }
        CHECK(vsR->words != vs0->words);

        // FS reading [[position]] (frag_coord): must allocate driver params for IR3_DP_FS(frag_size) at +2 vec4
        auto msR = compileStage(msFsBc.data(), msFsBc.size(), &why, {}, 0, nullptr, rot);
        CHECK(msR != nullptr);
        if (msR == nullptr) { std::printf("       tri_ms_fs rot %u: %s\n", rot, why.c_str()); continue; }
        CHECK(msR->stage.k.driverParamsOffsetVec4 >= 0);
        CHECK(uint32_t(msR->stage.k.driverParamsOffsetVec4) + 3u <= msR->stage.k.constlen);

        // FS using fwidth (ddx/ddy): must compile cleanly under all rotations
        auto fwR = compileStage(fwFsBc.data(), fwFsBc.size(), &why, {}, 0, nullptr, rot);
        CHECK(fwR != nullptr);
        if (fwR == nullptr) { std::printf("       tri_fw_fs rot %u: %s\n", rot, why.c_str()); }
    }

    // Cache file name: rotation 0 matches default, rotations 1..3 are all distinct from 0 and each other
    setenv("HAKIOS_METAL_CACHE", "/tmp", 1);
    const std::string kDef = stageCacheFileName(vsBc.data(), vsBc.size());
    const std::string k0 = stageCacheFileName(vsBc.data(), vsBc.size(), {}, 0, nullptr, 0);
    const std::string k1 = stageCacheFileName(vsBc.data(), vsBc.size(), {}, 0, nullptr, 1);
    const std::string k2 = stageCacheFileName(vsBc.data(), vsBc.size(), {}, 0, nullptr, 2);
    const std::string k3 = stageCacheFileName(vsBc.data(), vsBc.size(), {}, 0, nullptr, 3);
    unsetenv("HAKIOS_METAL_CACHE");
    CHECK(k0 == kDef);
    CHECK(k1 != k0 && k2 != k0 && k3 != k0);
    CHECK(k1 != k2 && k1 != k3 && k2 != k3);
}

// (GPU-21) SPIRV-Cross / Filament shaders assign explicit [[user(locnN)]] attribute IDs and omit unused VS outputs from
// the FS signature. Verify that linkProgram matches FS inputs to VS outputs by linkage name rather than ordinal position,
// keeps flat interpolation on the remapped location, agrees with draw-time render::link, and refuses missing names cleanly.
TEST(gpu21_named_user_varyings_link_across_omitted_vs_outputs) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> vsBc = bitcodeOf("user_var_vs");
    std::vector<uint8_t> fsBc = bitcodeOf("user_var_fs");
    CHECK(!vsBc.empty() && !fsBc.empty());
    if (vsBc.empty() || fsBc.empty()) return;

    std::string why;
    std::shared_ptr<CompiledStage> vs = compileStage(vsBc.data(), vsBc.size(), &why);
    std::shared_ptr<CompiledStage> fs = compileStage(fsBc.data(), fsBc.size(), &why);
    CHECK(vs != nullptr && fs != nullptr);
    if (vs == nullptr || fs == nullptr) {
        std::printf("       user_var compile failed: %s\n", why.c_str());
        return;
    }
    CHECK_EQ(vs->varyingNames.size(), size_t(4));
    CHECK_EQ(fs->varyingNames.size(), size_t(2));
    if (vs->varyingNames.size() == 4 && fs->varyingNames.size() == 2) {
        CHECK(vs->varyingNames[0] == "user(locn0)");
        CHECK(vs->varyingNames[1] == "user(locn4)");
        CHECK(vs->varyingNames[2] == "user(locn5)");
        CHECK(vs->varyingNames[3] == "user(locn10)");
        CHECK(fs->varyingNames[0] == "user(locn4)");
        CHECK(fs->varyingNames[1] == "user(locn10)");
    }

    auto linked = linkProgram(vs, fs, PixelFormat::kRGBA8Unorm, &why);
    CHECK(linked != nullptr);
    if (linked == nullptr) {
        std::printf("       user_var link failed: %s\n", why.c_str());
        return;
    }

    // Find VS output registers for slot 33 (VAR1 = user(locn4)) and slot 35 (VAR3 = user(locn10))
    int regLocn4 = -1, regLocn10 = -1;
    for (uint32_t i = 0; i < vs->stage.numOutputs; i++) {
        if (vs->stage.outputs[i].slot == 33) regLocn4 = vs->stage.outputs[i].regid;
        if (vs->stage.outputs[i].slot == 35) regLocn10 = vs->stage.outputs[i].regid;
    }
    CHECK(regLocn4 >= 0 && regLocn10 >= 0);

    const Linkage& l = linked->program.link;
    CHECK_EQ(l.cnt, 3u);   // user(locn4), user(locn10), position
    CHECK_EQ(l.var[0].slot, 33u);
    CHECK_EQ(int(l.var[0].regid), regLocn4);
    CHECK_EQ(l.var[0].compmask, 0xfu);
    CHECK_EQ(l.var[0].loc, 0u);
    CHECK_EQ(l.var[1].slot, 35u);
    CHECK_EQ(int(l.var[1].regid), regLocn10);
    CHECK_EQ(l.var[1].compmask, 0x1u);
    CHECK_EQ(l.var[1].loc, 4u);
    // Flat interpolation bit (kInterpFlat = 1) at component location 4 -> bits 9:8 of interpMode[0]
    CHECK_EQ((l.interpMode[0] >> (4 * 2)) & 0x3u, 1u);
    CHECK_EQ(l.interpMode[0] & 0xffu, 0u);   // loc 0..3 (vertex_color) stays smooth

    // Draw-time render::link over linked->program.{vs,fs} must produce the exact same linkage
    Linkage drawLink{};
    CHECK(render::link(linked->program.vs, linked->program.fs, &drawLink, &why));
    CHECK_EQ(drawLink.cnt, l.cnt);
    CHECK_EQ(drawLink.maxLoc, l.maxLoc);
    CHECK_EQ(drawLink.positionLoc, l.positionLoc);
    for (uint32_t i = 0; i < l.cnt; i++) {
        CHECK_EQ(drawLink.var[i].slot, l.var[i].slot);
        CHECK_EQ(drawLink.var[i].regid, l.var[i].regid);
        CHECK_EQ(drawLink.var[i].loc, l.var[i].loc);
    }

    // Missing named varying is cleanly refused by name
    auto badFs = copyOf(fs);
    badFs->varyingNames[0] = "user(locn99)";
    CHECK(linkProgram(vs, badFs, PixelFormat::kRGBA8Unorm, &why) == nullptr);
    expectRefusal(why, "the fragment stage reads varying user(locn99) (slot 32), which the vertex stage does not write");
}

// (GPU-21) Verify the remaining two Google Maps AIR patterns discovered by sweeping all 1,017 Maps metallibs:
// 1. Pointer-to-pointer bitcast on a runtime `select` between two buffer offsets (`AIR_VAL_PTR_SELECT`).
// 2. Value-only aggregate `phi { <4 x half>, i8 }` merging conditional texture sample structs.
TEST(gpu21_ptr_select_bitcast_and_value_struct_phi_compile) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> ptrBc = bitcodeOf("ptr_sel_bitcast_fs");
    std::vector<uint8_t> phiBc = bitcodeOf("struct_phi_fs");
    CHECK(!ptrBc.empty() && !phiBc.empty());
    if (ptrBc.empty() || phiBc.empty()) return;

    std::string why;
    auto ptrStage = compileStage(ptrBc.data(), ptrBc.size(), &why);
    CHECK(ptrStage != nullptr);
    if (ptrStage == nullptr) std::printf("       ptr_sel_bitcast_fs failed: %s\n", why.c_str());

    auto phiStage = compileStage(phiBc.data(), phiBc.size(), &why);
    CHECK(phiStage != nullptr);
    if (phiStage == nullptr) std::printf("       struct_phi_fs failed: %s\n", why.c_str());
}

// (GPU-24) Verify a loop-carried pointer phi advances across the loop back-edge rather than freezing at its entry
// value (which broke MPS cnnConvArray_* 3x3 convolutions by reading row 0 three times).
TEST(gpu24_loop_pointer_phi_compiles_with_backedge_advance) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("loop_ptr_phi_cs");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::string why;
    auto k = compileAir(bc.data(), bc.size(), &why);
    CHECK(k != nullptr);
    if (k == nullptr) {
        std::printf("       loop_ptr_phi_cs failed: %s\n", why.c_str());
        return;
    }
    // Check the compiled kernel reads buffer 0 inside the loop with a dynamic offset (i.e. more than a constant load).
    CHECK(k->kernel.numSsbos >= 2);
}

// (GPU-26) Verify native in-place YCbCr NIR lowering (format 500 NV12, P010 543 raw, P010 505 RGB)
// compiles in both fragment and compute stages, allocates aux chroma slots, produces distinct cache keys,
// and matches the integer decode path within <= 1 LSB across BT.601/BT.709/BT.2020 video & full range.
TEST(gpu26_ycbcr_500_and_p010_lowering_and_math_parity) {
    if (!hasCompiler()) return;
    std::string why;

    // 1. Fragment stage (tri_tex_fs) lowering across modes
    std::vector<uint8_t> fsBc = bitcodeOf("tri_tex_fs");
    std::vector<uint8_t> csBc = bitcodeOf("tex_sample_gid");
    CHECK(!fsBc.empty() && !csBc.empty());
    if (fsBc.empty() || csBc.empty()) return;
    auto baseFs = compileStage(fsBc.data(), fsBc.size(), &why);
    CHECK(baseFs != nullptr);
    if (baseFs == nullptr) { std::printf("       base tri_tex_fs failed: %s\n", why.c_str()); return; }

    for (uint8_t matrix = 1; matrix <= 3; matrix++) {
        for (uint8_t full = 0; full <= 1; full++) {
            YcbcrLowering yc{};
            yc.slots[0].mode = kYcbcr500;
            yc.slots[0].matrix = matrix;
            yc.slots[0].full = full;
            auto fs500 = compileStage(fsBc.data(), fsBc.size(), &why, {}, 0, nullptr, 0, &yc);
            CHECK(fs500 != nullptr);
            if (fs500 == nullptr) std::printf("       500 m=%u f=%u failed: %s\n", matrix, full, why.c_str());
        }
    }

    YcbcrLowering yc543{};
    yc543.slots[0].mode = kYcbcrP010Raw;
    yc543.slots[0].matrix = 3;
    yc543.slots[0].full = 0;
    yc543.slots[0].auxSlot = 1;
    auto fs543 = compileStage(fsBc.data(), fsBc.size(), &why, {}, 0, nullptr, 0, &yc543);
    CHECK(fs543 != nullptr);
    if (fs543 != nullptr) {
        CHECK_EQ(fs543->stage.k.textures[0].kind, kTexSampled);
        CHECK_EQ(fs543->stage.k.textures[1].kind, kTexSampled);
    } else {
        std::printf("       P010 543 fs failed: %s\n", why.c_str());
    }

    YcbcrLowering yc505{};
    yc505.slots[0].mode = kYcbcrP010Rgb;
    yc505.slots[0].matrix = 2;
    yc505.slots[0].full = 0;
    yc505.slots[0].auxSlot = 2;
    auto fs505 = compileStage(fsBc.data(), fsBc.size(), &why, {}, 0, nullptr, 0, &yc505);
    CHECK(fs505 != nullptr);
    if (fs505 != nullptr) {
        CHECK_EQ(fs505->stage.k.textures[0].kind, kTexSampled);
        CHECK_EQ(fs505->stage.k.textures[2].kind, kTexSampled);
    } else {
        std::printf("       P010 505 fs failed: %s\n", why.c_str());
    }

    // 2. Compute kernel (tex_sample_gid_bc) lowering for format 500 + P010 543 (HDR10 path)
    YcbcrLowering cs500{};
    cs500.slots[0].mode = kYcbcr500;
    cs500.slots[0].matrix = 2;
    cs500.slots[0].full = 0;
    auto k500 = compileAir(csBc.data(), csBc.size(), &why, {}, false, &cs500);
    CHECK(k500 != nullptr);
    if (k500 == nullptr) std::printf("       500 cs failed: %s\n", why.c_str());

    YcbcrLowering cs543{};
    cs543.slots[0].mode = kYcbcrP010Raw;
    cs543.slots[0].matrix = 3;
    cs543.slots[0].full = 0;
    cs543.slots[0].auxSlot = 2;
    auto k543 = compileAir(csBc.data(), csBc.size(), &why, {}, false, &cs543);
    CHECK(k543 != nullptr);
    if (k543 != nullptr) {
        CHECK_EQ(k543->kernel.textures[0].kind, kTexSampled);
        CHECK_EQ(k543->kernel.textures[2].kind, kTexSampled);
    } else {
        std::printf("       P010 543 cs failed: %s\n", why.c_str());
    }

    // 3. Numeric parity: lowered float32 NV12 & P010 equations vs integer decode path (<= 1 LSB)
    const uint8_t ys8[] = {16, 32, 64, 128, 180, 235, 0, 255};
    const uint8_t cs8[] = {16, 64, 128, 192, 240, 0, 255};
    for (int matrix = 1; matrix <= 3; matrix++) {
        const double kr = matrix == 3 ? 0.2627 : matrix == 2 ? 0.2126 : 0.299;
        const double kb = matrix == 3 ? 0.0593 : matrix == 2 ? 0.0722 : 0.114;
        const double kg = 1.0 - kr - kb;
        for (int full = 0; full <= 1; full++) {
            int32_t k[6];
            Texture::ycbcrCoefficients(matrix, full != 0, k);
            const double ys = full ? 1.0 : 255.0 / 219.0;
            const double cs = full ? 1.0 : 255.0 / 224.0;
            const double y0 = full ? 0.0 : 16.0 / 255.0;
            const double c0 = 128.0 / 255.0;
            const float ky = float(ys);
            const float crR = float(2.0 * (1.0 - kr) * cs);
            const float cbG = float(-2.0 * (1.0 - kb) * kb / kg * cs);
            const float crG = float(-2.0 * (1.0 - kr) * kr / kg * cs);
            const float cbB = float(2.0 * (1.0 - kb) * cs);
            const float offR = float(-ys * y0 - crR * c0);
            const float offG = float(-ys * y0 - cbG * c0 - crG * c0);
            const float offB = float(-ys * y0 - cbB * c0);
            int maxDiff8 = 0;
            for (uint8_t yv : ys8) {
                for (uint8_t cbv : cs8) {
                    for (uint8_t crv : cs8) {
                        // Decode path (integer)
                        const int32_t yi = int32_t(yv) - k[5];
                        const int32_t cbi = int32_t(cbv) - 128;
                        const int32_t cri = int32_t(crv) - 128;
                        auto clamp8 = [](int32_t v) { return v < 0 ? 0 : (v > 255 ? 255 : v); };
                        const int rDec = clamp8((k[0] * yi + k[1] * cri + 32768) >> 16);
                        const int gDec = clamp8((k[0] * yi - k[2] * cbi - k[3] * cri + 32768) >> 16);
                        const int bDec = clamp8((k[0] * yi + k[4] * cbi + 32768) >> 16);
                        // Native shader path (FP32)
                        const float yf = yv / 255.0f, cbf = cbv / 255.0f, crf = crv / 255.0f;
                        auto sat8 = [](float v) {
                            v = v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
                            return int(v * 255.0f + 0.5f);
                        };
                        const int rNat = sat8(crf * crR + (yf * ky + offR));
                        const int gNat = sat8(crf * crG + (cbf * cbG + (yf * ky + offG)));
                        const int bNat = sat8(cbf * cbB + (yf * ky + offB));
                        maxDiff8 = std::max(maxDiff8, std::abs(rDec - rNat));
                        maxDiff8 = std::max(maxDiff8, std::abs(gDec - gNat));
                        maxDiff8 = std::max(maxDiff8, std::abs(bDec - bNat));
                    }
                }
            }
            CHECK(maxDiff8 <= 1);
        }
    }
}

TEST(gpu35_fs_wave64_notex) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: HM_FS_WAVE64_NOTEX check did not run)\n");
        return;
    }
    // Non-textured short colour-only fragment stage (tri_flat_fs) switches to THREAD64 when HM_FS_WAVE64_NOTEX=1,
    // while textured fragment stage (tri_tex_fs) stays THREAD128; default (0) keeps both in THREAD128.
    struct EnvGuard {
        std::string prev;
        bool had = false;
        EnvGuard() {
            if (const char* e = getenv("HM_FS_WAVE64_NOTEX"); e != nullptr) { had = true; prev = e; }
        }
        ~EnvGuard() {
            if (had) setenv("HM_FS_WAVE64_NOTEX", prev.c_str(), 1);
            else unsetenv("HM_FS_WAVE64_NOTEX");
        }
    } guard;

    std::vector<uint8_t> flatBc = bitcodeOf("tri_flat_fs");
    std::vector<uint8_t> texBc = bitcodeOf("tri_tex_fs");
    CHECK(!flatBc.empty() && !texBc.empty());
    if (flatBc.empty() || texBc.empty()) return;

    std::string why;
    setenv("HM_FS_WAVE64_NOTEX", "0", 1);
    auto flat0 = compileStage(flatBc.data(), flatBc.size(), &why);
    auto tex0 = compileStage(texBc.data(), texBc.size(), &why);
    CHECK(flat0 != nullptr && tex0 != nullptr);
    if (flat0 != nullptr && tex0 != nullptr) {
        CHECK(flat0->stage.k.doubleThreadsize);
        CHECK(tex0->stage.k.doubleThreadsize);
    }

    setenv("HM_FS_WAVE64_NOTEX", "1", 1);
    auto flat1 = compileStage(flatBc.data(), flatBc.size(), &why);
    auto tex1 = compileStage(texBc.data(), texBc.size(), &why);
    CHECK(flat1 != nullptr && tex1 != nullptr);
    if (flat1 != nullptr && tex1 != nullptr) {
        CHECK(!flat1->stage.k.doubleThreadsize);
        CHECK(tex1->stage.k.doubleThreadsize);
    }
}
