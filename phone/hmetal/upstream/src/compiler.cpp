#include "hakios-metal/compiler.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <condition_variable>
#include <chrono>
#include <atomic>
#include <deque>
#include <map>
#include <set>
#include <memory>
#include <functional>
#include <thread>
#include <pthread.h>
#include <ctime>
#include <sys/stat.h>
#include <dirent.h>
#include <unistd.h>

#ifdef HAKIOS_METAL_MESA
// Mesa's headers carry their own C++ guards (and templates behind them: no extern "C" around these) and are not clean
// under -Wextra, so the Makefile hands them in as system headers (tools/compiler.mk)
#include "nir.h"
#include "nir_control_flow.h"
#include "nir_air.h"
#include "ir3/ir3_compiler.h"
#include "ir3/ir3_nir.h"
#include "ir3/ir3_shader.h"
#include "common/freedreno_dev_info.h"
#include "util/ralloc.h"
#include "hakios-metal/a6xx.hpp"
#include "hakios-metal/render.hpp"
#include "hakios-metal/trace.hpp"   // (redfin hm-trace)
#include "hakios-metal/perf.hpp"    // (ws-hm-perf)
#endif

namespace hakios::metal {

#ifndef HAKIOS_METAL_MESA

bool hasCompiler() { return false; }
CompileStats compileStats() { return CompileStats{}; }
void setCompileBackground(bool) {}
std::string stageCacheFileName(const void*, size_t, const FunctionConstants&, uint32_t, const KnownBuffer*, uint8_t, const YcbcrLowering*) { return {}; }
const char* stageCacheKeyText() { return ""; }
bool stageManifestRead(const std::string&, StageManifest*) { return false; }
RewarmCounts stageCacheRewarm(int (*)(void*), void*) { return {}; }
bool compileManifestEntry(const void*, size_t, std::string* why, const FunctionConstants&, uint32_t, const KnownBuffer*) {
    *why = "no compiler in this build";
    return false;
}

std::unique_ptr<CompiledKernel> compileAir(const void*, size_t, std::string* why, const FunctionConstants&, bool, const YcbcrLowering*) {
    *why = "no compiler in this build: it is linked in with MESA_BUILD= (tools/compiler.mk), and was not";
    return nullptr;
}

std::unique_ptr<CompiledStage> compileStage(const void*, size_t, std::string* why, const FunctionConstants&, uint32_t, const KnownBuffer*, uint8_t, const YcbcrLowering*, bool) {
    *why = "no compiler in this build: it is linked in with MESA_BUILD= (tools/compiler.mk), and was not";
    return nullptr;
}
int knownReadMask(const void*, size_t, const FunctionConstants&, uint32_t, size_t, std::vector<uint8_t>*, std::string* why) {
    *why = "no compiler in this build";
    return -1;
}
int knownReadMaskCached(const void*, size_t, const FunctionConstants&, uint32_t, size_t, std::vector<uint8_t>*) { return -2; }
bool specCtrlOnly() { return false; }
int knownControlMaskCached(const void*, size_t, const FunctionConstants&, uint32_t, size_t, std::vector<uint8_t>*) { return -2; }
int knownControlMask(const void*, size_t, const FunctionConstants&, uint32_t, size_t, std::vector<uint8_t>*, std::string* why) {
    *why = "no compiler in this build";
    return -1;
}
void cacheTotals(uint64_t out[12]) {
    for (int i = 0; i < 12; i++) out[i] = 0;
}

std::unique_ptr<CompiledProgram> linkProgram(std::shared_ptr<CompiledStage>, std::shared_ptr<CompiledStage>, PixelFormat, std::string* why) {
    *why = "no compiler in this build: it is linked in with MESA_BUILD= (tools/compiler.mk), and was not";
    return nullptr;
}

bool argumentBufferLayout(const void*, size_t, uint32_t, std::vector<std::pair<uint32_t, uint32_t>>*, std::string* why) {
    *why = "no compiler in this build: it is linked in with MESA_BUILD= (tools/compiler.mk), and was not";
    return false;
}

#else

namespace {

std::mutex gCompilerLock;   // ir3 keeps state in the compiler object; one compilation at a time
std::mutex gBackgroundCompilerLock;   // (redfin hm-cache) the background threads' compiler's (HM_COMPILE_SPLIT)
// (redfin hm-cache) where a compile's time goes, this thread's totals (CompileStats): the front end, the known buffer's
// folding (a specialisation), and the rest (ir3 and the stage's tables)
thread_local uint64_t tTranslateNs = 0, tFoldNs = 0;
bool envOn(const char* name, bool fallback) {
    const char* e = getenv(name);
    return e == nullptr || e[0] == 0 ? fallback : atoi(e) != 0;
}
uint64_t monoNs() { return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()); }

// one compiler for the chip, as the kernel names it: Mesa's table resolves 0x06030500 to the Adreno 7c+ Gen 3 row and
// (redfin) 0x06020000 to FD620 through its 0x060200ff wildcard. The chip is the device's own (a6xx::chip(), selected
// when the Gpu was made), so a Gpu must exist before the first compile; one GPU per process
ir3_compiler* makeCompiler() {
    fd_dev_id id{};
    id.gpu_id = 0;
    id.chip_id = a6xx::chip().chipId;
    // A framebuffer fetch (nir_texop_txf_ms_fb) through the FS's own texture table, at the slot after its last
    // texture, as turnip has it (tu_device.cc: -1): the zero default would make it a bindless read of descriptor
    // set 0, which this driver never binds
    ir3_compiler_options options{};
    options.bindless_fb_read_descriptor = -1;
    // the GLSL type cache, which ir3 uses for the driver UBOs' types (get_driver_ubo_type: a module's constant table
    // is read through one); held for the life of the process, as the compiler is
    static const bool glslInit = [] { glsl_type_singleton_init_or_ref(); return true; }();
    (void)glslInit;
    return ir3_compiler_create(nullptr, &id, fd_dev_info_raw(&id), &options);
}
// (redfin hm-cache) HM_COMPILE_SPLIT=1 (default): a thread marked background (the pre-warm, the specialiser's queue,
// HM_CACHE_VERIFY's checks) compiles on a second ir3 compiler under a lock of its own (CompileTurn), so the render
// thread never waits behind a background compile that runs at background priority on a little core -- the wait that
// made AdrenoMetal's window server spend 755 ms of wall time on 88 ms of compiling (UniXNU/AdrenoMetal c135133).
// One compilation at a time per compiler still: compileStage flips has_preamble on the compiler it holds.
bool tlsCompilerOn() {
    static const bool on = [] { const char* e = getenv("HM_COMPILE_TLS"); return e == nullptr || e[0] == 0 || atoi(e) != 0; }();
    return on;
}
// (upstream 29e1664fb, redfin A620/A635-aware) one ir3_compiler per compiling thread: zero lock contention between
// the render thread and background/parallel specialization threads; destroyed cleanly when the thread exits
struct ThreadCompiler {
    ir3_compiler* compiler = nullptr;
    uint32_t chipId = 0;
    ir3_compiler* get() {
        const uint32_t want = a6xx::chip().chipId;
        if (compiler != nullptr && chipId == want) return compiler;
        if (compiler != nullptr) {
            ir3_compiler_destroy(compiler);
            compiler = nullptr;
        }
        compiler = makeCompiler();
        chipId = want;
        return compiler;
    }
    ~ThreadCompiler() {
        if (compiler != nullptr) {
            ir3_compiler_destroy(compiler);
        }
    }
};
thread_local int tCompilerSlot = 0;   // 1 inside a background CompileTurn with HM_COMPILE_TLS=0 + HM_COMPILE_SPLIT=1
ir3_compiler* theCompiler() {
    if (tlsCompilerOn()) {
        thread_local ThreadCompiler mine;
        return mine.get();
    }
    static ir3_compiler* compiler = makeCompiler();
    if (tCompilerSlot == 0) return compiler;
    static ir3_compiler* background = makeCompiler();
    return background;
}
// (redfin fix) nir_shader::options points at the compiler options used to build/clone a NIR shader. Because
// FrontEndMemo caches m->nir across threads while ThreadCompiler frees per-thread ir3_compiler* on thread exit,
// keeping a process-lifetime copy prevents dangling nir->options pointers across threads.
const nir_shader_compiler_options* compilerOptions() {
    static std::mutex lock;
    static uint32_t cachedChip = 0;
    static nir_shader_compiler_options cached{};
    const uint32_t want = a6xx::chip().chipId;
    std::lock_guard<std::mutex> g(lock);
    if (cachedChip != want) {
        cached = *ir3_get_compiler_options(theCompiler());
        cachedChip = want;
    }
    return &cached;
}

bool refuse(std::string* why, const std::string& text) {
    *why = text;
    return false;
}

// KernelTextureDim from the NIR's sampler dimension; false, with the dimension's name, for the ones no Texture can be
// made of yet (a buffer texture, a rectangle, a multisampled or subpass image): the dispatch would otherwise bind a 2D
// texture to a txf_ms and read numbers neither right nor obviously wrong
bool textureDim(glsl_sampler_dim dim, uint8_t* out, const char** name) {
    switch (dim) {
    case GLSL_SAMPLER_DIM_1D: *out = kTexDim1D; return true;
    case GLSL_SAMPLER_DIM_2D: *out = kTexDim2D; return true;
    case GLSL_SAMPLER_DIM_3D: *out = kTexDim3D; return true;
    case GLSL_SAMPLER_DIM_CUBE: *out = kTexDimCube; return true;
    case GLSL_SAMPLER_DIM_RECT: *name = "a rectangle"; return false;
    case GLSL_SAMPLER_DIM_BUF: *name = "a texture buffer"; return false;
    case GLSL_SAMPLER_DIM_MS: *out = kTexDimMS; return true;   // texture2d_ms.read(coord, sample): a txf_ms, the sample in its own source
    default: *name = "of a dimension no texture here has"; return false;
    }
}

// The element class Apple DECLARED for a texture argument, read off air.arg_type_name ("texture2d<half, write>",
// "texture2d<uint, read>", "texture2d_array<ushort, sample>" ...): the scalar type between the first '<' and the next ','
// or '>'. False when the name has no such type (a sampler, a buffer, an unknown spelling).
bool declaredElement(const std::string& typeName, uint8_t* element) {
    size_t lt = typeName.find('<');
    if (lt == std::string::npos) return false;
    size_t b = lt + 1;
    while (b < typeName.size() && typeName[b] == ' ') b++;
    size_t e = b;
    while (e < typeName.size() && typeName[e] != ',' && typeName[e] != '>' && typeName[e] != ' ') e++;
    std::string t = typeName.substr(b, e - b);
    if (t == "half" || t == "float" || t == "bfloat") *element = kElemFloat;
    else if (t == "uint" || t == "ushort" || t == "uchar") *element = kElemUint;
    else if (t == "int" || t == "short" || t == "char") *element = kElemInt;
    else return false;
    return true;
}

uint8_t elementOf(nir_alu_type t) {
    switch (nir_alu_type_get_base_type(t)) {
    case nir_type_uint: return kElemUint;
    case nir_type_int: return kElemInt;
    default: return kElemFloat;
    }
}

// What the kernel's instructions do with each Metal texture and sampler index, read off the NIR the front end produced,
// before ir3 lowers and consumes it (ir3 clones it: ir3_context.c:68). This is the source of Kernel::textures,
// numTextureSlots and samplerMask (kernel.hpp says why ir3's own num_samp cannot be): a nir_tex_instr addresses
// texture_index through the texture table (Metal's [[texture(n)]], air_intrinsics.c:2536) and, for the ops that
// sample, sampler_index through the sampler table ([[sampler(m)]], :2537; a txf names 0 and reads no sampler:
// nir_tex_instr_need_sampler); an image intrinsic addresses src[0], a constant the front end wrote from the binding
// (air_intrinsics.c:2306-2347), through IBO slot numSsbos + index (ir3_image.c:50-52). The front end emits no deref,
// no handle and no texture_offset, so a non-constant index is refused by name rather than guessed at.
bool walkTextures(nir_shader* nir, Kernel& k, uint32_t* highestSampler, std::string* why) {
    const std::string name = nir->info.name ? nir->info.name : "the kernel";
    *highestSampler = 0;
    bool anySampler = false;
    auto slot = [&](uint32_t index, const char* what, KernelTexture** out) -> bool {
        if (index >= kMaxTextureSlots) {
            return refuse(why, name + " addresses " + what + " " + std::to_string(index) + ": the tables hold " + std::to_string(kMaxTextureSlots) +
                                   " (0 to " + std::to_string(kMaxTextureSlots - 1) + ")");
        }
        *out = &k.textures[index];
        return true;
    };
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type == nir_instr_type_tex) {
                    nir_tex_instr* tex = nir_instr_as_tex(instr);
                    if (nir_tex_instr_src_index(tex, nir_tex_src_texture_offset) >= 0 || nir_tex_instr_src_index(tex, nir_tex_src_sampler_offset) >= 0 ||
                        nir_tex_instr_src_index(tex, nir_tex_src_texture_handle) >= 0 || nir_tex_instr_src_index(tex, nir_tex_src_sampler_handle) >= 0 ||
                        nir_tex_instr_src_index(tex, nir_tex_src_texture_deref) >= 0 || nir_tex_instr_src_index(tex, nir_tex_src_sampler_deref) >= 0) {
                        return refuse(why, name + " samples a texture or sampler chosen at run time: only Metal's own [[texture(n)]] and [[sampler(m)]] indices are served");
                    }
                    KernelTexture* t = nullptr;
                    if (!slot(tex->texture_index, "texture", &t)) return false;
                    const char* dimName = nullptr;
                    uint8_t dim = 0;
                    if (!textureDim(tex->sampler_dim, &dim, &dimName)) {
                        return refuse(why, name + ": texture " + std::to_string(tex->texture_index) + " is " + dimName + ": not served yet");
                    }
                    if (t->kind == kTexImage) {
                        // the front end makes an index a TEXTURE or an IMAGE resource, never both (air_to_nir.c:2205-2223)
                        return refuse(why, name + " both samples and stores through texture " + std::to_string(tex->texture_index));
                    }
                    t->kind = kTexSampled;
                    t->dim = dim;
                    t->isArray = tex->is_array ? 1 : 0;
                    // a query's result is an integer whatever the texture holds (txs, query_levels...): the class comes
                    // from what reads its texels, as the fixture writer takes it
                    if (!nir_tex_instr_is_query(tex)) t->element = elementOf(tex->dest_type);
                    t->bits = 0;
                    t->read = 1;
                    if (nir_tex_instr_need_sampler(tex)) {
                        if (tex->sampler_index >= kMaxTextureSlots) {
                            return refuse(why, name + " addresses sampler " + std::to_string(tex->sampler_index) + ": the tables hold " +
                                                   std::to_string(kMaxTextureSlots) + " (0 to " + std::to_string(kMaxTextureSlots - 1) + ")");
                        }
                        k.samplerMask |= 1u << tex->sampler_index;
                        if (!anySampler || tex->sampler_index > *highestSampler) *highestSampler = tex->sampler_index;
                        anySampler = true;
                    }
                } else if (instr->type == nir_instr_type_intrinsic) {
                    nir_intrinsic_instr* in = nir_instr_as_intrinsic(instr);
                    bool load = in->intrinsic == nir_intrinsic_image_load, store = in->intrinsic == nir_intrinsic_image_store;
                    bool size = in->intrinsic == nir_intrinsic_image_size || in->intrinsic == nir_intrinsic_image_levels || in->intrinsic == nir_intrinsic_image_samples;
                    if (in->intrinsic == nir_intrinsic_image_atomic || in->intrinsic == nir_intrinsic_image_atomic_swap) {
                        return refuse(why, name + " uses an image atomic: not served yet");
                    }
                    if (!load && !store && !size) continue;
                    if (!nir_src_is_const(in->src[0])) {
                        return refuse(why, name + " stores or loads through an image chosen at run time: only Metal's own [[texture(n)]] indices are served");
                    }
                    uint32_t index = uint32_t(nir_src_as_uint(in->src[0]));
                    KernelTexture* t = nullptr;
                    if (!slot(index, "image", &t)) return false;
                    const char* dimName = nullptr;
                    uint8_t dim = 0;
                    if (!textureDim(nir_intrinsic_image_dim(in), &dim, &dimName)) {
                        return refuse(why, name + ": image " + std::to_string(index) + " is " + dimName + ": not served yet");
                    }
                    if (t->kind == kTexSampled) {
                        return refuse(why, name + " both samples and stores through texture " + std::to_string(index));
                    }
                    t->kind = kTexImage;
                    t->dim = dim;
                    t->isArray = nir_intrinsic_image_array(in) ? 1 : 0;
                    // the width is the value's own (the front end's src_type/dest_type carry the class without a size:
                    // "src_type=uint" in the listings); a half image stores a 16-bit value
                    if (store) {
                        t->element = elementOf(nir_intrinsic_src_type(in));
                        t->bits = uint8_t(nir_src_bit_size(in->src[3]));
                        t->write = 1;
                    } else if (load) {
                        t->element = elementOf(nir_intrinsic_dest_type(in));
                        t->bits = uint8_t(in->def.bit_size);
                        t->read = 1;
                    }
                }
            }
        }
    }
    k.numTextureSlots = 0;
    for (uint32_t i = 0; i < kMaxTextureSlots; i++) {
        if (k.textures[i].kind == kTexSampled) k.numTextureSlots = i + 1;
    }
    return true;
}

// --- the road from bitcode to an assembled variant, shared by compileAir and compileStage --------------------------------
// The front end's output and everything ir3 built on it, freed together when the compile is over (the Kernel and the
// Stage copy what they keep: the words, the immediates, the tables).
struct Translation {
    void* mem = nullptr;                  // ralloc context: the function constants, the NIR, the front end's info
    nir_shader* nir = nullptr;
    air_shader_info info{};
    ir3_shader* shader = nullptr;         // the hand-built shader; its variant hangs off it
    ir3_shader_variant* v = nullptr;
    uint32_t* bin = nullptr;              // the assembled binary (ralloc'd under the variant)
    uint8_t fbTargets[kMaxTextureSlots] = {};   // lowerFbRead's slots: n + 1 where colour attachment n is read
    uint8_t fbElems[kMaxTextureSlots] = {};     // (GPU-14) element class per fbTarget slot (kElemFloat/kElemUint/kElemInt)
    uint8_t lutBuffers[kMaxTextureSlots] = {};  // (DSP-14) lowerLutBuffers slots: n + 1 where 131072-byte [[buffer(n)]] is read via TP
    uint32_t declaredTexMask = 0;               // (DSP-14) declared/walked texture+image slot mask to avoid LUT slot collisions
    uint32_t iboBase = 0;                       // (DSP-14) fragment stage's SSBO index offset in the shared 3D IBO table
    uint8_t uboMap[kMaxHwUbos] = {};            // (GPU-18) dense hw ST6_UBO slot -> Bindings::buffers index when uboMapped
    bool uboMapped = false;
    Translation() = default;
    Translation(const Translation&) = delete;
    Translation& operator=(const Translation&) = delete;
    ~Translation() {
        if (shader != nullptr) ralloc_free(shader);
        if (mem != nullptr) ralloc_free(mem);
    }
    const char* name() const { return nir != nullptr && nir->info.name ? nir->info.name : "the function"; }
};

// AIR to NIR: the front end, with the module's function constants as the pipeline supplied them (the rest not
// supplied: the front end tells the module so, and reads them as zero)
// a load of the known buffer at a constant offset inside its bytes: those bytes, as the load's components
bool foldKnownLoad(nir_builder* b, nir_intrinsic_instr* intr, void* data) {
    const KnownBuffer* known = static_cast<const KnownBuffer*>(data);
    if (intr->intrinsic != nir_intrinsic_load_ubo || !nir_src_is_const(intr->src[0]) || !nir_src_is_const(intr->src[1])) return false;
    if (nir_src_as_uint(intr->src[0]) != known->binding) return false;
    const unsigned bits = intr->def.bit_size, comps = intr->def.num_components;
    const uint64_t at = nir_src_as_uint(intr->src[1]);
    const uint64_t bytes = uint64_t(comps) * (bits / 8);
    if (bits % 8 != 0 || at > known->bytes.size() || bytes > known->bytes.size() - at) return false;
    if (!known->fold.empty()) {
        if (at > known->fold.size() || bytes > known->fold.size() - at) return false;
        for (uint64_t i = 0; i < bytes; i++) {
            if (known->fold[at + i] == 0) return false;
        }
    }
    nir_const_value values[NIR_MAX_VEC_COMPONENTS];
    for (unsigned c = 0; c < comps; c++) {
        uint64_t v = 0;
        memcpy(&v, known->bytes.data() + at + c * (bits / 8), bits / 8);   // (little-endian, as the GPU reads it)
        values[c] = nir_const_value_for_raw_uint(v, bits);
    }
    b->cursor = nir_before_instr(&intr->instr);
    nir_def_replace(&intr->def, nir_build_imm(b, comps, bits, values));
    return true;
}

// (redfin hm-cache) HM_SCRATCH_FOLD=1 (default 0 until tested on the phone): from xm6661885/hakios-xnu-kernel-umi-fixes
// 05f7477 hakios-metal/src/compiler.cpp (MIT), unchanged but for this note. On the host it takes a specialisation of
// fixed_frag_lph_cpf from ~530 ms to ~200 ms (ir3's part from ~390 ms to ~7 ms): the uber shader's configuration
// struct, copied into scratch by its static_init, is answered at compile time and the branches on it fold away. The
// value is part of the stage cache's key (stageCacheName), so a stage compiled either way is never taken for the other.
// A load of private memory (scratch) at a constant offset whose bytes are known: every store that writes them is a
// constant at a constant offset in ONE block outside any loop, that block runs before the load (it dominates it, or it
// is the load's own and the stores come first), and the reaching store of each byte is the last of them there. This
// is how iOS 16.5's CoreAnimation uber shaders specialise. Their air.static_init copies the 58 function constants into
// program-scope variables, the 31 of the FragmentShaderConfig into ONE zero-initialised struct
// (fc_fragment_shader_config) field by field. The front end folds a scalar such variable (plan_global_folding); the
// struct goes to scratch, so without this every branch on texture_function, blend_function, dest_index ... stayed in
// the code -- 22 000 lines of NIR, every texture slot taken, and "reads its render targets through slots past the 16"
// for every specialisation. Sound only while no store can reach a byte the scan did not see: one store at a
// non-constant offset turns the pass off, and a byte also written by a value not constant, or in a second block or a
// loop, is never answered.
bool inLoop(nir_block* block) {
    for (nir_cf_node* n = block->cf_node.parent; n != nullptr; n = n->parent)
        if (n->type == nir_cf_node_loop) return true;
    return false;
}

bool forwardConstantScratch(nir_shader* nir) {
    struct Write { nir_intrinsic_instr* store; uint8_t value; bool constant; };
    std::vector<std::vector<Write>> bytes;
    bool usable = true, loads = false;
    nir_foreach_function_impl(impl, nir) {
        nir_metadata_require(impl, nir_metadata_dominance | nir_metadata_instr_index);
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                nir_intrinsic_instr* in = nir_instr_as_intrinsic(instr);
                if (in->intrinsic == nir_intrinsic_load_scratch) {
                    loads = true;
                    continue;
                }
                if (in->intrinsic != nir_intrinsic_store_scratch) continue;
                if (!nir_src_is_const(in->src[1]) || in->src[0].ssa->bit_size % 8 != 0) {
                    usable = false;
                    continue;
                }
                const unsigned width = in->src[0].ssa->bit_size / 8, mask = nir_intrinsic_write_mask(in);
                const uint64_t at = nir_src_as_uint(in->src[1]);
                const bool constant = nir_src_is_const(in->src[0]);
                for (unsigned c = 0; c < in->src[0].ssa->num_components && usable; c++) {
                    if (!(mask & (1u << c))) continue;
                    const uint64_t v = constant ? nir_src_comp_as_uint(in->src[0], c) : 0;
                    for (unsigned k = 0; k < width; k++) {
                        const uint64_t at_b = at + c * width + k;
                        if (at_b >= (1u << 20)) {
                            usable = false;
                            break;
                        }
                        if (at_b >= bytes.size()) bytes.resize(at_b + 1);
                        bytes[at_b].push_back(Write{in, uint8_t(v >> (8 * k)), constant});
                    }
                }
            }
        }
    }
    if (!usable || !loads || bytes.empty()) return false;
    bool progress = false;
    nir_foreach_function_impl(impl, nir) {
        nir_builder b = nir_builder_create(impl);
        nir_foreach_block(block, impl) {
            nir_foreach_instr_safe(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                nir_intrinsic_instr* in = nir_instr_as_intrinsic(instr);
                if (in->intrinsic != nir_intrinsic_load_scratch || !nir_src_is_const(in->src[0]) || in->def.bit_size % 8 != 0) continue;
                const unsigned width = in->def.bit_size / 8, comps = in->def.num_components;
                const uint64_t at = nir_src_as_uint(in->src[0]);
                if (at + uint64_t(width) * comps > bytes.size()) continue;
                bool ok = true;
                nir_const_value values[NIR_MAX_VEC_COMPONENTS];
                for (unsigned c = 0; c < comps && ok; c++) {
                    uint64_t v = 0;
                    for (unsigned k = 0; k < width && ok; k++) {
                        const Write* reaching = nullptr;
                        for (const Write& w : bytes[at + c * width + k]) {
                            nir_block* wb = w.store->instr.block;
                            ok = w.constant && nir_cf_node_get_function(&wb->cf_node) == impl && !inLoop(wb) &&
                                 (reaching == nullptr || reaching->store->instr.block == wb);
                            if (!ok) break;
                            const bool before = wb == block ? w.store->instr.index < instr->index : nir_block_dominates(wb, block);
                            if (!before) {
                                ok = wb != block;   // after the load in its own block: it does not reach the load
                                if (!ok) break;
                                ok = false;          // in a block that does not run first: not answered
                                break;
                            }
                            if (reaching == nullptr || reaching->store->instr.index < w.store->instr.index) reaching = &w;
                        }
                        ok = ok && reaching != nullptr;
                        if (ok) v |= uint64_t(reaching->value) << (8 * k);
                    }
                    values[c] = nir_const_value_for_raw_uint(v, in->def.bit_size);
                }
                if (!ok) continue;
                b.cursor = nir_before_instr(instr);
                nir_def_replace(&in->def, nir_build_imm(&b, comps, in->def.bit_size, values));
                progress = true;
            }
        }
        nir_metadata_preserve(impl, nir_metadata_control_flow);
    }
    return progress;
}

// (upstream 5a6f79175) store_scratch with no load_scratch anywhere: written and never read, removed with scratch_size
bool dropUnreadScratch(nir_shader* nir) {
    bool reads = false;
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type == nir_instr_type_intrinsic && nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_load_scratch) {
                    reads = true;
                }
            }
        }
    }
    if (reads || nir->scratch_size == 0) return false;
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr_safe(instr, block) {
                if (instr->type == nir_instr_type_intrinsic && nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_store_scratch) {
                    nir_instr_remove(instr);
                }
            }
        }
        nir_metadata_preserve(impl, nir_metadata_control_flow);
    }
    nir->scratch_size = 0;
    return true;
}

bool scratchFoldOn() {
#ifdef __APPLE__
    return envOn("HM_SCRATCH_FOLD", true);
#else
    return envOn("HM_SCRATCH_FOLD", false);
#endif
}
// (redfin hm-int4) HM_FC_OUTPUT_FOLD=1 (default): the front end leaves out a colour output whose air.function_constant
// predicate the pipeline's constants make false, and llvm.used lists no longer keep the implicit predicates from folding
// (umi 05f7477 air_to_nir.c, MIT). 0: every output written, as in hm-int3. Part of the stage cache's key with
// HM_SCRATCH_FOLD (codegenFlags).
bool fcOutputFoldOn() { return envOn("HM_FC_OUTPUT_FOLD", true); }
// (DSP-14) HM_LUT_TEX=1 (default): lower read-only 131072-byte 16-bit LUT device buffers (e.g. CoreAnimation's
// GammaLUTs: 2 x [32768 x half]) in fragment shaders from divergent UCHE ldib SSBO loads to 256x256 FMT6_16_UINT
// TP L1 texture-cached isam fetches (bit-exact across all 65536 16-bit patterns including denorms). Note bit 3 (8u)
// avoids colliding with fePreOn()'s 4u in FrontEndMemo::flags.
bool lutTexOn() { return envOn("HM_LUT_TEX", true); }
uint32_t codegenFlags() { return (scratchFoldOn() ? 1u : 0u) | (fcOutputFoldOn() ? 0u : 2u) | (lutTexOn() ? 0u : 8u); }

// (redfin hm-int4) HM_FE_MEMO=1 (default): the front end's NIR of a stage that is specialised (compileStage with a
// KnownBuffer) is kept, and every later specialisation of the same bitcode + constants starts from a clone of it instead
// of translating the AIR again (CoreAnimation's fixed_frag_lph_cpf: ~100 ms of a ~370 ms specialisation on the host).
// At most kFeMemoMax functions are kept, for the life of the process (their NIR and the front end's info, a few MB
// each); later ones translate as before. The same entry answers knownReadMask. 0: translate every time, as hm-int3.
struct FrontEndMemo {
    uint64_t hash = 0;
    size_t size = 0;
    uint32_t flags = 0;
    std::vector<std::pair<uint32_t, uint64_t>> constants;
    void* mem = nullptr;
    nir_shader* nir = nullptr;
    air_shader_info info{};
    std::vector<std::pair<uint32_t, std::vector<uint8_t>>> readMasks;      // binding -> its bytes read (1) or not (0)
    std::vector<std::pair<uint32_t, std::vector<uint8_t>>> controlMasks;   // binding -> its control-flow bytes (1) or not (0)
};
constexpr size_t kFeMemoMax = 8;
struct FeInFlight {
    uint64_t hash = 0;
    size_t size = 0;
    uint32_t flags = 0;
    std::vector<std::pair<uint32_t, uint64_t>> constants;
    bool operator==(const FeInFlight& o) const {
        return hash == o.hash && size == o.size && flags == o.flags && constants == o.constants;
    }
};
// (upstream 09c12530) never destroyed at process exit, as the kept NIR ralloc contexts are not: prevents exit-time
// destruction races with background compilation threads and LeakSanitizer false positives.
std::mutex& gFeMemoLock = *new std::mutex;
std::condition_variable& gFeMemoChanged = *new std::condition_variable;
std::vector<FrontEndMemo*>& gFeMemo = *new std::vector<FrontEndMemo*>;
std::vector<FeInFlight>& gFeTranslating = *new std::vector<FeInFlight>;
bool feMemoOn() { return envOn("HM_FE_MEMO", true); }
// (redfin hm-int5) HM_FE_PRE=1 (default): the kept front-end NIR (HM_FE_MEMO) is first put through the passes every
// specialisation of it runs before the known buffer can fold anything -- the variables' copies split and lowered, the
// locals made SSA, copies propagated, constants folded, dead control flow and code dropped -- once, when it is kept.
// Each specialisation then clones and folds that smaller shader (the phone's int4 run: clone ~30 ms + folding ~25 ms of
// a ~85 ms specialisation of CoreAnimation's fixed_frag_lph_cpf, the uber shader's locals still memory). knownReadMask
// reads the same NIR, so a configuration's mask is that of the shader that is specialised. Not part of the stage cache's
// key: only configuration-independent NIR passes, which the specialisation's own shrink runs too, moved before the fold
// (host, the 11 configurations the phone waited for in its first int4 minute: the same stages, word for word, by fnv;
// 28.4 -> 12.2 ms median, front end 11.7 -> 4.3, folding 11.0 -> 3.9); HM_CACHE_VERIFY would say STALE if one differed.
// 0: as hm-int4 (the front end's NIR kept as it came).
bool fePreOn() { return envOn("HM_FE_PRE", true); }
void fePreShrink(nir_shader* nir) {
    for (int round = 0; round < 16; round++) {
        bool progress = false;
        progress = nir_split_var_copies(nir) || progress;
        progress = nir_lower_var_copies(nir) || progress;
        progress = nir_lower_vars_to_ssa(nir) || progress;
        nir_copy_prop(nir);
        progress = nir_opt_constant_folding(nir) || progress;
        progress = nir_opt_dead_cf(nir) || progress;
        progress = nir_opt_dce(nir) || progress;
        if (!progress) break;
    }
}
uint64_t feHash(const void* bitcode, size_t size) {
    uint64_t h = 1469598103934665603ull;
    const uint8_t* p = static_cast<const uint8_t*>(bitcode);
    for (size_t i = 0; i < size; i++) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}
std::vector<std::pair<uint32_t, uint64_t>> feConstants(const FunctionConstants& supplied) {
    std::vector<std::pair<uint32_t, uint64_t>> c;
    for (const FunctionConstant& f : supplied) c.emplace_back(f.index, f.bits);
    std::sort(c.begin(), c.end());
    return c;
}
// (under gFeMemoLock)
FrontEndMemo* feMemoFind(uint64_t hash, size_t size, const std::vector<std::pair<uint32_t, uint64_t>>& constants) {
    const uint32_t flags = codegenFlags() | (fePreOn() ? 4u : 0u);
    for (FrontEndMemo* m : gFeMemo) {
        if (m->hash == hash && m->size == size && m->flags == flags && m->constants == constants) return m;
    }
    return nullptr;
}

bool translate(const void* bitcode, size_t size, Translation& t, std::string* why, const FunctionConstants& supplied, const KnownBuffer* known = nullptr,
               bool memoWanted = false, FrontEndMemo** memoOut = nullptr) {
    t.mem = ralloc_context(nullptr);
    air_constant_value* constants = nullptr;
    unsigned numConstants = air_module_function_constants(t.mem, bitcode, size, &constants);
    for (const FunctionConstant& f : supplied) {
        for (unsigned i = 0; i < numConstants; i++) {
            if (constants[i].index == f.index) {
                constants[i].bits = f.bits;
                constants[i].supplied = true;
            }
        }
    }
    air_to_nir_options options{};
    options.constants = constants;
    options.num_constants = numConstants;
    options.keep_false_outputs = !fcOutputFoldOn();   // (redfin hm-int4) HM_FC_OUTPUT_FOLD=0
    const char* error = nullptr;
    const uint64_t t0 = monoNs();
    // (redfin hm-int4) HM_FE_MEMO: a specialisation starts from the kept front-end NIR of its function
    const bool memo = (known != nullptr || memoWanted) && feMemoOn();
    bool fromMemo = false;
    if (memo) {
        const uint64_t hash = feHash(bitcode, size);
        const auto key = feConstants(supplied);
        const uint32_t flags = codegenFlags() | (fePreOn() ? 4u : 0u);
        const FeInFlight flight{hash, size, flags, key};
        std::unique_lock<std::mutex> g(gFeMemoLock);
        gFeMemoChanged.wait(g, [&] {
            return feMemoFind(hash, size, key) != nullptr ||
                   std::find(gFeTranslating.begin(), gFeTranslating.end(), flight) == gFeTranslating.end();
        });
        FrontEndMemo* m = feMemoFind(hash, size, key);
        if (m == nullptr && gFeMemo.size() < kFeMemoMax) {
            gFeTranslating.push_back(flight);
            g.unlock();
            auto* built = new FrontEndMemo;
            built->hash = hash;
            built->size = size;
            built->flags = flags;
            built->constants = key;
            built->mem = ralloc_context(nullptr);
            built->nir = air_to_nir(built->mem, bitcode, size, nullptr, &options, compilerOptions(), &built->info, &error);
            if (built->nir != nullptr && fePreOn()) fePreShrink(built->nir);   // (redfin hm-int5) HM_FE_PRE
            g.lock();
            auto it = std::find(gFeTranslating.begin(), gFeTranslating.end(), flight);
            if (it != gFeTranslating.end()) gFeTranslating.erase(it);
            if (built->nir == nullptr) {
                gFeMemoChanged.notify_all();
                g.unlock();
                ralloc_free(built->mem);
                delete built;
                tTranslateNs += monoNs() - t0;
                return refuse(why, std::string("the front end refused it: ") + (error ? error : "no reason given"));
            }
            if (FrontEndMemo* raced = feMemoFind(hash, size, key)) {
                ralloc_free(built->mem);
                delete built;
                m = raced;
            } else {
                gFeMemo.push_back(built);
                m = built;
            }
            gFeMemoChanged.notify_all();
        }
        if (m != nullptr) {
            t.nir = nir_shader_clone(t.mem, m->nir);
            t.nir->options = compilerOptions();
            t.info = m->info;   // (its arrays live in the memo's context, which is never freed)
            if (memoOut != nullptr) *memoOut = m;
            fromMemo = true;
        }
    }
    if (!fromMemo) t.nir = air_to_nir(t.mem, bitcode, size, nullptr, &options, compilerOptions(), &t.info, &error);
    const uint64_t t1 = monoNs();
    tTranslateNs += t1 - t0;
    if (t.nir == nullptr) return refuse(why, std::string("the front end refused it: ") + (error ? error : "no reason given"));
    if (memoWanted) return true;   // (knownReadMask: the NIR as the front end made it)
    // the known buffer's reads folded, its offsets folded first (a field's offset is the front end's arithmetic on the
    // pointer), until nothing more folds: a value read may decide the offset of another read
    // (called directly, not under NIR_PASS: a debug build validates the whole shader after each, and an uber shader
    // takes rounds of this. nir_copy_prop's own answer does not count: on CoreAnimation's uber shader it says it made
    // progress every time, 21 000 rounds and on)
    bool scratch = false;
    if (scratchFoldOn()) {   // (redfin hm-cache) HM_SCRATCH_FOLD: the constant scratch struct too (forwardConstantScratch)
        nir_foreach_function_impl(impl, t.nir) {
            nir_foreach_block(block, impl) {
                nir_foreach_instr(instr, block) {
                    scratch |= instr->type == nir_instr_type_intrinsic && nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_load_scratch;
                }
            }
        }
    }
    for (bool progress = known != nullptr || scratch; progress;) {
        nir_copy_prop(t.nir);
        progress = nir_opt_constant_folding(t.nir);
        if (known != nullptr) progress = nir_shader_intrinsics_pass(t.nir, foldKnownLoad, nir_metadata_control_flow, const_cast<KnownBuffer*>(known)) || progress;
        if (scratch) {
            progress = forwardConstantScratch(t.nir) || progress;
            progress = nir_opt_dead_cf(t.nir) || progress;
            progress = nir_opt_dce(t.nir) || progress;
        }
    }
    // (redfin hm-int4) HM_SPEC_SHRINK=1 (default): a specialisation's folded values reach its branches here, before
    // ir3's passes see the whole uber shader. The front end's locals are memory (derefs) until nir_lower_vars_to_ssa, so
    // the values read from the known buffer only decide the branches once they are SSA; dead_cf then drops the paths the
    // configuration does not take. ir3_finalize_nir would get there too, through every pass over ~24 000 instructions.
    // The passes are NIR's own, in the order its optimisation loops run them. 0: as hm-int3.
    if (known != nullptr && envOn("HM_SPEC_SHRINK", true)) {
        for (int round = 0; round < 16; round++) {
            bool progress = false;
            progress = nir_split_var_copies(t.nir) || progress;
            progress = nir_lower_var_copies(t.nir) || progress;
            progress = nir_lower_vars_to_ssa(t.nir) || progress;
            nir_copy_prop(t.nir);
            progress = nir_opt_constant_folding(t.nir) || progress;
            progress = nir_shader_intrinsics_pass(t.nir, foldKnownLoad, nir_metadata_control_flow, const_cast<KnownBuffer*>(known)) || progress;
            progress = nir_opt_dead_cf(t.nir) || progress;
            progress = nir_opt_dce(t.nir) || progress;
            if (!progress) break;
        }
        dropUnreadScratch(t.nir);
    }
    tFoldNs += monoNs() - t1;
    return true;
}

// IEEE half bits to float, for the lod clamps air_sampler_state keeps as halves
float floatOfHalf(uint16_t h) {
    const uint32_t sign = uint32_t(h & 0x8000u) << 16, exp = (h >> 10) & 0x1f, mant = h & 0x3ffu;
    uint32_t bits;
    if (exp == 0) {
        float v = float(mant) / 16777216.0f;   // subnormal: mant * 2^-24
        return (h & 0x8000u) ? -v : v;
    }
    bits = exp == 31 ? sign | 0x7f800000u | (mant << 13) : sign | ((exp + 112) << 23) | (mant << 13);
    float f;
    memcpy(&f, &bits, 4);
    return f;
}

// Each constexpr sampler the function declares, as Metal's descriptor (air_sampler_state's fields onto MTLSampler.h's
// numbering: AIR's clamp_to_zero 0 / clamp_to_edge 1 / repeat 2 / mirrored_repeat 3 / clamp_to_border 4 are Metal's
// 4 / 0 / 2 / 3 / 5; the filters, the mip filter and the border colour share Metal's numbers; coord::pixel is the
// descriptor's normalizedCoordinates false) and made into its TEX_SAMP words as the API's samplers are (makeSampler).
// Refused by name: what makeSampler does not serve.
bool inlineSamplersOf(const Translation& t, std::vector<std::pair<uint32_t, Sampler>>* out, std::string* why) {
    static const uint32_t kAddress[5] = {4, 0, 2, 3, 5};
    for (unsigned i = 0; i < t.info.num_resources; i++) {
        const air_resource& r = t.info.resources[i];
        if (r.kind != AIR_RESOURCE_SAMPLER || !r.inline_sampler) continue;
        const air_sampler_state& st = r.sampler;
        const std::string what = std::string(t.name()) + "'s constexpr sampler at index " + std::to_string(r.index);
        SamplerDesc d;
        for (int a = 0; a < 3; a++) {
            if (unsigned(st.address[a]) > 4) return refuse(why, what + " has address mode " + std::to_string(unsigned(st.address[a])) + ", which AIR does not have");
        }
        d.sAddress = kAddress[st.address[0]];
        d.tAddress = kAddress[st.address[1]];
        d.rAddress = kAddress[st.address[2]];
        // (bicubic: the TP's cubic filter, makeSampler's 2)
        d.minFilter = st.min_filter == AIR_SAMPLER_BICUBIC ? 2 : st.min_filter == AIR_SAMPLER_LINEAR ? 1 : 0;
        d.magFilter = st.mag_filter == AIR_SAMPLER_BICUBIC ? 2 : st.mag_filter == AIR_SAMPLER_LINEAR ? 1 : 0;
        d.mipFilter = unsigned(st.mip_filter);
        d.normalizedCoordinates = !st.pixel_coord;
        // AIR keeps MSL's compare_func numbering (none 0, less .. always 1 to 7, never 8 -- CoreAnimation's constexpr
        // samplers all carry 8): none and never are a sampler that does not compare, which is what an ordinary sample()
        // reads it as; a real comparison sampler is not served
        if (st.compare_func != 0 && st.compare_func != 8) {
            return refuse(why, what + " compares (compare_func " + std::to_string(st.compare_func) + " in MSL's numbering): comparison samplers are not served yet");
        }
        d.compareFunction = 0;
        d.maxAnisotropy = st.max_anisotropy == 0 ? 1 : st.max_anisotropy;
        d.lodMinClamp = floatOfHalf(st.lod_min);
        d.lodMaxClamp = floatOfHalf(st.lod_max);
        d.borderColor = st.border_color;
        Sampler s;
        std::string swhy;
        if (!makeSampler(d, &s, &swhy)) {
            return refuse(why, what + ": " + swhy);
        }
        out->push_back({r.index, s});
    }
    return true;
}

// The slot the front end reserves for air.get_null_texture_*, which the runtime owes a 1x1 texture of its own
// (nir_air.h). A draw binds one (CommandQueue::nullTexture); a dispatch does not yet, so a kernel asking for it is
// refused here rather than at every dispatch. A stage's slot is marked in the kernel's table for the draw to find.
bool nullTextures(const Translation& t, Kernel& k, bool served, std::string* why) {
    for (unsigned i = 0; i < t.info.num_resources; i++) {
        const air_resource& r = t.info.resources[i];
        if (r.kind != AIR_RESOURCE_TEXTURE || !r.null_texture) continue;
        if (!served) {
            return refuse(why, std::string(t.name()) + " asks for Metal's null texture at index " + std::to_string(r.index) + ": not served in a dispatch yet");
        }
        // (a slot no instruction samples stays kTexNone: nothing is bound there, as for any declared and unread texture)
        if (r.index < kMaxTextureSlots && k.textures[r.index].kind == kTexSampled) k.textures[r.index].isNull = 1;
    }
    return true;
}

// Which order the lowering runs in, because the two consumers Mesa has for this NIR disagree and the fixtures follow
// one each (tools/mesa/ir3-dump.patch runs the same two orders, so a fixture and an in-process compile agree):
//   kCompute   what ir3_cmdline.c's AIR path does and this file always did for a kernel: nir_lower_io BEFORE
//              ir3_nir_lower_io_to_temporaries. A kernel has no IO variables, so the order is moot for it, and the
//              fill_id/tex_* fixtures were written by it; it stays so that they do not move.
//   kGraphics  turnip's (tu_shader.cc:2527, then ir3_nir_post_finalize's nir_lower_io, ir3_nir.c:755-757):
//              ir3_nir_lower_io_to_temporaries on the IO VARIABLES, nir_lower_io inside ir3_nir_post_finalize with
//              nir_lower_io_lower_64bit_to_32 added. Run the other way round, io_to_temporaries finds no variables to
//              copy and leaves orphan `out@position-temp` temporaries whose undef stores only nir_opt_undef removes
//              later (air-vs-fs.md, the logged tri_vary_vs NIR) -- the right output by luck, and a second store_output
//              to one slot would win in ir3's setup_output (ir3_compiler_nir.c:5239-5242).
enum class PassOrder { kCompute, kGraphics };

// NIR to an assembled ir3 variant: the lowering the consumer owes, the hand-built shader and variant as Mesa's own
// command-line compiler builds them (ir3_cmdline.c:491-507) with what alloc_variant would have set (ir3_shader.c:
// 279-355), ir3_compile_shader_nir, one ir3_shader_assemble (it frees the constant data it appends to the binary, so
// there is no second call)
// A framebuffer fetch lowered here, before ir3_nir_post_finalize would do it, so that the layer and the sample it reads
// can be what they always are on this road: 0. nir_lower_fb_read builds txf_ms_fb's coordinate from load_layer_id
// (which ir3 then makes a flat varying of VARYING_SLOT_LAYER, which no vertex stage here writes: layered targets are
// refused) and its sample from load_sample_id (which makes ir3 load the sample id: MSAA is refused too). Only reads the
// lowering itself added are zeroed: one the shader made of its own is left for the draw to refuse by name.
// tools/mesa/ir3-dump.patch runs the same, so that a fixture and a compile here agree.
namespace {
struct FbReadCounts {
    unsigned layer = 0, sample = 0;
};
bool countLayerSample(nir_builder*, nir_intrinsic_instr* in, void* data) {
    auto* c = static_cast<FbReadCounts*>(data);
    c->layer += in->intrinsic == nir_intrinsic_load_layer_id;
    c->sample += in->intrinsic == nir_intrinsic_load_sample_id;
    return false;
}
bool zeroLayerSample(nir_builder* b, nir_intrinsic_instr* in, void* data) {
    const auto* own = static_cast<const FbReadCounts*>(data);
    if (!((in->intrinsic == nir_intrinsic_load_layer_id && own->layer == 0) || (in->intrinsic == nir_intrinsic_load_sample_id && own->sample == 0))) {
        return false;
    }
    b->cursor = nir_before_instr(&in->instr);
    nir_def_rewrite_uses(&in->def, nir_imm_intN_t(b, 0, in->def.bit_size));
    nir_instr_remove(&in->instr);
    return true;
}
}  // namespace

// Varyings cross the VPC at 32 bits. ir3 keeps a 16-bit vertex output in a half register, and SP_VS_OUT_REG's 8-bit
// regid has no room for ir3's HALF_REG_ID, so the VPC read the full register of that number -- another register in the
// merged file: probe 9d2's half4 colour came out 255 0 0 where tri_color's was due. turnip never meets this (its vertex
// outputs are 32-bit); CoreAnimation's fixed_vert writes its colour and texcoords as half. So after nir_lower_io a
// 16-bit store_output is widened, and a fragment stage's 16-bit input is read at 32 bits and narrowed, the VPC holding
// 32 bits on both sides. The fixture writer (tools/mesa/ir3-dump.patch: widen_half_varyings) runs the same pass.
bool widenHalfVarying(nir_builder* b, nir_intrinsic_instr* intr, void*) {
    const bool store = intr->intrinsic == nir_intrinsic_store_output && b->shader->info.stage == MESA_SHADER_VERTEX;
    const bool load = (intr->intrinsic == nir_intrinsic_load_interpolated_input || intr->intrinsic == nir_intrinsic_load_input) &&
                      b->shader->info.stage == MESA_SHADER_FRAGMENT;
    if (store) {
        if (nir_src_bit_size(intr->src[0]) != 16) return false;
        const nir_alu_type t = nir_intrinsic_src_type(intr);
        const nir_alu_type base = nir_alu_type_get_base_type(t);
        b->cursor = nir_before_instr(&intr->instr);
        nir_def* w = base == nir_type_float ? nir_f2f32(b, intr->src[0].ssa) : base == nir_type_int ? nir_i2i32(b, intr->src[0].ssa) : nir_u2u32(b, intr->src[0].ssa);
        nir_src_rewrite(&intr->src[0], w);
        nir_intrinsic_set_src_type(intr, nir_alu_type(base | 32));
        return true;
    }
    if (load) {
        if (intr->def.bit_size != 16) return false;
        const nir_alu_type base = nir_alu_type_get_base_type(nir_intrinsic_dest_type(intr));
        nir_intrinsic_instr* wide = nir_instr_as_intrinsic(nir_instr_clone(b->shader, &intr->instr));
        wide->def.bit_size = 32;
        nir_intrinsic_set_dest_type(wide, nir_alu_type(base | 32));
        b->cursor = nir_before_instr(&intr->instr);
        nir_builder_instr_insert(b, &wide->instr);
        nir_def* n = base == nir_type_float ? nir_f2f16(b, &wide->def) : nir_u2u16(b, &wide->def);
        nir_def_rewrite_uses(&intr->def, n);
        nir_instr_remove(&intr->instr);
        return true;
    }
    return false;
}

// A sampler prefetch's sampler is the one the function samples its texture with. ir3 writes the texture's index there
// instead (get_tex_samp_tex_src, non-bindless: info.samp_idx = tex->texture_index), which in GL, where the two are
// always one index, is the same number; Metal binds textures and samplers apart, and QuartzCore's home_affordance_base
// samples [[texture(3)]] through the constexpr sampler at 0 -- its prefetch named sampler 3, which nothing was bound
// at. The pairs are read off the NIR before ir3's variant lowering (it works on a clone); a texture sampled through two
// different samplers cannot be told apart here and is refused. The fixture writer runs the same correction.
bool fixPrefetchSamplers(nir_shader* nir, ir3_shader_variant* v, std::string* name, std::string* why) {
    uint8_t samplerOf[32];
    memset(samplerOf, 0xfe, sizeof samplerOf);   // 0xfe: not sampled; 0xff: through more than one sampler
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_tex) continue;
                nir_tex_instr* tex = nir_instr_as_tex(instr);
                if (!nir_tex_instr_need_sampler(tex) || tex->texture_index >= 32) continue;
                uint8_t& s = samplerOf[tex->texture_index];
                s = s == 0xfe ? uint8_t(tex->sampler_index) : s == tex->sampler_index ? s : 0xff;
            }
        }
    }
    for (unsigned i = 0; i < v->num_sampler_prefetch; i++) {
        ir3_sampler_prefetch& p = v->sampler_prefetch[i];
        if (p.bindless || p.tex_id >= 32 || samplerOf[p.tex_id] == 0xfe) continue;
        if (samplerOf[p.tex_id] == 0xff) {
            return refuse(why, *name + " prefetches texture " + std::to_string(p.tex_id) + ", which it samples through more than one sampler");
        }
        p.samp_id = samplerOf[p.tex_id];
    }
    return true;
}

// A 16-bit screen-space derivative is taken at 32 bits. ir3 emits dsx and dsy at the source's own size, and on the
// phone dsx.f16 returned the y derivative: probe 9u2's fwidth of y / 64, whose x derivative is 0, came out 1/32 in half
// and 1/64 in float. CoreAnimation's rounded-rect coverage is fwidth of a half texcoord, and with the wrong one its
// edges were noise. The value is widened, its derivative taken, and narrowed again; the same pass is in the fixture
// writer (tools/mesa/ir3-dump.patch: lower_half_derivatives), so the fixtures are what compileStage makes.
// an SSBO access's buffer index plus *DATA (compileStage's iboBase): the index source of load_ssbo, store_ssbo and the
// two atomics, the forms the AIR front end emits (air_to_nir.c)
bool shiftSsbo(nir_builder* b, nir_intrinsic_instr* intr, void* data) {
    int src;
    switch (intr->intrinsic) {
    case nir_intrinsic_load_ssbo:
    case nir_intrinsic_ssbo_atomic:
    case nir_intrinsic_ssbo_atomic_swap:
    case nir_intrinsic_get_ssbo_size: src = 0; break;
    case nir_intrinsic_store_ssbo: src = 1; break;
    default: return false;
    }
    b->cursor = nir_before_instr(&intr->instr);
    nir_src_rewrite(&intr->src[src], nir_iadd_imm(b, intr->src[src].ssa, *static_cast<const uint32_t*>(data)));
    return true;
}

// load_point_coord as a load of a vec2 shader input at VARYING_SLOT_PNTC, one variable for every read of it
bool lowerPointCoord(nir_builder* b, nir_intrinsic_instr* intr, void*) {
    if (intr->intrinsic != nir_intrinsic_load_point_coord) return false;
    nir_variable* pc = nir_find_variable_with_location(b->shader, nir_var_shader_in, VARYING_SLOT_PNTC);
    if (pc == nullptr) {
        pc = nir_create_variable_with_location(b->shader, nir_var_shader_in, VARYING_SLOT_PNTC, glsl_vec_type(2));
    }
    b->cursor = nir_before_instr(&intr->instr);
    nir_def_rewrite_uses(&intr->def, nir_load_var(b, pc));
    nir_instr_remove(&intr->instr);
    return true;
}

// uclz (count leading zeros) has no ir3 translation: ir3 reports "Unhandled ALU op: uclz" and ends the process --
// Resident Evil 4's CubemapFilterCS, from AIR's air.clz. As 31 - ufind_msb(x), which ir3 has: ufind_msb of 0 is -1, so
// zero gives 32 with no select. A narrower operand is counted in 32 bits and the difference taken off; a 64-bit one
// is its high half's count, or 32 and the low half's when the high half is 0.
bool lowerUclz(nir_builder* b, nir_instr* instr, void*) {
    if (instr->type != nir_instr_type_alu) return false;
    nir_alu_instr* alu = nir_instr_as_alu(instr);
    if (alu->op != nir_op_uclz) return false;
    b->cursor = nir_before_instr(instr);
    nir_def* x = nir_ssa_for_alu_src(b, alu, 0);
    auto clz32 = [&](nir_def* v) { return nir_isub(b, nir_imm_int(b, 31), nir_ufind_msb(b, v)); };
    nir_def* r;
    if (x->bit_size == 64) {
        nir_def* hi = nir_unpack_64_2x32_split_y(b, x);
        nir_def* lo = nir_unpack_64_2x32_split_x(b, x);
        r = nir_bcsel(b, nir_ieq_imm(b, hi, 0), nir_iadd_imm(b, clz32(lo), 32), clz32(hi));
    } else if (x->bit_size < 32) {
        r = nir_iadd_imm(b, clz32(nir_u2u32(b, x)), -int64_t(32 - x->bit_size));
    } else {
        r = clz32(x);
    }
    nir_def_replace(&alu->def, r);
    return true;
}

bool lowerHalfDerivative(nir_builder* b, nir_intrinsic_instr* intr, void*) {
    switch (intr->intrinsic) {
    case nir_intrinsic_ddx: case nir_intrinsic_ddx_fine: case nir_intrinsic_ddx_coarse:
    case nir_intrinsic_ddy: case nir_intrinsic_ddy_fine: case nir_intrinsic_ddy_coarse:
        break;
    default:
        return false;
    }
    if (intr->def.bit_size != 16) return false;
    b->cursor = nir_before_instr(&intr->instr);
    nir_def* wide = nir_f2f32(b, intr->src[0].ssa);
    nir_intrinsic_instr* d = nir_intrinsic_instr_create(b->shader, intr->intrinsic);
    d->num_components = intr->num_components;
    d->src[0] = nir_src_for_ssa(wide);
    nir_def_init(&d->instr, &d->def, intr->num_components, 32);
    nir_builder_instr_insert(b, &d->instr);
    nir_def_rewrite_uses(&intr->def, nir_f2f16(b, &d->def));
    nir_instr_remove(&intr->instr);
    return true;
}

// Each fetch then becomes an ordinary texel fetch (txf, lod 0) of a texture slot of its target's own: the lowest slot
// the function does not sample, taken in the order the targets are first read. (Not one past the highest sampled slot:
// the front end's null texture sits high in the table, and CoreAnimation's fixed_frag_lph_cpf, which samples it and
// reads its target, would then need a 17th.) ir3's own non-bindless fetch gives every fetch
// INSTRUCTION a slot of its own (num_samp, then num_samp++), so two reads of one target took two slots and a read of
// [[color(1)]] could not be told from one of [[color(0)]]; here two reads of a target share a slot and each target has
// one, which the draw fills with that attachment's view (KernelTexture::fbTarget). FB_TARGETS: n + 1 at each such slot.
// False with *WHY when the slots would run past the table.
bool lowerFbRead(nir_shader* nir, uint8_t fbTargets[kMaxTextureSlots], uint8_t fbElems[kMaxTextureSlots],
                 const uint8_t lutBuffers[kMaxTextureSlots], std::string* why) {
    if (nir->info.stage != MESA_SHADER_FRAGMENT || !nir->info.fs.uses_fbfetch_output) return true;
    // (GPU-14) record each target's dest_type before nir_lower_fb_read overwrites it with nir_type_float32
    nir_alu_type targetType[kMaxTextureSlots];
    for (nir_alu_type& t : targetType) t = nir_type_float32;
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                nir_intrinsic_instr* in = nir_instr_as_intrinsic(instr);
                if (in->intrinsic != nir_intrinsic_load_output) continue;
                const nir_io_semantics io = nir_intrinsic_io_semantics(in);
                if (io.location >= FRAG_RESULT_DATA0 && uint32_t(io.location - FRAG_RESULT_DATA0) < kMaxTextureSlots) {
                    const nir_alu_type dt = nir_intrinsic_dest_type(in);
                    if (dt != nir_type_invalid) targetType[io.location - FRAG_RESULT_DATA0] = dt;
                }
            }
        }
    }
    FbReadCounts own;
    nir_shader_intrinsics_pass(nir, countLayerSample, nir_metadata_all, &own);
    nir_lower_fb_read(nir);
    nir_shader_intrinsics_pass(nir, zeroLayerSample, nir_metadata_control_flow, &own);
    int slotOf[kMaxTextureSlots];   // a target's slot, -1 before its first read
    for (int& x : slotOf) x = -1;
    unsigned nextFree = 0;
    bool ok = true;
    nir_foreach_function_impl(impl, nir) {
        nir_builder b = nir_builder_create(impl);
        nir_foreach_block(block, impl) {
            nir_foreach_instr_safe(instr, block) {
                if (instr->type != nir_instr_type_tex) continue;
                nir_tex_instr* fb = nir_instr_as_tex(instr);
                if (fb->op != nir_texop_txf_ms_fb) continue;
                const int h = nir_tex_instr_src_index(fb, nir_tex_src_texture_handle), c = nir_tex_instr_src_index(fb, nir_tex_src_coord);
                const unsigned target = h >= 0 && nir_src_is_const(fb->src[h].src) ? unsigned(nir_src_as_uint(fb->src[h].src)) : 0;
                if (target >= kMaxTextureSlots || c < 0) {
                    ok = false;
                    continue;
                }
                if (slotOf[target] < 0) {
                    while (nextFree < kMaxTextureSlots && (BITSET_TEST(nir->info.textures_used, nextFree) || lutBuffers[nextFree] != 0)) nextFree++;
                    if (nextFree >= kMaxTextureSlots) {
                        ok = false;
                        continue;
                    }
                    slotOf[target] = int(nextFree++);
                }
                const unsigned slot = unsigned(slotOf[target]);
                const nir_alu_type dtype = targetType[target];
                b.cursor = nir_before_instr(instr);
                nir_def* coord = fb->src[c].src.ssa;
                nir_tex_instr* tx = nir_tex_instr_create(nir, 2);
                tx->op = nir_texop_txf;
                tx->sampler_dim = GLSL_SAMPLER_DIM_2D;
                tx->coord_components = 2;
                tx->dest_type = dtype;
                tx->texture_index = slot;
                tx->sampler_index = 0;
                tx->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, nir_trim_vector(&b, coord, 2));
                tx->src[1] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_int(&b, 0));
                nir_def_init(&tx->instr, &tx->def, 4, 32);
                nir_builder_instr_insert(&b, &tx->instr);
                nir_def_rewrite_uses(&fb->def, &tx->def);
                nir_instr_remove(instr);
                BITSET_SET(nir->info.textures_used, slot);
                fbTargets[slot] = uint8_t(target + 1);
                fbElems[slot] = elementOf(dtype);
            }
        }
        nir_metadata_preserve(impl, nir_metadata_control_flow);
    }
    if (!ok) return refuse(why, std::string(nir->info.name ? nir->info.name : "the function") + " reads its render targets through slots past the 16 the table holds");
    return true;
}

uint32_t recomputeFragmentNumSsbos(nir_shader* nir, uint32_t iboBase) {
    uint32_t maxPlus1 = 0;
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                nir_intrinsic_instr* in = nir_instr_as_intrinsic(instr);
                int src = -1;
                switch (in->intrinsic) {
                case nir_intrinsic_load_ssbo:
                case nir_intrinsic_ssbo_atomic:
                case nir_intrinsic_ssbo_atomic_swap:
                case nir_intrinsic_get_ssbo_size: src = 0; break;
                case nir_intrinsic_store_ssbo: src = 1; break;
                default: break;
                }
                if (src >= 0 && nir_src_is_const(in->src[src])) {
                    maxPlus1 = std::max(maxPlus1, uint32_t(nir_src_as_uint(in->src[src])) + 1u);
                }
            }
        }
    }
    return maxPlus1 != 0 ? maxPlus1 : (nir->info.num_images != 0 ? iboBase : 0u);
}

// (DSP-14) Lower read-only 131072-byte 16-bit LUT device buffers in fragment shaders to 256x256 FMT6_16_UINT
// TP L1 texture fetches (txf / isam). Returns true if at least one buffer was lowered.
bool lowerLutBuffers(Translation& t) {
    nir_shader* nir = t.nir;
    if (!lutTexOn() || nir->info.stage != MESA_SHADER_FRAGMENT || nir->info.num_ssbos == 0) return false;
    uint64_t candidates = 0;
    for (unsigned i = 0; i < t.info.num_resources; i++) {
        const air_resource& r = t.info.resources[i];
        const bool is128kLut = r.size == 131072u || (r.type_name != nullptr && strstr(r.type_name, "GammaLUTs") != nullptr);
        if (r.kind == AIR_RESOURCE_DEVICE_BUFFER && r.argbuf_set == ~0u && !r.write && !r.ir_write &&
            is128kLut && r.index < 64u) {
            candidates |= 1ull << r.index;
        }
    }
    if (candidates == 0) return false;
    fePreShrink(nir);   // drop dead FC/spec branches before scanning SSBO accesses
    candidates = 0;
    for (unsigned i = 0; i < t.info.num_resources; i++) {
        const air_resource& r = t.info.resources[i];
        const bool is128kLut = r.size == 131072u || (r.type_name != nullptr && strstr(r.type_name, "GammaLUTs") != nullptr);
        if (r.kind == AIR_RESOURCE_DEVICE_BUFFER && r.argbuf_set == ~0u && !r.write && !r.ir_write &&
            is128kLut && r.index < 64u) {
            candidates |= 1ull << r.index;
        }
    }
    if (candidates == 0) return false;
    uint64_t disqualified = 0;
    uint32_t loads[64] = {};
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                nir_intrinsic_instr* in = nir_instr_as_intrinsic(instr);
                switch (in->intrinsic) {
                case nir_intrinsic_store_global:
                case nir_intrinsic_global_atomic:
                case nir_intrinsic_global_atomic_swap:
                    return false;
                case nir_intrinsic_store_ssbo: {
                    if (!nir_src_is_const(in->src[1])) return false;
                    const uint32_t idx = uint32_t(nir_src_as_uint(in->src[1]));
                    if (idx >= t.iboBase && idx - t.iboBase < 64u) disqualified |= 1ull << (idx - t.iboBase);
                    break;
                }
                case nir_intrinsic_ssbo_atomic:
                case nir_intrinsic_ssbo_atomic_swap:
                case nir_intrinsic_get_ssbo_size: {
                    if (!nir_src_is_const(in->src[0])) return false;
                    const uint32_t idx = uint32_t(nir_src_as_uint(in->src[0]));
                    if (idx >= t.iboBase && idx - t.iboBase < 64u) disqualified |= 1ull << (idx - t.iboBase);
                    break;
                }
                case nir_intrinsic_load_ssbo: {
                    if (!nir_src_is_const(in->src[0])) return false;
                    const uint32_t idx = uint32_t(nir_src_as_uint(in->src[0]));
                    if (idx < t.iboBase || idx - t.iboBase >= 64u) break;
                    const uint32_t orig = idx - t.iboBase;
                    if (((candidates >> orig) & 1ull) == 0) break;
                    if (in->def.bit_size == 16 && in->def.num_components == 1) {
                        loads[orig]++;
                    } else {
                        disqualified |= 1ull << orig;
                    }
                    break;
                }
                default:
                    break;
                }
            }
        }
    }
    candidates &= ~disqualified;
    if (candidates == 0) return false;
    int slotForOrig[64];
    for (int& s : slotForOrig) s = -1;
    unsigned nextFree = 0;
    bool any = false;
    for (uint32_t orig = 0; orig < 64u; orig++) {
        if (((candidates >> orig) & 1ull) == 0 || loads[orig] == 0) continue;
        while (nextFree < kMaxTextureSlots &&
               (BITSET_TEST(nir->info.textures_used, nextFree) || ((t.declaredTexMask >> nextFree) & 1u) != 0 ||
                t.fbTargets[nextFree] != 0 || t.lutBuffers[nextFree] != 0)) {
            nextFree++;
        }
        if (nextFree >= kMaxTextureSlots) break;
        const unsigned slot = nextFree++;
        slotForOrig[orig] = int(slot);
        t.lutBuffers[slot] = uint8_t(orig + 1u);
        BITSET_SET(nir->info.textures_used, slot);
        any = true;
    }
    if (!any) return false;
    nir_foreach_function_impl(impl, nir) {
        nir_builder b = nir_builder_create(impl);
        nir_foreach_block(block, impl) {
            nir_foreach_instr_safe(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                nir_intrinsic_instr* in = nir_instr_as_intrinsic(instr);
                if (in->intrinsic != nir_intrinsic_load_ssbo || !nir_src_is_const(in->src[0])) continue;
                const uint32_t idx = uint32_t(nir_src_as_uint(in->src[0]));
                if (idx < t.iboBase || idx - t.iboBase >= 64u) continue;
                const int slot = slotForOrig[idx - t.iboBase];
                if (slot < 0) continue;
                b.cursor = nir_before_instr(instr);
                nir_def* byteOff = in->src[1].ssa;
                nir_def* elemIdx = nir_iand_imm(&b, nir_ushr_imm(&b, byteOff, 1), 0xffff);
                nir_def* cx = nir_iand_imm(&b, elemIdx, 0xff);
                nir_def* cy = nir_ushr_imm(&b, elemIdx, 8);
                nir_tex_instr* tx = nir_tex_instr_create(nir, 2);
                tx->op = nir_texop_txf;
                tx->sampler_dim = GLSL_SAMPLER_DIM_2D;
                tx->coord_components = 2;
                tx->dest_type = nir_type_uint32;
                tx->texture_index = unsigned(slot);
                tx->sampler_index = 0;
                tx->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, nir_vec2(&b, cx, cy));
                tx->src[1] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_int(&b, 0));
                nir_def_init(&tx->instr, &tx->def, 4, 32);
                nir_builder_instr_insert(&b, &tx->instr);
                nir_def* u16 = nir_u2u16(&b, nir_channel(&b, &tx->def, 0));
                nir_def_rewrite_uses(&in->def, u16);
                nir_instr_remove(instr);
            }
        }
        nir_metadata_preserve(impl, nir_metadata_control_flow);
    }
    nir->info.num_ssbos = recomputeFragmentNumSsbos(nir, t.iboBase);
    return true;
}

// Whether a fragment stage needs its 2x2 quads whole -- helper lanes for the pixels its primitive does not cover --
// as nir_shader_gather_info would say (gather_tex_info, gather_intrinsic_info): a sample with an implicit level, or a
// derivative. ir3 sets need_pixlod and need_full_quad from it (SP_FS_CTRL_REG0's PIXLODENABLE, LODPIXMASK); the AIR front
// end does not run gather_info, and without the flag a quad straddling two triangles of one mesh worked its level from
// lanes that were never shaded: sokol's mipmap sample drew a line of the smallest levels along every quad's diagonal,
// probe 9lod 128 pixels of levels 2 to 6 on its quad's diagonal where all are level 0.
bool needsQuadHelpers(nir_shader* nir) {
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type == nir_instr_type_tex && nir_tex_instr_has_implicit_derivative(nir_instr_as_tex(instr))) return true;
                if (instr->type != nir_instr_type_intrinsic) continue;
                switch (nir_instr_as_intrinsic(instr)->intrinsic) {
                case nir_intrinsic_ddx: case nir_intrinsic_ddx_fine: case nir_intrinsic_ddx_coarse:
                case nir_intrinsic_ddy: case nir_intrinsic_ddy_fine: case nir_intrinsic_ddy_coarse:
                    return true;
                default:
                    break;
                }
            }
        }
    }
    return false;
}

// Whether a stage works across its subgroup (a SIMD-group to Metal): asks its size or its lane, or reads, votes, reduces
// or shuffles over it. Quad operations are not among them: a quad is four lanes at any wave size.
bool usesSubgroup(nir_shader* nir) {
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                const char* name = nir_intrinsic_infos[nir_instr_as_intrinsic(instr)->intrinsic].name;
                if (strncmp(name, "quad_", 5) == 0) continue;
                for (const char* word : {"subgroup", "ballot", "vote", "shuffle", "reduce", "scan", "read_invocation", "read_first_invocation", "elect", "rotate"}) {
                    if (strstr(name, word) != nullptr) return true;
                }
            }
        }
    }
    return false;
}

// (redfin hm-int4) HM_COMPILE_PHASES=1: each phase of compileVariant's time on stderr (host diagnosis: hm-seed time)
struct PhaseClock {
    const bool on = getenv("HM_COMPILE_PHASES") != nullptr && atoi(getenv("HM_COMPILE_PHASES")) > 0;
    uint64_t at = monoNs();
    void mark(const char* what, nir_shader* nir) {
        if (!on) return;
        const uint64_t now = monoNs();
        unsigned n = 0;
        if (nir != nullptr) {
            nir_foreach_function_impl(impl, nir) { nir_foreach_block(block, impl) { nir_foreach_instr(instr, block) { (void)instr; n++; } } }
        }
        std::fprintf(stderr, "  phase %-28s %7.1f ms  (%u NIR instructions after)\n", what, (now - at) / 1e6, n);
        at = now;
    }
};


// (GPU-08) HM_NONUNIFORM_TG: lower non-uniform compute dispatchThreads:threadsPerThreadgroup:.
// Runs right after nir_lower_compute_system_values(nir, {.has_base_workgroup_id = false}) so
// global_invocation_id is already (wg_id * wg_size + local_id) without base_workgroup_id, leaving
// ir3_driver_params_cs.base_group_{x,y,z} (params[4..6]) free to carry exact threadsPerGrid.
bool isNumWgOrWgSize(const nir_def* d, nir_intrinsic_op op) {
    if (d == nullptr || d->parent_instr->type != nir_instr_type_intrinsic) return false;
    return nir_instr_as_intrinsic(d->parent_instr)->intrinsic == op;
}

bool isSideEffectWrite(nir_intrinsic_op op) {
    switch (op) {
    case nir_intrinsic_store_ssbo:
    case nir_intrinsic_ssbo_atomic:
    case nir_intrinsic_ssbo_atomic_swap:
    case nir_intrinsic_store_global:
    case nir_intrinsic_global_atomic:
    case nir_intrinsic_global_atomic_swap:
    case nir_intrinsic_image_store:
    case nir_intrinsic_image_atomic:
    case nir_intrinsic_image_atomic_swap:
    case nir_intrinsic_bindless_image_store:
    case nir_intrinsic_bindless_image_atomic:
    case nir_intrinsic_bindless_image_atomic_swap:
        return true;
    default:
        return false;
    }
}

void lowerNonUniformGrid(nir_shader* nir) {
    nir_function_impl* impl = nir_shader_get_entrypoint(nir);
    if (impl == nullptr) return;

    nir_builder b = nir_builder_at(nir_before_impl(impl));
    nir_def* tpg = nir_load_base_workgroup_id(&b, 32);

    // 1. Replace AIR_SV_THREADS_PER_GRID (emitted by air_to_nir as imul(load_num_workgroups, load_workgroup_size))
    bool hasBarrier = usesSubgroup(nir);
    std::vector<nir_intrinsic_instr*> writes;
    nir_foreach_block(block, impl) {
        nir_foreach_instr_safe(instr, block) {
            if (instr->type == nir_instr_type_alu) {
                nir_alu_instr* alu = nir_instr_as_alu(instr);
                if (alu->op == nir_op_imul && alu->def.num_components == 3 && alu->def.bit_size == 32) {
                    nir_def* s0 = alu->src[0].src.ssa;
                    nir_def* s1 = alu->src[1].src.ssa;
                    if ((isNumWgOrWgSize(s0, nir_intrinsic_load_num_workgroups) && isNumWgOrWgSize(s1, nir_intrinsic_load_workgroup_size)) ||
                        (isNumWgOrWgSize(s1, nir_intrinsic_load_num_workgroups) && isNumWgOrWgSize(s0, nir_intrinsic_load_workgroup_size))) {
                        nir_def_rewrite_uses(&alu->def, tpg);
                        nir_instr_remove(instr);
                        continue;
                    }
                }
            } else if (instr->type == nir_instr_type_intrinsic) {
                nir_intrinsic_instr* intr = nir_instr_as_intrinsic(instr);
                if (intr->intrinsic == nir_intrinsic_barrier && nir_intrinsic_execution_scope(intr) != SCOPE_NONE) {
                    hasBarrier = true;
                } else if (isSideEffectWrite(intr->intrinsic)) {
                    writes.push_back(intr);
                }
            }
        }
    }

    // 2. Compute inBounds = gid.x < tpg.x && gid.y < tpg.y && gid.z < tpg.z
    nir_def* gid = nir_iadd(&b, nir_imul(&b, nir_load_workgroup_id(&b), nir_load_workgroup_size(&b)), nir_load_local_invocation_id(&b));
    nir_def* inX = nir_ult(&b, nir_channel(&b, gid, 0), nir_channel(&b, tpg, 0));
    nir_def* inY = nir_ult(&b, nir_channel(&b, gid, 1), nir_channel(&b, tpg, 1));
    nir_def* inZ = nir_ult(&b, nir_channel(&b, gid, 2), nir_channel(&b, tpg, 2));
    nir_def* inBounds = nir_iand(&b, nir_iand(&b, inX, inY), inZ);

    if (!hasBarrier) {
        // Barrier-free kernel: wrap the entire body in if (inBounds) so OOB lanes skip all loads & stores cleanly
        nir_cf_list body;
        nir_cf_extract(&body, nir_after_instr(inBounds->parent_instr), nir_after_impl(impl));
        b.cursor = nir_after_instr(inBounds->parent_instr);
        nir_if* nif = nir_push_if(&b, inBounds);
        nir_cf_reinsert(&body, nir_before_cf_list(&nif->then_list));
        nir_pop_if(&b, nif);
    } else {
        // Barrier-bearing or subgroup kernel: keep barriers uniform across all lanes; guard only side-effecting writes/atomics
        for (nir_intrinsic_instr* intr : writes) {
            const bool hasDest = nir_intrinsic_infos[intr->intrinsic].has_dest;
            nir_cf_list one;
            nir_cursor after = nir_cf_extract(&one, nir_before_instr(&intr->instr), nir_after_instr(&intr->instr));
            b.cursor = after;
            nir_if* nif = nir_push_if(&b, inBounds);
            nir_cf_reinsert(&one, nir_before_cf_list(&nif->then_list));
            if (hasDest) {
                nir_push_else(&b, nif);
                nir_def* zero = nir_imm_zero(&b, intr->def.num_components, intr->def.bit_size);
                nir_pop_if(&b, nif);
                nir_def* phi = nir_if_phi(&b, &intr->def, zero);
                nir_def_rewrite_uses_after(&intr->def, phi, phi->parent_instr);
            } else {
                nir_pop_if(&b, nif);
            }
        }
    }
    nir_metadata_preserve(impl, nir_metadata_none);
}

// (GPU-18) Adreno A620's bindful ST6_UBO hardware table holds kMaxHwUbos (20) descriptors (0..19; ldc >= 20 silently
// clamps to slot 19 on A620). When a shader references sparse UBO indices >= 20 (e.g. Metal [[buffer(25..30)]] or
// argument-buffer members allocated above direct buffers by allocate_argbuf_indices), compact the distinct live UBO
// blocks into dense slots 0..N-1 (< kMaxHwUbos) before ir3 compiles and record slot -> Bindings::buffers index in
// t.uboMap[]. Shaders whose UBO indices (+ optional consts_ubo) already fit in 0..kMaxHwUbos-1 are left untouched
// so existing fixtures stay bit-exact.
void compactUbos(Translation& t) {
    nir_shader* nir = t.nir;
    std::vector<uint32_t> blocks;
    bool hasLoadConst = false;
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                nir_intrinsic_instr* in = nir_instr_as_intrinsic(instr);
                if (in->intrinsic == nir_intrinsic_load_constant) {
                    hasLoadConst = true;
                    continue;
                }
                if (in->intrinsic != nir_intrinsic_load_ubo) continue;
                if (!nir_src_is_const(in->src[0])) return;   // dynamic UBO index: cannot remap statically
                const uint32_t b = nir_src_as_uint(in->src[0]);
                if (b > 255) return;
                if (std::find(blocks.begin(), blocks.end(), b) == blocks.end()) blocks.push_back(b);
            }
        }
    }
    std::sort(blocks.begin(), blocks.end());
    const uint32_t maxBlock = blocks.empty() ? 0 : blocks.back() + 1;
    // ir3_get_driver_ubo skips slot 0 when nir->info.num_ubos == 0, else allocates at nir->info.num_ubos
    const uint32_t constReserve = hasLoadConst ? (blocks.empty() ? 2u : 1u) : 0u;
    const uint32_t sparseLimit = std::max(maxBlock, uint32_t(nir->info.num_ubos)) + (hasLoadConst ? 1u : 0u);
    if (sparseLimit <= kMaxHwUbos) return;
    if (uint32_t(blocks.size()) + constReserve > kMaxHwUbos) return;   // genuinely >20 live UBOs: let encoder refuse by name

    uint8_t rev[256];
    memset(rev, 0xff, sizeof(rev));
    for (uint32_t i = 0; i < blocks.size(); i++) {
        t.uboMap[i] = uint8_t(blocks[i]);
        rev[blocks[i]] = uint8_t(i);
    }
    t.uboMapped = true;
    nir_foreach_function_impl(impl, nir) {
        nir_builder b = nir_builder_create(impl);
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                nir_intrinsic_instr* in = nir_instr_as_intrinsic(instr);
                if (in->intrinsic != nir_intrinsic_load_ubo || !nir_src_is_const(in->src[0])) continue;
                const uint32_t oldIdx = nir_src_as_uint(in->src[0]);
                const uint8_t newIdx = rev[oldIdx];
                if (newIdx == 0xff || newIdx == oldIdx) continue;
                b.cursor = nir_before_instr(instr);
                nir_src_rewrite(&in->src[0], nir_imm_int(&b, newIdx));
            }
        }
        nir_metadata_preserve(impl, nir_metadata_control_flow);
    }
    nir_foreach_variable_with_modes(var, nir, nir_var_mem_ubo) {
        if (var->data.binding < 256 && rev[var->data.binding] != 0xff) {
            var->data.binding = rev[var->data.binding];
            var->data.driver_location = var->data.binding;
        }
    }
    nir->info.num_ubos = uint32_t(blocks.size());
}

// (DSP-15) Direct rotated rasterization NIR passes (measured a6xx_rotation: 1 = 90 CW, 2 = 180, 3 = 90 CCW).
bool rotateVertexPosition(nir_builder* b, nir_intrinsic_instr* intr, void* data) {
    if (intr->intrinsic != nir_intrinsic_store_output || b->shader->info.stage != MESA_SHADER_VERTEX) return false;
    if (nir_intrinsic_io_semantics(intr).location != VARYING_SLOT_POS) return false;
    nir_def* pos = intr->src[0].ssa;
    if (pos->num_components < 2) return false;
    const uint8_t rot = *static_cast<const uint8_t*>(data);
    b->cursor = nir_before_instr(&intr->instr);
    nir_def* x = nir_channel(b, pos, 0);
    nir_def* y = nir_channel(b, pos, 1);
    nir_def* comps[4] = {};
    if (rot == 1) {
        comps[0] = y;
        comps[1] = nir_fneg(b, x);
    } else if (rot == 2) {
        comps[0] = nir_fneg(b, x);
        comps[1] = nir_fneg(b, y);
    } else if (rot == 3) {
        comps[0] = nir_fneg(b, y);
        comps[1] = x;
    } else {
        return false;
    }
    for (unsigned c = 2; c < pos->num_components && c < 4; c++) comps[c] = nir_channel(b, pos, c);
    nir_src_rewrite(&intr->src[0], nir_vec(b, comps, pos->num_components));
    return true;
}

bool rotateFragCoord(nir_builder* b, nir_intrinsic_instr* intr, void* data) {
    if (intr->intrinsic != nir_intrinsic_load_frag_coord || b->shader->info.stage != MESA_SHADER_FRAGMENT) return false;
    const uint8_t rot = *static_cast<const uint8_t*>(data);
    if (rot < 1 || rot > 3) return false;
    b->cursor = nir_after_instr(&intr->instr);
    nir_def* fc = &intr->def;
    nir_def* x = nir_channel(b, fc, 0);
    nir_def* y = nir_channel(b, fc, 1);
    nir_def* sz = nir_load_frag_size_ir3(b, nir_imm_int(b, 0), 0);
    nir_def* ws = nir_channel(b, sz, 0);
    nir_def* hs = nir_channel(b, sz, 1);
    nir_def* comps[4] = {};
    if (rot == 1) {
        comps[0] = y;
        comps[1] = nir_fsub(b, ws, x);
    } else if (rot == 2) {
        comps[0] = nir_fsub(b, ws, x);
        comps[1] = nir_fsub(b, hs, y);
    } else {
        comps[0] = nir_fsub(b, hs, y);
        comps[1] = x;
    }
    for (unsigned c = 2; c < fc->num_components && c < 4; c++) comps[c] = nir_channel(b, fc, c);
    nir_def* out = nir_vec(b, comps, fc->num_components);
    nir_def_rewrite_uses_after(&intr->def, out, out->parent_instr);
    return true;
}

bool rotateDerivatives(nir_builder* b, nir_intrinsic_instr* intr, void* data) {
    if (b->shader->info.stage != MESA_SHADER_FRAGMENT) return false;
    const uint8_t rot = *static_cast<const uint8_t*>(data);
    if (rot < 1 || rot > 3) return false;
    nir_intrinsic_op swapped = intr->intrinsic;
    bool neg = false;
    switch (intr->intrinsic) {
    case nir_intrinsic_ddx:
        if (rot == 1) { swapped = nir_intrinsic_ddy; }
        else if (rot == 2) { neg = true; }
        else { swapped = nir_intrinsic_ddy; neg = true; }
        break;
    case nir_intrinsic_ddx_fine:
        if (rot == 1) { swapped = nir_intrinsic_ddy_fine; }
        else if (rot == 2) { neg = true; }
        else { swapped = nir_intrinsic_ddy_fine; neg = true; }
        break;
    case nir_intrinsic_ddx_coarse:
        if (rot == 1) { swapped = nir_intrinsic_ddy_coarse; }
        else if (rot == 2) { neg = true; }
        else { swapped = nir_intrinsic_ddy_coarse; neg = true; }
        break;
    case nir_intrinsic_ddy:
        if (rot == 1) { swapped = nir_intrinsic_ddx; neg = true; }
        else if (rot == 2) { neg = true; }
        else { swapped = nir_intrinsic_ddx; }
        break;
    case nir_intrinsic_ddy_fine:
        if (rot == 1) { swapped = nir_intrinsic_ddx_fine; neg = true; }
        else if (rot == 2) { neg = true; }
        else { swapped = nir_intrinsic_ddx_fine; }
        break;
    case nir_intrinsic_ddy_coarse:
        if (rot == 1) { swapped = nir_intrinsic_ddx_coarse; neg = true; }
        else if (rot == 2) { neg = true; }
        else { swapped = nir_intrinsic_ddx_coarse; }
        break;
    default:
        return false;
    }
    intr->intrinsic = swapped;
    if (neg) {
        b->cursor = nir_after_instr(&intr->instr);
        nir_def* n = nir_fneg(b, &intr->def);
        nir_def_rewrite_uses_after(&intr->def, n, n->parent_instr);
    }
    return true;
}

bool compileVariant(Translation& t, PassOrder order, std::string* why, bool nonUniform = false, uint8_t rotation = 0) {
    ir3_compiler* compiler = theCompiler();
    nir_shader* nir = t.nir;
    PhaseClock clock;
    clock.mark("(start)", nir);
    // what the consumer owes before ir3: the front end emits NIR's own system values, as the SPIR-V one does
    nir_lower_system_values(nir);
    if (rotation != 0 && nir->info.stage == MESA_SHADER_FRAGMENT) {
        nir_shader_intrinsics_pass(nir, rotateFragCoord, nir_metadata_control_flow, &rotation);
    }
    if (order == PassOrder::kCompute && nonUniform) {
        nir_lower_compute_system_values_options csOpts{};
        csOpts.has_base_workgroup_id = false;
        nir_lower_compute_system_values(nir, &csOpts);
        lowerNonUniformGrid(nir);
    } else {
        nir_lower_compute_system_values(nir, nullptr);   // a no-op outside compute, run for every stage as ir3_cmdline.c runs it
    }
    // [[point_coord]] is a varying the hardware fills for a point sprite (VPC_VARYING_PS_REPL_MODE), not a system value
    // ir3 knows: left as load_point_coord, ir3 reports "Unhandled intrinsic" and then reaches unreachable(), which a
    // release build turns into a trap in the application -- backboardd, for CoreAnimation's fixed_frag_lph_cpf. turnip
    // has it as a VARYING_SLOT_PNTC input (nir_lower_sysvals_to_varyings, which takes the system-value variable; the
    // front end emits the intrinsic itself, hence lowerPointCoord); the link gives that input its replacement.
    if (nir->info.stage == MESA_SHADER_FRAGMENT) {
        nir_shader_intrinsics_pass(nir, lowerPointCoord, nir_metadata_control_flow, nullptr);
    }
    if (order == PassOrder::kCompute) {
        nir_lower_io(nir, nir_variable_mode(nir_var_shader_in | nir_var_shader_out), ir3_glsl_type_size,
                     nir_lower_io_use_interpolated_input_intrinsics);
    }
    ir3_shader_nir_options nirOptions{};
    nir_shader_intrinsics_pass(nir, lowerHalfDerivative, nir_metadata_control_flow, nullptr);
    if (rotation != 0 && nir->info.stage == MESA_SHADER_FRAGMENT) {
        nir_shader_intrinsics_pass(nir, rotateDerivatives, nir_metadata_control_flow, &rotation);
    }
    nir_shader_instructions_pass(nir, lowerUclz, nir_metadata_control_flow, nullptr);
    ir3_nir_lower_io_to_temporaries(nir);
    clock.mark("lower_io_to_temporaries", nir);
    const bool lutLowered = lowerLutBuffers(t);
    ir3_finalize_nir(compiler, &nirOptions, nir);
    clock.mark("ir3_finalize_nir", nir);
    if (!lowerFbRead(nir, t.fbTargets, t.fbElems, t.lutBuffers, why)) return false;

    t.shader = static_cast<ir3_shader*>(rzalloc_size(nullptr, sizeof(ir3_shader)));
    t.shader->compiler = compiler;
    t.shader->type = nir->info.stage;
    t.shader->nir = nir;
    ir3_nir_post_finalize(t.shader);
    if (lutLowered) nir->info.num_ssbos = recomputeFragmentNumSsbos(nir, t.iboBase);
    clock.mark("ir3_nir_post_finalize", nir);
    // (and what the widening left -- f2f16 of an f2f32 -- folded as ir3's own passes leave nothing to fold: its variant
    // lowering asserts that the loop has no more to do)
    bool optMore = nir_shader_intrinsics_pass(nir, widenHalfVarying, nir_metadata_control_flow, nullptr);
    if (rotation != 0 && nir->info.stage == MESA_SHADER_VERTEX) {
        optMore = nir_shader_intrinsics_pass(nir, rotateVertexPosition, nir_metadata_control_flow, &rotation) || optMore;
    }
    if (optMore) {
        ir3_optimize_loop(compiler, &t.shader->options.nir_options, nir);
    }
    compactUbos(t);
    ir3_shader_variant* v = static_cast<ir3_shader_variant*>(rzalloc_size(t.shader, sizeof(ir3_shader_variant)));
    t.v = v;
    v->type = t.shader->type;   // the key stays zero: no ucp, msaa, sample shading or rasterflat (ir3_cmdline.c:336, 504)
    v->compiler = compiler;
    v->const_state = static_cast<struct ir3_const_state*>(rzalloc_size(v, sizeof(struct ir3_const_state)));
    // the driver UBOs unassigned, as alloc_variant leaves them (ir3_shader.c:347-350): ir3_get_driver_ubo takes the next
    // free UBO index for one only when it reads -1 -- zeroed, the constant data's (a module constant table) asserted
    v->const_state->consts_ubo.idx = -1;
    v->const_state->driver_params_ubo.idx = -1;
    v->const_state->primitive_map_ubo.idx = -1;
    v->const_state->primitive_param_ubo.idx = -1;
    // what ir3_shader.c's alloc_variant sets and a hand-built variant must too: the merged register file every gen-6
    // driver compiles for (SP_xS_CTRL_REG0.MERGEDREGS says what the code was allocated for), the IBO counts the
    // dispatch programs into SP_xS_CONFIG, the name, and for a fragment stage the four fs fields it copies from
    // nir->info.fs (ir3_shader.c:322-326): early tests, dual-source colour, framebuffer fetch and its coherence
    v->mergedregs = compiler->gen >= 6;
    v->num_ssbos = nir->info.num_ssbos;
    v->num_ibos = nir->info.num_ssbos + nir->info.num_images;
    v->name = ralloc_strdup(v, nir->info.name);
    if (v->type == MESA_SHADER_FRAGMENT) {
        v->fs.early_fragment_tests = nir->info.fs.early_fragment_tests;
        v->fs.color_is_dual_source = nir->info.fs.color_is_dual_source;
        v->fs.uses_fbfetch_output = nir->info.fs.uses_fbfetch_output;
        v->fs.fbfetch_coherent = nir->info.fs.fbfetch_coherent;
    }
    // A fragment stage in waves of 128 where its registers fit twice (ir3_should_double_threadsize), as turnip lets one
    // (tu_shader.cc's SINGLE_OR_DOUBLE): a variant built by hand has its options zeroed, and zero is IR3_SINGLE_ONLY,
    // which held every fragment stage here to 64. A stage that works across its subgroup keeps 64, the size it was
    // given before
    if (v->type == MESA_SHADER_FRAGMENT && !usesSubgroup(nir)) {
        v->shader_options.api_wavesize = v->shader_options.real_wavesize = IR3_SINGLE_OR_DOUBLE;
    }
    t.shader->variants = v;
    t.shader->variant_count = 1;
    if (nir->info.stage == MESA_SHADER_FRAGMENT && needsQuadHelpers(nir)) nir->info.fs.needs_quad_helper_invocations = true;
    if (ir3_compile_shader_nir(compiler, t.shader, v) != 0) return refuse(why, std::string("ir3 refused ") + t.name());
    clock.mark("ir3_compile_shader_nir", nullptr);
    {
        std::string name = t.name();
        if (!fixPrefetchSamplers(nir, v, &name, why)) return false;
    }
    t.bin = static_cast<uint32_t*>(ir3_shader_assemble(v));
    clock.mark("assemble", nullptr);
    if (t.bin == nullptr) return refuse(why, std::string("ir3 compiled ") + t.name() + " and could not assemble it");
    return true;
}

// (ws-hm-perf) HM_PERF=4: the variant's numbers, as ir3 counted them
Ir3Stats ir3StatsOf(const ir3_shader_variant* v) {
    Ir3Stats s;
    s.instrs = v->info.instrs_count;
    s.alu = uint32_t(v->info.instrs_per_cat[2]) + v->info.instrs_per_cat[3] + v->info.instrs_per_cat[4];
    s.maxWaves = v->info.max_waves > 0 ? uint32_t(v->info.max_waves) : 0;
    s.spills = v->info.stp_count;
    s.fills = v->info.ldp_count;
    s.valid = true;
    return s;
}

// what a CompiledKernel and a CompiledStage both own around their Kernel
struct KernelHome {
    Kernel& k;
    std::vector<uint32_t>& words;
    std::vector<uint32_t>& immediates;
    std::vector<Resource>& resources;
    std::string& name;
    std::string& listing;
};

// The Kernel, field for field as tools/mesa/ir3-dump.patch writes a fixture (its emit_kernel_fields), the owned
// vectors it points into, the resources as the front end declared them with the instructions' shape beside each, and
// the listing. HIGHEST_SAMPLER is walkTextures' (see numSamp below). The compute-only fields of a vertex or fragment
// stage come out at their zeros / kNoRegid / kNoConstRegid from the same lines, as render.hpp says a Stage's do.
bool fillKernel(Translation& t, const KernelHome& out, uint32_t highestSampler, std::string* why) {
    ir3_shader_variant* v = t.v;
    Kernel& k = out.k;
    const struct ir3_const_state* cs = ir3_const_state(v);
    if (cs->ubo_state.num_enabled > kMaxUboRanges) {
        return refuse(why, std::to_string(cs->ubo_state.num_enabled) + " pushed constant ranges: the Kernel holds " + std::to_string(kMaxUboRanges));
    }
    // ir3's num_samp is BITSET_LAST_BIT(textures_used) + num_images (ir3_compiler_nir.c:5394-5395): the texture count
    // with the images added, never a sampler count. NTEX = NSAMP = num_samp is what Gallium and computerator program,
    // so it is kept; a sampler index at or past it is only reasoned about (ir3_cp.c:586 keeps s# as its own field, so
    // the GPU sees the index whatever NSAMP says) and nothing has measured what NSAMP gates: raise NSAMP to cover the
    // highest sampler named, which costs nothing when, as in every kernel so far, the texture count already covers it.
    uint32_t numSamp = uint32_t(v->num_samp);
    if (k.samplerMask != 0 && highestSampler + 1 > numSamp) numSamp = highestSampler + 1;
    if (numSamp > 31) {
        // SP_CS_CONFIG.NSAMP is 5 bits (a6xx.hpp: A6XX_SP_CS_CONFIG_NSAMP__MASK) and field() masks silently
        return refuse(why, std::string(t.name()) + " counts " + std::to_string(numSamp) + " textures and images: NSAMP holds 31");
    }
    out.name = t.nir->info.name ? t.nir->info.name : "kernel";
    uint64_t bufWriteMask = 0;
    for (unsigned i = 0; i < t.info.num_resources; i++) {
        const air_resource& r = t.info.resources[i];
        Resource::Kind kind = r.kind == AIR_RESOURCE_CONSTANT_BUFFER   ? Resource::kConstantBuffer
                              : r.kind == AIR_RESOURCE_DEVICE_BUFFER   ? Resource::kDeviceBuffer
                              : r.kind == AIR_RESOURCE_THREADGROUP_BUFFER ? Resource::kThreadgroupBuffer
                              : r.kind == AIR_RESOURCE_TEXTURE         ? Resource::kTexture
                              : r.kind == AIR_RESOURCE_IMAGE           ? Resource::kImage
                                                                       : Resource::kSampler;
        if (kind == Resource::kDeviceBuffer && (r.write || r.ir_write)) {
            if (r.index < 64) bufWriteMask |= 1ull << r.index;
            if (r.argbuf_set != ~0u && r.argbuf_set < 64) bufWriteMask |= 1ull << r.argbuf_set;
        }
        Resource res{};
        res.kind = kind; res.index = r.index; res.sizeBytes = r.size; res.read = r.read; res.write = r.write; res.irWrite = r.ir_write;
        res.typeName = r.type_name ? r.type_name : "";
        res.nullTexture = r.null_texture;
        res.inlineSampler = r.inline_sampler;
        if (r.argbuf_set != ~0u) {
            res.argbufSet = r.argbuf_set;
            res.argbufOffset = r.argbuf_offset;
        }
        // the shape the instructions address the index with, from the walk; a declared texture no instruction touches
        // keeps its zeros (kTexDimNone), which the dispatch then does not check a binding against
        if ((kind == Resource::kTexture || kind == Resource::kImage) && r.index < kMaxTextureSlots) {
            const KernelTexture& tx = k.textures[r.index];
            if ((kind == Resource::kTexture && tx.kind == kTexSampled) || (kind == Resource::kImage && tx.kind == kTexImage)) {
                res.textureDim = tx.dim;
                res.textureArray = tx.isArray;
                res.element = tx.element;
            }
        }
        // The declaration and the instructions must name the same class. They did not for every half or float image
        // until 29 October: the front end typed a texture write by the call's return type (void, so uint), ir3 emitted
        // stib.b.typed.*.u16/u32 for half and float values, and a typed store converts its source as its type says. The
        // dispatch judges a bound format by the instructions' class, so a disagreement here would refuse the right
        // format or convert the wrong way; it is refused at compile time, naming both.
        uint8_t declared = 0;
        if ((kind == Resource::kTexture || kind == Resource::kImage) && res.textureDim != 0 && declaredElement(res.typeName, &declared) &&
            declared != res.element) {
            static const char* const names[] = {"float", "uint", "int"};
            return refuse(why, out.name + " declares texture " + std::to_string(r.index) + " as " + res.typeName + " but its instructions move " +
                                   names[res.element] + " values through it: the front end's typing of the access is off");
        }
        out.resources.push_back(std::move(res));
    }
    out.words.assign(t.bin, t.bin + v->info.size / 4);
    out.immediates.assign(cs->immediates, cs->immediates + cs->immediates_count);
    // (GPU-36) HAKIOS_METAL_LISTING defaults to 0: disassembly is ~20% of a CoreAnimation stage's compile and
    // production never reads out.listing. Set HAKIOS_METAL_LISTING=1 for diagnostics / compiler_test.
    static const bool listings = [] { const char* e = getenv("HAKIOS_METAL_LISTING"); return e != nullptr && e[0] != '0' && e[0] != '\0'; }();
    if (listings) {
        char* text = nullptr;
        size_t length = 0;
        FILE* f = open_memstream(&text, &length);
        if (f != nullptr) {
            ir3_shader_disasm(v, t.bin, f);
            fclose(f);
            out.listing.assign(text, length);
            free(text);
        }
    }
    k.words = out.words.data();
    k.numWords = uint32_t(out.words.size());
    k.instrlen = v->instrlen;
    k.constlen = v->constlen;
    k.maxReg = v->info.max_reg;
    k.maxHalfReg = v->info.max_half_reg;
    k.doubleThreadsize = v->info.double_threadsize;
    k.mergedRegs = v->mergedregs;
    k.earlyPreamble = v->early_preamble;
    k.branchstackHw = ir3_shader_branchstack_hw(v);
    k.sharedSize = v->shared_size;
    k.pvtmemSize = v->pvtmem_size;
    k.pvtmemPerWave = v->pvtmem_per_wave;
    for (int i = 0; i < 3; i++) k.localSize[i] = v->local_size[i];
    k.localSizeVariable = v->local_size_variable;
    k.localIdRegid = ir3_find_sysval_regid(v, SYSTEM_VALUE_LOCAL_INVOCATION_ID);
    k.workGroupIdRegid = ir3_find_sysval_regid(v, SYSTEM_VALUE_WORKGROUP_ID);
    k.immediates = out.immediates.empty() ? nullptr : out.immediates.data();
    k.numImmediates = uint32_t(out.immediates.size());
    k.immediatesOffsetVec4 = cs->allocs.max_const_offset_vec4;
    k.driverParamsOffsetVec4 = ir3_const_can_upload(&cs->allocs, IR3_CONST_ALLOC_DRIVER_PARAMS, v->constlen)
                                   ? int32_t(cs->allocs.consts[IR3_CONST_ALLOC_DRIVER_PARAMS].offset_vec4)
                                   : -1;
    k.numUbos = cs->num_ubos;
    k.numSsbos = v->num_ssbos;
    k.numIbos = v->num_ibos;
    k.numSamp = numSamp;
    for (uint32_t i = 0; i < kMaxUboRanges; i++) {
        if (i < cs->ubo_state.num_enabled) {
            const struct ir3_ubo_range& r = cs->ubo_state.range[i];
            k.uboRanges[i] = KernelUboRange{r.ubo.block, r.offset / 16, r.start / 4, (r.end - r.start) / 4};
        } else {
            k.uboRanges[i] = KernelUboRange{0, 0, 0, 0};
        }
    }
    k.numUboRanges = cs->ubo_state.num_enabled;
    k.numBufs = 0;   // a compiled kernel binds its buffers as SSBOs and UBOs, and reads its grid from the driver params
    for (uint32_t i = 0; i < kMaxBufs; i++) k.bufs[i] = KernelBuf{0, kNoConstRegid};
    k.numwgConstRegid = kNoConstRegid;
    k.constantDataOffset = v->info.constant_data_offset;
    k.constantDataSize = v->constant_data_size;
    k.constantDataUbo = cs->consts_ubo.idx >= 0 ? uint32_t(cs->consts_ubo.idx) + 1 : 0;
    k.uboMapped = t.uboMapped ? 1 : 0;
    for (uint32_t i = 0; i < kMaxHwUbos; i++) k.uboMap[i] = t.uboMapped ? t.uboMap[i] : 0;
    // (GPU-18) If NIR emits untyped global pointer stores, conservatively mark all buffers writable.
    if (t.nir != nullptr) {
        nir_foreach_function_impl(impl, t.nir) {
            nir_foreach_block(block, impl) {
                nir_foreach_instr(instr, block) {
                    if (instr->type != nir_instr_type_intrinsic) continue;
                    const nir_intrinsic_op op = nir_instr_as_intrinsic(instr)->intrinsic;
                    if (op == nir_intrinsic_store_global || op == nir_intrinsic_global_atomic || op == nir_intrinsic_global_atomic_swap) {
                        bufWriteMask = ~0ull;
                    }
                }
            }
        }
    }
    k.bufferWriteMask = bufWriteMask;
    k.name = out.name.c_str();
    k.source = "";
    return true;
}

// --- the vertex and fragment stage ---------------------------------------------------------------------------------------
// The class of each output's declared type, read off the NIR's shader_out variables BEFORE lowering (nir_lower_io
// turns them into store_output intrinsics and ir3's outputs[] then knows a register and a slot, not whether the bits
// were meant as a float or as an integer -- which is what a colour target's format must agree with). The front end
// types a float or half output as a float vector and EVERY integer output as GLSL_TYPE_INT (air_to_nir.c make_io_var:
// uint4 and int4 are both <4 x i32> in LLVM, and it does not read air.arg_type_name for outputs), so the classes are
// float (kElemFloat) and integer (kElemUint, the class of the Uint formats, the only integer formats served). Indexed
// by location: gl_varying_slot for a VS, gl_frag_result for an FS. The same walk is the fixture writer's
// walk_output_classes, and the class travels in StageOutput::pad until render.hpp names the field.
constexpr uint32_t kOutputLocations = 96;
struct OutputClasses {
    uint8_t cls[kOutputLocations] = {};
    bool known[kOutputLocations] = {};
};

// whether a stage writes memory a draw replayed tile by tile would write again: a store or an atomic on a device buffer
// or on global memory, as the front end emits them (images are refused at the link)
bool writesMemoryOf(nir_shader* nir) {
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                switch (nir_instr_as_intrinsic(instr)->intrinsic) {
                case nir_intrinsic_store_ssbo: case nir_intrinsic_ssbo_atomic: case nir_intrinsic_ssbo_atomic_swap: case nir_intrinsic_store_global:
                case nir_intrinsic_global_atomic: case nir_intrinsic_global_atomic_swap:
                case nir_intrinsic_image_store: case nir_intrinsic_image_atomic: case nir_intrinsic_image_atomic_swap:
                case nir_intrinsic_image_deref_store: case nir_intrinsic_image_deref_atomic: case nir_intrinsic_image_deref_atomic_swap:
                case nir_intrinsic_store_deref: {
                    if (nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_store_deref) {
                        nir_deref_instr* d = nir_src_as_deref(nir_instr_as_intrinsic(instr)->src[0]);
                        if (!nir_deref_mode_may_be(d, nir_var_mem_ssbo | nir_var_mem_global)) break;
                    }
                    return true;
                }
                case nir_intrinsic_deref_atomic: case nir_intrinsic_deref_atomic_swap: {
                    nir_deref_instr* d = nir_src_as_deref(nir_instr_as_intrinsic(instr)->src[0]);
                    if (nir_deref_mode_may_be(d, nir_var_mem_ssbo | nir_var_mem_global)) return true;
                    break;
                }
                default: break;
                }
            }
        }
    }
    return false;
}

// (redfin hmv2) Resource::readEnd of each constant buffer: the furthest byte the stage's load_ubo of that block reach in
// the NIR as ir3 takes it (after the front end's specialisation by the function constants and ir3_nir_post_finalize's
// optimisation, so a branch the constants made dead has gone): a constant offset's load ends at offset + its bytes, any
// other at its range_base + range (~0u when unbounded). ir3's pushed range is this rounded out to 64 bytes on gen 6
// (const_upload_unit 4 vec4, ir3_nir_analyze_ubo_ranges.c get_ubo_load_range), which is what pushedRanges checks a binding against
void cbReadEnds(nir_shader* nir, std::vector<Resource>* resources, const uint8_t* uboMap = nullptr) {
    uint32_t end[kMaxUboBuffers] = {};
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                nir_intrinsic_instr* in = nir_instr_as_intrinsic(instr);
                if (in->intrinsic != nir_intrinsic_load_ubo || !nir_src_is_const(in->src[0])) continue;
                const uint32_t raw = nir_src_as_uint(in->src[0]);
                const uint32_t b = (uboMap != nullptr && raw < kMaxHwUbos) ? uboMap[raw] : raw;
                if (b >= kMaxUboBuffers) continue;
                uint32_t e = ~0u;
                if (nir_src_is_const(in->src[1])) {
                    e = uint32_t(nir_src_as_uint(in->src[1])) + in->def.num_components * in->def.bit_size / 8;
                } else if (nir_intrinsic_range(in) != ~0u) {
                    e = nir_intrinsic_range_base(in) + nir_intrinsic_range(in);
                }
                end[b] = std::max(end[b], e);
            }
        }
    }
    for (Resource& r : *resources) {
        if (r.kind == Resource::kConstantBuffer && r.index < kMaxUboBuffers) r.readEnd = end[r.index];
    }
}

bool walkOutputClasses(nir_shader* nir, OutputClasses& oc, std::string* why) {
    nir_foreach_shader_out_variable(var, nir) {
        unsigned loc = var->data.location;
        if (loc >= kOutputLocations) {
            return refuse(why, std::string(nir->info.name ? nir->info.name : "the function") + " writes an output at location " + std::to_string(loc) +
                                   ", past the " + std::to_string(kOutputLocations) + " the Stage indexes");
        }
        oc.cls[loc] = glsl_type_is_float_16_32_64(glsl_without_array(var->type)) ? kElemFloat : kElemUint;
        oc.known[loc] = true;
    }
    return true;
}

// The fields of render.hpp's Stage after its Kernel, from the variant the way turnip and fd6 read them (the field
// comments in render.hpp name the register each feeds), with the semantics of tools/mesa/ir3-dump.patch's
// emit_stage_fields line for line: compiler_test holds the two to each other field for field. The slot namespaces
// differ by stage -- VARYING_SLOT_POS and FRAG_RESULT_DEPTH are both 0, PSIZ and STENCIL both 1 -- so the vertex-only
// fields are read from a VS only and the fragment-only ones from an FS only, the others staying at a6xx::kRegidNone / 0; a
// sysval lookup (ir3_find_sysval_regid filters on the sysval bit, gl_system_value numbering) is the same for both.
// ir3 places an output at its driver_location (setup_output: outputs[base]), and the front end gives every declared
// output one before NIR has seen which are written, so an output the function never writes (Resident Evil 4's VSGUI
// leaves its TexCoord1 undef) is a hole in the table: zeroed, slot 0, no register. Slot 0 is VARYING_SLOT_POS for a
// vertex stage and FRAG_RESULT_DEPTH for a fragment one, and ir3_find_output_regid takes the first match -- the hole --
// so VSGUI was refused as writing no position. A hole is not an output; these lookups pass over it.
int writtenOutput(const ir3_shader_variant* v, unsigned slot) {
    for (unsigned i = 0; i < v->outputs_count; i++) {
        if (v->outputs[i].slot == slot && v->outputs[i].regid != a6xx::kRegidNone) return int(i);
    }
    return -1;
}

uint32_t writtenOutputRegid(const ir3_shader_variant* v, unsigned slot) {
    const int k = writtenOutput(v, slot);
    return k < 0 ? a6xx::kRegidNone : ir3_get_output_regid(&v->outputs[k]);
}

bool fillStage(Translation& t, const OutputClasses& oc, Stage& s, std::string* why) {
    const ir3_shader_variant* v = t.v;
    const bool vs = v->type == MESA_SHADER_VERTEX;
    s.kind = vs ? kStageVertex : kStageFragment;
    if (v->inputs_count > kMaxStageInputs) {
        return refuse(why, std::string(t.name()) + " has " + std::to_string(v->inputs_count) + " inputs: the Stage holds " + std::to_string(kMaxStageInputs));
    }
    if (v->outputs_count > kMaxStageOutputs) {
        return refuse(why, std::string(t.name()) + " has " + std::to_string(v->outputs_count) + " outputs: the Stage holds " + std::to_string(kMaxStageOutputs));
    }
    for (unsigned i = 0; i < v->inputs_count; i++) {
        const auto& in = v->inputs[i];
        s.inputs[i] = StageInput{in.slot, in.regid, in.compmask, in.inloc, uint8_t(in.sysval), uint8_t(in.bary), uint8_t(in.flat), uint8_t(in.half)};
    }
    s.numInputs = v->inputs_count;
    s.numOutputs = 0;
    for (unsigned i = 0; i < v->outputs_count; i++) {
        const ir3_shader_output& o = v->outputs[i];
        if (o.regid == a6xx::kRegidNone) continue;   // a hole (writtenOutput), not an output to link
        uint8_t cls = o.slot < kOutputLocations && oc.known[o.slot] ? oc.cls[o.slot] : 0;
        s.outputs[s.numOutputs++] = StageOutput{o.slot, o.regid, uint8_t(o.half), cls};
    }
    // --- a vertex stage ---
    s.numAttributes = 0;
    s.positionRegid = a6xx::kRegidNone;
    s.pointSizeRegid = a6xx::kRegidNone;
    s.writesLayer = s.writesViewport = 0;
    if (vs) {
        for (unsigned i = 0; i < v->inputs_count; i++) {
            if (!v->inputs[i].sysval && v->inputs[i].regid != a6xx::kRegidNone) s.numAttributes++;
        }
        s.positionRegid = writtenOutputRegid(v, VARYING_SLOT_POS);
        s.pointSizeRegid = writtenOutputRegid(v, VARYING_SLOT_PSIZ);
        s.writesLayer = writtenOutput(v, VARYING_SLOT_LAYER) >= 0;
        s.writesViewport = writtenOutput(v, VARYING_SLOT_VIEWPORT) >= 0;
    }
    s.vertexIdRegid = ir3_find_sysval_regid(v, SYSTEM_VALUE_VERTEX_ID);
    s.instanceIdRegid = ir3_find_sysval_regid(v, SYSTEM_VALUE_INSTANCE_ID);
    s.clipMask = v->clip_mask;
    s.cullMask = v->cull_mask;
    // --- a fragment stage ---
    s.totalIn = v->total_in;
    s.fragCoordRegid = ir3_find_sysval_regid(v, SYSTEM_VALUE_FRAG_COORD);
    s.fragcoordCompmask = v->fragcoord_compmask;
    for (uint32_t i = 0; i < kIjCount; i++) s.ijRegid[i] = ir3_find_sysval_regid(v, SYSTEM_VALUE_BARYCENTRIC_PERSP_PIXEL + i);   // ir3's IJ order
    s.faceRegid = ir3_find_sysval_regid(v, SYSTEM_VALUE_FRONT_FACE);
    s.sampleIdRegid = ir3_find_sysval_regid(v, SYSTEM_VALUE_SAMPLE_ID);
    s.sampleMaskInRegid = ir3_find_sysval_regid(v, SYSTEM_VALUE_SAMPLE_MASK_IN);
    s.numColorOutputs = 0;
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        s.colorRegid[i] = a6xx::kRegidNone;
        s.colorHalf[i] = 0;
        if (!vs) {
            int k = writtenOutput(v, gl_varying_slot(FRAG_RESULT_DATA0 + i));
            if (k >= 0) {
                // ir3_get_output_regid's HALF_REG_ID, split into the two fields
                s.colorRegid[i] = v->outputs[k].regid;
                s.colorHalf[i] = v->outputs[k].half;
                s.numColorOutputs = i + 1;
            }
        }
    }
    s.depthRegid = s.sampleMaskRegid = s.stencilRefRegid = a6xx::kRegidNone;
    if (!vs) {
        s.depthRegid = writtenOutputRegid(v, FRAG_RESULT_DEPTH);
        s.sampleMaskRegid = writtenOutputRegid(v, FRAG_RESULT_SAMPLE_MASK);
        s.stencilRefRegid = writtenOutputRegid(v, FRAG_RESULT_STENCIL);
    }
    s.writesPos = v->writes_pos;
    s.writesSmask = v->writes_smask;
    s.writesStencilref = v->writes_stencilref;
    s.dualSrcBlend = v->dual_src_blend;
    s.hasKill = v->has_kill;
    s.perSamp = v->per_samp;
    s.readsPrimid = v->reads_primid;
    s.fbRead = v->fb_read;
    s.needPixlod = v->need_pixlod;
    s.needFullQuad = v->need_full_quad;
    s.numSamplerPrefetch = v->num_sampler_prefetch;
    for (unsigned i = 0; i < v->num_sampler_prefetch && i < kMaxSamplerPrefetch; i++) {
        const ir3_sampler_prefetch& p = v->sampler_prefetch[i];
        s.prefetch[i] = SamplerPrefetch{p.src, p.samp_id, p.tex_id, p.dst, p.wrmask, p.half_precision, uint8_t(p.tex_opc == OPC_SAM ? 1 : 0),
                                        uint8_t(p.bindless ? 1 : 0)};
    }
    s.prefetchEndOfQuad = v->prefetch_end_of_quad;
    return true;
}

std::string stageName(const CompiledStage& s) {
    return std::string(s.stage.kind == kStageVertex ? "the vertex stage " : "the fragment stage ") + s.name;
}

// the class a format holds its channels as, in the words the refusal uses
const char* className(uint8_t element) { return element == kElemFloat ? "floats" : "integers"; }

}  // namespace

bool hasCompiler() { return theCompiler() != nullptr; }

namespace {
// the refusal names the chip asked for (0x06030500 on the A635, as before)
std::string noCompilerText() {
    char t[64];
    snprintf(t, sizeof(t), "ir3 has no compiler for chip %#010x", a6xx::chip().chipId);
    return t;
}
}  // namespace

namespace {

// (GPU-26) Per-texture native in-place YCbCr lowering (modelled on Mesa nir_lower_tex external-YUV):
//   - kYcbcr500 (FMT6_R8_G8B8_2PLANE_420_UNORM): TP returns (Y, Cb, Cr, 1); emit BT.601/709/2020 video/full-range
//     YUV->RGB 3x3 matrix + clamp [0, 1] in FP32 and cast back to the sample instruction's bit size.
//   - kYcbcrP010Raw (format 543): plane 0 R16Unorm at slot i + cloned sample of plane 1 RG16Unorm at auxSlot
//     (with coord * 0.5 for unnormalized samplers or coord >> 1 for txf), returning (Cr, Y, Cb, 1.0).
//   - kYcbcrP010Rgb (format 505): plane 0 R16Unorm + plane 1 RG16Unorm + 10-bit P010 YUV->RGB matrix + clamp [0, 1].
bool lowerYcbcrTex(Translation& t, const YcbcrLowering& yc, std::string* why) {
    if (!yc.any()) return true;
    nir_shader* nir = t.nir;
    auto isSamplerUnnorm = [&](unsigned sampIdx) -> bool {
        for (unsigned i = 0; i < t.info.num_resources; i++) {
            const air_resource& r = t.info.resources[i];
            if (r.kind == AIR_RESOURCE_SAMPLER && r.inline_sampler && r.index == sampIdx) {
                return r.sampler.pixel_coord;
            }
        }
        return sampIdx < 16 && ((yc.unnormSamplers >> sampIdx) & 1u) != 0;
    };
    bool progress = false;
    nir_foreach_function_impl(impl, nir) {
        std::vector<nir_tex_instr*> targets;
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_tex) continue;
                nir_tex_instr* tex = nir_instr_as_tex(instr);
                if (tex->op != nir_texop_tex && tex->op != nir_texop_txb && tex->op != nir_texop_txl &&
                    tex->op != nir_texop_txd && tex->op != nir_texop_txf) {
                    continue;
                }
                if (tex->texture_index >= kMaxTextureSlots) continue;
                if (yc.slots[tex->texture_index].mode == kYcbcrNone) continue;
                targets.push_back(tex);
            }
        }
        if (targets.empty()) continue;
        nir_builder b = nir_builder_create(impl);
        for (nir_tex_instr* tex : targets) {
            const YcbcrSlot& slot = yc.slots[tex->texture_index];
            if (tex->sampler_dim != GLSL_SAMPLER_DIM_2D || tex->is_array) {
                return refuse(why, std::string(t.name()) + ": YCbCr lowering on texture " + std::to_string(tex->texture_index) +
                                       " requires a 2D non-array texture");
            }
            if (nir_alu_type_get_base_type(tex->dest_type) != nir_type_float || tex->def.num_components < 3) {
                return refuse(why, std::string(t.name()) + ": YCbCr lowering on texture " + std::to_string(tex->texture_index) +
                                       " requires a float3/float4 sample");
            }
            const unsigned origBits = tex->def.bit_size;
            const unsigned origComps = tex->def.num_components;
            b.cursor = nir_after_instr(&tex->instr);

            auto emitYuvToRgb = [&](nir_def* yIn, nir_def* cbIn, nir_def* crIn, bool p010) -> nir_def* {
                nir_def* y = origBits == 32 ? yIn : nir_f2f32(&b, yIn);
                nir_def* cb = origBits == 32 ? cbIn : nir_f2f32(&b, cbIn);
                nir_def* cr = origBits == 32 ? crIn : nir_f2f32(&b, crIn);
                const double kr = slot.matrix == 3 ? 0.2627 : slot.matrix == 2 ? 0.2126 : 0.299;
                const double kb = slot.matrix == 3 ? 0.0593 : slot.matrix == 2 ? 0.0722 : 0.114;
                const double kg = 1.0 - kr - kb;
                // 8-bit NV12: video Y [16..235]/255, C [16..240]/255 centered 128/255; full [0..255]/255
                // 10-bit P010 (MSB-aligned in UNORM16): video Y [4096..60160]/65535, C [4096..61440]/65535 centered 32768/65535
                const double ys = p010 ? (slot.full ? 65535.0 / 65472.0 : 65535.0 / 56064.0)
                                       : (slot.full ? 1.0 : 255.0 / 219.0);
                const double cs = p010 ? (slot.full ? 65535.0 / 65472.0 : 65535.0 / 57344.0)
                                       : (slot.full ? 1.0 : 255.0 / 224.0);
                const double y0 = p010 ? (slot.full ? 0.0 : 4096.0 / 65535.0)
                                       : (slot.full ? 0.0 : 16.0 / 255.0);
                const double c0 = p010 ? (32768.0 / 65535.0) : (128.0 / 255.0);
                const float ky = float(ys);
                const float crR = float(2.0 * (1.0 - kr) * cs);
                const float cbG = float(-2.0 * (1.0 - kb) * kb / kg * cs);
                const float crG = float(-2.0 * (1.0 - kr) * kr / kg * cs);
                const float cbB = float(2.0 * (1.0 - kb) * cs);
                const float offR = float(-ys * y0 - crR * c0);
                const float offG = float(-ys * y0 - cbG * c0 - crG * c0);
                const float offB = float(-ys * y0 - cbB * c0);

                nir_def* r = nir_fsat(&b, nir_ffma_imm1(&b, cr, crR, nir_ffma_imm12(&b, y, ky, offR)));
                nir_def* g = nir_fsat(&b, nir_ffma_imm1(&b, cr, crG, nir_ffma_imm1(&b, cb, cbG, nir_ffma_imm12(&b, y, ky, offG))));
                nir_def* bl = nir_fsat(&b, nir_ffma_imm1(&b, cb, cbB, nir_ffma_imm12(&b, y, ky, offB)));
                nir_def* rgb = origComps == 3 ? nir_vec3(&b, r, g, bl) : nir_vec4(&b, r, g, bl, nir_imm_float(&b, 1.0f));
                return origBits == 32 ? rgb : nir_f2fN(&b, rgb, origBits);
            };

            if (slot.mode == kYcbcr500) {
                nir_def* raw = &tex->def;
                nir_def* out = emitYuvToRgb(nir_channel(&b, raw, 0), nir_channel(&b, raw, 1), nir_channel(&b, raw, 2), false);
                nir_def_rewrite_uses_after(&tex->def, out, out->parent_instr);
                progress = true;
            } else if (slot.mode == kYcbcrP010Raw || slot.mode == kYcbcrP010Rgb) {
                if (slot.auxSlot >= kMaxTextureSlots || slot.auxSlot == tex->texture_index) {
                    return refuse(why, std::string(t.name()) + ": invalid P010 chroma auxSlot " + std::to_string(slot.auxSlot));
                }
                const bool isTxf = (tex->op == nir_texop_txf);
                const bool isUnnorm = !isTxf && isSamplerUnnorm(tex->sampler_index);
                nir_tex_instr* ctex = nir_tex_instr_create(nir, tex->num_srcs);
                ctex->op = tex->op;
                ctex->sampler_dim = tex->sampler_dim;
                ctex->is_array = tex->is_array;
                ctex->is_shadow = tex->is_shadow;
                ctex->is_new_style_shadow = tex->is_new_style_shadow;
                ctex->is_sparse = tex->is_sparse;
                ctex->dest_type = tex->dest_type;
                ctex->coord_components = tex->coord_components;
                ctex->texture_index = slot.auxSlot;
                ctex->sampler_index = tex->sampler_index;
                for (unsigned s = 0; s < tex->num_srcs; s++) {
                    nir_def* src = tex->src[s].src.ssa;
                    if (tex->src[s].src_type == nir_tex_src_coord) {
                        if (isTxf) {
                            src = nir_ushr_imm(&b, src, 1);
                        } else if (isUnnorm) {
                            src = nir_fmul_imm(&b, src, 0.5);
                        }
                    } else if (isUnnorm && (tex->src[s].src_type == nir_tex_src_ddx || tex->src[s].src_type == nir_tex_src_ddy)) {
                        src = nir_fmul_imm(&b, src, 0.5);
                    }
                    ctex->src[s] = nir_tex_src_for_ssa(tex->src[s].src_type, src);
                }
                nir_def_init(&ctex->instr, &ctex->def, origComps, origBits);
                nir_builder_instr_insert(&b, &ctex->instr);
                nir_def* y = nir_channel(&b, &tex->def, 0);
                nir_def* cb = nir_channel(&b, &ctex->def, 0);
                nir_def* cr = nir_channel(&b, &ctex->def, 1);
                nir_def* out = nullptr;
                if (slot.mode == kYcbcrP010Raw) {
                    nir_def* one = nir_imm_floatN_t(&b, 1.0, origBits);
                    out = origComps == 3 ? nir_vec3(&b, cr, y, cb) : nir_vec4(&b, cr, y, cb, one);
                } else {
                    out = emitYuvToRgb(y, cb, cr, true);
                }
                nir_def_rewrite_uses_after(&tex->def, out, out->parent_instr);
                progress = true;
            }
        }
        nir_metadata_preserve(impl, nir_metadata_control_flow);
    }
    if (progress) {
        nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
    }
    return true;
}

// (redfin hm-int3) one compile of a kernel, no cache; the caller holds the compiler (compileAirFresh's CompileTurn)
std::unique_ptr<CompiledKernel> compileAirOnce(const void* bitcode, size_t size, std::string* why, const FunctionConstants& constants, bool nonUniform = false, const YcbcrLowering* ycbcr = nullptr) {
    if (theCompiler() == nullptr) {
        refuse(why, noCompilerText());
        return nullptr;
    }
    Translation t;
    if (!translate(bitcode, size, t, why, constants)) return nullptr;
    if (t.nir->info.stage != MESA_SHADER_COMPUTE) {
        refuse(why, std::string(t.info.entry_point ? t.info.entry_point : "the function") +
                        " is not a compute kernel; a vertex or fragment function goes through compileStage");
        return nullptr;
    }
    // (GPU-26) Per-texture native YCbCr lowering before walkTextures so aux P010 chroma slots are registered
    if (ycbcr != nullptr && !lowerYcbcrTex(t, *ycbcr, why)) return nullptr;
    // the textures, images and samplers as the instructions address them, before any lowering touches them
    auto out = std::make_unique<CompiledKernel>();
    uint32_t highestSampler = 0;
    if (!walkTextures(t.nir, out->kernel, &highestSampler, why)) return nullptr;
    if (!nullTextures(t, out->kernel, false, why)) return nullptr;
    if (!inlineSamplersOf(t, &out->inlineSamplers, why)) return nullptr;
    if (!compileVariant(t, PassOrder::kCompute, why, nonUniform)) return nullptr;
    KernelHome home{out->kernel, out->words, out->immediates, out->resources, out->name, out->listing};
    if (!fillKernel(t, home, highestSampler, why)) return nullptr;
    out->ir3 = ir3StatsOf(t.v);   // (ws-hm-perf)
    out->threadgroupBytes = t.info.threadgroup_bytes;
    out->hasThreadgroupArg = t.info.has_threadgroup_arg;
    out->threadgroupArgBase = t.info.threadgroup_arg_base;
    return out;
}
}  // namespace

namespace {
std::unique_ptr<CompiledStage> compileStageOnce(const void* bitcode, size_t size, std::string* why, const FunctionConstants& constants, uint32_t iboBase,
                                                const KnownBuffer* known, uint8_t rotation = 0, const YcbcrLowering* ycbcr = nullptr);
}  // namespace

// A stage compiled as turnip compiles it, unless that spills: ir3's preamble pass hoists what is uniform into a
// prologue run once a draw, and the registers the prologue holds count against every fiber of the stage.
// CoreAnimation's uber shader (fixed_frag_lph_cpf: uniform branches over 102 samples) came out so at the 48 full
// registers the ISA addresses and still spilled to private memory -- 512 bytes a fiber, 144 reloads; without the
// preamble the same function needs 21 registers and spills nothing. A stage that spills is compiled again without
// it, and that one is taken when it spills less.
// Stages compiled before, kept on disk (HAKIOS_METAL_CACHE=DIR): a CoreAnimation uber shader variant takes up to a
// second to compile, and the window server draws nothing while one does -- 66 of them in a minute of use on the
// phone, every time the process starts. A stage is filed under a hash of what made it (the bitcode, the constants,
// IBO_BASE, the known buffer) and of this build (the layout of Stage is written as it lies in memory); what comes
// back is the CompiledStage as it was, its Kernel's pointers set to its own vectors again.
namespace {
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
// earlier boot and put into the system image, looked in after the writable one and never written.
std::string stageCacheName(const void* bitcode, size_t size, const FunctionConstants& constants, uint32_t iboBase, const KnownBuffer* known, uint8_t rotation = 0, const YcbcrLowering* ycbcr = nullptr) {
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

std::unique_ptr<CompiledStage> stageCacheLoad(const std::string& path, std::string* blob = nullptr, bool trusted = false) {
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
constexpr uint32_t kManifestMagic = 0x52534d48;   // "HMSR"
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
}  // namespace

// (redfin hm-cache) for bench/hm-seed: the name a stage is filed under, "" without a cache configured
std::string stageCacheFileName(const void* bitcode, size_t size, const FunctionConstants& constants, uint32_t iboBase, const KnownBuffer* known, uint8_t rotation, const YcbcrLowering* ycbcr) {
    cacheWritesDrain();   // (redfin hm-int5) HM_CACHE_WRITE_ASYNC
    return stageCacheName(bitcode, size, constants, iboBase, known, rotation, ycbcr);
}
const char* stageCacheKeyText() { return cacheKeyText(); }

// (redfin hmv4) Whose compile goes first. One compilation at a time (gCompilerLock), and a CoreAnimation uber shader
// takes up to a second: the window server's render thread, asking for a pipeline it has not compiled before, waited
// behind the specialiser's queue (hakios_metal_program_specialize, ~1 s each) and drew nothing for two seconds. A thread
// marked background (hakios_metal_compile_background: the specialiser, the pre-warm) takes the compiler only while no
// other thread waits for it (HM_COMPILE_PRIO=0: first come, as before); and a stage on disk is read without the lock.
// (redfin hm-cache) With HM_COMPILE_SPLIT=1 (default) a background thread has a compiler of its own (theCompiler), and
// the two never wait for each other.
namespace {
thread_local bool tBackground = false;
thread_local CompileStats tStats;
std::mutex gTurnLock;
std::condition_variable gTurnFree;
int gForegroundWaiting = 0;
bool prioOn() {
    static const bool on = [] { const char* e = getenv("HM_COMPILE_PRIO"); return e == nullptr || e[0] == 0 || atoi(e) != 0; }();
    return on;
}
bool splitOn() {
    static const bool on = envOn("HM_COMPILE_SPLIT", true);
    return on;
}
uint64_t nowNs() { return monoNs(); }
uint64_t threadCpuNs() {
    struct timespec ts;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0) return 0;
    return uint64_t(ts.tv_sec) * 1000000000ull + uint64_t(ts.tv_nsec);
}
// the compiler's lock, taken in turn: a background thread waits until no foreground one does
class CompileTurn {
public:
    CompileTurn() {
        if (tlsCompilerOn()) return;   // (upstream 29e1664fb) each thread owns its own ir3_compiler
        const uint64_t t0 = nowNs();
        if (tBackground && splitOn()) {
            lock_ = std::unique_lock<std::mutex>(gBackgroundCompilerLock);
            tCompilerSlot = 1;
            slot_ = true;
            tStats.waitNs += nowNs() - t0;
            return;
        }
        const bool prio = prioOn();
        if (prio && tBackground) {
            std::unique_lock<std::mutex> g(gTurnLock);
            gTurnFree.wait(g, [] { return gForegroundWaiting == 0; });
        } else if (prio) {
            std::lock_guard<std::mutex> g(gTurnLock);
            gForegroundWaiting++;
            counted_ = true;
        }
        lock_ = std::unique_lock<std::mutex>(gCompilerLock);
        if (counted_) {
            {
                std::lock_guard<std::mutex> g(gTurnLock);
                gForegroundWaiting--;
            }
            gTurnFree.notify_all();
        }
        tStats.waitNs += nowNs() - t0;
    }
    ~CompileTurn() {
        if (slot_) tCompilerSlot = 0;
    }
private:
    std::unique_lock<std::mutex> lock_;
    bool counted_ = false;
    bool slot_ = false;
};

// (redfin hm-cache) HM_CACHE_VERIFY=N: one stage in N read from the cache (or the memo) compiled again on a thread of
// its own, marked background, and compared (stageCacheDigest). A difference is said ("hm-cache: STALE ...": the
// stage format changed and HAKIOS_METAL_CACHE_FORMAT was not bumped, or the host that made a seed compiles otherwise)
// and the writable cache's file replaced by the new compile; a match is counted ("hm-cache: verify ok N of M").
// 0 or unset: off.
// a detached thread of STACK bytes running FN: std::thread's is 512 KB on Darwin, and ir3 over an uber shader recurses
// deeper (AdrenoMetal c135133: >= 2 MiB for a compile thread)
void runDetached(std::function<void()> fn, size_t stack) {
    auto* f = new std::function<void()>(std::move(fn));
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, stack);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    pthread_t t;
    auto body = [](void* p) -> void* {
        auto* g = static_cast<std::function<void()>*>(p);
        (*g)();
        delete g;
        return nullptr;
    };
    if (pthread_create(&t, &a, body, f) != 0) delete f;
    pthread_attr_destroy(&a);
}
unsigned verifyEvery() {
    static const unsigned n = [] { const char* e = getenv("HM_CACHE_VERIFY"); return e != nullptr && e[0] ? unsigned(atoi(e)) : 0u; }();
    return n;
}
std::atomic<unsigned> gVerifyHits{0}, gVerifyChecked{0}, gVerifyStale{0};
std::unique_ptr<CompiledStage> compileStageFresh(const void* bitcode, size_t size, std::string* why, const FunctionConstants& constants,
                                                 uint32_t iboBase, const KnownBuffer* known, uint8_t rotation = 0, const YcbcrLowering* ycbcr = nullptr);
void verifyLater(const std::string& name, const std::string& where, const CompiledStage& cached, const void* bitcode, size_t size,
                 const FunctionConstants& constants, uint32_t iboBase, const KnownBuffer* known, uint8_t rotation = 0, const YcbcrLowering* ycbcr = nullptr) {
    const unsigned every = verifyEvery();
    if (every == 0 || gVerifyHits.fetch_add(1) % every != 0) return;
    auto bc = std::make_shared<std::string>(static_cast<const char*>(bitcode), size);
    auto kb = known != nullptr ? std::make_shared<KnownBuffer>(*known) : nullptr;
    auto yc = (ycbcr != nullptr && ycbcr->any()) ? std::make_shared<YcbcrLowering>(*ycbcr) : nullptr;
    auto digest = std::make_shared<std::string>(stageCacheDigest(cached));
    const uint32_t words = uint32_t(cached.words.size());
    const std::string writable = stageCacheWritable(name);
    runDetached([=] {
        tBackground = true;
        std::string why;
        std::unique_ptr<CompiledStage> fresh = compileStageFresh(bc->data(), bc->size(), &why, constants, iboBase, kb.get(), rotation, yc.get());
        const unsigned checked = gVerifyChecked.fetch_add(1) + 1;
        if (fresh == nullptr) {
            render::notify("hm-cache: verify " + name.substr(1) + " (" + where + "): compiles no more: " + why);
            return;
        }
        if (stageCacheDigest(*fresh) == *digest) {
            if (checked <= 8 || checked % 50 == 0)
                render::notify("hm-cache: verify ok " + std::to_string(checked - gVerifyStale.load()) + " of " + std::to_string(checked) + " (" + where + ")");
            return;
        }
        gVerifyStale++;
        render::notify("hm-cache: STALE " + name.substr(1) + " (" + where + "): cached " + std::to_string(words) + " words, compiled now " +
                       std::to_string(fresh->words.size()) + "; " + std::to_string(gVerifyStale.load()) + " stale of " + std::to_string(checked) +
                       " checked (bump HAKIOS_METAL_CACHE_FORMAT)");
        if (!writable.empty()) writeFileAtomically(writable, stageCacheBlob(*fresh));
    }, size_t(8) << 20);
}
}  // namespace

void setCompileBackground(bool on) { tBackground = on; }
CompileStats compileStats() {
    CompileStats s = tStats;
    s.translateNs = tTranslateNs;
    s.foldNs = tFoldNs;
    return s;
}

// (redfin hm-int4) which of a constant buffer's first LENGTH bytes the stage reads, as the front end made it (its
// offsets' arithmetic folded, nothing known): MASK[i] = 1 for a byte a load at a constant offset covers. Any load of the
// buffer at an offset that is not constant then reads them all (every byte 1). The bytes it does not read cannot decide
// anything a specialisation folds, so a configuration's key may leave them out. Returns how many bytes are read, -1
// with *why when the front end refused the stage. Kept in the front-end memo (HM_FE_MEMO) with the NIR.
// (redfin hm-trace) HM_SPEC_MASK_DISK: where a read mask is filed, "" with no cache directory (DIR: the writable one)
namespace {
constexpr uint32_t kMaskMagic = 0x4b4d4d48;   // "HMMK"
bool maskDiskOn() { return envOn("HM_SPEC_MASK_DISK", true); }
std::string maskFileName(const void* bitcode, size_t size, const FunctionConstants& constants, uint32_t binding, size_t length,
                         const char* kind = "read-mask") {
    Hash128 h;
    const char* key = cacheKeyText();
    h.mix(key, strlen(key));
    h.mix(kind, strlen(kind));
    const uint64_t shape[3] = {uint64_t(binding), uint64_t(length), uint64_t(size)};
    h.mix(shape, sizeof(shape));
    h.mix(bitcode, size);
    for (const FunctionConstant& c : constants) {
        h.mix(&c.index, sizeof(c.index));
        h.mix(&c.bits, sizeof(c.bits));
    }
    return "/mask/" + h.hex() + ".mask";
}
int maskParse(const std::string& data, size_t length, std::vector<uint8_t>* mask) {
    CacheReader r{reinterpret_cast<const uint8_t*>(data.data()), reinterpret_cast<const uint8_t*>(data.data()) + data.size()};
    if (r.u32() != kMaskMagic || r.u32() != uint32_t(length)) return -2;
    const int n = int(r.u32());
    std::vector<uint8_t> m(length);
    if (!r.raw(m.data(), length) || !r.ok || r.p != r.end) return -2;
    *mask = std::move(m);
    return n;
}
void maskSave(const std::string& file, size_t length, const std::vector<uint8_t>& mask, int n) {
    const char* dir = getenv("HAKIOS_METAL_CACHE");
    if (dir == nullptr || dir[0] == 0 || mask.size() != length) return;
    if (access((std::string(dir) + file).c_str(), F_OK) == 0) return;   // (filed already)
    mkdir((std::string(dir) + "/mask").c_str(), 0755);
    CacheWriter w;
    w.u32(kMaskMagic);
    w.u32(uint32_t(length));
    w.u32(uint32_t(n));
    w.raw(mask.data(), length);
    if (writeFileAtomically(std::string(dir) + file, w.out)) totalsAdd(10, 1);
}
}  // namespace

int knownReadMaskCached(const void* bitcode, size_t size, const FunctionConstants& constants, uint32_t binding, size_t length,
                        std::vector<uint8_t>* mask) {
    if (!maskDiskOn()) return -2;
    const int64_t t0 = hakios::trace::nowNs();
    const std::string file = maskFileName(bitcode, size, constants, binding, length);
    std::vector<std::string> dirs;
    if (const char* d = getenv("HAKIOS_METAL_CACHE"); d != nullptr && d[0] != 0) dirs.push_back(d);
    const char* seed = getenv("HAKIOS_METAL_CACHE_SEED");
    for (const char* p = seed; p != nullptr && *p != 0;) {
        const char* colon = strchr(p, ':');
        dirs.emplace_back(p, colon != nullptr ? size_t(colon - p) : strlen(p));
        p = colon != nullptr ? colon + 1 : nullptr;
    }
    for (const std::string& d : dirs) {
        std::string data;
        if (d.empty() || !readFile(d + file, &data)) continue;
        const int n = maskParse(data, length, mask);
        if (n < 0) continue;
        totalsAdd(9, 1);
        if (hakios::trace::on()) hakios::trace::event("mask-disk", file.substr(6, 12), t0, hakios::trace::nowNs() - t0, length);
        return n;
    }
    return -2;
}

void cacheTotals(uint64_t out[12]) {
    for (int i = 0; i < 12; i++) out[i] = gTotals[i].load(std::memory_order_relaxed);
}

// (GPU-13) Immortal in-memory mask cache checked BEFORE CompileTurn/translate() so repeated knownReadMask /
// knownControlMask calls (e.g. hakios_metal_program_specialize) return in <5 us without cloning a 32K-word NIR uber-shader.
namespace {
struct MaskMemoEntry {
    uint64_t hash = 0;
    size_t size = 0;
    uint32_t flags = 0;
    uint32_t binding = 0;
    size_t length = 0;
    bool ctrl = false;
    std::vector<std::pair<uint32_t, uint64_t>> constants;
    std::vector<uint8_t> mask;
};
std::vector<MaskMemoEntry>& gMaskMemo = *new std::vector<MaskMemoEntry>;

int maskMemoFind(const void* bitcode, size_t size, const FunctionConstants& constants, uint32_t binding, size_t length, bool ctrl,
                 std::vector<uint8_t>* mask) {
    const uint64_t h = feHash(bitcode, size);
    const uint32_t flags = codegenFlags() | (fePreOn() ? 4u : 0u);
    const auto fc = feConstants(constants);
    std::lock_guard<std::mutex> g(gFeMemoLock);
    for (const auto& e : gMaskMemo) {
        if (e.hash == h && e.size == size && e.flags == flags && e.binding == binding && e.length == length &&
            e.ctrl == ctrl && e.constants == fc) {
            *mask = e.mask;
            return int(std::count(mask->begin(), mask->end(), uint8_t(1)));
        }
    }
    if (FrontEndMemo* m = feMemoFind(h, size, fc)) {
        const auto& vec = ctrl ? m->controlMasks : m->readMasks;
        for (const auto& r : vec) {
            if (r.first == binding && r.second.size() == length) {
                *mask = r.second;
                return int(std::count(mask->begin(), mask->end(), uint8_t(1)));
            }
        }
    }
    return -2;
}

void maskMemoPut(const void* bitcode, size_t size, const FunctionConstants& constants, uint32_t binding, size_t length, bool ctrl,
                 const std::vector<uint8_t>& mask) {
    const uint64_t h = feHash(bitcode, size);
    const uint32_t flags = codegenFlags() | (fePreOn() ? 4u : 0u);
    const auto fc = feConstants(constants);
    std::lock_guard<std::mutex> g(gFeMemoLock);
    for (const auto& e : gMaskMemo) {
        if (e.hash == h && e.size == size && e.flags == flags && e.binding == binding && e.length == length &&
            e.ctrl == ctrl && e.constants == fc) {
            return;
        }
    }
    if (gMaskMemo.size() >= 128) gMaskMemo.erase(gMaskMemo.begin());
    gMaskMemo.push_back(MaskMemoEntry{h, size, flags, binding, length, ctrl, fc, mask});
}
}  // namespace

int knownReadMask(const void* bitcode, size_t size, const FunctionConstants& constants, uint32_t binding, size_t length,
                  std::vector<uint8_t>* mask, std::string* why) {
    if (const int n = maskMemoFind(bitcode, size, constants, binding, length, false, mask); n >= 0) {
        if (maskDiskOn()) maskSave(maskFileName(bitcode, size, constants, binding, length), length, *mask, n);
        return n;
    }
    if (const int n = knownReadMaskCached(bitcode, size, constants, binding, length, mask); n >= 0) {
        maskMemoPut(bitcode, size, constants, binding, length, false, *mask);
        return n;
    }
    const int64_t trT0 = hakios::trace::nowNs();   // (redfin hm-trace)
    CompileTurn turn;
    Translation t;
    FrontEndMemo* m = nullptr;
    if (!translate(bitcode, size, t, why, constants, nullptr, true, &m)) return -1;
    if (m != nullptr) {
        std::lock_guard<std::mutex> g(gFeMemoLock);
        for (const auto& r : m->readMasks) {
            if (r.first == binding && r.second.size() == length) {
                *mask = r.second;
                const int count = int(std::count(mask->begin(), mask->end(), uint8_t(1)));
                if (maskDiskOn()) maskSave(maskFileName(bitcode, size, constants, binding, length), length, r.second, count);   // (redfin hm-trace)
                return count;
            }
        }
    }
    for (bool progress = true; progress;) {
        nir_copy_prop(t.nir);
        progress = nir_opt_constant_folding(t.nir);
    }
    std::vector<uint8_t> r(length, 0);
    bool all = false;
    nir_foreach_function_impl(impl, t.nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                nir_intrinsic_instr* in = nir_instr_as_intrinsic(instr);
                if (in->intrinsic != nir_intrinsic_load_ubo) continue;
                if (!nir_src_is_const(in->src[0])) { all = true; continue; }   // (a buffer chosen at run time: may be this one)
                if (nir_src_as_uint(in->src[0]) != binding) continue;
                if (!nir_src_is_const(in->src[1]) || in->def.bit_size % 8 != 0) { all = true; continue; }
                const uint64_t at = nir_src_as_uint(in->src[1]), n = uint64_t(in->def.num_components) * (in->def.bit_size / 8);
                for (uint64_t i = at; i < at + n && i < length; i++) r[i] = 1;
            }
        }
    }
    if (all) std::fill(r.begin(), r.end(), uint8_t(1));
    if (m != nullptr) {
        std::lock_guard<std::mutex> g(gFeMemoLock);
        m->readMasks.emplace_back(binding, r);
    }
    maskMemoPut(bitcode, size, constants, binding, length, false, r);
    *mask = r;
    const int count = int(std::count(r.begin(), r.end(), uint8_t(1)));
    {   // (redfin hm-trace) counted, traced, and filed for the next process (HM_SPEC_MASK_DISK)
        const int64_t d = hakios::trace::nowNs() - trT0;
        totalsAdd(7, 1), totalsAdd(8, uint64_t(d));
        if (hakios::trace::on()) hakios::trace::event("mask-translate", "", trT0, d, length);
        if (maskDiskOn()) maskSave(maskFileName(bitcode, size, constants, binding, length), length, r, count);
    }
    return count;
}

bool specCtrlOnly() {
    static const bool on = envOn("HM_SPEC_CTRL_ONLY", true);
    return on;
}

int knownControlMaskCached(const void* bitcode, size_t size, const FunctionConstants& constants, uint32_t binding, size_t length,
                           std::vector<uint8_t>* mask) {
    if (!specCtrlOnly()) return knownReadMaskCached(bitcode, size, constants, binding, length, mask);
    if (!maskDiskOn()) return -2;
    const int64_t t0 = hakios::trace::nowNs();
    const std::string file = maskFileName(bitcode, size, constants, binding, length, "ctrl-mask");
    std::vector<std::string> dirs;
    if (const char* d = getenv("HAKIOS_METAL_CACHE"); d != nullptr && d[0] != 0) dirs.push_back(d);
    const char* seed = getenv("HAKIOS_METAL_CACHE_SEED");
    for (const char* p = seed; p != nullptr && *p != 0;) {
        const char* colon = strchr(p, ':');
        dirs.emplace_back(p, colon != nullptr ? size_t(colon - p) : strlen(p));
        p = colon != nullptr ? colon + 1 : nullptr;
    }
    for (const std::string& d : dirs) {
        std::string data;
        if (d.empty() || !readFile(d + file, &data)) continue;
        const int n = maskParse(data, length, mask);
        if (n < 0) continue;
        maskMemoPut(bitcode, size, constants, binding, length, true, *mask);
        totalsAdd(9, 1);
        if (hakios::trace::on()) hakios::trace::event("ctrl-mask-disk", file.substr(6, 12), t0, hakios::trace::nowNs() - t0, length);
        return n;
    }
    return -2;
}

int knownControlMask(const void* bitcode, size_t size, const FunctionConstants& constants, uint32_t binding, size_t length,
                     std::vector<uint8_t>* mask, std::string* why) {
    if (!specCtrlOnly()) return knownReadMask(bitcode, size, constants, binding, length, mask, why);
    if (const int n = maskMemoFind(bitcode, size, constants, binding, length, true, mask); n >= 0) {
        if (maskDiskOn()) maskSave(maskFileName(bitcode, size, constants, binding, length, "ctrl-mask"), length, *mask, n);
        return n;
    }
    if (const int n = knownControlMaskCached(bitcode, size, constants, binding, length, mask); n >= 0) return n;
    const int64_t trT0 = hakios::trace::nowNs();
    CompileTurn turn;
    Translation t;
    FrontEndMemo* m = nullptr;
    if (!translate(bitcode, size, t, why, constants, nullptr, true, &m)) return -1;
    if (m != nullptr) {
        std::lock_guard<std::mutex> g(gFeMemoLock);
        for (const auto& r : m->controlMasks) {
            if (r.first == binding && r.second.size() == length) {
                *mask = r.second;
                const int count = int(std::count(mask->begin(), mask->end(), uint8_t(1)));
                if (maskDiskOn()) maskSave(maskFileName(bitcode, size, constants, binding, length, "ctrl-mask"), length, r.second, count);
                return count;
            }
        }
    }
    for (bool progress = true; progress;) {
        nir_copy_prop(t.nir);
        progress = nir_opt_constant_folding(t.nir);
    }
    // (upstream 1ed4bc4c0) trace backward from if/loop conditions and memory access addresses through ALU/phis to UBO reads
    std::vector<uint8_t> r(length, 0);
    std::vector<nir_def*> work;
    std::set<nir_def*> seen;
    auto want = [&](nir_src& src) {
        if (seen.insert(src.ssa).second) work.push_back(src.ssa);
    };
    nir_foreach_function_impl(impl, t.nir) {
        nir_foreach_block(block, impl) {
            if (nir_if* branch = nir_block_get_following_if(block)) want(branch->condition);
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                nir_intrinsic_instr* in = nir_instr_as_intrinsic(instr);
                switch (in->intrinsic) {
                case nir_intrinsic_load_ubo:
                case nir_intrinsic_load_ssbo:
                    want(in->src[0]);
                    want(in->src[1]);
                    break;
                case nir_intrinsic_store_ssbo:
                    want(in->src[1]);
                    want(in->src[2]);
                    break;
                case nir_intrinsic_load_global:
                case nir_intrinsic_load_scratch:
                    want(in->src[0]);
                    break;
                case nir_intrinsic_store_global:
                case nir_intrinsic_store_scratch:
                    want(in->src[1]);
                    break;
                default:
                    break;
                }
            }
        }
    }
    while (!work.empty()) {
        nir_def* def = work.back();
        work.pop_back();
        nir_instr* parent = def->parent_instr;
        if (parent->type == nir_instr_type_alu) {
            nir_alu_instr* alu = nir_instr_as_alu(parent);
            for (unsigned i = 0; i < nir_op_infos[alu->op].num_inputs; i++) want(alu->src[i].src);
        } else if (parent->type == nir_instr_type_phi) {
            nir_foreach_phi_src(ps, nir_instr_as_phi(parent)) want(ps->src);
        } else if (parent->type == nir_instr_type_intrinsic) {
            nir_intrinsic_instr* in = nir_instr_as_intrinsic(parent);
            if (in->intrinsic != nir_intrinsic_load_ubo || !nir_src_is_const(in->src[0]) || nir_src_as_uint(in->src[0]) != binding) continue;
            if (!nir_src_is_const(in->src[1]) || in->def.bit_size % 8 != 0) continue;
            const uint64_t at = nir_src_as_uint(in->src[1]), n = uint64_t(in->def.num_components) * (in->def.bit_size / 8);
            for (uint64_t i = at; i < at + n && i < length; i++) r[i] = 1;
        }
    }
    if (m != nullptr) {
        std::lock_guard<std::mutex> g(gFeMemoLock);
        m->controlMasks.emplace_back(binding, r);
    }
    maskMemoPut(bitcode, size, constants, binding, length, true, r);
    *mask = r;
    const int count = int(std::count(r.begin(), r.end(), uint8_t(1)));
    {
        const int64_t d = hakios::trace::nowNs() - trT0;
        totalsAdd(7, 1), totalsAdd(8, uint64_t(d));
        if (hakios::trace::on()) hakios::trace::event("ctrl-mask-translate", "", trT0, d, length);
        if (maskDiskOn()) maskSave(maskFileName(bitcode, size, constants, binding, length, "ctrl-mask"), length, r, count);
    }
    return count;
}

std::unique_ptr<CompiledStage> compileStageImpl(const void* bitcode, size_t size, std::string* why, const FunctionConstants& constants, uint32_t iboBase,
                                               const KnownBuffer* known, uint8_t rotation = 0, const YcbcrLowering* ycbcr = nullptr, bool cacheOnly = false) {   // (ws-hm-perf: compileStage below)
    const std::string name = stageCacheName(bitcode, size, constants, iboBase, known, rotation, ycbcr);
    // the memo's key: the cache's name, or (no cache configured) the same hash made here
    std::string memoKey = name;
    if (memoKey.empty() && memoOn()) {
        Hash128 h;
        const uint32_t chip[2] = {a6xx::chip().chipId, codegenFlags()};
        h.mix(chip, sizeof(chip));
        h.mix(bitcode, size);
        for (const FunctionConstant& c : constants) {
            h.mix(&c.index, sizeof(c.index));
            h.mix(&c.bits, sizeof(c.bits));
        }
        h.mix(&iboBase, sizeof(iboBase));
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
        memoKey = "/" + h.hex();
    }
    if (std::unique_ptr<CompiledStage> s = memoFind(memoKey)) {
        tStats.hits++;
        tStats.memoHits++;
        totalsAdd(6, 1);   // (redfin hm-trace)
        verifyLater(name, "memo", *s, bitcode, size, constants, iboBase, known, rotation, ycbcr);
        return s;
    }
    const std::string cached = stageCacheWritable(name);
    const int64_t trT0 = hakios::trace::nowNs();   // (redfin hm-trace) a read from disk or a compile: an event
    if (!cached.empty()) {
        std::string blob;
        if (std::unique_ptr<CompiledStage> s = stageCacheLoad(cached, &blob)) {
            tStats.hits++;
            const int64_t d = hakios::trace::nowNs() - trT0;
            totalsAdd(2, 1), totalsAdd(3, uint64_t(d));
            if (hakios::trace::on()) hakios::trace::event("stage-disk", s->name + " " + traceStageName(name), trT0, d, blob.size());
            memoKeep(memoKey, std::move(blob));
            verifyLater(name, "cache", *s, bitcode, size, constants, iboBase, known, rotation, ycbcr);
            return s;
        }
    }
    if (!name.empty()) {
        const char* seed = getenv("HAKIOS_METAL_CACHE_SEED");
        for (const char* p = seed; p != nullptr && *p != 0;) {
            const char* colon = strchr(p, ':');
            const std::string dir(p, colon != nullptr ? size_t(colon - p) : strlen(p));
            p = colon != nullptr ? colon + 1 : nullptr;
            if (dir.empty()) continue;
            std::string blob;
            if (std::unique_ptr<CompiledStage> s = stageCacheLoad(dir + name, &blob, true)) {
                tStats.hits++;
                tStats.seedHits++;
                const int64_t d = hakios::trace::nowNs() - trT0;   // (redfin hm-trace)
                totalsAdd(4, 1), totalsAdd(5, uint64_t(d));
                if (hakios::trace::on()) hakios::trace::event("stage-seed", s->name + " " + traceStageName(name), trT0, d, blob.size());
                memoKeep(memoKey, std::move(blob));
                verifyLater(name, "seed " + dir, *s, bitcode, size, constants, iboBase, known, rotation, ycbcr);
                return s;
            }
        }
    }
    if (cacheOnly) {
        if (why != nullptr) *why = "not in cache";
        return nullptr;
    }
    std::unique_ptr<CompiledStage> chosen = compileStageFresh(bitcode, size, why, constants, iboBase, known, rotation, ycbcr);
    {   // (redfin hm-trace)
        const int64_t d = hakios::trace::nowNs() - trT0;
        totalsAdd(0, 1), totalsAdd(1, uint64_t(d));
        if (hakios::trace::on())
            hakios::trace::event(known != nullptr ? "stage-compile-spec" : "stage-compile",
                                 (chosen != nullptr ? chosen->name : std::string("(refused)")) + " " + traceStageName(name) +
                                     (chosen != nullptr ? " " + std::to_string(chosen->words.size()) + "w" : std::string()),
                                 trT0, d, size);
    }
    if (chosen != nullptr && !cached.empty()) totalsAdd(11, 1);
    if (chosen != nullptr) {
        std::string blob = stageCacheBlob(*chosen);
        const bool saveManifest = (rotation == 0) && (ycbcr == nullptr || !ycbcr->any());
        if (!cached.empty() && known != nullptr && cacheWriteAsyncOn()) {   // (redfin hm-int5) after returning
            auto bc = std::make_shared<std::string>(static_cast<const char*>(bitcode), size);
            auto kb = std::make_shared<KnownBuffer>(*known);
            cacheWriteLater([cached, blob, name, bc, constants, iboBase, kb, saveManifest] {
                if (writeFileAtomically(cached, blob) && saveManifest) stageManifestSave(name, bc->data(), bc->size(), constants, iboBase, kb.get());
            });
        } else if (!cached.empty() && writeFileAtomically(cached, blob) && saveManifest) {
            stageManifestSave(name, bitcode, size, constants, iboBase, known);
        }
        memoKeep(memoKey, std::move(blob));
    }
    return chosen;
}

// ---- (redfin hm-int3) compute kernels in the stage cache (compiler.hpp kKernelCacheTag) ----
namespace {
constexpr uint32_t kKernelBlobMagic = 0x4b434d48;   // "HMCK"
std::string kernelCacheBlob(const CompiledKernel& k) {
    CacheWriter w;
    w.u32(kKernelBlobMagic);
    w.raw(&k.kernel, sizeof(k.kernel));
    w.u32(uint32_t(k.words.size()));
    w.raw(k.words.data(), k.words.size() * 4);
    w.u32(uint32_t(k.immediates.size()));
    w.raw(k.immediates.data(), k.immediates.size() * 4);
    w.u32(uint32_t(k.resources.size()));
    for (const Resource& r : k.resources) {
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
    w.u32(uint32_t(k.inlineSamplers.size()));
    for (const auto& is : k.inlineSamplers) {
        w.u32(is.first);
        w.raw(&is.second, sizeof(is.second));
    }
    w.u32(k.threadgroupBytes);
    w.u32(k.hasThreadgroupArg ? 1 : 0);
    w.u32(k.threadgroupArgBase);
    w.str(k.name);
    w.str(k.listing);
    return w.out;
}
// what HM_CACHE_VERIFY compares for a kernel (as stageCacheDigest: code and tables, not pointers or the listing)
std::string kernelCacheDigest(const CompiledKernel& k) {
    CacheWriter w;
    w.u32(uint32_t(k.words.size()));
    w.raw(k.words.data(), k.words.size() * 4);
    w.u32(uint32_t(k.immediates.size()));
    w.raw(k.immediates.data(), k.immediates.size() * 4);
    for (const Resource& r : k.resources) {
        w.u32(uint32_t(r.kind));
        w.u32(r.index);
        w.u32(r.sizeBytes);
        w.u32(r.readEnd);
    }
    const Kernel& kk = k.kernel;
    const uint32_t shape[7] = {kk.numWords, kk.numImmediates, kk.pvtmemSize, kk.numSsbos, kk.numTextureSlots, k.threadgroupBytes,
                               k.threadgroupArgBase};
    w.raw(shape, sizeof(shape));
    return w.out;
}
std::unique_ptr<CompiledKernel> kernelCacheParse(const std::string& data) {
    CacheReader r{reinterpret_cast<const uint8_t*>(data.data()), reinterpret_cast<const uint8_t*>(data.data()) + data.size()};
    auto k = std::make_unique<CompiledKernel>();
    if (r.u32() != kKernelBlobMagic || !r.raw(&k->kernel, sizeof(k->kernel))) return nullptr;
    k->words.resize(r.u32());
    r.raw(k->words.data(), k->words.size() * 4);
    k->immediates.resize(r.u32());
    r.raw(k->immediates.data(), k->immediates.size() * 4);
    k->resources.resize(r.u32());
    for (Resource& res : k->resources) {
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
    k->inlineSamplers.resize(r.u32());
    for (auto& is : k->inlineSamplers) {
        is.first = r.u32();
        r.raw(&is.second, sizeof(is.second));
    }
    k->threadgroupBytes = r.u32();
    k->hasThreadgroupArg = r.u32() != 0;
    k->threadgroupArgBase = r.u32();
    k->name = r.str();
    k->listing = r.str();
    if (!r.ok || r.p != r.end) return nullptr;
    k->kernel.words = k->words.data();
    k->kernel.numWords = uint32_t(k->words.size());
    k->kernel.immediates = k->immediates.empty() ? nullptr : k->immediates.data();
    k->kernel.numImmediates = uint32_t(k->immediates.size());
    k->kernel.name = k->name.c_str();
    k->kernel.source = "";
    return k;
}
std::unique_ptr<CompiledKernel> kernelCacheLoad(const std::string& path, std::string* blob) {
    cacheWritesDrain();   // (redfin hm-int5) HM_CACHE_WRITE_ASYNC: this process's own writes first
    std::string data;
    if (!readFile(path, &data)) return nullptr;
    std::unique_ptr<CompiledKernel> k = kernelCacheParse(data);
    if (k != nullptr && blob != nullptr) *blob = std::move(data);
    return k;
}
std::unique_ptr<CompiledKernel> kernelMemoFind(const std::string& key) {
    if (!memoOn() || key.empty()) return nullptr;
    std::shared_ptr<const std::string> blob;
    {
        std::lock_guard<std::mutex> g(gMemoLock);
        auto it = gMemo.find(key);
        if (it == gMemo.end()) return nullptr;
        blob = it->second;
    }
    return kernelCacheParse(*blob);
}
// a compile, no cache, counted as compileStageFresh counts one
std::unique_ptr<CompiledKernel> compileAirFresh(const void* bitcode, size_t size, std::string* why, const FunctionConstants& constants, bool nonUniform = false, const YcbcrLowering* ycbcr = nullptr) {
    CompileTurn turn;
    const uint64_t began = nowNs(), cpu0 = threadCpuNs();
    std::unique_ptr<CompiledKernel> k = compileAirOnce(bitcode, size, why, constants, nonUniform, ycbcr);
    tStats.compileNs += nowNs() - began;
    tStats.cpuNs += threadCpuNs() - cpu0;
    tStats.misses++;
    return k;
}
// HM_CACHE_VERIFY for a kernel read from the memo, the cache or a seed (verifyLater's counters and words)
void verifyKernelLater(const std::string& name, const std::string& where, const CompiledKernel& cached, const void* bitcode, size_t size,
                       const FunctionConstants& constants, bool nonUniform = false, const YcbcrLowering* ycbcr = nullptr) {
    const unsigned every = verifyEvery();
    if (every == 0 || gVerifyHits.fetch_add(1) % every != 0) return;
    auto bc = std::make_shared<std::string>(static_cast<const char*>(bitcode), size);
    auto yc = (ycbcr != nullptr && ycbcr->any()) ? std::make_shared<YcbcrLowering>(*ycbcr) : nullptr;
    auto digest = std::make_shared<std::string>(kernelCacheDigest(cached));
    const uint32_t words = uint32_t(cached.words.size());
    const std::string writable = stageCacheWritable(name);
    const std::string shown = name.empty() ? "kernel " + cached.name : name.substr(1);
    runDetached([=] {
        tBackground = true;
        std::string why;
        std::unique_ptr<CompiledKernel> fresh = compileAirFresh(bc->data(), bc->size(), &why, constants, nonUniform, yc.get());
        const unsigned checked = gVerifyChecked.fetch_add(1) + 1;
        if (fresh == nullptr) {
            render::notify("hm-cache: verify " + shown + " (" + where + ", kernel): compiles no more: " + why);
            return;
        }
        if (kernelCacheDigest(*fresh) == *digest) {
            if (checked <= 8 || checked % 50 == 0)
                render::notify("hm-cache: verify ok " + std::to_string(checked - gVerifyStale.load()) + " of " + std::to_string(checked) + " (" + where +
                               ", kernel " + fresh->name + ")");
            return;
        }
        gVerifyStale++;
        render::notify("hm-cache: STALE " + shown + " (" + where + ", kernel): cached " + std::to_string(words) + " words, compiled now " +
                       std::to_string(fresh->words.size()) + "; " + std::to_string(gVerifyStale.load()) + " stale of " + std::to_string(checked) +
                       " checked (bump HAKIOS_METAL_CACHE_FORMAT)");
        if (!writable.empty()) writeFileAtomically(writable, kernelCacheBlob(*fresh));
    }, size_t(8) << 20);
}
}  // namespace

constexpr uint32_t kKernelNonUniformCacheTag = kKernelCacheTag - 1u;

std::unique_ptr<CompiledKernel> compileAirImpl(const void* bitcode, size_t size, std::string* why, const FunctionConstants& constants, bool nonUniform = false, const YcbcrLowering* ycbcr = nullptr) {   // (ws-hm-perf: compileAir below)
    const uint32_t cacheTag = nonUniform ? kKernelNonUniformCacheTag : kKernelCacheTag;
    const std::string name = stageCacheName(bitcode, size, constants, cacheTag, nullptr, 0, ycbcr);
    std::string memoKey = name;
    if (memoKey.empty() && memoOn()) {
        Hash128 h;
        const uint32_t chip[3] = {a6xx::chip().chipId, codegenFlags(), cacheTag};
        h.mix(chip, sizeof(chip));
        h.mix(bitcode, size);
        for (const FunctionConstant& c : constants) {
            h.mix(&c.index, sizeof(c.index));
            h.mix(&c.bits, sizeof(c.bits));
        }
        if (ycbcr != nullptr && ycbcr->any()) {
            static const char kYcTag[] = "yc1";
            h.mix(kYcTag, sizeof(kYcTag));
            h.mix(ycbcr->slots, sizeof(ycbcr->slots));
            h.mix(&ycbcr->unnormSamplers, sizeof(ycbcr->unnormSamplers));
        }
        memoKey = "/" + h.hex() + ".kernel";
    }
    if (std::unique_ptr<CompiledKernel> k = kernelMemoFind(memoKey)) {
        tStats.hits++;
        tStats.memoHits++;
        totalsAdd(6, 1);   // (redfin hm-trace)
        verifyKernelLater(name, "memo", *k, bitcode, size, constants, nonUniform, ycbcr);
        return k;
    }
    const std::string cached = stageCacheWritable(name);
    const int64_t trT0 = hakios::trace::nowNs();   // (redfin hm-trace)
    if (!cached.empty()) {
        std::string blob;
        if (std::unique_ptr<CompiledKernel> k = kernelCacheLoad(cached, &blob)) {
            tStats.hits++;
            const int64_t d = hakios::trace::nowNs() - trT0;
            totalsAdd(2, 1), totalsAdd(3, uint64_t(d));
            if (hakios::trace::on()) hakios::trace::event("kernel-disk", k->name + " " + traceStageName(name), trT0, d, blob.size());
            memoKeep(memoKey, std::move(blob));
            verifyKernelLater(name, "cache", *k, bitcode, size, constants, nonUniform, ycbcr);
            return k;
        }
    }
    if (!name.empty()) {
        const char* seed = getenv("HAKIOS_METAL_CACHE_SEED");
        for (const char* p = seed; p != nullptr && *p != 0;) {
            const char* colon = strchr(p, ':');
            const std::string dir(p, colon != nullptr ? size_t(colon - p) : strlen(p));
            p = colon != nullptr ? colon + 1 : nullptr;
            if (dir.empty()) continue;
            std::string blob;
            if (std::unique_ptr<CompiledKernel> k = kernelCacheLoad(dir + name, &blob)) {
                tStats.hits++;
                tStats.seedHits++;
                const int64_t d = hakios::trace::nowNs() - trT0;   // (redfin hm-trace)
                totalsAdd(4, 1), totalsAdd(5, uint64_t(d));
                if (hakios::trace::on()) hakios::trace::event("kernel-seed", k->name + " " + traceStageName(name), trT0, d, blob.size());
                memoKeep(memoKey, std::move(blob));
                verifyKernelLater(name, "seed " + dir, *k, bitcode, size, constants, nonUniform, ycbcr);
                return k;
            }
        }
    }
    std::unique_ptr<CompiledKernel> k = compileAirFresh(bitcode, size, why, constants, nonUniform, ycbcr);
    {   // (redfin hm-trace)
        const int64_t d = hakios::trace::nowNs() - trT0;
        totalsAdd(0, 1), totalsAdd(1, uint64_t(d));
        if (k != nullptr && !cached.empty()) totalsAdd(11, 1);
        if (hakios::trace::on())
            hakios::trace::event("kernel-compile", (k != nullptr ? k->name : std::string("(refused)")) + " " + traceStageName(name), trT0, d, size);
    }
    if (k != nullptr) {
        std::string blob = kernelCacheBlob(*k);
        const bool saveManifest = (ycbcr == nullptr || !ycbcr->any());
        if (!cached.empty() && writeFileAtomically(cached, blob) && saveManifest) stageManifestSave(name, bitcode, size, constants, cacheTag, nullptr);
        memoKeep(memoKey, std::move(blob));
    }
    return k;
}

bool compileManifestEntry(const void* bitcode, size_t size, std::string* why, const FunctionConstants& constants, uint32_t iboBase,
                          const KnownBuffer* known) {
    if (iboBase == kKernelCacheTag) return compileAir(bitcode, size, why, constants, false) != nullptr;
    if (iboBase == kKernelNonUniformCacheTag) return compileAir(bitcode, size, why, constants, true) != nullptr;
    return compileStage(bitcode, size, why, constants, iboBase, known) != nullptr;
}

// (redfin hm-cache) a manifest (stageManifestSave) read back
bool stageManifestRead(const std::string& path, StageManifest* m) {
    cacheWritesDrain();   // (redfin hm-int5) HM_CACHE_WRITE_ASYNC: this process's own writes first
    std::string data;
    if (!readFile(path, &data)) return false;
    CacheReader r{reinterpret_cast<const uint8_t*>(data.data()), reinterpret_cast<const uint8_t*>(data.data()) + data.size()};
    if (r.u32() != kManifestMagic) return false;
    m->key = r.str();
    m->stageName = r.str();
    m->bitcodeName = r.str();
    m->bitcodeSize = r.u32();
    m->iboBase = r.u32();
    m->constants.resize(r.u32() & 0xffff);
    for (FunctionConstant& c : m->constants) {
        c.index = r.u32();
        r.raw(&c.bits, sizeof(c.bits));
    }
    m->hasKnown = r.u32() != 0;
    if (m->hasKnown) {
        m->known.binding = r.u32();
        const std::string b = r.str();
        m->known.bytes.assign(b.begin(), b.end());
    }
    return r.ok && r.p == r.end;
}

// (redfin hm-cache) the pre-warm: every manifest of the writable cache whose stage is in neither the cache nor a seed
// under this build's key (after HAKIOS_METAL_CACHE_FORMAT or the Mesa changed, or a stage the cache lost) compiled
// again, one at a time, from the bitcode kept beside it; while BUSY(CTX) answers non-zero (frames being drawn) it waits.
// The calling thread should be marked background (setCompileBackground) and run at a low priority.
RewarmCounts stageCacheRewarm(int (*busy)(void*), void* ctx) {
    cacheWritesDrain();   // (redfin hm-int5) HM_CACHE_WRITE_ASYNC
    RewarmCounts n;
    const char* dir = getenv("HAKIOS_METAL_CACHE");
    if (dir == nullptr || dir[0] == 0) return n;
    const std::string d(dir);
    std::vector<std::string> names;
    if (DIR* dd = opendir((d + "/src").c_str())) {
        for (dirent* e; (e = readdir(dd)) != nullptr;) {
            const std::string f = e->d_name;
            if (f.size() > 4 && f.compare(f.size() - 4, 4, ".src") == 0) names.push_back(f);
        }
        closedir(dd);
    }
    const char* seed = getenv("HAKIOS_METAL_CACHE_SEED");
    for (const std::string& f : names) {
        n.manifests++;
        StageManifest m;
        std::string bc;
        if (!stageManifestRead(d + "/src/" + f, &m) || !readFile(d + "/bc/" + m.bitcodeName, &bc) || bc.size() != m.bitcodeSize) {
            n.unreadable++;
            continue;
        }
        const KnownBuffer* kp = m.hasKnown ? &m.known : nullptr;
        const std::string name = stageCacheName(bc.data(), bc.size(), m.constants, m.iboBase, kp);
        bool have = access((d + name).c_str(), R_OK) == 0;
        for (const char* p = seed; !have && p != nullptr && *p != 0;) {
            const char* colon = strchr(p, ':');
            const std::string sd(p, colon != nullptr ? size_t(colon - p) : strlen(p));
            p = colon != nullptr ? colon + 1 : nullptr;
            have = !sd.empty() && access((sd + name).c_str(), R_OK) == 0;
        }
        if (have) {
            n.present++;
            continue;
        }
        for (int i = 0; busy != nullptr && busy(ctx) && i < 600; i++) usleep(100000);   // (at most a minute a stage)
        std::string why;
        if (compileManifestEntry(bc.data(), bc.size(), &why, m.constants, m.iboBase, kp)) n.made++;
        else n.failed++;
    }
    return n;
}

namespace {
// a compile, no cache: the preamble's second try as compileStage has always made it
std::unique_ptr<CompiledStage> compileStageFresh(const void* bitcode, size_t size, std::string* why, const FunctionConstants& constants,
                                                 uint32_t iboBase, const KnownBuffer* known, uint8_t rotation, const YcbcrLowering* ycbcr) {
    CompileTurn turn;
    if (theCompiler() == nullptr) {
        refuse(why, noCompilerText());
        return nullptr;
    }
    const uint64_t began = nowNs(), cpu0 = threadCpuNs();
    struct Count {
        uint64_t began, cpu0;
        ~Count() {
            tStats.compileNs += nowNs() - began;
            tStats.cpuNs += threadCpuNs() - cpu0;
            tStats.misses++;
        }
    } count{began, cpu0};
    std::unique_ptr<CompiledStage> with = compileStageOnce(bitcode, size, why, constants, iboBase, known, rotation, ycbcr);
    std::unique_ptr<CompiledStage> chosen;
    if (with == nullptr || with->stage.k.pvtmemSize == 0 || !theCompiler()->has_preamble) {
        chosen = std::move(with);
    } else {
        theCompiler()->has_preamble = false;
        std::string whyNot;
        std::unique_ptr<CompiledStage> without = compileStageOnce(bitcode, size, &whyNot, constants, iboBase, known, rotation, ycbcr);
        theCompiler()->has_preamble = true;
        chosen = without != nullptr && preferWithoutPreamble(with->stage.k, without->stage.k) ? std::move(without) : std::move(with);
    }
    return chosen;
}
}  // namespace




namespace {
std::unique_ptr<CompiledStage> compileStageOnce(const void* bitcode, size_t size, std::string* why, const FunctionConstants& constants, uint32_t iboBase,
                                                const KnownBuffer* known, uint8_t rotation, const YcbcrLowering* ycbcr) {
    Translation t;
    if (!translate(bitcode, size, t, why, constants, known)) return nullptr;
    // the stage is the module's named metadata (air.vertex / air.fragment / air.kernel: air_to_nir.c module_stage)
    const std::string name = t.info.entry_point ? t.info.entry_point : "the function";
    switch (t.nir->info.stage) {
    case MESA_SHADER_VERTEX:
    case MESA_SHADER_FRAGMENT:
        break;
    case MESA_SHADER_COMPUTE:
    case MESA_SHADER_KERNEL:
        refuse(why, name + " is a kernel: use compileAir");
        return nullptr;
    case MESA_SHADER_NONE:
        refuse(why, name + " is an air.visible function, not a vertex or fragment stage");
        return nullptr;
    default:
        refuse(why, name + " is a " + gl_shader_stage_name(t.nir->info.stage) + " shader: only vertex and fragment stages are compiled here");
        return nullptr;
    }
    // (GPU-26) Per-texture native YCbCr lowering before walkTextures so aux P010 chroma slots are registered
    if (ycbcr != nullptr && !lowerYcbcrTex(t, *ycbcr, why)) return nullptr;
    auto out = std::make_unique<CompiledStage>();
    // read off the NIR before any lowering touches it: the textures the instructions address and the outputs' classes
    uint32_t highestSampler = 0;
    if (!walkTextures(t.nir, out->stage.k, &highestSampler, why)) return nullptr;
    for (uint32_t i = 0; i < kMaxTextureSlots; i++) {
        if (out->stage.k.textures[i].kind != kTexNone) t.declaredTexMask |= 1u << i;
    }
    for (unsigned i = 0; i < t.info.num_resources; i++) {
        const air_resource& r = t.info.resources[i];
        if ((r.kind == AIR_RESOURCE_TEXTURE || r.kind == AIR_RESOURCE_IMAGE) && r.index < kMaxTextureSlots) {
            t.declaredTexMask |= 1u << r.index;
        }
    }
    OutputClasses classes;
    if (!walkOutputClasses(t.nir, classes, why)) return nullptr;
    out->writesMemory = writesMemoryOf(t.nir);
    if (!nullTextures(t, out->stage.k, true, why)) return nullptr;
    if (!inlineSamplersOf(t, &out->inlineSamplers, why)) return nullptr;
    // a fragment stage's device buffers past the vertex stage's in the one IBO table: every SSBO index the front end
    // emitted plus IBO_BASE, and ir3's count of them (num_ssbos, the table's extent) as far again
    if (iboBase != 0 && t.nir->info.stage == MESA_SHADER_FRAGMENT && (t.nir->info.num_ssbos != 0 || t.nir->info.num_images != 0)) {
        if (t.nir->info.num_ssbos != 0) nir_shader_intrinsics_pass(t.nir, shiftSsbo, nir_metadata_control_flow, &iboBase);
        t.nir->info.num_ssbos += iboBase;
        t.iboBase = iboBase;
        out->iboBase = iboBase;
    }
    if (!compileVariant(t, PassOrder::kGraphics, why, false, rotation)) return nullptr;
    KernelHome home{out->stage.k, out->words, out->immediates, out->resources, out->name, out->listing};
    if (!fillKernel(t, home, highestSampler, why)) return nullptr;
    if (out->stage.k.numIbos == 0) out->iboBase = 0;
    out->ir3 = ir3StatsOf(t.v);   // (ws-hm-perf)
    cbReadEnds(t.nir, &out->resources, t.uboMapped ? t.uboMap : nullptr);
    if (!fillStage(t, classes, out->stage, why)) return nullptr;
    // the fetch slots lowerFbRead made: sampled 2D floats the draw fills with the targets, and a stage that reads its
    // targets (the barrier before its draws keys on fbRead, which ir3 no longer sees: it has no txf_ms_fb left)
    for (uint32_t i = 0; i < kMaxTextureSlots; i++) {
        if (t.fbTargets[i] == 0) continue;
        KernelTexture& kt = out->stage.k.textures[i];
        kt = KernelTexture{};
        kt.kind = kTexSampled;
        kt.dim = kTexDim2D;
        kt.element = t.fbElems[i];
        kt.read = 1;
        kt.fbTarget = t.fbTargets[i];
        out->stage.k.numTextureSlots = std::max(out->stage.k.numTextureSlots, i + 1);
        out->stage.fbRead = 1;
    }
    // (DSP-14) 131072-byte 16-bit LUT buffers lowered by lowerLutBuffers to 256x256 FMT6_16_UINT TP textures
    for (uint32_t i = 0; i < kMaxTextureSlots; i++) {
        if (t.lutBuffers[i] == 0) continue;
        KernelTexture& kt = out->stage.k.textures[i];
        kt = KernelTexture{};
        kt.kind = kTexSampled;
        kt.dim = kTexDim2D;
        kt.element = kElemUint;
        kt.read = 1;
        kt.lutBuffer = t.lutBuffers[i];
        out->stage.k.numTextureSlots = std::max(out->stage.k.numTextureSlots, i + 1);
    }
    // The varyings' names, VAR0 first. The front end records the VERTEX side as the mangled string after the
    // air.vertex_output key ("generated(5colorDv4_f)", air_to_nir.c:2571-2573) and the FRAGMENT side as air.arg_name
    // ("color", :2499-2511) -- two different strings for one varying, and air_shader_info has no field for the FS's
    // (GPU-21) Both VS (`air.vertex_output`) and FS (`air.fragment_input`) record the linkage key string at operand
    // key + 1 ("user(locn4)" from SPIRV-Cross/Filament, "generated(5colorDv4_f)" from Apple's Metal compiler), in slot
    // order (VAR0 first). Recording both sides lets linkProgram match FS varyings to VS outputs by linkage name when an
    // FS omits unused varyings declared earlier in the VS signature, instead of mis-pairing them by ordinal position.
    if (out->stage.kind == kStageVertex || out->stage.kind == kStageFragment) {
        for (unsigned i = 0; i < t.info.num_varyings; i++) {
            const air_varying& var = t.info.varyings[i];
            if (var.slot < VARYING_SLOT_VAR0 || var.slot >= VARYING_SLOT_VAR0 + 32) continue;
            size_t n = var.slot - VARYING_SLOT_VAR0;
            if (out->varyingNames.size() <= n) out->varyingNames.resize(n + 1);
            out->varyingNames[n] = var.name ? var.name : "";
        }
    }
    return out;
}
}  // namespace

std::unique_ptr<CompiledProgram> linkProgram(std::shared_ptr<CompiledStage> vs, std::shared_ptr<CompiledStage> fs, PixelFormat color0,
                                             std::string* why) {
    if (vs == nullptr || fs == nullptr) {
        refuse(why, "linkProgram needs a vertex and a fragment stage; one is missing");
        return nullptr;
    }
    const Stage& V = vs->stage;
    Stage F = fs->stage;
    if (V.kind != kStageVertex) {
        refuse(why, vs->name + " is not a vertex stage");
        return nullptr;
    }
    if (F.kind != kStageFragment) {
        refuse(why, fs->name + " is not a fragment stage");
        return nullptr;
    }
    // --- what the first draw does not serve, refused by name before any link (render.hpp names the list) ---
    // (a VS's [[stage_in]] attributes link: what they are in memory is the vertex descriptor's, judged by the draw)
    (void)V;
    for (const CompiledStage* s : {vs.get(), fs.get()}) {
        const Kernel& k = s->stage.k;
        // pushed constant ranges, indexed UBOs, sampled textures, device buffers (SSBOs), and storage images
        // (through the 3D IBO table, DSP-12) all link; the draw validates bindings against kMaxGfxIbos.
        (void)k;
    }
    // [[color(0)]] and up to seven after it, without a gap: the draw's rule (render.cpp), said here at the pipeline's
    // creation; the class of each output past 0 is held to its attachment's format by the draw, which knows the format
    if (F.numColorOutputs > kMaxColorOutputs) {
        refuse(why, stageName(*fs) + " writes " + std::to_string(F.numColorOutputs) + " colour output(s): 8 at most are served (the draw's rule)");
        return nullptr;
    }
    // (a stage writing depth is served: the draw gives its register to the depth test, render.cpp)
    if (F.stencilRefRegid != a6xx::kRegidNone || F.writesStencilref) {
        refuse(why, stageName(*fs) + " writes a stencil reference: no stencil attachment is served");
        return nullptr;
    }
    if (F.sampleMaskRegid != a6xx::kRegidNone || F.writesSmask) {
        refuse(why, stageName(*fs) + " writes a sample mask: no multisampling is served");
        return nullptr;
    }
    if (F.perSamp) {
        refuse(why, stageName(*fs) + " runs per sample: no multisampling is served");
        return nullptr;
    }
    // (a dual-source stage is served: the draw takes its second colour as the blend's second source, render.cpp)
    if (F.readsPrimid) {
        refuse(why, stageName(*fs) + " reads the primitive id: not served");
        return nullptr;
    }
    // --- the colour output's class against the target's format: a float4 into a Unorm/Float format, an integer vector
    // into a Uint one; the hardware converts the FS's raw register as the format says, so a mismatch is garbage, not an
    // error, on the phone
    // Pixel format 0 (Invalid) is a pipeline with no colour attachment 0 -- a depth-only one, or one whose first
    // target is a later index: [[color(0)]], if written, goes nowhere (render.cpp's fsDrawn), so there is no class to match.
    const FormatInfo* format = formatInfo(color0);
    if (format == nullptr && uint32_t(color0) != 0) {
        refuse(why, "pixel format " + std::to_string(uint32_t(color0)) + " is not served");
        return nullptr;
    }
    uint8_t fsClass = kElemFloat;
    for (uint32_t i = 0; i < F.numOutputs; i++) {
        if (F.outputs[i].slot == FRAG_RESULT_DATA0) fsClass = F.outputs[i].pad;
    }
    const uint8_t formatClass = format == nullptr || format->element == kElemFloat ? kElemFloat : kElemUint;
    if (format != nullptr && fsClass != formatClass) {
        refuse(why, stageName(*fs) + " returns " + (fsClass == kElemFloat ? "floats" : "integers") + " into " + format->name + ", which holds " +
                        className(formatClass));
        return nullptr;
    }
    // --- the pipeline's constant budget: ir3_compiler.c:185 max_const_pipeline = 512 vec4 for gen 6 (ir3_trim_constlen
    // in tu_pipeline.cc:2207 trims when the stages' sum exceeds it; here the sum is refused instead of trimmed)
    constexpr uint32_t kMaxConstPipeline = 512;
    if (V.k.constlen + F.k.constlen > kMaxConstPipeline) {
        refuse(why, "the two stages need " + std::to_string(V.k.constlen + F.k.constlen) + " vec4 of constants together (" + std::to_string(V.k.constlen) +
                        " + " + std::to_string(F.k.constlen) + "): the pipeline has " + std::to_string(kMaxConstPipeline) + " (ir3_compiler.c max_const_pipeline)");
        return nullptr;
    }
    // (GPU-21) Remap named FS barycentric inputs (`[[user(...)]]` / `generated(...)`) onto the matching VS output slot
    // before render::link and ir3_link_shaders run (and keep the remapped Stage in out->program.fs so draw-time
    // encodeDraw link checks agree). Preserves F.inputs[i].inloc (the VPC offset FS bary.f reads) while routing the
    // right VS output register into that VPC location when the FS omits earlier VS varyings. Falls back to positional
    // slot matching when either stage carries no varyingNames (synthetic/hand-built stages, or position-only VS).
    if (!vs->varyingNames.empty() && !fs->varyingNames.empty()) {
        for (uint32_t i = 0; i < F.numInputs; i++) {
            StageInput& in = F.inputs[i];
            if (in.sysval || !in.bary || in.compmask == 0 || in.inloc >= F.totalIn) continue;
            if (in.slot < VARYING_SLOT_VAR0 || in.slot >= VARYING_SLOT_VAR0 + 32) continue;
            const size_t fn = in.slot - VARYING_SLOT_VAR0;
            if (fn >= fs->varyingNames.size() || fs->varyingNames[fn].empty()) continue;
            const std::string& want = fs->varyingNames[fn];
            int matched = -1;
            for (size_t vn = 0; vn < vs->varyingNames.size() && vn < 32; vn++) {
                if (vs->varyingNames[vn] == want) {
                    matched = int(vn);
                    break;
                }
            }
            if (matched < 0) {
                refuse(why, "the fragment stage reads varying " + want + " (slot " + std::to_string(in.slot) +
                                "), which the vertex stage does not write");
                return nullptr;
            }
            in.slot = uint8_t(VARYING_SLOT_VAR0 + matched);
        }
    }
    // --- the link, ours, then held to Mesa's own ir3_link_shaders over the same two tables ---
    auto out = std::make_unique<CompiledProgram>();
    if (!render::link(V, F, &out->program.link, why)) return nullptr;
    {
        // ir3_link_shaders (ir3_shader.h:1311-1361) reads inputs[], inputs_count, outputs[], outputs_count and total_in,
        // which the Stage copied from the real variants verbatim (fillStage; compiler_test holds the copies to the
        // fixture writer's). The variants themselves are not kept past compileStage (CompiledStage has no field for
        // them), so two variants are rebuilt from the Stages for the cross-check, as turnip calls it (tu_pipeline.cc:
        // 889: pack_vs_out true) followed by the position appended at max_loc (:931-942). A disagreement is a bug in
        // src/link.cpp's port and is refused by the field that differs.
        auto fill = [](const Stage& s, ir3_shader_variant& v) {
            v.type = s.kind == kStageVertex ? MESA_SHADER_VERTEX : MESA_SHADER_FRAGMENT;
            v.inputs_count = s.numInputs;
            for (uint32_t i = 0; i < s.numInputs; i++) {
                v.inputs[i].slot = s.inputs[i].slot;
                v.inputs[i].regid = s.inputs[i].regid;
                v.inputs[i].compmask = s.inputs[i].compmask;
                v.inputs[i].inloc = s.inputs[i].inloc;
                v.inputs[i].sysval = s.inputs[i].sysval;
                v.inputs[i].bary = s.inputs[i].bary;
                v.inputs[i].flat = s.inputs[i].flat;
                v.inputs[i].half = s.inputs[i].half;
            }
            v.outputs_count = s.numOutputs;
            for (uint32_t i = 0; i < s.numOutputs; i++) {
                v.outputs[i].slot = s.outputs[i].slot;
                v.outputs[i].regid = s.outputs[i].regid;
                v.outputs[i].half = s.outputs[i].half;
            }
            v.total_in = s.totalIn;
        };
        static_assert(sizeof(ir3_shader_variant) < 65536, "two variants fit on the stack");
        ir3_shader_variant mv{}, mf{};
        fill(V, mv);
        fill(F, mf);
        ir3_shader_linkage ml{};
        ir3_link_shaders(&ml, &mv, &mf, true);
        // the varmask as fd6 takes it, before the position (fd6_program.cc:654-658; src/link.cpp says why)
        uint32_t varmask[4] = {ml.varmask[0], ml.varmask[1], ml.varmask[2], ml.varmask[3]};
        uint32_t positionLoc = ml.max_loc;
        ir3_link_add(&ml, VARYING_SLOT_POS, uint8_t(V.positionRegid), 0xf, uint8_t(ml.max_loc));
        // and the point size after it, which turnip adds itself (tu6_emit_vpc, tu_pipeline.cc:944-947), not ir3_link_shaders
        if (V.pointSizeRegid != a6xx::kRegidNone) {
            ir3_link_add(&ml, VARYING_SLOT_PSIZ, uint8_t(V.pointSizeRegid), 0x1, uint8_t(ml.max_loc));
        }
        const Linkage& l = out->program.link;
        std::string differs;
        if (ml.cnt != l.cnt) differs = "cnt " + std::to_string(l.cnt) + " vs Mesa's " + std::to_string(ml.cnt);
        else if (ml.max_loc != l.maxLoc) differs = "maxLoc " + std::to_string(l.maxLoc) + " vs Mesa's " + std::to_string(ml.max_loc);
        else if (positionLoc != l.positionLoc) differs = "positionLoc " + std::to_string(l.positionLoc) + " vs Mesa's " + std::to_string(positionLoc);
        for (uint32_t i = 0; differs.empty() && i < 4; i++) {
            if (varmask[i] != l.varmask[i]) differs = "varmask[" + std::to_string(i) + "]";
        }
        for (uint32_t i = 0; differs.empty() && i < l.cnt; i++) {
            if (ml.var[i].slot != l.var[i].slot || ml.var[i].regid != l.var[i].regid || ml.var[i].compmask != l.var[i].compmask ||
                ml.var[i].loc != l.var[i].loc) {
                differs = "var[" + std::to_string(i) + "]";
            }
        }
        if (!differs.empty()) {
            refuse(why, "render::link disagrees with ir3_link_shaders on " + differs + " for " + vs->name + "+" + fs->name);
            return nullptr;
        }
    }
    out->vs = vs;
    out->fs = fs;
    out->name = vs->name + "+" + fs->name;
    out->program.vs = V;
    out->program.fs = F;
    out->program.fsIboBase = fs->iboBase;
    out->program.ssboWrites = uint8_t((vs->writesMemory ? 1 : 0) | (fs->writesMemory ? 2 : 0));
    for (int st = 0; st < 2; st++) {
        for (const Resource& r : (st == 0 ? vs : fs)->resources) {
            if (r.kind == Resource::kConstantBuffer && r.index < kMaxUboBuffers) out->program.cbReadEnd[st][r.index] = r.readEnd;
        }
    }
    out->program.name = out->name.c_str();
    return out;
}

bool argumentBufferLayout(const void* bitcode, size_t size, uint32_t set, std::vector<std::pair<uint32_t, uint32_t>>* members, std::string* why) {
    // under the compilers' lock as well: the front end and theCompiler() are the same ones compileAir uses, and Resident
    // Evil 4 asks for encoders on one thread while it compiles on others -- unlocked, the same function's layout came
    // back with 23 members, then 12, its set numbers garbage, and the encoders built from it wrote nothing
    std::lock_guard<std::mutex> g(gCompilerLock);
    // the interface alone: a body the front end cannot translate yet does not keep a set's layout from being known
    Translation t;
    t.mem = ralloc_context(nullptr);
    air_to_nir_options options{};
    options.interface_only = true;
    const char* error = nullptr;
    t.nir = air_to_nir(t.mem, bitcode, size, nullptr, &options, compilerOptions(), &t.info, &error);
    if (t.nir == nullptr) return refuse(why, std::string("the front end refused its interface: ") + (error ? error : "no reason given"));
    members->clear();
    for (unsigned i = 0; i < t.info.num_resources; i++) {
        const air_resource& r = t.info.resources[i];
        if (r.argbuf_set == set) members->emplace_back(r.argbuf_id, r.argbuf_offset);
    }
    if (members->empty()) {
        // which sets it has, to tell an index asked wrong from a set the metadata does not describe
        std::string sets;
        for (unsigned i = 0; i < t.info.num_resources; i++) {
            const unsigned at = t.info.resources[i].argbuf_set;
            if (at != ~0u && sets.find("[" + std::to_string(at) + "]") == std::string::npos) sets += "[" + std::to_string(at) + "]";
        }
        return refuse(why, std::string(t.name()) + " has no argument buffer at buffer index " + std::to_string(set) + " (its sets: " +
                               (sets.empty() ? "none" : sets) + "; " + std::to_string(t.info.num_resources) + " resources read)");
    }
    std::sort(members->begin(), members->end());
    return true;
}

// (ws-hm-perf) HM_PERF=4: HM_SHADER for every stage and kernel handed out, compiled now (ir3's numbers, bit 63 set) or
// read back from the memo, the cache or a seed (the Kernel's: instructions = words / 2, no ALU count, waves or spills)
namespace {
void perfShader(const std::string& name, const Kernel& k, const Ir3Stats& s, uint64_t stage, int64_t ns) {
    const uint32_t h = perf::labelHash(name);
    const uint64_t instrs = s.valid ? s.instrs : uint64_t(k.numWords) / 2;
    const uint64_t full = uint64_t(uint32_t(k.maxReg + 1) & 0xffff), half = uint64_t(uint32_t(k.maxHalfReg + 1) & 0xffff);
    perf::emit(perf::kShader, h, (instrs & 0xffffffffull) | uint64_t(s.alu) << 32,
               full | half << 16 | uint64_t(s.maxWaves & 0xffff) << 32 | (stage & 0x7fff) << 48 | uint64_t(s.valid ? 1 : 0) << 63,
               uint64_t(s.spills & 0xffff) | uint64_t(s.fills & 0xffff) << 16 | uint64_t(ns > 0 ? ns / 1000 : 0) << 32);
}
}  // namespace

// (GPU-31) HM_FS_WAVE64=NAME,NAME,... (substrings of a fragment function's name; "all" every one; "" or "0" none;
// unset: "downsample_8"): those fragment stages are drawn in waves of 64 where ir3 let them double to 128. ir3's code
// does not depend on the wave size (a stage that uses subgroup operations is never doubled, compileOnce), so the choice
// is made on the stage handed out, after the cache and the memo: the disk cache, its key and the stage's record stay
// ir3's. A stage with private memory keeps ir3's size (its per-wave layout was sized for it).
// Why: CoreAnimation's downsample_8 blur step (an 8:1 reduction, 4x4 bilinear taps over an 8x8 source block per
// fragment) is bound by the TP L1: each sample instruction of a 128-fibre wave touches twice the cache lines of a
// 64-fibre one, and they do not stay between taps (GPU-28: TP L1 miss ~99 %, ALU ~2 %). Measured on Control Center
// (GPU-31, HM_TRACE=2 per program): downsample_8 144x308 2970 -> 2233 us per pass; downsample_4, narrow_blur_N and
// single_pass_blur_3 gain nothing or lose (single_pass_blur_3 1312 -> 1513 us), so they stay in ir3's waves.
const std::vector<std::string>& fsWave64List() {
    static const std::vector<std::string> v = [] {
        std::vector<std::string> out;
        const char* e = getenv("HM_FS_WAVE64");
        std::string s = e != nullptr ? std::string(e) : std::string("downsample_8"), cur;
        if (s == "0") return out;
        for (char c : s + ",") {
            if (c == ',' || c == ' ') {
                if (!cur.empty()) out.push_back(cur);
                cur.clear();
            } else {
                cur += c;
            }
        }
        return out;
    }();
    return v;
}
bool fsWave64(const std::string& name) {
    for (const std::string& w : fsWave64List()) {
        if (w == "all" || name.find(w) != std::string::npos) return true;
    }
    return false;
}
// (GPU-35) HM_FS_WAVE64_NOTEX (default 0; enabled on A620 via /var/local/hmetal/env): ultra-short non-textured colour-only fragment stages (<=64 words, no
// textures/IBOs/fbRead) hit an Adreno 620 HLSQ->SP_FS wave-retirement serialization bubble in THREAD128 (GPU-14 W5/W8:
// ~2.15 ms per 1125x2436 fill at 1.04-1.57 waves). Running them in THREAD64 cures the bubble (2.15 -> 0.80 ms, 2.7x
// faster; open2 p90 13.0 -> 9.4 ms) with zero effect on textured shaders.
bool fsWave64NoTexOn() {
#ifdef __APPLE__
    static const bool on = [] { const char* e = getenv("HM_FS_WAVE64_NOTEX"); return e == nullptr || e[0] == 0 || atoi(e) != 0; }();
    return on;
#else
    const char* e = getenv("HM_FS_WAVE64_NOTEX");
    return e != nullptr && e[0] != 0 && atoi(e) != 0;
#endif
}
std::atomic<uint64_t> gFsWave64{0};
// (GPU-37) HM_FS_MIN_REGS=substr:N,substr2:N2 (default "downsample_8:24,downsample_4:24" on __APPLE__, "0" off):
// raise SP_FS_CTRL_REG0.FULLREGFOOTPRINT (maxReg = max(maxReg, N-1)) on TP-L1-thrashing blur downsamples to
// throttle concurrent waves competing for Adreno 620's 16 KB TP L1 (100% bit-exact, zero shader change;
// Control Center 6-point sweep: mean GPU time 5.07 -> 4.86 ms, perf run 5.26 -> 4.89 ms, mosaic 16/16 + 8/8 exact).
uint32_t fsMinRegsFor(const std::string& name) {
    static const std::vector<std::pair<std::string, uint32_t>> rules = [] {
        std::vector<std::pair<std::string, uint32_t>> out;
        const char* e = getenv("HM_FS_MIN_REGS");
#ifdef __APPLE__
        std::string s = (e != nullptr) ? std::string(e) : std::string("downsample_8:24,downsample_4:24");
#else
        std::string s = (e != nullptr) ? std::string(e) : std::string();
#endif
        if (s.empty() || s == "0") return out;
        std::string cur;
        for (char c : s + ",") {
            if (c == ',' || c == ' ') {
                size_t col = cur.find(':');
                if (col != std::string::npos && col > 0) {
                    unsigned n = unsigned(strtoul(cur.c_str() + col + 1, nullptr, 0));
                    if (n >= 1 && n <= 48) out.emplace_back(cur.substr(0, col), uint32_t(n));
                }
                cur.clear();
            } else {
                cur += c;
            }
        }
        return out;
    }();
    uint32_t want = 0;
    for (const auto& r : rules) {
        if (r.first == "all" || name.find(r.first) != std::string::npos) {
            if (r.second > want) want = r.second;
        }
    }
    return want;
}
void fsWave64Apply(CompiledStage* s) {
    if (s == nullptr || s->stage.kind != kStageFragment || s->stage.k.pvtmemSize != 0) return;
    if (s->stage.k.doubleThreadsize) {
        const bool noTexShort = fsWave64NoTexOn() && s->stage.k.numTextureSlots == 0 && s->stage.k.numIbos == 0 &&
                                !s->stage.fbRead && s->stage.k.numWords <= 64;
        if (noTexShort || fsWave64(s->name)) {
            s->stage.k.doubleThreadsize = false;
            gFsWave64.fetch_add(1, std::memory_order_relaxed);
        }
    }
    const uint32_t minRegs = fsMinRegsFor(s->name);
    if (minRegs != 0 && uint32_t(s->stage.k.maxReg + 1) < minRegs) {
        s->stage.k.maxReg = int32_t(minRegs - 1);
    }
}

std::unique_ptr<CompiledStage> compileStage(const void* bitcode, size_t size, std::string* why, const FunctionConstants& constants, uint32_t iboBase,
                                           const KnownBuffer* known, uint8_t rotation, const YcbcrLowering* ycbcr, bool cacheOnly) {
    if (!perf::on(perf::kShaders)) {
        std::unique_ptr<CompiledStage> s = compileStageImpl(bitcode, size, why, constants, iboBase, known, rotation, ycbcr, cacheOnly);
        fsWave64Apply(s.get());
        return s;
    }
    const int64_t t0 = hakios::trace::nowNs();
    std::unique_ptr<CompiledStage> s = compileStageImpl(bitcode, size, why, constants, iboBase, known, rotation, ycbcr, cacheOnly);
    fsWave64Apply(s.get());
    if (s != nullptr) perfShader(s->name, s->stage.k, s->ir3, s->stage.kind == kStageFragment ? 1 : 0, hakios::trace::nowNs() - t0);
    return s;
}

std::unique_ptr<CompiledKernel> compileAir(const void* bitcode, size_t size, std::string* why, const FunctionConstants& constants, bool nonUniform, const YcbcrLowering* ycbcr) {
    if (!perf::on(perf::kShaders)) return compileAirImpl(bitcode, size, why, constants, nonUniform, ycbcr);
    const int64_t t0 = hakios::trace::nowNs();
    std::unique_ptr<CompiledKernel> k = compileAirImpl(bitcode, size, why, constants, nonUniform, ycbcr);
    if (k != nullptr) perfShader(k->name, k->kernel, k->ir3, 2, hakios::trace::nowNs() - t0);
    return k;
}

#endif

bool bindArgumentBuffers(const std::vector<Resource>& resources, Bindings* b, std::vector<std::shared_ptr<const void>>* kept, std::string* why) {
    // the sets as the caller bound them: a member's allocated index may be a set's own Metal index (the front end
    // allocates above the direct arguments, and a set is not one), so a member bound there must not change where the
    // next member's set is read from
    // (ws-hm-int13) none: nothing to do (the copy of the table below was made for every draw, members or not)
    bool any = false;
    for (const Resource& r : resources) any = any || r.argbufSet != ~0u;
    if (!any) return true;
    const std::vector<Binding> sets = b->buffers;
    for (const Resource& r : resources) {
        if (r.argbufSet == ~0u) continue;
        // a member names nothing until its word does: the slot is emptied first, so that a set bound at the same index
        // is not what a member left unset reads
        switch (r.kind) {
        case Resource::kConstantBuffer:
        case Resource::kDeviceBuffer:
            if (r.index < b->buffers.size()) b->buffers[r.index] = Binding{};
            break;
        case Resource::kTexture:
        case Resource::kImage:
            if (r.index < b->textures.size()) b->textures[r.index] = nullptr;
            break;
        case Resource::kSampler:
            if (r.index < b->samplers.size()) b->samplers[r.index] = nullptr;
            break;
        default:
            break;
        }
        if (r.argbufSet >= sets.size() || sets[r.argbufSet].buffer == nullptr) {
            *why = "argument buffer " + std::to_string(r.argbufSet) + " (" + r.typeName + "'s set) is not bound";
            return false;
        }
        const Binding& set = sets[r.argbufSet];
        // (upstream 5d912e882) subtract form so set.offset + argbufOffset + 8 cannot wrap past buffer->length()
        const uint64_t bound = set.offset <= set.buffer->length() ? set.buffer->length() - set.offset : 0;
        if (set.buffer->contents() == nullptr || set.offset > set.buffer->length() || r.argbufOffset > bound || 8 > bound - r.argbufOffset) {
            *why = "argument buffer " + std::to_string(r.argbufSet) + ": its member at byte " + std::to_string(r.argbufOffset) + " lies past the " +
                   std::to_string(bound) + " bytes bound";
            return false;
        }
        uint64_t word = 0;
        // (ws-hm-int12) HM_NOUC: through cpuRead (the shadow, or one 8-byte copy; counted)
        if (const uint8_t* w = render::cpuRead(set.buffer, set.offset + r.argbufOffset, 8, &word); w != reinterpret_cast<const uint8_t*>(&word)) {
            memcpy(&word, w != nullptr ? w : static_cast<const uint8_t*>(set.buffer->contents()) + set.offset + r.argbufOffset, 8);
        }
        if (word == 0) continue;
        switch (r.kind) {
        case Resource::kConstantBuffer:
        case Resource::kDeviceBuffer: {
            uint64_t offset = 0;
            std::shared_ptr<Buffer> buffer = bufferAt(word, &offset);
            if (buffer == nullptr) continue;
            if (b->buffers.size() <= r.index) b->buffers.resize(r.index + 1);
            b->buffers[r.index] = Binding{buffer.get(), offset};
            kept->push_back(buffer);
            break;
        }
        case Resource::kTexture:
        case Resource::kImage: {
            std::shared_ptr<Texture> t = Texture::byResourceId(word);
            if (t == nullptr) continue;
            if (b->textures.size() <= r.index) b->textures.resize(r.index + 1, nullptr);
            b->textures[r.index] = t.get();
            kept->push_back(t);
            break;
        }
        case Resource::kSampler: {
            const Sampler* s = samplerById(word);
            if (s == nullptr) continue;
            if (b->samplers.size() <= r.index) b->samplers.resize(r.index + 1, nullptr);
            b->samplers[r.index] = s;
            break;
        }
        default:
            break;
        }
    }
    return true;
}

bool preferWithoutPreamble(const Kernel& with, const Kernel& without) {
    return without.pvtmemSize < with.pvtmemSize || (without.pvtmemSize == with.pvtmemSize && without.maxReg < with.maxReg);
}

}  // namespace hakios::metal
