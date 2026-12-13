#include "hakios-metal/texture.hpp"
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
// (ws-hm-int6) compressed textures made by Texture::make, and of them render targets whose flag buffer was zeroed
// (hakios_metal_ubwc_counts [1], [2])
std::atomic<uint64_t> gUbwcMade[2];
void ubwcMadeCounts(uint64_t out[2]) {
    out[0] = gUbwcMade[0].load(std::memory_order_relaxed);
    out[1] = gUbwcMade[1].load(std::memory_order_relaxed);
}

// (ws-hm-ubwc2) HM_UBWC_MIN / HM_UBWC_ALIGN / HM_UBWC_FETCH / HM_UBWC_ZERO / HM_UBWC_LOG (texture.hpp)
namespace {
std::atomic<uint64_t> gDecodeUseSeq{1};

uint64_t decodedCopyCacheBudgetBytes() {
    static const uint64_t b = [] {
        const char* e = getenv("HM_DECODE_CACHE_MB");
        if (e != nullptr && e[0] != 0) {
            const long v = strtol(e, nullptr, 0);
            return v <= 0 ? 0ull : uint64_t(v) << 20;
        }
        return 96ull << 20;   // (GPU-16) 96 MB soft cap across XR + YCbCr decoded copies (e.g. 2x 4K or ~5x Safari XR)
    }();
    return b;
}

UbwcRules rulesFromEnvironment() {
    UbwcRules r;
    if (const char* e = getenv("HM_UBWC_MIN"); e != nullptr && e[0] != 0) {
        unsigned w = 0, h = 0;
        if (std::sscanf(e, "%ux%u", &w, &h) == 2) {
            r.minWidth = w, r.minHeight = h;
        } else if (std::sscanf(e, "%u", &w) == 1) {
            r.minWidth = r.minHeight = w;
        }
    }
    if (const char* e = getenv("HM_UBWC_ALIGN"); e != nullptr && e[0] != 0) r.aligned = atoi(e) != 0;
    if (const char* e = getenv("HM_UBWC_FETCH"); e != nullptr && e[0] != 0) r.fetch = atoi(e);
    if (const char* e = getenv("HM_UBWC_ZERO"); e != nullptr && e[0] != 0) r.zeroKiB = uint32_t(strtoul(e, nullptr, 0));
    if (const char* e = getenv("HM_UBWC_LOG"); e != nullptr && e[0] != 0) r.log = atoi(e) != 0;
    return r;
}
std::mutex gUbwcRulesLock;
UbwcRules gUbwcRules;
std::atomic<bool> gUbwcRulesRead{false};
std::mutex gUbwcLogLock;
std::set<std::string> gUbwcLogSeen;
}  // namespace

const UbwcRules& ubwcRules() {
    if (!gUbwcRulesRead.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> g(gUbwcRulesLock);
        if (!gUbwcRulesRead.load(std::memory_order_relaxed)) {
            gUbwcRules = rulesFromEnvironment();
            gUbwcRulesRead.store(true, std::memory_order_release);
            if (gUbwcRules.log) {
                char line[256];
                std::snprintf(line, sizeof line, "ubwc: rules: HM_UBWC_MIN=%ux%u HM_UBWC_ALIGN=%d HM_UBWC_FETCH=%d HM_UBWC_ZERO=%u KiB (Mesa's floor: 16 wide)",
                              gUbwcRules.minWidth, gUbwcRules.minHeight, int(gUbwcRules.aligned), gUbwcRules.fetch, gUbwcRules.zeroKiB);
                render::notify(line);
            }
        }
    }
    return gUbwcRules;
}

void setUbwcRules(const UbwcRules& r) {
    std::lock_guard<std::mutex> g(gUbwcRulesLock);
    gUbwcRules = r;
    gUbwcRulesRead.store(true, std::memory_order_release);
}

void resetUbwcRules() {
    std::lock_guard<std::mutex> g(gUbwcRulesLock);
    gUbwcRules = rulesFromEnvironment();
    gUbwcRulesRead.store(true, std::memory_order_release);
}

void ubwcLog(const std::string& line) {
    if (!ubwcRules().log) return;
    {
        std::lock_guard<std::mutex> g(gUbwcLogLock);
        if (gUbwcLogSeen.size() >= 400 || !gUbwcLogSeen.insert(line).second) return;
    }
    render::notify("ubwc: " + line);
}

bool ubwcRenderTargetEligible(uint32_t width, uint32_t height, uint32_t usage, std::string* why) {
    const UbwcRules& r = ubwcRules();
    char text[200];
    text[0] = 0;
    if (width < FDL_MIN_UBWC_WIDTH_HM) {
        std::snprintf(text, sizeof text, "%ux%u stays linear: under %u wide (Mesa's FDL_MIN_UBWC_WIDTH)", width, height, FDL_MIN_UBWC_WIDTH_HM);
    } else if (width < r.minWidth || height < r.minHeight) {
        std::snprintf(text, sizeof text, "%ux%u stays linear: under HM_UBWC_MIN=%ux%u", width, height, r.minWidth, r.minHeight);
    } else if (r.aligned && (width % 16 != 0 || height % 4 != 0)) {
        std::snprintf(text, sizeof text, "%ux%u stays linear: not whole 16x4 UBWC blocks (HM_UBWC_ALIGN=1)", width, height);
    } else if ((usage & kTextureUsageWrite) != 0) {
        std::snprintf(text, sizeof text, "%ux%u stays linear: shader-written", width, height);
    }
    if (text[0] != 0) {
        if (why != nullptr) *why = text;
        ubwcLog(text);
        return false;
    }
    return true;
}

namespace {

using namespace a6xx;

std::string n(uint64_t v) { return std::to_string(v); }

bool refuse(std::string* why, const std::string& text) {
    *why = text;
    return false;
}

// The formats served, each with what fd6_format_table.c says of it: the .tex column (which is also the .rb one
// for every format here, so one FMT serves the sampled and the storage descriptor), the swap (fd6_pipe2swap: WXYZ for
// the BGRA pair at :174, :176; WZYX for the rest), and whether it has alpha (fdl6_format_swiz reads W as ONE without
// one, fd6_view.c:117-120). The sRGB pair is the UNORM format plus TEX_CONST_0_SRGB (:165, :176). The element class
// is Metal's rule for texture2d<T>: unorm, float and sRGB formats are read as float (or half), *Uint as uint.
constexpr FormatInfo kFormats[] = {
    // A8: a format of its own to the TP and the RB, which put the one channel in alpha themselves, so the identity
    // swizzle reads (0, 0, 0, a) as Metal's A8Unorm does (fd6_format_table.c:53 _TC(A8_UNORM, A8_UNORM, WZYX))
    {PixelFormat::kA8Unorm, FMT6_A8_UNORM, 1, WZYX, true, false, kElemFloat, "A8Unorm"},
    {PixelFormat::kR8Unorm, FMT6_8_UNORM, 1, WZYX, false, false, kElemFloat, "R8Unorm"},
    {PixelFormat::kR8Snorm, FMT6_8_SNORM, 1, WZYX, false, false, kElemFloat, "R8Snorm"},
    {PixelFormat::kR8Uint, FMT6_8_UINT, 1, WZYX, false, false, kElemUint, "R8Uint"},
    {PixelFormat::kR8Sint, FMT6_8_SINT, 1, WZYX, false, false, kElemInt, "R8Sint"},
    {PixelFormat::kR16Snorm, FMT6_16_SNORM, 2, WZYX, false, false, kElemFloat, "R16Snorm"},
    {PixelFormat::kRG8Snorm, FMT6_8_8_SNORM, 2, WZYX, false, false, kElemFloat, "RG8Snorm"},
    {PixelFormat::kRG8Uint, FMT6_8_8_UINT, 2, WZYX, false, false, kElemUint, "RG8Uint"},
    {PixelFormat::kRG8Sint, FMT6_8_8_SINT, 2, WZYX, false, false, kElemInt, "RG8Sint"},
    {PixelFormat::kR32Sint, FMT6_32_SINT, 4, WZYX, false, false, kElemInt, "R32Sint"},
    {PixelFormat::kRG16Unorm, FMT6_16_16_UNORM, 4, WZYX, false, false, kElemFloat, "RG16Unorm"},
    {PixelFormat::kRG16Snorm, FMT6_16_16_SNORM, 4, WZYX, false, false, kElemFloat, "RG16Snorm"},
    {PixelFormat::kRG16Uint, FMT6_16_16_UINT, 4, WZYX, false, false, kElemUint, "RG16Uint"},
    {PixelFormat::kRG16Sint, FMT6_16_16_SINT, 4, WZYX, false, false, kElemInt, "RG16Sint"},
    {PixelFormat::kRGBA8Snorm, FMT6_8_8_8_8_SNORM, 4, WZYX, true, false, kElemFloat, "RGBA8Snorm"},
    {PixelFormat::kRGBA8Uint, FMT6_8_8_8_8_UINT, 4, WZYX, true, false, kElemUint, "RGBA8Uint"},
    {PixelFormat::kRGBA8Sint, FMT6_8_8_8_8_SINT, 4, WZYX, true, false, kElemInt, "RGBA8Sint"},
    {PixelFormat::kRG32Uint, FMT6_32_32_UINT, 8, WZYX, false, false, kElemUint, "RG32Uint"},
    {PixelFormat::kRG32Sint, FMT6_32_32_SINT, 8, WZYX, false, false, kElemInt, "RG32Sint"},
    {PixelFormat::kRGBA16Unorm, FMT6_16_16_16_16_UNORM, 8, WZYX, true, false, kElemFloat, "RGBA16Unorm"},
    {PixelFormat::kRGBA16Snorm, FMT6_16_16_16_16_SNORM, 8, WZYX, true, false, kElemFloat, "RGBA16Snorm"},
    {PixelFormat::kRGBA16Uint, FMT6_16_16_16_16_UINT, 8, WZYX, true, false, kElemUint, "RGBA16Uint"},
    {PixelFormat::kRGBA16Sint, FMT6_16_16_16_16_SINT, 8, WZYX, true, false, kElemInt, "RGBA16Sint"},
    {PixelFormat::kRGBA32Sint, FMT6_32_32_32_32_SINT, 16, WZYX, true, false, kElemInt, "RGBA32Sint"},
    // the two packed 16-bit formats: Metal names their channels from the low bits up, as Gallium does, so they are
    // Gallium's B5G6R5_UNORM and B5G5R5A1_UNORM, both WXYZ to the TP and the RB (fd6_format_table.c:108, 111)
    {PixelFormat::kB5G6R5Unorm, FMT6_5_6_5_UNORM, 2, WXYZ, false, false, kElemFloat, "B5G6R5Unorm"},
    {PixelFormat::kBGR5A1Unorm, FMT6_5_5_5_1_UNORM, 2, WXYZ, true, false, kElemFloat, "BGR5A1Unorm"},
    {PixelFormat::kR16Float, FMT6_16_FLOAT, 2, WZYX, false, false, kElemFloat, "R16Float"},
    {PixelFormat::kR16Unorm, FMT6_16_UNORM, 2, WZYX, false, false, kElemFloat, "R16Unorm"},
    {PixelFormat::kR16Uint, FMT6_16_UINT, 2, WZYX, false, false, kElemUint, "R16Uint"},
    {PixelFormat::kR16Sint, FMT6_16_SINT, 2, WZYX, false, false, kElemInt, "R16Sint"},
    {PixelFormat::kRG8Unorm, FMT6_8_8_UNORM, 2, WZYX, false, false, kElemFloat, "RG8Unorm"},
    {PixelFormat::kRG16Float, FMT6_16_16_FLOAT, 4, WZYX, false, false, kElemFloat, "RG16Float"},
    {PixelFormat::kRG32Float, FMT6_32_32_FLOAT, 8, WZYX, false, false, kElemFloat, "RG32Float"},
    {PixelFormat::kR32Uint, FMT6_32_UINT, 4, WZYX, false, false, kElemUint, "R32Uint"},
    {PixelFormat::kR32Float, FMT6_32_FLOAT, 4, WZYX, false, false, kElemFloat, "R32Float"},
    {PixelFormat::kRGBA8Unorm, FMT6_8_8_8_8_UNORM, 4, WZYX, true, false, kElemFloat, "RGBA8Unorm"},
    {PixelFormat::kRGBA8UnormSrgb, FMT6_8_8_8_8_UNORM, 4, WZYX, true, true, kElemFloat, "RGBA8Unorm_sRGB"},
    {PixelFormat::kBGRA8Unorm, FMT6_8_8_8_8_UNORM, 4, WXYZ, true, false, kElemFloat, "BGRA8Unorm"},
    {PixelFormat::kBGRA8UnormSrgb, FMT6_8_8_8_8_UNORM, 4, WXYZ, true, true, kElemFloat, "BGRA8Unorm_sRGB"},
    {PixelFormat::kRGBA16Float, FMT6_16_16_16_16_FLOAT, 8, WZYX, true, false, kElemFloat, "RGBA16Float"},
    {PixelFormat::kRG11B10Float, FMT6_11_11_10_FLOAT, 4, WZYX, false, false, kElemFloat, "RG11B10Float"},
    {PixelFormat::kRGB10A2Unorm, FMT6_10_10_10_2_UNORM, 4, WZYX, true, false, kElemFloat, "RGB10A2Unorm", false, false, false, 1, 1, FMT6_10_10_10_2_UNORM_DEST},
    {PixelFormat::kBGR10A2Unorm, FMT6_10_10_10_2_UNORM, 4, WXYZ, true, false, kElemFloat, "BGR10A2Unorm", false, false, false, 1, 1, FMT6_10_10_10_2_UNORM_DEST},
    // (redfin hmv2) the extended-range formats as the TP can read their bytes, the codes as unorm (HM_XR=2; HM_XR=1 samples
    // a decoded RGBA16Float copy instead): BGR10_XR as B10G10R10A2's layout with no alpha, BGRA10_XR as BGRA16's
    {PixelFormat::kRGB10A8_2P_XR10, FMT6_10_10_10_2_UNORM, 4, WXYZ, true, false, kElemFloat, "RGB10A8_2P_XR10", false, false, false, 1, 1, FMT6_NONE, 0, 5},
    {PixelFormat::kRGB10A8_2P_XR10_sRGB, FMT6_10_10_10_2_UNORM, 4, WXYZ, true, false, kElemFloat, "RGB10A8_2P_XR10_sRGB", false, false, false, 1, 1, FMT6_NONE, 0, 6},
    {PixelFormat::kBGR10_XR, FMT6_10_10_10_2_UNORM, 4, WXYZ, false, false, kElemFloat, "BGR10_XR", false, false, false, 1, 1, FMT6_NONE, 0, 1},
    {PixelFormat::kBGR10_XR_sRGB, FMT6_10_10_10_2_UNORM, 4, WXYZ, false, false, kElemFloat, "BGR10_XR_sRGB", false, false, false, 1, 1, FMT6_NONE, 0, 2},
    {PixelFormat::kBGRA10_XR, FMT6_16_16_16_16_UNORM, 8, WXYZ, true, false, kElemFloat, "BGRA10_XR", false, false, false, 1, 1, FMT6_NONE, 0, 3},
    {PixelFormat::kBGRA10_XR_sRGB, FMT6_16_16_16_16_UNORM, 8, WXYZ, true, false, kElemFloat, "BGRA10_XR_sRGB", false, false, false, 1, 1, FMT6_NONE, 0, 4},
    {PixelFormat::kRGBA32Uint, FMT6_32_32_32_32_UINT, 16, WZYX, true, false, kElemUint, "RGBA32Uint"},
    {PixelFormat::kRGBA32Float, FMT6_32_32_32_32_FLOAT, 16, WZYX, true, false, kElemFloat, "RGBA32Float"},
    // Z32_FLOAT is FMT6_32_FLOAT to the TP and the 2D engine (fd6_format_table.c:330 VT(Z32_FLOAT, 32_FLOAT, WZYX)) and
    // DEPTH6_32 to the RB (fd6_pipe2depth)
    {PixelFormat::kDepth32Float, FMT6_32_FLOAT, 4, WZYX, false, false, kElemFloat, "Depth32Float", true},
    // (redfin hm-int4) Z16_UNORM: FMT6_16_UNORM to the TP and the 2D engine, DEPTH6_16 to the RB (fd6_format_table.c Z16_UNORM,
    // fd6_pipe2depth); tiled as Depth32Float is (PridePosterExtension's textures, refused in hm-int3)
    {PixelFormat::kDepth16Unorm, FMT6_16_UNORM, 2, WZYX, false, false, kElemFloat, "Depth16Unorm", true},
    // the S8 plane read as its own image (fdl6_view_init over a stencil layout): FMT6_8_UINT, tiled as the plane is laid
    // out (TILE6_3, its rows to 32, its pitch to 128) -- "depth" here for the tiling, which a stencil view shares
    {PixelFormat::kX32Stencil8, FMT6_8_UINT, 1, WZYX, false, false, kElemUint, "X32_Stencil8", true},
    {PixelFormat::kDepth32FloatStencil8, FMT6_32_FLOAT, 4, WZYX, false, false, kElemFloat, "Depth32Float_Stencil8", true, true},
    // NV12: R8_G8B8_420_UNORM, WZYX (fd6_format_table.c:357): Y in x, Cb in y, Cr in z, and no alpha, so w reads one
    {PixelFormat::kYCbCr8_420_2P, FMT6_R8_G8B8_2PLANE_420_UNORM, 1, WZYX, false, false, kElemFloat, "YCbCr8_420_2P", false, false, true},
    // ASTC: 16 bytes a block, sampled alone, LDR and sRGB the same storage (fd6_format_table.c:324-337 _T_)
    {PixelFormat::kASTC_4x4_LDR, FMT6_ASTC_4x4, 16, WZYX, true, false, kElemFloat, "ASTC_4x4_LDR", false, false, false, 4, 4},
    {PixelFormat::kEAC_R11Unorm, FMT6_ETC2_R11_UNORM, 8, WZYX, false, false, kElemFloat, "EAC_R11Unorm", false, false, false, 4, 4},
    {PixelFormat::kEAC_R11Snorm, FMT6_ETC2_R11_SNORM, 8, WZYX, false, false, kElemFloat, "EAC_R11Snorm", false, false, false, 4, 4},
    {PixelFormat::kEAC_RG11Unorm, FMT6_ETC2_RG11_UNORM, 16, WZYX, false, false, kElemFloat, "EAC_RG11Unorm", false, false, false, 4, 4},
    {PixelFormat::kEAC_RG11Snorm, FMT6_ETC2_RG11_SNORM, 16, WZYX, false, false, kElemFloat, "EAC_RG11Snorm", false, false, false, 4, 4},
    {PixelFormat::kEAC_RGBA8, FMT6_ETC2_RGBA8, 16, WZYX, true, false, kElemFloat, "EAC_RGBA8", false, false, false, 4, 4},
    {PixelFormat::kEAC_RGBA8_sRGB, FMT6_ETC2_RGBA8, 16, WZYX, true, true, kElemFloat, "EAC_RGBA8_sRGB", false, false, false, 4, 4},
    {PixelFormat::kETC2_RGB8, FMT6_ETC2_RGB8, 8, WZYX, false, false, kElemFloat, "ETC2_RGB8", false, false, false, 4, 4},
    {PixelFormat::kETC2_RGB8_sRGB, FMT6_ETC2_RGB8, 8, WZYX, false, true, kElemFloat, "ETC2_RGB8_sRGB", false, false, false, 4, 4},
    {PixelFormat::kETC2_RGB8A1, FMT6_ETC2_RGB8A1, 8, WZYX, true, false, kElemFloat, "ETC2_RGB8A1", false, false, false, 4, 4},
    {PixelFormat::kETC2_RGB8A1_sRGB, FMT6_ETC2_RGB8A1, 8, WZYX, true, true, kElemFloat, "ETC2_RGB8A1_sRGB", false, false, false, 4, 4},
    {PixelFormat::kASTC_4x4_sRGB, FMT6_ASTC_4x4, 16, WZYX, true, true, kElemFloat, "ASTC_4x4_sRGB", false, false, false, 4, 4},
    {PixelFormat::kASTC_5x4_LDR, FMT6_ASTC_5x4, 16, WZYX, true, false, kElemFloat, "ASTC_5x4_LDR", false, false, false, 5, 4},
    {PixelFormat::kASTC_5x4_sRGB, FMT6_ASTC_5x4, 16, WZYX, true, true, kElemFloat, "ASTC_5x4_sRGB", false, false, false, 5, 4},
    {PixelFormat::kASTC_5x5_LDR, FMT6_ASTC_5x5, 16, WZYX, true, false, kElemFloat, "ASTC_5x5_LDR", false, false, false, 5, 5},
    {PixelFormat::kASTC_5x5_sRGB, FMT6_ASTC_5x5, 16, WZYX, true, true, kElemFloat, "ASTC_5x5_sRGB", false, false, false, 5, 5},
    {PixelFormat::kASTC_6x5_LDR, FMT6_ASTC_6x5, 16, WZYX, true, false, kElemFloat, "ASTC_6x5_LDR", false, false, false, 6, 5},
    {PixelFormat::kASTC_6x5_sRGB, FMT6_ASTC_6x5, 16, WZYX, true, true, kElemFloat, "ASTC_6x5_sRGB", false, false, false, 6, 5},
    {PixelFormat::kASTC_6x6_LDR, FMT6_ASTC_6x6, 16, WZYX, true, false, kElemFloat, "ASTC_6x6_LDR", false, false, false, 6, 6},
    {PixelFormat::kASTC_6x6_sRGB, FMT6_ASTC_6x6, 16, WZYX, true, true, kElemFloat, "ASTC_6x6_sRGB", false, false, false, 6, 6},
    {PixelFormat::kASTC_8x5_LDR, FMT6_ASTC_8x5, 16, WZYX, true, false, kElemFloat, "ASTC_8x5_LDR", false, false, false, 8, 5},
    {PixelFormat::kASTC_8x5_sRGB, FMT6_ASTC_8x5, 16, WZYX, true, true, kElemFloat, "ASTC_8x5_sRGB", false, false, false, 8, 5},
    {PixelFormat::kASTC_8x6_LDR, FMT6_ASTC_8x6, 16, WZYX, true, false, kElemFloat, "ASTC_8x6_LDR", false, false, false, 8, 6},
    {PixelFormat::kASTC_8x6_sRGB, FMT6_ASTC_8x6, 16, WZYX, true, true, kElemFloat, "ASTC_8x6_sRGB", false, false, false, 8, 6},
    {PixelFormat::kASTC_8x8_LDR, FMT6_ASTC_8x8, 16, WZYX, true, false, kElemFloat, "ASTC_8x8_LDR", false, false, false, 8, 8},
    {PixelFormat::kASTC_8x8_sRGB, FMT6_ASTC_8x8, 16, WZYX, true, true, kElemFloat, "ASTC_8x8_sRGB", false, false, false, 8, 8},
    {PixelFormat::kASTC_10x5_LDR, FMT6_ASTC_10x5, 16, WZYX, true, false, kElemFloat, "ASTC_10x5_LDR", false, false, false, 10, 5},
    {PixelFormat::kASTC_10x5_sRGB, FMT6_ASTC_10x5, 16, WZYX, true, true, kElemFloat, "ASTC_10x5_sRGB", false, false, false, 10, 5},
    {PixelFormat::kASTC_10x6_LDR, FMT6_ASTC_10x6, 16, WZYX, true, false, kElemFloat, "ASTC_10x6_LDR", false, false, false, 10, 6},
    {PixelFormat::kASTC_10x6_sRGB, FMT6_ASTC_10x6, 16, WZYX, true, true, kElemFloat, "ASTC_10x6_sRGB", false, false, false, 10, 6},
    {PixelFormat::kASTC_10x8_LDR, FMT6_ASTC_10x8, 16, WZYX, true, false, kElemFloat, "ASTC_10x8_LDR", false, false, false, 10, 8},
    {PixelFormat::kASTC_10x8_sRGB, FMT6_ASTC_10x8, 16, WZYX, true, true, kElemFloat, "ASTC_10x8_sRGB", false, false, false, 10, 8},
    {PixelFormat::kASTC_10x10_LDR, FMT6_ASTC_10x10, 16, WZYX, true, false, kElemFloat, "ASTC_10x10_LDR", false, false, false, 10, 10},
    {PixelFormat::kASTC_10x10_sRGB, FMT6_ASTC_10x10, 16, WZYX, true, true, kElemFloat, "ASTC_10x10_sRGB", false, false, false, 10, 10},
    {PixelFormat::kASTC_12x10_LDR, FMT6_ASTC_12x10, 16, WZYX, true, false, kElemFloat, "ASTC_12x10_LDR", false, false, false, 12, 10},
    {PixelFormat::kASTC_12x10_sRGB, FMT6_ASTC_12x10, 16, WZYX, true, true, kElemFloat, "ASTC_12x10_sRGB", false, false, false, 12, 10},
    {PixelFormat::kASTC_12x12_LDR, FMT6_ASTC_12x12, 16, WZYX, true, false, kElemFloat, "ASTC_12x12_LDR", false, false, false, 12, 12},
    {PixelFormat::kASTC_12x12_sRGB, FMT6_ASTC_12x12, 16, WZYX, true, true, kElemFloat, "ASTC_12x12_sRGB", false, false, false, 12, 12},
    // PVRTC: RGBA8 storage, decoded by the processor when written (FormatInfo::pvrtcBpp)
    {PixelFormat::kPVRTC_RGB_2BPP, FMT6_8_8_8_8_UNORM, 4, WZYX, true, false, kElemFloat, "PVRTC_RGB_2BPP", false, false, false, 1, 1, FMT6_NONE, 2},
    {PixelFormat::kPVRTC_RGB_2BPP_sRGB, FMT6_8_8_8_8_UNORM, 4, WZYX, true, true, kElemFloat, "PVRTC_RGB_2BPP_sRGB", false, false, false, 1, 1, FMT6_NONE, 2},
    {PixelFormat::kPVRTC_RGB_4BPP, FMT6_8_8_8_8_UNORM, 4, WZYX, true, false, kElemFloat, "PVRTC_RGB_4BPP", false, false, false, 1, 1, FMT6_NONE, 4},
    {PixelFormat::kPVRTC_RGB_4BPP_sRGB, FMT6_8_8_8_8_UNORM, 4, WZYX, true, true, kElemFloat, "PVRTC_RGB_4BPP_sRGB", false, false, false, 1, 1, FMT6_NONE, 4},
    {PixelFormat::kPVRTC_RGBA_2BPP, FMT6_8_8_8_8_UNORM, 4, WZYX, true, false, kElemFloat, "PVRTC_RGBA_2BPP", false, false, false, 1, 1, FMT6_NONE, 2},
    {PixelFormat::kPVRTC_RGBA_2BPP_sRGB, FMT6_8_8_8_8_UNORM, 4, WZYX, true, true, kElemFloat, "PVRTC_RGBA_2BPP_sRGB", false, false, false, 1, 1, FMT6_NONE, 2},
    {PixelFormat::kPVRTC_RGBA_4BPP, FMT6_8_8_8_8_UNORM, 4, WZYX, true, false, kElemFloat, "PVRTC_RGBA_4BPP", false, false, false, 1, 1, FMT6_NONE, 4},
    {PixelFormat::kPVRTC_RGBA_4BPP_sRGB, FMT6_8_8_8_8_UNORM, 4, WZYX, true, true, kElemFloat, "PVRTC_RGBA_4BPP_sRGB", false, false, false, 1, 1, FMT6_NONE, 4},
    // HDR: the same storage and the same FMT6 as LDR -- A6xx has one ASTC decoder, and probe 9j2h measures what it makes
    // of an HDR block
    {PixelFormat::kASTC_4x4_HDR, FMT6_ASTC_4x4, 16, WZYX, true, false, kElemFloat, "ASTC_4x4_HDR", false, false, false, 4, 4},
    {PixelFormat::kASTC_5x4_HDR, FMT6_ASTC_5x4, 16, WZYX, true, false, kElemFloat, "ASTC_5x4_HDR", false, false, false, 5, 4},
    {PixelFormat::kASTC_5x5_HDR, FMT6_ASTC_5x5, 16, WZYX, true, false, kElemFloat, "ASTC_5x5_HDR", false, false, false, 5, 5},
    {PixelFormat::kASTC_6x5_HDR, FMT6_ASTC_6x5, 16, WZYX, true, false, kElemFloat, "ASTC_6x5_HDR", false, false, false, 6, 5},
    {PixelFormat::kASTC_6x6_HDR, FMT6_ASTC_6x6, 16, WZYX, true, false, kElemFloat, "ASTC_6x6_HDR", false, false, false, 6, 6},
    {PixelFormat::kASTC_8x5_HDR, FMT6_ASTC_8x5, 16, WZYX, true, false, kElemFloat, "ASTC_8x5_HDR", false, false, false, 8, 5},
    {PixelFormat::kASTC_8x6_HDR, FMT6_ASTC_8x6, 16, WZYX, true, false, kElemFloat, "ASTC_8x6_HDR", false, false, false, 8, 6},
    {PixelFormat::kASTC_8x8_HDR, FMT6_ASTC_8x8, 16, WZYX, true, false, kElemFloat, "ASTC_8x8_HDR", false, false, false, 8, 8},
    {PixelFormat::kASTC_10x5_HDR, FMT6_ASTC_10x5, 16, WZYX, true, false, kElemFloat, "ASTC_10x5_HDR", false, false, false, 10, 5},
    {PixelFormat::kASTC_10x6_HDR, FMT6_ASTC_10x6, 16, WZYX, true, false, kElemFloat, "ASTC_10x6_HDR", false, false, false, 10, 6},
    {PixelFormat::kASTC_10x8_HDR, FMT6_ASTC_10x8, 16, WZYX, true, false, kElemFloat, "ASTC_10x8_HDR", false, false, false, 10, 8},
    {PixelFormat::kASTC_10x10_HDR, FMT6_ASTC_10x10, 16, WZYX, true, false, kElemFloat, "ASTC_10x10_HDR", false, false, false, 10, 10},
    {PixelFormat::kASTC_12x10_HDR, FMT6_ASTC_12x10, 16, WZYX, true, false, kElemFloat, "ASTC_12x10_HDR", false, false, false, 12, 10},
    {PixelFormat::kASTC_12x12_HDR, FMT6_ASTC_12x12, 16, WZYX, true, false, kElemFloat, "ASTC_12x12_HDR", false, false, false, 12, 12},
};

const char* typeName(TextureType t) {
    switch (t) {
    case TextureType::k1D: return "1D";
    case TextureType::k1DArray: return "1DArray";
    case TextureType::k2D: return "2D";
    case TextureType::k2DArray: return "2DArray";
    case TextureType::k2DMultisample: return "2DMultisample";
    case TextureType::kCube: return "Cube";
    case TextureType::kCubeArray: return "CubeArray";
    case TextureType::k3D: return "3D";
    }
    return "?";
}

uint32_t log2u(uint32_t v) {
    uint32_t r = 0;
    while ((1u << (r + 1)) <= v) r++;
    return r;
}

// a level of detail as the 12-bit unsigned 4.8 fixed point the TEX_SAMP fields hold: Mesa's encoder is uint32_t(val * 256.0),
// which for Metal's default lodMaxClamp of FLT_MAX is undefined in C, so the value is clamped to the field first, as
// turnip clamps it (tu_sampler.cc:66-67: MIN2(..., 4095/256))
uint32_t lodFixed(float lod) {
    double scaled = double(lod) * double(1u << kLodFractionBits);
    if (!(scaled > 0.0)) return 0;   // negative, zero, or NaN
    if (scaled >= double(kLodMaxFixed)) return kLodMaxFixed;
    return uint32_t(scaled);
}

}  // namespace

const FormatInfo* formatInfo(PixelFormat format) {
    for (const FormatInfo& f : kFormats) {
        if (f.format == format) return f.xr != 0 && xrMode() == 0 ? nullptr : &f;
    }
    return nullptr;
}

int xrMode() {
    static const int mode = [] { const char* e = getenv("HM_XR"); return e == nullptr || e[0] == 0 ? 1 : atoi(e); }();
    return mode;
}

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

namespace {
std::shared_ptr<Texture> takeYcCopyFromPool(const Gpu& gpu, PixelFormat fmt, uint32_t w, uint32_t h);
}  // namespace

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
    {
        std::lock_guard<std::mutex> g(gXrLock);
        t = xrTarget_;
        if (t == nullptr && surface_ != 0) {
            auto it = gXrBySurface.find(surface_);
            if (it != gXrBySurface.end()) {
                t = it->second.lock();
                if (t != nullptr && (t->tex->width() != cw || t->tex->height() != ch)) t = nullptr;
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
    {
        std::lock_guard<std::mutex> g(gXrLock);
        t = xrTarget_;
        if (t == nullptr && surface_ != 0) {
            auto it = gXrBySurface.find(surface_);
            if (it != gXrBySurface.end()) t = it->second.lock();
            uint32_t cw = 0, ch = 0;
            xrCompanionSize(&cw, &ch);
            if (t != nullptr && (t->tex->width() != cw || t->tex->height() != ch)) t = nullptr;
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

bool depth16On() {
    static const bool on = [] { const char* e = getenv("HM_DEPTH16"); return e == nullptr || e[0] == 0 || atoi(e) != 0; }();
    return on;
}

uint64_t texturePitch(const FormatInfo& format, uint32_t width) {
    // fd6_layout.c:181-201 for a layout the driver chooses: pitchalign = cpp_shift, then pitch0 = align(width * cpp,
    // 1 << (pitchalign + 6)) = align(width * cpp, 64 * cpp); so a row is a multiple of 64 pixels
    // (a block format counts blocks across, as fdl_set_pitchalign does: nblocksx * cpp, cpp the block's bytes)
    uint64_t unit = 64ull * format.bytesPerPixel;
    // (redfin hm-int5) a 2-byte depth (Depth16Unorm, tiled): fdl6_tile_alignment gives cpp 2 a pitchalign of 2, not
    // cpp_shift 1, so its rows are a multiple of 256 bytes (128 texels), as a 4-byte depth's are; HM_DEPTH16=0: 128
    if (format.depth && format.bytesPerPixel == 2 && depth16On()) unit = 256;
    return (uint64_t(blocksAcross(format, width)) * format.bytesPerPixel + unit - 1) / unit * unit;
}

TextureLevel textureLevel(const FormatInfo& format, uint32_t width, uint32_t height, uint32_t levels, uint32_t level) {
    const uint64_t align = 64ull * format.bytesPerPixel;   // 1 << pitchalign, pitchalign = cpp_shift + 6
    const uint64_t pitch0 = texturePitch(format, width);
    uint64_t offset = 0;
    TextureLevel out{};
    for (uint32_t l = 0; l <= level; l++) {
        const uint64_t pitch = (std::max<uint64_t>(1, pitch0 >> l) + align - 1) / align * align;
        const uint32_t h = std::max<uint32_t>(1, height >> l);
        const uint64_t down = blocksDown(format, h);   // rows of blocks for a block format (fd6_layout.c's nblocksy)
        const uint64_t rows = l == levels - 1 ? (down + 3) / 4 * 4 : down;
        out = TextureLevel{offset, pitch, std::max<uint32_t>(1, width >> l), h};
        offset += rows * pitch;
    }
    return out;
}

namespace {
uint64_t depthBytes(const FormatInfo& format, uint32_t width, uint32_t height) {
    uint64_t rows = (uint64_t(height) + 15) / 16 * 16;
    return (rows * texturePitch(format, width) + 4095) / 4096 * 4096;
}
uint64_t s8Pitch(uint32_t width) { return (uint64_t(width) + 127) / 128 * 128; }
}  // namespace

// A depth texture's mip level: each level its own tiled layout -- the pitch for its width, its rows to 16, its start
// 4096-aligned -- one after another. The RB draws into a level at that base and pitch and the Clear fills it there; the
// TP is not given these offsets (it would work fdl6's out), so a sampled view of such a texture is of level 0 alone.
TextureLevel depthLevel(const FormatInfo& format, uint32_t width, uint32_t height, uint32_t level) {
    uint64_t offset = 0;
    for (uint32_t l = 0; l < level; l++) {
        offset += depthBytes(format, std::max<uint32_t>(1, width >> l), std::max<uint32_t>(1, height >> l));
    }
    const uint32_t w = std::max<uint32_t>(1, width >> level), h = std::max<uint32_t>(1, height >> level);
    return TextureLevel{offset, texturePitch(format, w), w, h};
}

namespace {
uint64_t s8Bytes(uint32_t width, uint32_t height) { return ((uint64_t(height) + 31) / 32 * 32 * s8Pitch(width) + 4095) / 4096 * 4096; }
}  // namespace

uint64_t textureBytes(const FormatInfo& format, uint32_t width, uint32_t height, uint32_t levels) {
    if (format.depth && levels > 1) {
        const TextureLevel last = depthLevel(format, width, height, levels - 1);
        return last.offset + depthBytes(format, last.width, last.height);
    }
    if (format.stencil) {
        return depthBytes(format, width, height) + s8Bytes(width, height);
    }
    if (levels > 1 && !format.depth) {
        const TextureLevel last = textureLevel(format, width, height, levels, levels - 1);
        return (last.offset + (uint64_t(blocksDown(format, last.height)) + 3) / 4 * 4 * last.pitch + 4095) / 4096 * 4096;
    }
    if (format.depth) {
        // "Linear D/S is not supported by HW" (fd6_layout.c:157-164): a depth format is laid out TILE6_3 on every level, its
        // rows counted to the tiled height alignment of 16 for cpp 4 (fdl6_tile_alignment, :81-95; the pitch is
        // texturePitch's, the same 64 * cpp), the layer 4096-aligned, and so is the base (base_align, :102-104: the
        // buffer is whole pages)
        uint64_t rows = (uint64_t(height) + 15) / 16 * 16;
        return (rows * texturePitch(format, width) + 4095) / 4096 * 4096;
    }
    return layerBytes2d(blocksDown(format, height), texturePitch(format, width));
}

bool Texture::plan(const TextureDesc& desc, const FormatInfo** infoOut, uint64_t* pitchOut, uint64_t* bytesOut, std::string* why) {
    // 1D is a 2D layout one row high under the TP's 1D type (fd6_view.c:247, fdl6_tex_type): CoreAnimation keeps its
    // gamma tables in them. 3D is that 2D layout once a depth slice, each slice 4096-aligned (fd6_layout.c's size0 for a
    // 3D level 0): CoreAnimation's colour lookup tables, read by fixed_frag's 3D sample.
    // A 2D array is the same slices as layers (fd6_layout.c: a level's layers each layer_size apart, one level here)
    // under the TP's 2D type with DEPTH the layer count (fdl6_view_init's array view); DEPTH carries its layers.
    // A cube is a 2D array of its 6 faces in Metal's order (+X, -X, +Y, -Y, +Z, -Z), which is the TP's layer order too,
    // under the cube type with DEPTH the layers over 6 (fd6_view.c:178-182)
    // A multisample texture is a render target whose pixels each hold SAMPLES samples side by side: fdl6_layout
    // multiplies cpp by the count (fd6_layout.c:134), so in the linear layout it is the memory of a single-sample
    // texture SAMPLES times as wide -- the RB writes it under DEST_MSAA_CNTL's count, the 2D engine resolves it reading
    // SAMPLES of them a pixel, and a Clear fills it as the wider texture it is in memory.
    // (a 1D array is the 2D array's layout one row high under TYPE 1D; a cube array the cube's, six faces a cube, under
    // TYPE CUBE with DEPTH the cubes: fdl6_view_init's views of both, fd6_view.c:172-182)
    const bool slices = desc.type == TextureType::k3D || desc.type == TextureType::k2DArray || desc.type == TextureType::kCube ||
                        desc.type == TextureType::k1DArray || desc.type == TextureType::kCubeArray;
    const bool multisample = desc.type == TextureType::k2DMultisample;
    if (desc.type != TextureType::k2D && desc.type != TextureType::k1D && !slices && !multisample) {
        refuse(why, std::string("texture type ") + n(uint32_t(desc.type)) + " (" + typeName(desc.type) +
                        "): MTLTextureType is 0 to 7");
        return false;
    }
    if (multisample != (desc.samples != 1) || (multisample && desc.samples != 2 && desc.samples != 4)) {
        refuse(why, "a texture of type " + n(uint32_t(desc.type)) + " with " + n(desc.samples) + " samples: a 2D multisample texture (4) of 2 or 4, every other type of 1");
        return false;
    }
    if (desc.type == TextureType::kCube && (desc.depth != 6 || desc.width != desc.height)) {
        refuse(why, "a cube of " + n(desc.width) + " x " + n(desc.height) + " with " + n(desc.depth) + " faces: square faces, 6 of them");
        return false;
    }
    if (desc.type == TextureType::kCubeArray && (desc.depth == 0 || desc.depth % 6 != 0 || desc.width != desc.height)) {
        refuse(why, "a cube array of " + n(desc.width) + " x " + n(desc.height) + " with " + n(desc.depth) + " faces: square faces, 6 a cube");
        return false;
    }
    // (a 3D texture's levels shrink in depth too -- fdl6 lays them level-major -- and are not served; an array's or a
    // cube's are each layer's own chain, layer after layer: sliceBytes)
    if (slices && (desc.depth == 0 || desc.depth > 2048 || (desc.type == TextureType::k3D && desc.mipLevels != 1))) {
        refuse(why, std::string(desc.type == TextureType::k3D ? "a 3D texture " : "a 2D array of ") + n(desc.depth) +
                        (desc.type == TextureType::k3D ? " deep" : " layers") + " of " + n(desc.mipLevels) +
                        " levels: 1 to 2048 slices are served, of one level for a 3D texture");
        return false;
    }
    if (!slices && desc.depth != 1) {
        refuse(why, "a depth of " + n(desc.depth) + " for a texture of type " + n(uint32_t(desc.type)) + ": only a 3D texture or a 2D array has slices");
        return false;
    }
    if ((desc.type == TextureType::k1D || desc.type == TextureType::k1DArray) && desc.height != 1) {
        refuse(why, "a 1D texture " + n(desc.height) + " high: a 1D texture is one row");
        return false;
    }
    const FormatInfo* info = formatInfo(desc.format);
    if (info == nullptr) {
        refuse(why, "pixel format " + n(uint32_t(desc.format)) + ": not one of the formats served (texture.hpp: PixelFormat)");
        return false;
    }
    // (redfin hmv4) with HM_XR_RT=1 one of its own memory too (CoreAnimation's offscreen extended-range layers): its rows
    // are the codes, sampled through a decoded copy and drawn into through a companion as a surface's are
    if (info->xr != 0 && (xrRenderMode() == 0 || desc.type != TextureType::k2D || desc.mipLevels != 1 || desc.compressed)) {
        refuse(why, std::string("a ") + info->name + " texture of its own memory: the extended-range formats are served over an IOSurface alone, for reading"
                    " (and with HM_XR_RT=1 as one level of 2D)");
        return false;
    }
    if (info->twoPlane || info->xr >= 5) {
        refuse(why, std::string("a ") + info->name + " texture of its own memory: the format is served over a two-plane IOSurface alone");
        return false;
    }
    // TEX_CONST_1's WIDTH and HEIGHT are 15 bits each (a6xx.hpp: A6XX_TEX_CONST_1_WIDTH__MASK)
    if (desc.width == 0 || desc.width > 32767 || desc.height == 0 || desc.height > 32767) {
        refuse(why, "a texture of " + n(desc.width) + " x " + n(desc.height) + ": each side is 1 to 32767 (the descriptor's fields are 15 bits)");
        return false;
    }
    // MTLTextureUsageRenderTarget (4) is taken alone or beside the shader bits: a draw's colour target has the same linear
    // layout as a sampled or stored texture (render.cpp reads RB_MRT_BUF_INFO/PITCH/ARRAY_PITCH/BASE off the same fields,
    // as fdl6_view_init does for both views, fd6_view.c:232-250 and 408-413); what differs is only who writes it
    if ((desc.usage & ~(kTextureUsageRead | kTextureUsageWrite | kTextureUsageRenderTarget)) != 0) {
        refuse(why, "texture usage " + n(desc.usage) + " has bits other than shader read (1), shader write (2) and render target (4): not served");
        return false;
    }
    uint32_t most = 1;
    while ((std::max(desc.width, desc.height) >> most) != 0) most++;   // floor(log2(max(w, h))) + 1
    if (desc.mipLevels == 0 || desc.mipLevels > most || desc.mipLevels > 16) {
        refuse(why, "a " + n(desc.width) + " x " + n(desc.height) + " texture of " + n(desc.mipLevels) + " mip levels: 1 to " + n(std::min<uint32_t>(most, 16)) +
                        " (down to 1 x 1, and MIPLVLS holds 16)");
        return false;
    }
    if (info->blockW > 1 && desc.usage != kTextureUsageRead) {
        refuse(why, std::string("a ") + info->name + " texture with usage " + n(desc.usage) + ": a compressed format is sampled alone (1), not stored or drawn into");
        return false;
    }
    if (info->depth && desc.mipLevels != 1 && (info->stencil || desc.samples != 1)) {
        refuse(why, std::string("a ") + info->name + " texture of " + n(desc.mipLevels) + " mip levels: mip levels of a depth texture with a stencil plane or "
                        "samples are not served");
        return false;
    }
    if (info->depth && (desc.usage & ~kTextureUsageRead) != kTextureUsageRenderTarget) {
        // a depth texture is an attachment the RB writes, and may be sampled (a shadow map): the TP reads the tiled layout
        // as fdl6_view_init describes it (sampledDescriptor); a store into it would need the tiled IBO, which is not here
        refuse(why, std::string("a ") + info->name + " texture with usage " + n(desc.usage) +
                        ": a depth texture is tiled (TILE6_3) and is served as a render target (4), sampled too (5), not stored");
        return false;
    }
    // (shader read is taken beside render target -- sokol asks for both on every attachment; a shader sampling one as a
    // 2D texture is refused at its draw by the type, a texture2d_ms read is served as such)
    if (multisample && (info->stencil || info->blockW > 1 || desc.mipLevels != 1 || (desc.usage & ~kTextureUsageRead) != kTextureUsageRenderTarget)) {
        refuse(why, std::string("a multisample ") + info->name + " texture of " + n(desc.mipLevels) + " levels with usage " + n(desc.usage) +
                        ": one level of an uncompressed colour format or Depth32Float, a render target (4) alone, is served (a stencil plane is "
                        "laid out apart and not for samples here)");
        return false;
    }
    // (a slice texture is sampled or stored by a kernel, and may be drawn into a slice at a time: the slices are 2D layouts
    // like any target, and a kernel's store reaches slice z through the storage view's ARRAY_PITCH -- a 1D array's
    // through its rows, storageDescriptor says why. A cube is not stored: a kernel addressing one is refused at its
    // dispatch, so its usage stays what is served)
    const uint32_t sliceUsage = desc.type == TextureType::kCube || desc.type == TextureType::kCubeArray
                                    ? kTextureUsageRead | kTextureUsageRenderTarget
                                                               : kTextureUsageRead | kTextureUsageWrite | kTextureUsageRenderTarget;
    // (a depth 2D array -- a shadow map's cascades -- is each layer a tiled depth plane, drawn into and sampled: one level,
    // no stencil plane; what the depth check above already asked of its usage)
    const bool depthArray = info->depth && !info->stencil && desc.type == TextureType::k2DArray && desc.mipLevels == 1 && desc.samples == 1;
    if (slices && !depthArray && (info->depth || info->twoPlane || info->blockW > 1 || (desc.usage & (kTextureUsageRead | kTextureUsageWrite)) == 0 ||
                   (desc.usage & ~sliceUsage) != 0)) {
        refuse(why, std::string("a ") + (desc.type == TextureType::k3D ? "3D " : desc.type == TextureType::kCube ? "cube " : "2D array ") + info->name + " texture with usage " + n(desc.usage) +
                        ": one of an uncompressed colour format, sampled (1)" + (desc.type == TextureType::kCube ? "" : " or stored by a kernel (2)") +
                        ", and drawn into a slice at a time too (4), is served");
        return false;
    }
    const uint32_t memoryWidth = desc.width * desc.samples;   // the width of its memory: a multisample texture's samples side by side
    uint64_t pitch = texturePitch(*info, memoryWidth);
    // (GPU-27) Single-level non-render-target narrow 2DArray/3D textures (e.g. MPS/Espresso 1x14 RGBA32Float or
    // 12x12 RGBA16Float): A6xx TP and IBO allow 64-byte linear pitch (PITCHALIGN=0, fd6_layout.c:180-182). When
    // 64*cpp pitch pushes a slice across extra 4096-byte ARRAY_PITCH pages, drop to 64-byte alignment (2x-5x smaller).
    if (!info->depth && !info->twoPlane && info->blockW == 1 && desc.samples == 1 && desc.mipLevels == 1 &&
        (desc.usage & kTextureUsageRenderTarget) == 0 && (desc.type == TextureType::k2DArray || desc.type == TextureType::k3D)) {
        const uint64_t tight = (uint64_t(desc.width) * info->bytesPerPixel + 63) / 64 * 64;
        if (tight < pitch) {
            const uint64_t wideSlice = (uint64_t(desc.height) * pitch + 4095) / 4096 * 4096;
            const uint64_t tightSlice = (uint64_t(desc.height) * tight + 4095) / 4096 * 4096;
            if (tightSlice < wideSlice) pitch = tight;
        }
    }
    const uint64_t layer = depthArray            ? depthBytes(*info, desc.width, desc.height)
                           : desc.mipLevels > 1 ? textureBytes(*info, desc.width, desc.height, desc.mipLevels)
                                                : (uint64_t(blocksDown(*info, desc.height)) * pitch + 4095) / 4096 * 4096;
    uint64_t bytes = slices ? layer * desc.depth : textureBytes(*info, memoryWidth, desc.height, desc.mipLevels);
    if (info->depth && desc.samples > 1) {
        // a multisample depth layout is fdl6's tiled one at cpp 4 * samples: the pitch aligned to 64 such texels
        // (fdl6_tile_alignment's pitchalign = log2(cpp)), its rows counted to 16, the layer 4096-aligned
        const uint64_t cpp = uint64_t(info->bytesPerPixel) * desc.samples;
        pitch = (uint64_t(desc.width) * cpp + 64 * cpp - 1) / (64 * cpp) * (64 * cpp);
        bytes = ((uint64_t(desc.height) + 15) / 16 * 16 * pitch + 4095) / 4096 * 4096;
    }
    *infoOut = info;
    *pitchOut = pitch;
    *bytesOut = bytes;
    return true;
}

namespace {
std::mutex gIdLock;
uint64_t gNextId = 1;
std::unordered_map<uint64_t, std::weak_ptr<Texture>> gTextures;
std::unordered_map<uint64_t, Sampler> gSamplers;
}  // namespace

std::shared_ptr<Texture> Texture::adopt(Texture* t) {
    std::lock_guard<std::mutex> g(gIdLock);
    t->id_ = gNextId++;
    const uint64_t id = t->id_;
    std::shared_ptr<Texture> s(t, [id](Texture* x) {
        {
            std::lock_guard<std::mutex> g2(gIdLock);
            gTextures.erase(id);
        }
        for (int i = 0; i < kYcSlots; i++) {
            if (x->ycCopy_[i] != nullptr) Texture::recycleYcCopy(std::move(x->ycCopy_[i]));
        }
        for (int i = 0; i < 2; i++) {
            if (x->xrCopy_[i] != nullptr) Texture::recycleYcCopy(std::move(x->xrCopy_[i]));
        }
        delete x;
    });
    gTextures[id] = s;
    return s;
}

std::shared_ptr<Texture> Texture::byResourceId(uint64_t id) {
    std::lock_guard<std::mutex> g(gIdLock);
    auto it = gTextures.find(id);
    return it != gTextures.end() ? it->second.lock() : nullptr;
}

const Sampler* samplerById(uint64_t id) {
    std::lock_guard<std::mutex> g(gIdLock);
    auto it = gSamplers.find(id);
    return it != gSamplers.end() ? &it->second : nullptr;   // (an unordered_map's elements stay where they are)
}

std::shared_ptr<Texture> Texture::make(Gpu& gpu, const TextureDesc& desc, std::string* why) {
    const FormatInfo* info = nullptr;
    uint64_t pitch = 0, bytes = 0;
    if (!plan(desc, &info, &pitch, &bytes, why)) {
        return nullptr;
    }
    if (desc.compressed) {
        // UBWC as Mesa lays it out for this chip (fdl6_layout with the tile mode and UBWC asked for, as turnip asks when
        // an image is optimal): the flag buffer first, then the tiled data, at offsets fdl gives
#ifdef HAKIOS_METAL_MESA
        // (redfin hmv2: and their sRGB twins, the same storage, for CoreAnimation's render targets under HM_UBWC_RT; never
        // one a kernel stores to, whose image descriptor names no flag buffer)
        if (desc.type != TextureType::k2D || desc.mipLevels != 1 || desc.samples != 1 || (desc.usage & kTextureUsageWrite) != 0 ||
            (desc.format != PixelFormat::kRGBA8Unorm && desc.format != PixelFormat::kBGRA8Unorm && desc.format != PixelFormat::kRGBA8UnormSrgb &&
             desc.format != PixelFormat::kBGRA8UnormSrgb)) {
            refuse(why, std::string("a compressed ") + info->name + " texture: one level of 2D, single-sampled RGBA8Unorm or BGRA8Unorm (or sRGB), not shader-written, is what is served");
            return nullptr;
        }
        // (ws-hm-ubwc2) Mesa's floor: fdl6_layout makes nothing under 16 wide UBWC unless forced (turnip and freedreno
        // never force it for an image of their own), and its level is linear there (fdl_level_linear)
        if (desc.width < FDL_MIN_UBWC_WIDTH_HM) {
            refuse(why, "a compressed texture " + n(desc.width) + " wide: under Mesa's FDL_MIN_UBWC_WIDTH (16), which fdl6 lays out linear");
            return nullptr;
        }
        // (rows for this processor only for one it does not draw into: a render target's truth is what the GPU drew,
        // in the compressed layout alone, and replace and read refuse it)
        std::shared_ptr<Texture> staging;
        if ((desc.usage & kTextureUsageRenderTarget) == 0) {
            TextureDesc linear = desc;
            linear.compressed = false;
            staging = make(gpu, linear, why);
            if (staging == nullptr) return nullptr;
        }
        fd_dev_id id{};
        id.chip_id = a6xx::chip().chipId;   // (redfin) the device's chip, not the A635's
        const struct ::fd_dev_info* dev = ::fd_dev_info_raw(&id);
        fdl_layout l{};
        l.ubwc = true;
        l.tile_mode = a6xx::TILE6_3;
        if (dev == nullptr || !fdl6_layout(&l, dev, PIPE_FORMAT_R8G8B8A8_UNORM, 1, desc.width, desc.height, 1, 1, 1, false, false, true, nullptr) || !l.ubwc) {
            refuse(why, "no UBWC layout for a " + n(desc.width) + " x " + n(desc.height) + " texture on this chip");
            return nullptr;
        }
        std::shared_ptr<Buffer> buffer = newBuffer(gpu, l.size, why, kPoolTexture, (desc.usage & kTextureUsageRenderTarget) != 0);   // (ws-hm-pool) HM_RT_CACHE
        if (buffer == nullptr) return nullptr;
        uint32_t bw = 0, bh = 0;
        fdl6_get_ubwc_blockwidth(&l, &bw, &bh);
        auto log2ceil = [](uint32_t v) { uint32_t r = 0; while ((1u << r) < v) r++; return r; };
        Texture* t = new Texture(std::move(buffer), desc, info, fdl_pitch(&l, 0), fdl_surface_offset(&l, 0, 0), l.pitchalign - 6);
        t->ubwc_ = true;
        t->ubwcOffset_ = fdl_ubwc_offset(&l, 0, 0);
        t->ubwcPitch_ = fdl_ubwc_pitch(&l, 0);
        t->ubwcLayerSize_ = l.ubwc_layer_size;
        t->ubwcLogW_ = log2ceil((desc.width + bw - 1) / bw);
        t->ubwcLogH_ = log2ceil((desc.height + bh - 1) / bh);
        t->stale_ = staging != nullptr;
        t->staging_ = std::move(staging);   // (its first draw copies the rows in, zeros or not: the flag buffer's zeros are not known to read as them)
        // (redfin ws-hm-ubwc) a compressed render target's flag buffer zeroed, as freedreno clears a new UBWC resource's
        // flags before first use (needs_ubwc_clear): the kernel hands a client back a freed buffer of the same size
        // without zeroing it (xnu 0156, the per-client reuse list), and flags left by whatever that buffer held before
        // describe compressed blocks the data under them is not -- a first pass that loads, or draws part of the target,
        // would then read and sample garbage colours. Zero flags with the data as it lies is what a fresh one reads.
        // (ws-hm-ubwc2) HM_UBWC_ZERO: a small one's pixels too (the whole layout), so that a first pass that loads it, or
        // draws part of it, reads what a fresh GEM object reads -- zero flags over zero data -- not zero flags over the
        // bytes a recycled buffer held
        bool zeroedAll = false;
        if ((desc.usage & kTextureUsageRenderTarget) != 0 && t->buffer()->contents() != nullptr && t->ubwcOffset_ + t->ubwcLayerSize_ <= t->buffer()->length()) {
            const UbwcRules& rules = ubwcRules();
            // (GPU-37) HM_UBWC_FASTZERO (default 1): zero only the tiny flag buffer on CPU (~16-32 KB, ~0.02 ms)
            // instead of 10.9-14.2 ms WC CPU memset of the full RT; GPU CP_BLIT solid-zero runs on non-Clear first use.
            auto fastZeroOn = []() {
#ifdef __APPLE__
                static const bool on = [] { const char* e = getenv("HM_UBWC_FASTZERO"); return e == nullptr || e[0] == 0 || atoi(e) != 0; }();
                return on;
#else
                const char* e = getenv("HM_UBWC_FASTZERO");
                return e == nullptr || e[0] == 0 || atoi(e) != 0;
#endif
            };
            if (rules.zeroKiB != 0 && l.size <= uint64_t(rules.zeroKiB) * 1024 && l.size <= t->buffer()->length()) {
                if (fastZeroOn()) {
                    std::memset(static_cast<uint8_t*>(t->buffer()->contents()) + t->ubwcOffset_, 0, t->ubwcLayerSize_);
                    t->ubwcNeedsZero_.store(true, std::memory_order_release);
                } else {
                    std::memset(t->buffer()->contents(), 0, l.size);
                    zeroedAll = true;
                }
            } else {
                std::memset(static_cast<uint8_t*>(t->buffer()->contents()) + t->ubwcOffset_, 0, t->ubwcLayerSize_);
            }
            gUbwcMade[1].fetch_add(1, std::memory_order_relaxed);   // (ws-hm-int6)
        }
        if (ubwcRules().log) {
            char line[320];
            std::snprintf(line, sizeof line, "made %ux%u fmt %u usage %#x: UBWC, layout %u bytes (flags %u at +%llu, pitch %u, blocks %ux%u of %ux%u), %s%s",
                          desc.width, desc.height, unsigned(desc.format), unsigned(desc.usage), unsigned(l.size), unsigned(t->ubwcLayerSize_),
                          (unsigned long long)t->ubwcOffset_, t->ubwcPitch_, (desc.width + bw - 1) / bw, (desc.height + bh - 1) / bh, bw, bh,
                          (desc.usage & kTextureUsageRenderTarget) == 0 ? "rows staged (copied in before a draw samples it)"
                          : zeroedAll ? "flags and pixels zeroed" : "flags zeroed",
                          (desc.width % bw != 0 || desc.height % bh != 0) ? "; partial edge blocks" : "");
            ubwcLog(line);
        }
        gUbwcMade[0].fetch_add(1, std::memory_order_relaxed);
        return adopt(t);
#else
        refuse(why, "a compressed texture: the UBWC layout is Mesa's, and this build has none");
        return nullptr;
#endif
    }
    // (ws-hm-pool) HM_RT_CACHE: a render target's memory may be a released one's (its contents undefined, as Metal's are)
    static const bool allTex = [] { const char* e = getenv("HM_TEX_CACHE_ALL"); return e != nullptr && atoi(e) != 0; }();
    std::shared_ptr<Buffer> buffer = newBuffer(gpu, bytes, why, kPoolTexture, allTex || (desc.usage & kTextureUsageRenderTarget) != 0);
    if (buffer == nullptr) {
        return nullptr;
    }
    uint32_t pitchAlign = ~0u;
    if (!info->depth && !info->twoPlane && info->blockW == 1 && desc.samples == 1 && desc.mipLevels == 1 &&
        pitch < texturePitch(*info, desc.width)) {
        pitchAlign = 0;
        while (pitchAlign < log2u(info->bytesPerPixel) && pitch % (64u << (pitchAlign + 1)) == 0) pitchAlign++;
    }
    return adopt(new Texture(std::move(buffer), desc, info, pitch, 0, pitchAlign));
}

namespace {
// the region check both directions share: W x H pixels at (X, Y) inside the texture, and the caller's rows at least a
// row of W pixels apart (Metal's -replaceRegion: asks the same of bytesPerRow)
bool regionFits(const Texture& t, uint32_t level, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint64_t bytesPerRow, std::string* why) {
    if (level >= t.levels()) {
        return refuse(why, "mip level " + n(level) + " of a texture of " + n(t.levels()));
    }
    const TextureLevel L = t.level(level);
    if (uint64_t(x) + w > L.width || uint64_t(y) + h > L.height) {
        return refuse(why, "region " + n(w) + " x " + n(h) + " at (" + n(x) + ", " + n(y) + ") lies outside the " + n(L.width) + " x " +
                               n(L.height) + (level != 0 ? " level " + n(level) + " of the" : std::string()) + " texture");
    }
    const FormatInfo& f = t.info();
    if (f.blockW > 1 && (x % f.blockW != 0 || y % f.blockH != 0 || (w % f.blockW != 0 && x + w != L.width) || (h % f.blockH != 0 && y + h != L.height))) {
        return refuse(why, "region " + n(w) + " x " + n(h) + " at (" + n(x) + ", " + n(y) + ") of a " + f.name + " texture: whole " + n(f.blockW) + " x " +
                               n(f.blockH) + " blocks (or up to the edge)");
    }
    uint64_t row = uint64_t(blocksAcross(f, w)) * f.bytesPerPixel;
    if (blocksDown(f, h) > 1 && bytesPerRow < row) {
        return refuse(why, "bytesPerRow " + n(bytesPerRow) + " is shorter than a row of " + n(w) + " pixels (" + n(row) + " bytes)");
    }
    return true;
}
}  // namespace

uint64_t Texture::depthPlaneBytes() const { return info_->depth ? depthBytes(*info_, desc_.width, desc_.height) : buffer_->length(); }
uint64_t Texture::stencilOffset() const { return info_->stencil ? depthPlaneBytes() : 0; }
uint64_t Texture::stencilPitch() const { return info_->stencil ? s8Pitch(desc_.width) : 0; }
uint64_t Texture::stencilPlaneBytes() const { return info_->stencil ? s8Bytes(desc_.width, desc_.height) : 0; }

TextureLevel Texture::level(uint32_t l) const {
    if (surface_ != 0 || desc_.mipLevels <= 1) return TextureLevel{0, pitch_, desc_.width, desc_.height};
    // (upstream 984e334ee) clamp past-the-end levels so callers asking before refusing never spin on 0xffffffff
    l = std::min(l, desc_.mipLevels - 1);
    if (info_->depth) return depthLevel(*info_, desc_.width, desc_.height, l);
    return textureLevel(*info_, desc_.width, desc_.height, desc_.mipLevels, l);
}

uint64_t pvrtcBytes(uint32_t w, uint32_t h, uint32_t bpp) {
    const uint32_t bw = bpp == 2 ? 8 : 4;
    return uint64_t(std::max<uint32_t>((w + bw - 1) / bw, 2)) * std::max<uint32_t>((h + 3) / 4, 2) * 8;
}

namespace {
// a block's place in PVRTC1's order: the bits of its x and y interleaved, y's lower, for as many bits as the smaller of
// the two counts has; the larger coordinate's remaining bits above them
uint32_t pvrtcTwiddle(uint32_t x, uint32_t y, uint32_t wb, uint32_t hb) {
    const uint32_t minDim = std::min(wb, hb);
    uint32_t idx = 0, shift = 0;
    for (uint32_t bit = 1; bit < minDim; bit <<= 1) {
        if (y & bit) idx |= 1u << shift;
        shift++;
        if (x & bit) idx |= 1u << shift;
        shift++;
    }
    const uint32_t rest = (wb > hb ? x : y) >> (shift / 2);
    return idx | (rest << shift);
}

// colour A (the word's low half) and B (its high half), as 5-bit red, green, blue and 4-bit alpha: an opaque colour
// (the top bit set) is RGB 554 for A, 555 for B; a translucent one ARGB 3443 for A, 3444 for B, widened the same way
void pvrtcColours(uint32_t c, int a[4], int b[4]) {
    if (c & 0x8000) {
        a[0] = (c >> 10) & 0x1f;
        a[1] = (c >> 5) & 0x1f;
        a[2] = (c & 0x1e) | ((c & 0x1e) >> 4);
        a[3] = 0xf;
    } else {
        a[0] = ((c >> 7) & 0x1e) | ((c >> 11) & 0x1);
        a[1] = ((c >> 3) & 0x1e) | ((c >> 7) & 0x1);
        a[2] = ((c << 1) & 0x1c) | ((c >> 2) & 0x3);
        a[3] = (c >> 11) & 0xe;
    }
    if (c & 0x80000000u) {
        b[0] = (c >> 26) & 0x1f;
        b[1] = (c >> 21) & 0x1f;
        b[2] = (c >> 16) & 0x1f;
        b[3] = 0xf;
    } else {
        b[0] = ((c >> 23) & 0x1e) | ((c >> 27) & 0x1);
        b[1] = ((c >> 19) & 0x1e) | ((c >> 23) & 0x1);
        b[2] = ((c >> 15) & 0x1e) | ((c >> 19) & 0x1);
        b[3] = (c >> 27) & 0xe;
    }
}
}  // namespace

// Each texel's two colours are its four nearest blocks' A and B weighted by where it lies between their centres (the
// texture wraps), and its own block's two bits a texel blend them: 0, 3/8, 5/8, 1 -- or, in a block whose colour word
// has bit 0 set (punch-through), 0, 1/2, 1/2 with alpha 0, and 1. At 2 bpp a block is 8 x 4 and one bit a texel picks
// A or B (its block's mode bit set: the texels between are read from their neighbours, approximated here by the
// texel's own bit). Written from the format's description; the probe's tests hold it to known blocks.
void decodePvrtc(const uint8_t* data, uint32_t w, uint32_t h, uint32_t bpp, uint8_t* rgba) {
    const uint32_t bw = bpp == 2 ? 8 : 4, bh = 4;
    const uint32_t wb = std::max<uint32_t>((w + bw - 1) / bw, 2), hb = std::max<uint32_t>((h + bh - 1) / bh, 2);
    auto word = [&](uint32_t bx, uint32_t by, int half) {
        const uint8_t* p = data + 8ull * pvrtcTwiddle(bx % wb, by % hb, wb, hb) + 4 * half;
        return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
    };
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            // the four blocks around the texel, by their centres, and its weights between them
            const int px = int(x) - int(bw / 2), py = int(y) - int(bh / 2);
            const int bx0 = px >= 0 ? px / int(bw) : (px - int(bw) + 1) / int(bw), by0 = py >= 0 ? py / int(bh) : (py - int(bh) + 1) / int(bh);
            const float fx = float(px - bx0 * int(bw)) / bw, fy = float(py - by0 * int(bh)) / bh;
            float A[4] = {0, 0, 0, 0}, B[4] = {0, 0, 0, 0};
            for (int k = 0; k < 4; k++) {
                const uint32_t qx = uint32_t(bx0 + (k & 1) + int(wb)) % wb, qy = uint32_t(by0 + (k >> 1) + int(hb)) % hb;
                const float wgt = ((k & 1) ? fx : 1 - fx) * ((k >> 1) ? fy : 1 - fy);
                int a[4], b[4];
                pvrtcColours(word(qx, qy, 1), a, b);
                for (int c = 0; c < 4; c++) {
                    A[c] += wgt * a[c];
                    B[c] += wgt * b[c];
                }
            }
            const uint32_t ox = x / bw, oy = y / bh;
            const uint32_t mod = word(ox, oy, 0), colour = word(ox, oy, 1);
            float m;
            bool clear = false;
            if (bpp == 2) {
                const uint32_t i = (y % bh) * bw + (x % bw);
                m = ((mod >> i) & 1) ? 1.0f : 0.0f;
            } else {
                const uint32_t i = (y % bh) * bw + (x % bw), v = (mod >> (2 * i)) & 3;
                if (colour & 1) {
                    m = v == 0 ? 0.0f : v == 3 ? 1.0f : 0.5f;
                    clear = v == 2;
                } else {
                    m = v == 0 ? 0.0f : v == 1 ? 3.0f / 8 : v == 2 ? 5.0f / 8 : 1.0f;
                }
            }
            uint8_t* out = rgba + (uint64_t(y) * w + x) * 4;
            for (int c = 0; c < 3; c++) {
                const float v = A[c] + (B[c] - A[c]) * m;   // 5 bits
                out[c] = uint8_t(std::lround(std::min(31.0f, std::max(0.0f, v)) * 255.0f / 31.0f));
            }
            const float al = A[3] + (B[3] - A[3]) * m;      // 4 bits
            out[3] = clear ? 0 : uint8_t(std::lround(std::min(15.0f, std::max(0.0f, al)) * 255.0f / 15.0f));
        }
    }
}

bool Texture::replace(uint32_t level, uint32_t x, uint32_t y, uint32_t w, uint32_t h, const void* bytes, uint64_t bytesPerRow, std::string* why) {
    if (staging_ != nullptr) {
        const bool ok = staging_->replace(level, x, y, w, h, bytes, bytesPerRow, why);
        if (ok) {
            stale_ = true;
            if (buffer_ != nullptr) buffer_->bumpWriteGen();
        }
        return ok;
    }
    if (ubwc_) return refuse(why, "a compressed render target: its pixels are the GPU's alone, in a layout this processor does not write");
    // (ws-hm-int6) HM_FLUSH_AFTER=lazy: a pending invalidate first (a partial-line write into a line cached before the
    // GPU wrote memory would put the stale rest of the line back over the GPU's bytes)
    if (surface_ != 0 && buffer_ != nullptr) buffer_->bo().cpuAccess();
    if (info_->pvrtcBpp != 0) {
        // PVRTC: the whole level, as Metal requires of it (its blocks are read by their neighbours' texels), decoded
        // into the RGBA8 this texture holds
        const TextureLevel L = this->level(level);
        if (level >= levels() || x != 0 || y != 0 || w != L.width || h != L.height) {
            return refuse(why, std::string("a ") + info_->name + " write of " + n(w) + " x " + n(h) + " at (" + n(x) + ", " + n(y) +
                                   "): PVRTC is written a whole level at a time");
        }
        std::vector<uint8_t> rgba(uint64_t(w) * h * 4);
        decodePvrtc(static_cast<const uint8_t*>(bytes), w, h, info_->pvrtcBpp, rgba.data());
        auto* dst = static_cast<uint8_t*>(contents()) + L.offset;
        for (uint32_t r = 0; r < h; r++) memcpy(dst + uint64_t(r) * L.pitch, rgba.data() + uint64_t(r) * w * 4, uint64_t(w) * 4);
        (void)bytesPerRow;
        if (buffer_ != nullptr) buffer_->bumpWriteGen();
        return true;
    }
    if (desc_.samples != 1) {
        return refuse(why, "a multisample texture's samples are the GPU's alone: resolve it into a texture of one sample first (Metal refuses this too)");
    }
    if (info_->depth) {
        return refuse(why, std::string("a ") + info_->name + " texture is tiled (TILE6_3): its bytes are not rows the CPU can address");
    }
    if (info_->twoPlane || info_->xr >= 5) {
        return refuse(why, std::string("a ") + info_->name + " texture is two planes of different sizes: write the surface's planes through the surface");
    }
    if (contents() == nullptr) {
        return refuse(why, "IOSurface " + n(surface_) + "'s memory is mapped nowhere in this process by the driver: write it through the surface");
    }
    if (!regionFits(*this, level, x, y, w, h, bytesPerRow, why)) {
        return false;
    }
    const TextureLevel L = this->level(level);
    // (in blocks for a block format: a row is a row of blocks, the caller's bytesPerRow too, as Metal has it)
    uint64_t row = uint64_t(blocksAcross(*info_, w)) * info_->bytesPerPixel;
    auto* dst = static_cast<uint8_t*>(contents()) + L.offset + uint64_t(y / info_->blockH) * L.pitch + uint64_t(x / info_->blockW) * info_->bytesPerPixel;
    auto* src = static_cast<const uint8_t*>(bytes);
    // one row at a time, in order: the mapping is write-combined, and a row is the longest run that is contiguous in both
    for (uint32_t r = 0; r < blocksDown(*info_, h); r++) {
        memcpy(dst + uint64_t(r) * L.pitch, src + uint64_t(r) * bytesPerRow, row);
    }
#if defined(__aarch64__)
    if (surface_ != 0) {
        for (uint32_t r = 0; r < blocksDown(*info_, h); r++) {
            uintptr_t a = reinterpret_cast<uintptr_t>(dst + uint64_t(r) * L.pitch) & ~uintptr_t(63);
            const uintptr_t end = reinterpret_cast<uintptr_t>(dst + uint64_t(r) * L.pitch) + row;
            for (; a < end; a += 64) __asm__ volatile("dc cvac, %0" ::"r"(a) : "memory");
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");   // (GPU-16) drain CPU WC store buffer / dc cvac before cross-thread GPU submit
#endif
    if (buffer_ != nullptr) buffer_->bumpWriteGen();
    return true;
}

bool Texture::read(uint32_t level, uint32_t x, uint32_t y, uint32_t w, uint32_t h, void* bytes, uint64_t bytesPerRow, std::string* why) const {
    if (staging_ != nullptr) return staging_->read(level, x, y, w, h, bytes, bytesPerRow, why);   // (the GPU never writes it: read-only usage)
    if (ubwc_) return refuse(why, "a compressed render target: its pixels are the GPU's alone, in a layout this processor does not read");
    if (desc_.samples != 1) {
        return refuse(why, "a multisample texture's samples are the GPU's alone: resolve it into a texture of one sample first (Metal refuses this too)");
    }
    if (info_->depth) {
        return refuse(why, std::string("a ") + info_->name + " texture is tiled (TILE6_3): its bytes are not rows the CPU can address");
    }
    if (info_->twoPlane || info_->xr >= 5) {
        return refuse(why, std::string("a ") + info_->name + " texture is two planes of different sizes: read the surface's planes through the surface");
    }
    if (contents() == nullptr) {
        return refuse(why, "IOSurface " + n(surface_) + "'s memory is mapped nowhere in this process by the driver: read it through the surface");
    }
    if (!regionFits(*this, level, x, y, w, h, bytesPerRow, why)) {
        return false;
    }
    if (surface_ != 0) buffer_->bo().cpuAccess();   // (ws-hm-int6) HM_FLUSH_AFTER=lazy: a pending invalidate first
    const TextureLevel L = this->level(level);
    uint64_t row = uint64_t(blocksAcross(*info_, w)) * info_->bytesPerPixel;
    auto* src = static_cast<const uint8_t*>(contents()) + L.offset + uint64_t(y / info_->blockH) * L.pitch + uint64_t(x / info_->blockW) * info_->bytesPerPixel;
    auto* dst = static_cast<uint8_t*>(bytes);
    for (uint32_t r = 0; r < blocksDown(*info_, h); r++) {
        memcpy(dst + uint64_t(r) * bytesPerRow, src + uint64_t(r) * L.pitch, row);
    }
    return true;
}

uint64_t Texture::sliceBytes() const {
    if (desc_.type != TextureType::k3D && desc_.type != TextureType::k2DArray && desc_.type != TextureType::kCube &&
        desc_.type != TextureType::k1DArray && desc_.type != TextureType::kCubeArray) {
        return 0;
    }
    if (layerPitch_ != 0) return layerPitch_;
    if (info_->depth) return depthBytes(*info_, desc_.width, desc_.height);   // a depth array's layer: a tiled plane
    if (desc_.mipLevels > 1 && desc_.type != TextureType::k3D) return textureBytes(*info_, desc_.width, desc_.height, desc_.mipLevels);
    return (uint64_t(blocksDown(*info_, desc_.height)) * pitch_ + 4095) / 4096 * 4096;
}

namespace {
bool slicesFit(const Texture& t, uint32_t x, uint32_t y, uint32_t z, uint32_t w, uint32_t h, uint32_t d, uint64_t bytesPerRow, uint64_t bytesPerImage,
               std::string* why) {
    if (t.type() != TextureType::k3D && t.type() != TextureType::k2DArray && t.type() != TextureType::kCube && t.type() != TextureType::k1DArray &&
        t.type() != TextureType::kCubeArray) {
        return refuse(why, "slices of a texture that is not 3D, a 2D array or a cube");
    }
    if (t.contents() == nullptr) return refuse(why, "the texture's memory is mapped nowhere in this process");
    if (uint64_t(z) + d > t.depth() || d == 0) {
        return refuse(why, n(d) + " slices from " + n(z) + " of a " + (t.type() == TextureType::k3D ? "3D texture " : "2D array ") + n(t.depth()) +
                               (t.type() == TextureType::k3D ? " deep" : " layers"));
    }
    if (d > 1 && bytesPerImage < bytesPerRow * h) {
        return refuse(why, "bytesPerImage " + n(bytesPerImage) + " is shorter than an image of " + n(h) + " rows of " + n(bytesPerRow) + " bytes");
    }
    (void)x, (void)y, (void)w;
    return true;
}
}  // namespace

bool Texture::replaceSlices(uint32_t level, uint32_t x, uint32_t y, uint32_t z, uint32_t w, uint32_t h, uint32_t d, const void* bytes,
                            uint64_t bytesPerRow, uint64_t bytesPerImage, std::string* why) {
    if (!slicesFit(*this, x, y, z, w, h, d, bytesPerRow, bytesPerImage, why) || !regionFits(*this, level, x, y, w, h, bytesPerRow, why)) return false;
    const TextureLevel L = this->level(level);
    const uint64_t row = uint64_t(w) * info_->bytesPerPixel;
    for (uint32_t s = 0; s < d; s++) {
        auto* dst = static_cast<uint8_t*>(contents()) + L.offset + (uint64_t(z) + s) * sliceBytes() + uint64_t(y) * L.pitch + uint64_t(x) * info_->bytesPerPixel;
        auto* src = static_cast<const uint8_t*>(bytes) + uint64_t(s) * bytesPerImage;
        for (uint32_t r = 0; r < h; r++) {
            memcpy(dst + uint64_t(r) * L.pitch, src + uint64_t(r) * bytesPerRow, row);
#if defined(__aarch64__)
            if (surface_ != 0) {
                uintptr_t a = reinterpret_cast<uintptr_t>(dst + uint64_t(r) * L.pitch) & ~uintptr_t(63);
                const uintptr_t end = reinterpret_cast<uintptr_t>(dst + uint64_t(r) * L.pitch) + row;
                for (; a < end; a += 64) __asm__ volatile("dc cvac, %0" ::"r"(a) : "memory");
            }
#endif
        }
    }
#if defined(__aarch64__)
    __asm__ volatile("dsb sy" ::: "memory");   // (GPU-16) drain CPU WC store buffer / dc cvac before cross-thread GPU submit
#endif
    if (buffer_ != nullptr) buffer_->bumpWriteGen();
    return true;
}

bool Texture::sourceBytes(uint32_t w, uint32_t h, uint32_t d, uint64_t bytesPerRow, uint64_t bytesPerImage, uint64_t* out) const {
    *out = 0;
    if (d == 0 && staging_ != nullptr) return staging_->sourceBytes(w, h, d, bytesPerRow, bytesPerImage, out);
    if (w == 0 || h == 0) return true;
    if (d == 0 && info_->pvrtcBpp != 0) {
        const uint32_t bw = info_->pvrtcBpp == 2 ? 8 : 4, bh = 4;
        const uint32_t wb = std::max<uint32_t>((w + bw - 1) / bw, 2), hb = std::max<uint32_t>((h + bh - 1) / bh, 2);
        uint64_t last = 0;
        for (uint32_t by = 0; by < hb; by++) {
            for (uint32_t bx = 0; bx < wb; bx++) last = std::max<uint64_t>(last, pvrtcTwiddle(bx, by, wb, hb));
        }
        *out = 8 * (last + 1);
        return true;
    }
    const uint64_t rows = d == 0 ? blocksDown(*info_, h) : h;
    const uint64_t row = d == 0 ? uint64_t(blocksAcross(*info_, w)) * info_->bytesPerPixel : uint64_t(w) * info_->bytesPerPixel;
    uint64_t images = 0, lines = 0;
    return !__builtin_mul_overflow(uint64_t(d == 0 ? 0 : d - 1), bytesPerImage, &images) && !__builtin_mul_overflow(rows - 1, bytesPerRow, &lines) &&
           !__builtin_add_overflow(images, lines, out) && !__builtin_add_overflow(*out, row, out);
}

bool Texture::readSlices(uint32_t level, uint32_t x, uint32_t y, uint32_t z, uint32_t w, uint32_t h, uint32_t d, void* bytes, uint64_t bytesPerRow,
                         uint64_t bytesPerImage, std::string* why) const {
    if (!slicesFit(*this, x, y, z, w, h, d, bytesPerRow, bytesPerImage, why) || !regionFits(*this, level, x, y, w, h, bytesPerRow, why)) return false;
    const TextureLevel L = this->level(level);
    const uint64_t row = uint64_t(w) * info_->bytesPerPixel;
    for (uint32_t s = 0; s < d; s++) {
        const auto* src = static_cast<const uint8_t*>(contents()) + L.offset + (uint64_t(z) + s) * sliceBytes() + uint64_t(y) * L.pitch +
                          uint64_t(x) * info_->bytesPerPixel;
        auto* dst = static_cast<uint8_t*>(bytes) + uint64_t(s) * bytesPerImage;
        for (uint32_t r = 0; r < h; r++) memcpy(dst + uint64_t(r) * bytesPerRow, src + uint64_t(r) * L.pitch, row);
    }
    return true;
}

a6xx::TexConst Texture::sampledDescriptor() const {
    if (sampledDescReady_.load(std::memory_order_acquire)) return sampledDesc_;
    // PITCHALIGN = log2(pitch alignment / 64) = log2(cpp) for the pitch texturePitch chose (fd6_layout.c:194-201, fd6_view.c:244);
    // a surface's rows carry the alignment their pitch has, wrapSurface worked it out
    // (redfin hm-int5) a Depth16Unorm's layout has fdl6's tiled pitchalign 2 (texturePitch), so its PITCHALIGN is 2
    const uint32_t ownAlign = info_->depth && info_->bytesPerPixel == 2 && desc_.samples == 1 && depth16On() ? 2u : log2u(info_->bytesPerPixel);
    a6xx::TexConst d = texture2d(gpuAddress(), desc_.width, desc_.height, uint32_t(pitch_), pitchAlign_ != ~0u ? pitchAlign_ : ownAlign,
                                 info_->fmt6, info_->swap, info_->hasAlpha, info_->srgb, desc_.mipLevels, desc_.mipLevels > 1 ? buffer_->length() : 0);
    if (desc_.type == TextureType::k1D) {
        d.dword[2] = (d.dword[2] & ~A6XX_TEX_CONST_2_TYPE__MASK) | A6XX_TEX_CONST_2_TYPE(A6XX_TEX_1D);
    }
    if (desc_.type == TextureType::k3D) {
        // fdl6_view_init's 3D view (fd6_view.c:172-177, 247-249, 308-310): DEPTH the slices, ARRAY_PITCH one slice, and
        // MIN_LAYERSZ the last level's slice -- the one level's here
        d.dword[2] = (d.dword[2] & ~A6XX_TEX_CONST_2_TYPE__MASK) | A6XX_TEX_CONST_2_TYPE(A6XX_TEX_3D);
        d.dword[3] = A6XX_TEX_CONST_3_ARRAY_PITCH(uint32_t(sliceBytes())) | A6XX_TEX_CONST_3_MIN_LAYERSZ(uint32_t(sliceBytes()));
        d.dword[5] = (d.dword[5] & ~A6XX_TEX_CONST_5_DEPTH__MASK) | A6XX_TEX_CONST_5_DEPTH(desc_.depth);
    }
    if (desc_.type == TextureType::kCube || desc_.type == TextureType::kCubeArray) {
        // a cube view (fd6_view.c:178-182, 247-249): TYPE CUBE, DEPTH the layers over 6 (the cubes), ARRAY_PITCH one face
        d.dword[2] = (d.dword[2] & ~A6XX_TEX_CONST_2_TYPE__MASK) | A6XX_TEX_CONST_2_TYPE(A6XX_TEX_CUBE);
        d.dword[3] = A6XX_TEX_CONST_3_ARRAY_PITCH(uint32_t(sliceBytes()));
        d.dword[5] = (d.dword[5] & ~A6XX_TEX_CONST_5_DEPTH__MASK) | A6XX_TEX_CONST_5_DEPTH(desc_.depth / 6);
    }
    if (desc_.type == TextureType::k2DArray || desc_.type == TextureType::k1DArray) {
        // an array view (fd6_view.c:172-177, 247-249): TYPE 2D (1D for a 1D array), DEPTH the layers, ARRAY_PITCH one layer
        if (desc_.type == TextureType::k1DArray) d.dword[2] = (d.dword[2] & ~A6XX_TEX_CONST_2_TYPE__MASK) | A6XX_TEX_CONST_2_TYPE(A6XX_TEX_1D);
        d.dword[3] = A6XX_TEX_CONST_3_ARRAY_PITCH(uint32_t(sliceBytes()));
        d.dword[5] = (d.dword[5] & ~A6XX_TEX_CONST_5_DEPTH__MASK) | A6XX_TEX_CONST_5_DEPTH(desc_.depth);
    }
    if (desc_.samples > 1) {
        // a multisample texture read by sample (texture2d_ms, ir3's isam for txf_ms): the pixels' size, the layout's pitch
        // (the samples side by side) and SAMPLES the log2 of the count (fdl6_view_init: A6XX_TEX_CONST_0_SAMPLES)
        d.dword[0] = (d.dword[0] & ~A6XX_TEX_CONST_0_SAMPLES__MASK) |
                     A6XX_TEX_CONST_0_SAMPLES(desc_.samples == 4 ? MSAA_FOUR : MSAA_TWO);
    }
    if (ubwc_) ubwcDescriptor(d);
    if (info_->depth) {
        // the depth plane as the TP reads it (fdl6_view_init over a depth layout): TILE6_3, and TILE_ALL since every level
        // of a depth layout is tiled (fd6_layout.c:157-164 "Linear D/S is not supported by HW"); FMT6_32_FLOAT, the depth
        // in the first component, as fd6_format_texture gives Z32_FLOAT. Its pitch is the layout's (PITCHALIGN log2(cpp)
        // for cpp 4, fdl6_tile_alignment)
        d.dword[0] = (d.dword[0] & ~(A6XX_TEX_CONST_0_TILE_MODE__MASK | A6XX_TEX_CONST_0_MIPLVLS__MASK)) | A6XX_TEX_CONST_0_TILE_MODE(TILE6_3);   // level 0 alone (depthLevel)
        d.dword[3] |= A6XX_TEX_CONST_3_TILE_ALL;
    }
    if (info_->twoPlane) {
        // the second plane as fdl6_view_init gives it (fd6_view.c:255-289): its pitch over MIN_LOD_CLAMP's dword and its
        // address in dwords 7 and 8; MIPLVLS bits carry chroma siting (fd6_view.c:258-263)
        if ((yc_.chromaLoc & 1u) != 0) d.dword[0] |= A6XX_TEX_CONST_0_CHROMA_MIDPOINT_X;
        if ((yc_.chromaLoc & 2u) != 0) d.dword[0] |= A6XX_TEX_CONST_0_CHROMA_MIDPOINT_Y;
        const uint64_t chroma = buffer_->gpuAddress() + chroma_.offset;
        d.dword[6] = A6XX_TEX_CONST_6_PLANE_PITCH(chroma_.rowBytes);
        d.dword[7] = uint32_t(chroma);
        d.dword[8] = uint32_t(chroma >> 32);
    }
    d.dword[0] = swizzleWord(d.dword[0]);
    if (buffer_ != nullptr) {
        sampledDesc_ = d;
        sampledDescReady_.store(true, std::memory_order_release);
    }
    return d;
}

void Texture::ubwcDescriptor(a6xx::TexConst& d) const {
    using namespace a6xx;
    // a UBWC texture (fdl6_view_init, fd6_view.c:251-306): TILE6_3, TILE_ALL (fdl6_layout sets it for UBWC on a
    // chip without has_ubwc_linear_mipmap_fallback), and the flag buffer's address, pitch, layer and blocks
    // (a tiled layout holds every 8-bit format in WZYX order: fd6_texture_swap gives WZYX for one that is not linear,
    // and the 2D copy that fills it from the linear rows reorders a BGRA texture's bytes so)
    d.dword[0] = (d.dword[0] & ~(A6XX_TEX_CONST_0_TILE_MODE__MASK | A6XX_TEX_CONST_0_SWAP__MASK)) | A6XX_TEX_CONST_0_TILE_MODE(TILE6_3) |
                 A6XX_TEX_CONST_0_SWAP(WZYX);
    d.dword[3] |= A6XX_TEX_CONST_3_TILE_ALL | A6XX_TEX_CONST_3_FLAG;
    const uint64_t flags = flagAddress();
    d.dword[7] = uint32_t(flags);
    d.dword[8] = uint32_t(flags >> 32);
    d.dword[9] |= A6XX_TEX_CONST_9_FLAG_BUFFER_ARRAY_PITCH(ubwcLayerSize_ >> 2);
    d.dword[10] |= A6XX_TEX_CONST_10_FLAG_BUFFER_PITCH(ubwcPitch_) | A6XX_TEX_CONST_10_FLAG_BUFFER_LOGW(ubwcLogW_) |
                   A6XX_TEX_CONST_10_FLAG_BUFFER_LOGH(ubwcLogH_);
}

a6xx::TexConst Texture::levelDescriptor(uint32_t level) const {
    const TextureLevel L = this->level(level);
    a6xx::TexConst d = texture2d(levelAddress(level), L.width, L.height, uint32_t(L.pitch), pitchAlign_ != ~0u ? pitchAlign_ : log2u(info_->bytesPerPixel),
                                 info_->fmt6, info_->swap, info_->hasAlpha, info_->srgb);
    // (redfin hmv3) a compressed render target (HM_UBWC_RT) read by a framebuffer fetch in sysmem: its tiles and flag
    // buffer, as sampledDescriptor gives them -- this descriptor took it as linear rows, so a fetching draw read the
    // compressed bytes as pixels (the likely cause of hmt4's whitish-green dock and search-pill material under
    // HM_UBWC_RT=1, a blend CoreAnimation does by fetch). One level is all a compressed texture has.
    if (ubwc_ && level == 0) ubwcDescriptor(d);
    d.dword[0] = swizzleWord(d.dword[0]);
    return d;
}

uint32_t Texture::swizzleWord(uint32_t dword0) const {
    using namespace a6xx;
    if (swizzle_[0] == 2 && swizzle_[1] == 3 && swizzle_[2] == 4 && swizzle_[3] == 5) return dword0;
    // what each of SWIZ_X..W reads now (the format's: X, Y, Z, and W or ONE), then each channel of the view its
    // Metal component's: zero, one, or the field that component already reads
    uint32_t now[4], out = 0;
    for (int c = 0; c < 4; c++) now[c] = (dword0 >> (A6XX_TEX_CONST_0_SWIZ_X__SHIFT + 3 * c)) & 7;
    for (int c = 0; c < 4; c++) {
        const uint8_t s = swizzle_[c];
        const uint32_t v = s == 0 ? uint32_t(A6XX_TEX_ZERO) : s == 1 ? uint32_t(A6XX_TEX_ONE) : now[s - 2];
        out |= v << (A6XX_TEX_CONST_0_SWIZ_X__SHIFT + 3 * c);
    }
    const uint32_t fields = A6XX_TEX_CONST_0_SWIZ_X__MASK | A6XX_TEX_CONST_0_SWIZ_Y__MASK | A6XX_TEX_CONST_0_SWIZ_Z__MASK | A6XX_TEX_CONST_0_SWIZ_W__MASK;
    return (dword0 & ~fields) | out;
}

std::shared_ptr<Texture> Texture::swizzled(const std::shared_ptr<Texture>& texture, const uint8_t swizzle[4], std::string* why) {
    if (texture->staging_ != nullptr) return swizzled(texture->staging_, swizzle, why);
    const Texture& p = *texture;
    for (int c = 0; c < 4; c++) {
        if (swizzle[c] > 5) {
            refuse(why, "a swizzle component of " + n(swizzle[c]) + ": MTLTextureSwizzle runs from zero (0) to alpha (5)");
            return nullptr;
        }
    }
    if (p.ycbcrLowerMode_ != 0 && !(swizzle[0] == 2 && swizzle[1] == 3 && swizzle[2] == 4 && swizzle[3] == 5)) {
        refuse(why, "a non-identity swizzle on an in-place YCbCr texture is not served (falls back to decoded copy)");
        return nullptr;
    }
    std::shared_ptr<Texture> t = adopt(new Texture(p.buffer_, p.desc_, p.info_, p.pitch_, p.offset_, p.pitchAlign_, p.surface_));
    t->chroma_ = p.chroma_;
    t->yc_ = p.yc_;   // (ws-hm-planes) a swizzled two-plane YCbCr texture (Metal's descriptor swizzle) is decoded as its parent
    t->ycbcrLowerMode_ = p.ycbcrLowerMode_;
    t->p010Chroma_ = p.p010Chroma_;
    t->layerPitch_ = p.layerPitch_;
    t->takeUbwc(p);   // (redfin hmv2: a compressed render target's swizzled view reads it compressed too)
    // over the parent's: a component naming red reads what the parent's red reads
    for (int c = 0; c < 4; c++) t->swizzle_[c] = swizzle[c] < 2 ? swizzle[c] : p.swizzle_[swizzle[c] - 2];
    return t;
}

a6xx::TexConst Texture::storageDescriptor() const {
    a6xx::TexConst d = image2d(gpuAddress(), desc_.width, desc_.height, uint32_t(pitch_), info_->fmt6, info_->swap, info_->hasAlpha, info_->srgb);
    if (desc_.type == TextureType::k2DArray || desc_.type == TextureType::k3D || desc_.type == TextureType::kCube) {
        // fdl6_view_init's storage view (fd6_view.c:172-182, 390-395): ir3 addresses every layered image as 3D (stib.3d,
        // the layer as z), so what tells the TP where layer z lies is ARRAY_PITCH, and DEPTH bounds it. A cube is stored
        // as the 2D array of its six faces (fdl6_tex_type with storage); a 3D view keeps TYPE 3D and MIN_LAYERSZ as the
        // sampled view does
        const bool is3d = desc_.type == TextureType::k3D;
        d.dword[2] = (d.dword[2] & ~A6XX_TEX_CONST_2_TYPE__MASK) | A6XX_TEX_CONST_2_TYPE(is3d ? A6XX_TEX_3D : A6XX_TEX_2D);
        d.dword[3] = A6XX_TEX_CONST_3_ARRAY_PITCH(uint32_t(sliceBytes())) | (is3d ? A6XX_TEX_CONST_3_MIN_LAYERSZ(uint32_t(sliceBytes())) : 0u);
        d.dword[5] = (d.dword[5] & ~A6XX_TEX_CONST_5_DEPTH__MASK) | A6XX_TEX_CONST_5_DEPTH(desc_.depth);
    }
    if (desc_.type == TextureType::k1DArray) {
        // ir3 addresses an image by as many coordinates as it has (ir3_get_image_coords): a 1D array's are (x, layer),
        // a 2D store, so the view is the 2D image whose rows are the layers -- each one row, a slice apart
        d = image2d(gpuAddress(), desc_.width, desc_.depth, uint32_t(sliceBytes()), info_->fmt6, info_->swap, info_->hasAlpha, info_->srgb);
    }
    return d;
}

bool Texture::isShaped(const KernelTexture& t) const {
    switch (desc_.type) {
    case TextureType::k1D: return t.dim == kTexDim1D && !t.isArray;
    case TextureType::k2D: return t.dim == kTexDim2D && !t.isArray;
    case TextureType::k2DArray: return t.dim == kTexDim2D && t.isArray;
    case TextureType::k3D: return t.dim == kTexDim3D;
    case TextureType::kCube: return t.dim == kTexDimCube && !t.isArray;
    case TextureType::k2DMultisample: return t.dim == kTexDimMS && !t.isArray;
    case TextureType::k1DArray: return t.dim == kTexDim1D && t.isArray;
    case TextureType::kCubeArray: return t.dim == kTexDimCube && t.isArray;
    }
    return false;
}

bool ubwcDisplayOn();   // (redfin ws-hm-ubwc3) below

std::shared_ptr<Texture> Texture::wrapSurface(Gpu& gpu, uint32_t surfaceId, const TextureDesc& desc, std::string* why, const SurfacePlane* chroma) {
    const FormatInfo* info = formatInfo(desc.format);
    if (info == nullptr || desc.type != TextureType::k2D) {
        refuse(why, "a texture over IOSurface " + n(surfaceId) + " of type " + n(uint32_t(desc.type)) + " and pixel format " + n(uint32_t(desc.format)) +
                        ": a 2D texture of one of the served colour formats is what a surface takes");
        return nullptr;
    }
    if (info->depth) {
        refuse(why, std::string("a ") + info->name + " texture over an IOSurface: a depth texture is tiled, a surface's rows are linear");
        return nullptr;
    }
    if (info->blockW > 1) {
        refuse(why, std::string("a ") + info->name + " texture over an IOSurface: a compressed format is a texture of its own (-replaceRegion: fills it)");
        return nullptr;
    }
    if ((desc.usage & ~(kTextureUsageRead | kTextureUsageWrite | kTextureUsageRenderTarget)) != 0) {
        refuse(why, "texture usage " + n(desc.usage) + " has bits other than shader read (1), shader write (2) and render target (4): not served");
        return nullptr;
    }
    SurfaceInfo s;
    std::shared_ptr<Buffer> buffer = surfaceBuffer(gpu, surfaceId, &s, why);
    if (buffer == nullptr) {
        return nullptr;
    }
    // (upstream 3eafdc21d) surfaceBuffer keeps the last buffers wrapped for the next wrap: one whose texture is refused here is not kept
    struct KeptIfWrapped {
        Gpu& gpu;
        std::shared_ptr<Buffer> buffer;
        bool wrapped = false;
        ~KeptIfWrapped() {
            if (!wrapped) forgetSurfaceBuffer(&gpu, buffer);
        }
    } kept{gpu, buffer};
    const std::string name = "IOSurface " + n(surfaceId);
    // (redfin ws-hm-ubwc) a surface the kernel made compressed (a UBWC scanout surface: kHakiosSurfaceUbwc answers its
    // layout) is drawn into and sampled as a compressed render target over the surface's own memory, under
    // HM_UBWC_DISPLAY=1; under 0 (the default) it is refused by name, since linear rows drawn into it would be scanned
    // out through flags that say otherwise. A transport or kernel that does not answer leaves every surface linear.
    {
        HakiosSurfaceUbwc u{};
        // (redfin ws-hm-ubwc3) asked only under HM_UBWC_DISPLAY=1: the redfin kernel (1111) turns a UBWC-ready display
        // surface compressed for the display engine when its metadata is asked, so a client that would refuse it must
        // not ask (it then stays a linear surface, scanned out linear)
        if (!info->twoPlane && ubwcDisplayOn() && gpu.surfaceUbwc(surfaceId, &u) == 0) {
            std::shared_ptr<Texture> t = wrapUbwcSurface(gpu, std::move(buffer), s, u, name, desc, info, surfaceId, why);
            kept.wrapped = t != nullptr;
            return t;
        }
    }
    if (info->twoPlane) {
        std::shared_ptr<Texture> t = wrapTwoPlanes(std::move(buffer), s, name, desc, info, chroma, why);
        if (t != nullptr) t->surface_ = surfaceId;
        kept.wrapped = t != nullptr;
        return t;
    }
    // (redfin hmv4) a 'b3a8' surface (CoreAnimation's deep layer: BGRA plane + A8 plane, Metal's RGB10A8_2P_XR10 550) read
    // as BGRA8 over its first plane, the alpha plane left out, as SweetMetal2 serves it (HM_XR10=0 asks for that format)
    // (ws-hm-alib) and as BGR10_XR (or its _sRGB twin) over that plane: what the plug-in serves for Metal's
    // RGB10A8_2P_XR10 under HM_CA_B3A8 (CoreAnimation's deep snapshots: the App Library's backdrop), the codes decoded
    // for a draw and written back after one, as over a 'w30r' surface; the alpha plane is not read (alpha 1)
    const bool b3a8 = (s.pixelFormat == 0x62336138u || s.pixelFormat == 0x26623338u) && s.planes == 2 && info->bytesPerPixel == 4 &&
                      (info->xr == 0 || info->xr == 1 || info->xr == 2 || info->xr >= 5);
    if (info->xr >= 5 && (!b3a8 || chroma == nullptr || chroma->rowBytes < desc.width ||
                          chroma->offset + uint64_t(chroma->rowBytes) * desc.height > s.size)) {
        refuse(why, std::string("a ") + info->name + " texture over " + name + ": expects a two-plane 'b3a8' surface with a valid A8 plane 1");
        return nullptr;
    }
    if (s.planes > 1 && !b3a8) {
        refuse(why, name + " has " + n(s.planes) + " planes: a single-plane surface is what is served");
        return nullptr;
    }
    if (desc.width == 0 || desc.height == 0 || desc.width > s.width || desc.height > s.height) {
        refuse(why, "a " + n(desc.width) + " x " + n(desc.height) + " texture over the " + n(s.width) + " x " + n(s.height) + " " + name);
        return nullptr;
    }
    // the FourCC of the surface against the format, by the bytes a pixel each names: a texture of any colour format of
    // that size reads over it, its bytes as they are, as an Apple GPU reads them -- a 'BGRA' surface as RGBA8Unorm has
    // red and blue the other way round, which is what the caller asked for (MPS in mediaserverd reads CoreVideo's
    // buffers so, 'L00h' as R16Float among them). CoreAnimation's masks are 'LA08' (luminance and alpha, a byte each)
    // and 'L008'. A FourCC not in this list is refused by name.
    struct FourCC { uint32_t code; uint32_t bytes; };
    static const FourCC kFourCCs[] = {
        {0x42475241u, 4},   // 'BGRA'
        {0x52474241u, 4},   // 'RGBA'
        {0x4c413038u, 2},   // 'LA08'
        {0x4c303038u, 1},   // 'L008'
        {0x4c303068u, 2},   // 'L00h': one half
        {0x4c303066u, 4},   // 'L00f': one float
        {0x32433068u, 4},   // '2C0h': two halves
        {0x32433066u, 8},   // '2C0f': two floats
        {0x52476841u, 8},   // 'RGhA': four halves
        {0x52476641u, 16},  // 'RGfA': four floats
        {0x77333072u, 4},   // 'w30r': BGR10_XR (redfin hmv2)
        {0x26773461u, 8},   // '&w4a': BGRA10_XR (redfin hmv2)
        {0x62336138u, 4},   // 'b3a8': its BGRA plane (redfin hmv4)
        {0x26623338u, 4},   // '&b38': compressed/variant b3a8 FourCC (ws-hm-alib)
    };
    uint32_t surfaceBytes = 0;
    for (const FourCC& f : kFourCCs) {
        if (f.code == s.pixelFormat) surfaceBytes = f.bytes;
    }
    // A texture of a wider format names the same bytes as fewer, wider pixels: the live wallpaper's kernels write a
    // 'BGRA' surface through RGBA32Uint, four pixels a texel, a width of a quarter. That is the surface's rows as they
    // are too, so what is asked is that the texture's row fits the surface's, not that the two sizes match.
    const bool plainColour = info->blockW == 1 && !info->depth && !info->twoPlane;
    const bool rowFits = uint64_t(desc.width) * info->bytesPerPixel <= uint64_t(s.width) * surfaceBytes;
    if (s.pixelFormat != 0 && !(surfaceBytes != 0 && plainColour && (info->bytesPerPixel == surfaceBytes || (info->bytesPerPixel > surfaceBytes && rowFits)))) {
        refuse(why, name + "'s pixel format " + n(s.pixelFormat) + " is not " + info->name + "'s: a surface is read in a colour format of the bytes a "
                        "pixel its FourCC names ('BGRA' and 'RGBA' 4, 'LA08' and 'L00h' 2, 'L008' 1, 'L00f' 4, 'RGhA' 8, 'RGfA' 16 ...)");
        return nullptr;
    }
    // the rows: RB_MRT_PITCH and TEX_CONST_2's pitch are in 64-byte units and the RB/TP want the start 64-aligned
    // (fd6_layout.c's linear base_align); rows as long as the width
    if (s.rowBytes % 64 != 0 || s.offset % 64 != 0 || uint64_t(s.rowBytes) < uint64_t(desc.width) * info->bytesPerPixel ||
        uint64_t(s.offset) + uint64_t(s.rowBytes) * desc.height > s.size) {
        refuse(why, name + "'s rows of " + n(s.rowBytes) + " bytes from offset " + n(s.offset) + " in its " + n(s.size) +
                        " bytes: the GPU wants a pitch and a start that are multiples of 64 bytes, rows that hold the width, and the rows inside the surface");
        return nullptr;
    }
    // TEX_CONST_2.PITCHALIGN: the largest k up to log2(cpp) with the pitch a multiple of 64 << k
    uint32_t pitchAlign = 0;
    while (pitchAlign < log2u(info->bytesPerPixel) && s.rowBytes % (64u << (pitchAlign + 1)) == 0) pitchAlign++;
    std::shared_ptr<Texture> t = adopt(new Texture(std::move(buffer), desc, info, s.rowBytes, s.offset, pitchAlign, surfaceId));
    if (t != nullptr) {   // (redfin hm-int5) the surface's own size: an extended-range companion is the surface's (xrTarget)
        t->surfaceW_ = s.width;
        t->surfaceH_ = s.height;
        if (info->xr >= 5 && chroma != nullptr) t->chroma_ = *chroma;
        kept.wrapped = true;
    }
    return t;
}

// (ws-hm-planes) one plane of a multi-plane surface as a linear texture over that plane's rows (texture.hpp)
std::shared_ptr<Texture> Texture::wrapSurfacePlane(Gpu& gpu, uint32_t surfaceId, uint32_t plane, const TextureDesc& desc, const PlaneRows& p,
                                                   std::string* why) {
    const FormatInfo* info = formatInfo(desc.format);
    const std::string asked = "a texture over plane " + n(plane) + " of IOSurface " + n(surfaceId);
    if (info == nullptr || desc.type != TextureType::k2D || info->depth || info->blockW > 1 || info->twoPlane || desc.mipLevels != 1 ||
        desc.samples != 1) {
        refuse(why, asked + " of pixel format " + n(uint32_t(desc.format)) + ": one level of a 2D uncompressed colour format is what a plane takes");
        return nullptr;
    }
    if ((desc.usage & ~(kTextureUsageRead | kTextureUsageWrite | kTextureUsageRenderTarget)) != 0) {
        refuse(why, asked + ": texture usage " + n(desc.usage) + " has bits other than shader read (1), shader write (2) and render target (4)");
        return nullptr;
    }
    SurfaceInfo s;
    std::shared_ptr<Buffer> buffer = surfaceBuffer(gpu, surfaceId, &s, why);
    if (buffer == nullptr) {
        return nullptr;
    }
    struct KeptIfWrapped {
        Gpu& gpu;
        std::shared_ptr<Buffer> buffer;
        bool wrapped = false;
        ~KeptIfWrapped() { if (!wrapped) forgetSurfaceBuffer(&gpu, buffer); }
    } kept{gpu, buffer};
    if (s.planes < 2 || plane >= s.planes) {
        refuse(why, asked + " of " + n(s.planes) + " plane(s): a plane of a multi-plane surface is what this takes");
        return nullptr;
    }
    const uint64_t rowUsed = uint64_t(desc.width) * info->bytesPerPixel;
    if (desc.width == 0 || desc.height == 0 || p.bytesPerElement == 0 || rowUsed > uint64_t(p.width) * p.bytesPerElement || rowUsed > p.rowBytes ||
        desc.height > p.height) {
        refuse(why, "a " + n(desc.width) + " x " + n(desc.height) + " " + info->name + " " + asked + " (" + n(p.width) + " x " + n(p.height) + ", " +
                        n(p.bytesPerElement) + " bytes an element, rows of " + n(p.rowBytes) + "): the texture's rows must fit the plane's");
        return nullptr;
    }
    // the rows where they lie: RB_MRT_PITCH and TEX_CONST_2's pitch in 64-byte units, the start 64-aligned (fd6_layout.c's
    // linear base_align), as for a whole surface (wrapSurface); the plane's rows inside the surface's memory
    if (p.rowBytes % 64 != 0 || p.offset % 64 != 0 || p.offset + uint64_t(p.rowBytes) * desc.height > s.size) {
        refuse(why, asked + ": rows of " + n(p.rowBytes) + " bytes from offset " + n(p.offset) + " in its " + n(s.size) +
                        " bytes: the GPU wants a pitch and a start that are multiples of 64 bytes, and the rows inside the surface");
        return nullptr;
    }
    // TEX_CONST_2.PITCHALIGN: the largest k up to log2(cpp) with the pitch a multiple of 64 << k (as wrapSurface)
    uint32_t pitchAlign = 0;
    while (pitchAlign < log2u(info->bytesPerPixel) && p.rowBytes % (64u << (pitchAlign + 1)) == 0) pitchAlign++;
    kept.wrapped = true;
    return adopt(new Texture(std::move(buffer), desc, info, p.rowBytes, p.offset, pitchAlign, surfaceId));
}

// (redfin ws-hm-ubwc) HM_UBWC_DISPLAY: 0 (default) a UBWC surface is refused; 1 it is drawn compressed
bool ubwcDisplayOn() {
#ifdef __APPLE__
    static const bool on = [] { const char* e = getenv("HM_UBWC_DISPLAY"); return e != nullptr && atoi(e) != 0; }();
    return on;
#else
    const char* e = getenv("HM_UBWC_DISPLAY");
    return e != nullptr && atoi(e) != 0;
#endif
}

// (redfin ws-hm-ubwc) a UBWC surface (wrapSurface): the kernel's layout checked against the one fdl6 gives this chip for
// the surface's size -- the GPU and the display engine read the same planes only if they agree on every pitch and
// offset -- then a compressed texture over the surface's memory: the flag plane at META, the colour plane at DATA.
// One level of 2D, single-sampled, the whole surface, RGBA8-sized ('BGRA' or 'RGBA'), not shader-written; the same
// highest bank bit as the GPU's (the MDP must decode with the swizzle the GPU encoded with).
std::shared_ptr<Texture> Texture::wrapUbwcSurface(Gpu& gpu, std::shared_ptr<Buffer> buffer, const SurfaceInfo& s, const HakiosSurfaceUbwc& u,
                                                  const std::string& name, const TextureDesc& desc, const FormatInfo* info, uint32_t surfaceId,
                                                  std::string* why) {
    if (!ubwcDisplayOn()) {
        refuse(why, name + " is UBWC-compressed (the kernel's layout, UBWC " + n(u.version) + ") and HM_UBWC_DISPLAY is 0: rows drawn linear "
                    "into it would be scanned out through flags that say otherwise");
        return nullptr;
    }
#ifdef HAKIOS_METAL_MESA
    const bool fourcc = s.pixelFormat == 0x42475241u || s.pixelFormat == 0x52474241u;   // 'BGRA', 'RGBA'
    if (!fourcc || s.planes != 1 || info->fmt6 != FMT6_8_8_8_8_UNORM || info->bytesPerPixel != 4 || desc.width != s.width || desc.height != s.height ||
        desc.mipLevels != 1 || desc.samples != 1 || (desc.usage & kTextureUsageWrite) != 0 || u.version < 3) {
        refuse(why, "a " + std::string(info->name) + " " + n(desc.width) + "x" + n(desc.height) + " texture over the compressed " + name + " (" + n(s.width) + "x" +
                        n(s.height) + ", format " + n(s.pixelFormat) + ", " + n(s.planes) + " plane(s), UBWC " + n(u.version) +
                        "): the whole surface as one level of RGBA8-sized 2D, not shader-written, UBWC 3 or later, is what is served");
        return nullptr;
    }
    fd_dev_id id{};
    id.chip_id = a6xx::chip().chipId;
    const struct ::fd_dev_info* dev = ::fd_dev_info_raw(&id);
    fdl_layout l{};
    l.ubwc = true;
    l.tile_mode = a6xx::TILE6_3;
    if (dev == nullptr || !fdl6_layout(&l, dev, PIPE_FORMAT_R8G8B8A8_UNORM, 1, desc.width, desc.height, 1, 1, 1, false, false, true, nullptr) || !l.ubwc) {
        refuse(why, "no UBWC layout for the " + n(desc.width) + " x " + n(desc.height) + " " + name + " on this chip");
        return nullptr;
    }
    const uint64_t rows = (uint64_t(desc.height) + 15) / 16 * 16;
    const bool agrees = u.dataPitch == fdl_pitch(&l, 0) && u.metaPitch == fdl_ubwc_pitch(&l, 0) && u.metaSize >= l.ubwc_layer_size &&
                        u.metaOffset % 4096 == 0 && u.dataOffset % 4096 == 0 && u.dataOffset >= u.metaOffset + l.ubwc_layer_size &&
                        uint64_t(s.offset) + u.metaOffset + u.metaSize <= s.size && uint64_t(s.offset) + u.dataOffset + uint64_t(u.dataPitch) * rows <= s.size &&
                        s.offset % 4096 == 0 && u.highestBankBit == gpu.ubwc().highestBankBit;
    if (!agrees) {
        refuse(why, name + "'s UBWC layout (meta at " + n(u.metaOffset) + " pitch " + n(u.metaPitch) + " size " + n(u.metaSize) + ", colour at " + n(u.dataOffset) +
                        " pitch " + n(u.dataPitch) + ", highest bank bit " + n(u.highestBankBit) + ", in " + n(s.size) + " bytes from " + n(s.offset) +
                        ") is not this GPU's for the size (meta pitch " + n(fdl_ubwc_pitch(&l, 0)) + " size " + n(uint64_t(l.ubwc_layer_size)) + ", colour pitch " +
                        n(fdl_pitch(&l, 0)) + ", highest bank bit " + n(gpu.ubwc().highestBankBit) + ")");
        return nullptr;
    }
    uint32_t bw = 0, bh = 0;
    fdl6_get_ubwc_blockwidth(&l, &bw, &bh);
    auto log2ceil = [](uint32_t v) { uint32_t r = 0; while ((1u << r) < v) r++; return r; };
    Texture* t = new Texture(std::move(buffer), desc, info, u.dataPitch, uint64_t(s.offset) + u.dataOffset, l.pitchalign - 6, surfaceId);
    t->ubwc_ = true;
    t->ubwcOffset_ = uint64_t(s.offset) + u.metaOffset;
    t->ubwcPitch_ = u.metaPitch;
    t->ubwcLayerSize_ = l.ubwc_layer_size;
    t->ubwcLogW_ = log2ceil((desc.width + bw - 1) / bw);
    t->ubwcLogH_ = log2ceil((desc.height + bh - 1) / bh);
    t->surfaceW_ = s.width;
    t->surfaceH_ = s.height;
    return adopt(t);
#else
    (void)gpu, (void)buffer, (void)s, (void)desc, (void)info, (void)surfaceId;
    refuse(why, name + " is UBWC-compressed and this build has no Mesa (the UBWC layout is fdl6's)");
    return nullptr;
#endif
}

// A '420f' or '420v' surface as one YCbCr8_420_2P texture: plane 0 the luma rows the kernel describes, plane 1 the
// interleaved CbCr rows at half the size the caller read off the surface. Both must be rows the TP takes from their
// own addresses (64-byte pitches and starts, as for any linear texture here) and lie inside the surface's memory.
std::shared_ptr<Texture> Texture::wrapTwoPlanes(std::shared_ptr<Buffer> buffer, const SurfaceInfo& s, const std::string& name, const TextureDesc& desc,
                                                const FormatInfo* info, const SurfacePlane* chroma, std::string* why) {
    const uint32_t f420 = 0x34323066u, v420 = 0x34323076u;   // '420f', '420v'
    if (s.planes != 2 || chroma == nullptr || (s.pixelFormat != f420 && s.pixelFormat != v420)) {
        refuse(why, std::string("a ") + info->name + " texture over " + name + " of " + n(s.planes) + " plane(s) and pixel format " + n(s.pixelFormat) +
                        (chroma == nullptr ? " with no second plane given" : "") + ": a two-plane '420f' or '420v' surface and its second plane are what it takes");
        return nullptr;
    }
    if (desc.usage != kTextureUsageRead || desc.mipLevels != 1) {
        refuse(why, std::string("a ") + info->name + " texture of usage " + n(desc.usage) + " and " + n(desc.mipLevels) +
                        " level(s): one level, read by shaders, is what it serves (the TP reads NV12; nothing here writes it)");
        return nullptr;
    }
    if (desc.width == 0 || desc.height == 0 || desc.width > s.width || desc.height > s.height) {
        refuse(why, "a " + n(desc.width) + " x " + n(desc.height) + " texture over the " + n(s.width) + " x " + n(s.height) + " " + name);
        return nullptr;
    }
    const uint64_t cw = (uint64_t(desc.width) + 1) / 2, ch = (uint64_t(desc.height) + 1) / 2;
    uint64_t chromaEnd = 0;
    const bool chromaWraps = __builtin_add_overflow(chroma->offset, uint64_t(chroma->rowBytes) * ch, &chromaEnd);
    if (s.rowBytes % 64 != 0 || s.offset % 64 != 0 || s.rowBytes < desc.width || uint64_t(s.offset) + uint64_t(s.rowBytes) * desc.height > s.size ||
        chroma->rowBytes % 64 != 0 || chroma->offset % 64 != 0 || chroma->rowBytes < 2 * cw || chromaWraps || chromaEnd > s.size) {
        refuse(why, name + "'s planes, luma rows of " + n(s.rowBytes) + " bytes from " + n(s.offset) + ", chroma rows of " + n(chroma->rowBytes) + " from " +
                        n(chroma->offset) + ", in its " + n(s.size) + " bytes: each plane wants a pitch and a start that are multiples of 64 bytes, rows that "
                        "hold its width, and its rows inside the surface");
        return nullptr;
    }
    std::shared_ptr<Texture> t = adopt(new Texture(std::move(buffer), desc, info, s.rowBytes, s.offset, 0));
    t->chroma_ = *chroma;
    return t;
}

// (redfin hmyc) HM_YCBCR=native: a '420f' / '420v' surface's two planes, read by ycbcr_decode as words of the surface's
// memory (never by the TP: a draw samples the decoded copy), so a pitch or a start needs only to be a multiple of 4
std::shared_ptr<Texture> Texture::wrapSurfaceYcbcr(Gpu& gpu, uint32_t surfaceId, uint32_t width, uint32_t height, const Ycbcr& yc, std::string* why) {
    SurfaceInfo s;
    std::shared_ptr<Buffer> buffer = surfaceBuffer(gpu, surfaceId, &s, why);
    if (buffer == nullptr) return nullptr;
    struct KeptIfWrapped {
        Gpu& gpu;
        std::shared_ptr<Buffer> buffer;
        bool wrapped = false;
        ~KeptIfWrapped() { if (!wrapped) forgetSurfaceBuffer(&gpu, buffer); }
    } kept{gpu, buffer};
    const std::string name = "IOSurface " + n(surfaceId);
    const uint32_t f420 = 0x34323066u, v420 = 0x34323076u;   // '420f', '420v'
    const uint32_t x420 = 0x78343230u, xf20 = 0x78663230u;   // 'x420', 'xf20' (DSP-13: 10-bit P010)
    const bool p010 = (yc.planes == 2 || yc.planes == 3);
    const bool fmtOk = p010 ? (s.pixelFormat == x420 || s.pixelFormat == xf20) : (s.pixelFormat == f420 || s.pixelFormat == v420);
    if (s.planes != 2 || !fmtOk || (yc.matrix < 1 || yc.matrix > 3)) {
        refuse(why, "a YCbCr texture over " + name + " of " + n(s.planes) + " plane(s), pixel format " + n(s.pixelFormat) + " and matrix " +
                        n(yc.matrix) + ": a two-plane " + std::string(p010 ? "'x420' or 'xf20' P010" : "'420f' or '420v'") + " surface, BT.601 (1) or BT.709 (2), is what it takes");
        return nullptr;
    }
    if (width == 0 || height == 0 || width > 16384 || height > 16384 || width > s.width || height > s.height) {
        refuse(why, "a " + n(width) + " x " + n(height) + " YCbCr texture over the " + n(s.width) + " x " + n(s.height) + " " + name);
        return nullptr;
    }
    const uint64_t cw = (uint64_t(width) + 1) / 2, ch = (uint64_t(height) + 1) / 2;
    const uint64_t minLuma = p010 ? uint64_t(width) * 2 : uint64_t(width);
    const uint64_t minChroma = p010 ? 4 * cw : 2 * cw;
    if (yc.lumaRow % 4 != 0 || yc.lumaOffset % 4 != 0 || yc.lumaRow < minLuma || yc.lumaOffset + uint64_t(yc.lumaRow) * height > s.size ||
        yc.chromaRow % 4 != 0 || yc.chromaOffset % 4 != 0 || yc.chromaRow < minChroma || yc.chromaOffset + uint64_t(yc.chromaRow) * ch > s.size) {
        refuse(why, name + "'s planes, luma rows of " + n(yc.lumaRow) + " bytes from " + n(yc.lumaOffset) + ", chroma rows of " + n(yc.chromaRow) +
                        " from " + n(yc.chromaOffset) + ", in its " + n(s.size) + " bytes: each plane wants a pitch and a start that are multiples "
                        "of 4 bytes, rows that hold its width, and its rows inside the surface");
        return nullptr;
    }
    TextureDesc d;
    d.format = PixelFormat::kYCbCr8_420_2P;
    d.width = width;
    d.height = height;
    d.usage = kTextureUsageRead;
    std::shared_ptr<Texture> t = adopt(new Texture(std::move(buffer), d, formatInfo(d.format), yc.lumaRow, yc.lumaOffset, 0));
    t->chroma_ = SurfacePlane{yc.chromaOffset, yc.chromaRow};
    t->yc_ = yc;
    t->surface_ = surfaceId;
    kept.wrapped = true;
    return t;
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
}  // namespace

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
    {
        std::lock_guard<std::mutex> g(gIdLock);
        live.reserve(gTextures.size());
        for (const auto& kv : gTextures) {
            if (auto t = kv.second.lock()) {
                if (t.get() != keep && (t->yc_.matrix != 0 || t->info_->xr != 0)) {
                    live.push_back(std::move(t));
                }
            }
        }
    }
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

std::shared_ptr<Texture> Texture::overBuffer(std::shared_ptr<Buffer> buffer, uint64_t offset, uint64_t bytesPerRow, const TextureDesc& desc, std::string* why) {
    const FormatInfo* info = formatInfo(desc.format);
    if (info == nullptr || info->depth || info->twoPlane || info->blockW > 1) {
        refuse(why, "a texture over a buffer of pixel format " + n(uint32_t(desc.format)) + ": one of the colour formats served (texture.hpp: PixelFormat) is what a buffer takes");
        return nullptr;
    }
    if ((desc.type != TextureType::k2D && desc.type != TextureType::k1D) || desc.mipLevels != 1 || (desc.type == TextureType::k1D && desc.height != 1)) {
        refuse(why, "a texture over a buffer of type " + n(uint32_t(desc.type)) + " and " + n(desc.mipLevels) + " level(s): one level, 1D or 2D, is what a buffer takes");
        return nullptr;
    }
    if (desc.width == 0 || desc.width > 32767 || desc.height == 0 || desc.height > 32767 ||
        (desc.usage & ~(kTextureUsageRead | kTextureUsageWrite | kTextureUsageRenderTarget)) != 0) {
        refuse(why, "a " + n(desc.width) + " x " + n(desc.height) + " texture of usage " + n(desc.usage) + " over a buffer: each side 1 to 32767, usage read, write and render target");
        return nullptr;
    }
    constexpr uint64_t kPitchMax = a6xx::A6XX_TEX_CONST_2_PITCH__MASK >> a6xx::A6XX_TEX_CONST_2_PITCH__SHIFT;
    uint64_t end = 0;
    const bool wraps = __builtin_mul_overflow(bytesPerRow, uint64_t(desc.height - 1), &end) || __builtin_add_overflow(end, offset, &end) ||
                       __builtin_add_overflow(end, uint64_t(desc.width) * info->bytesPerPixel, &end);
    if (bytesPerRow % 64 != 0 || offset % 64 != 0 || bytesPerRow < uint64_t(desc.width) * info->bytesPerPixel || bytesPerRow > kPitchMax || wraps ||
        end > buffer->length()) {
        refuse(why, "rows of " + n(bytesPerRow) + " bytes from offset " + n(offset) + " of a " + n(buffer->length()) + "-byte buffer for a " + n(desc.width) + " x " +
                        n(desc.height) + " " + info->name + " texture: the GPU wants a pitch and a start that are multiples of 64 bytes, rows that hold the width, "
                        "a pitch of " + n(kPitchMax) + " bytes at most, and the rows inside the buffer");
        return nullptr;
    }
    uint32_t pitchAlign = 0;
    while (pitchAlign < log2u(info->bytesPerPixel) && bytesPerRow % (64u << (pitchAlign + 1)) == 0) pitchAlign++;
    Texture* t = new Texture(std::move(buffer), desc, info, bytesPerRow, offset, pitchAlign);
    t->overBuffer_ = true;
    return adopt(t);
}

std::shared_ptr<Texture> Texture::view(const std::shared_ptr<Texture>& parent, PixelFormat format, TextureType type, uint32_t baseLevel, uint32_t levels,
                                       uint32_t baseSlice, uint32_t slices, std::string* why) {
    // (a view of a compressed texture is a view of its rows: their layout is the one a view reinterprets)
    if (parent->staging_ != nullptr) return view(parent->staging_, format, type, baseLevel, levels, baseSlice, slices, why);
    if (parent->ubwc_) {
        // (redfin hmv2) a compressed render target (HM_UBWC_RT) has no rows to reinterpret: a view of it in a format of the
        // same storage (its sRGB twin), as the whole 2D texture, reads it compressed; any other is refused
        const FormatInfo* vi = formatInfo(format);
        // (redfin ws-hm-ubwc) and the same swap: the layout holds the parent's components in WZYX order whatever its
        // format, so an RGBA8 view of a BGRA8 target would read red where Metal's view reads the parent's blue
        if (vi == nullptr || vi->fmt6 != parent->info_->fmt6 || vi->swap != parent->info_->swap || vi->bytesPerPixel != parent->info_->bytesPerPixel || type != TextureType::k2D ||
            baseLevel != 0 || levels != 1 || baseSlice != 0 || slices != 1) {
            refuse(why, "a view in pixel format " + n(uint32_t(format)) + " of a compressed " + parent->info_->name +
                            " render target: its own storage format as the whole 2D texture is what is served");
            return nullptr;
        }
        TextureDesc d = parent->desc_;
        d.format = format;
        std::shared_ptr<Texture> t = adopt(new Texture(parent->buffer_, d, vi, parent->pitch_, parent->offset_, parent->pitchAlign_, parent->surface_));
        t->takeUbwc(*parent);
        for (int c = 0; c < 4; c++) t->swizzle_[c] = parent->swizzle_[c];
        return t;
    }
    const Texture& p = *parent;
    const FormatInfo* info = formatInfo(format);
    const bool layered = p.type() == TextureType::k2DArray || p.type() == TextureType::kCube || p.type() == TextureType::kCubeArray;
    const uint32_t parentSlices = layered ? p.depth() : 1;
    const std::string asked = "a view in pixel format " + n(uint32_t(format)) + ", type " + n(uint32_t(type)) + ", levels " + n(baseLevel) + "+" + n(levels) +
                              ", slices " + n(baseSlice) + "+" + n(slices) + " of a " + p.info().name + " texture of type " + n(uint32_t(p.type())) + " with " +
                              n(p.levels()) + " level(s) and " + n(parentSlices) + " slice(s)";
    if (levels == 0 || slices == 0 || baseLevel + uint64_t(levels) > p.levels() || baseSlice + uint64_t(slices) > parentSlices) {
        refuse(why, asked + ": the range lies outside the texture");
        return nullptr;
    }
    // the stencil plane of a Depth32Float_Stencil8 texture as X32_Stencil8 (Resident Evil 4 samples it so): the S8 plane's
    // own image, past the depth plane, at its pitch -- 128-byte aligned, PITCHALIGN 1 (fdl6's tiled alignment for cpp 1)
    if (format == PixelFormat::kX32Stencil8) {
        if (p.format() != PixelFormat::kDepth32FloatStencil8 || levels != 1 || slices != 1 ||
            (type != TextureType::k2D && type != TextureType::k2DArray)) {
            refuse(why, asked + ": X32_Stencil8 is a Depth32Float_Stencil8 texture's stencil plane, one level, as 2D or a one-slice 2D array");
            return nullptr;
        }
        TextureDesc d = p.desc_;
        d.format = format;
        d.type = type;
        d.depth = 1;
        d.mipLevels = 1;
        std::shared_ptr<Texture> t = adopt(new Texture(p.buffer_, d, info, p.stencilPitch(), p.offset_ + p.stencilOffset(), 1));
        t->layerPitch_ = p.stencilPlaneBytes();
        return t;
    }
    // another format reads the same bytes otherwise: the same size a pixel and a plain colour layout on both sides, as
    // Metal's own rule for views has it (a depth or two-plane layout is not rows of pixels a second format could name)
    if (info == nullptr || (format != p.format() && (info->depth || info->twoPlane || info->blockW > 1 || p.info().depth || p.info().twoPlane ||
                                                      p.info().blockW > 1 || info->bytesPerPixel != p.info().bytesPerPixel))) {
        refuse(why, asked + ": a view reads the texture's own format, or another uncompressed colour format of as many bytes a pixel");
        return nullptr;
    }
    if (p.surface() != 0 || p.info().twoPlane || p.samples() != 1) {
        if (format == p.format() && type == p.type() && levels == p.levels() && slices == parentSlices) {
            std::shared_ptr<Texture> t = adopt(new Texture(p.buffer_, p.desc_, p.info_, p.pitch_, p.offset_, p.pitchAlign_, p.surface_));
            t->chroma_ = p.chroma_;
            t->yc_ = p.yc_;
            t->ycbcrLowerMode_ = p.ycbcrLowerMode_;
            t->p010Chroma_ = p.p010Chroma_;
            return t;
        }
        // ...or the whole of a single-plane surface's texture in another colour format of as many bytes a pixel, its
        // rows as they are (mediaserverd's MPS reads an RGBA8 surface's texture as R32Uint so)
        if (p.surface() != 0 && !p.info().twoPlane && p.samples() == 1 && type == p.type() && levels == p.levels() && slices == parentSlices &&
            info->bytesPerPixel == p.info().bytesPerPixel && !info->depth && !info->twoPlane && info->blockW == 1) {
            TextureDesc d = p.desc_;
            d.format = format;
            std::shared_ptr<Texture> t = adopt(new Texture(p.buffer_, d, info, p.pitch_, p.offset_, p.pitchAlign_, p.surface_));
            if (info->xr >= 5 && p.info().xr >= 5) t->chroma_ = p.chroma_;
            return t;
        }
        refuse(why, asked + ": a view of an IOSurface's, a two-plane or a multisample texture is served only as the whole of it");
        return nullptr;
    }
    TextureDesc d = p.desc_;
    d.format = format;
    d.type = type;
    // every level from 0, the slices all there, the type the parent's: the same layout, its first LEVELS levels
    if (type == p.type() && baseLevel == 0 && baseSlice == 0 && slices == parentSlices) {
        d.mipLevels = levels;
        std::shared_ptr<Texture> t = adopt(new Texture(p.buffer_, d, info, p.pitch_, p.offset_, p.pitchAlign_));
        t->layerPitch_ = p.layerPitch_ != 0 ? p.layerPitch_ : (layered ? p.sliceBytes() : 0);
        return t;
    }
    // one level as a 2D texture: level L's rows, at its pitch, are a one-level 2D layout of their own (the TP reads a
    // single level by PITCH alone); of a layered parent that has the one level, slice BASE_SLICE's rows
    if (type == TextureType::k2D && levels == 1 && slices == 1 && !p.info().depth && (p.type() == TextureType::k2D || layered)) {
        const TextureLevel L = p.level(baseLevel);
        d.width = L.width;
        d.height = L.height;
        d.mipLevels = 1;
        d.depth = 1;
        uint32_t pitchAlign = 0;
        while (pitchAlign < log2u(info->bytesPerPixel) && L.pitch % (64u << (pitchAlign + 1)) == 0) pitchAlign++;
        return adopt(new Texture(p.buffer_, d, info, L.pitch, p.offset_ + L.offset + uint64_t(baseSlice) * p.sliceBytes(), pitchAlign));
    }
    // one layer of a one-level depth array as 2D (Resident Evil 4's shadow cascades: 32 layers of Depth32Float, each
    // drawn and then sampled on its own): a depth texture is tiled, so the linear rows the branch above gives a colour
    // layer are not its layout -- but one layer of one level is the parent's own tiled image, same pitch and tiling, a
    // layer further on, which is where a pass with depth_slice draws it
    if (type == TextureType::k2D && slices == 1 && levels == 1 && p.levels() == 1 && p.info().depth && info->depth &&
        (p.type() == TextureType::k2DArray || p.type() == TextureType::kCube || p.type() == TextureType::kCubeArray)) {
        d.mipLevels = 1;
        d.depth = 1;
        return adopt(new Texture(p.buffer_, d, info, p.pitch_, p.offset_ + uint64_t(baseSlice) * p.sliceBytes(), p.pitchAlign_));
    }
    // a 2D texture as a 2D array of that one slice, or a 1D one as a 1D array (Resident Evil 4 makes such views of its
    // targets, depth buffers and 1D tables, to bind them where a shader takes an array): its levels from 0 are the one
    // layer's chain as they lie, depth's tiled layout included -- one layer has no pitch to keep apart
    if (((type == TextureType::k2DArray && p.type() == TextureType::k2D) || (type == TextureType::k1DArray && p.type() == TextureType::k1D)) &&
        baseLevel == 0 && slices == 1) {
        d.depth = 1;
        d.mipLevels = levels;
        std::shared_ptr<Texture> t = adopt(new Texture(p.buffer_, d, info, p.pitch_, p.offset_, p.pitchAlign_));
        t->layerPitch_ = textureBytes(p.info(), p.width(), p.height(), p.levels());
        return t;
    }
    // ...and one level of it, the level's rows as the 2D view above
    if (type == TextureType::k2DArray && p.type() == TextureType::k2D && levels == 1 && slices == 1 && !p.info().depth) {
        const TextureLevel L = p.level(baseLevel);
        d.width = L.width;
        d.height = L.height;
        d.mipLevels = 1;
        d.depth = 1;
        uint32_t pitchAlign = 0;
        while (pitchAlign < log2u(info->bytesPerPixel) && L.pitch % (64u << (pitchAlign + 1)) == 0) pitchAlign++;
        return adopt(new Texture(p.buffer_, d, info, L.pitch, p.offset_ + L.offset, pitchAlign));
    }
    // a run of a one-level layered texture's slices as a 2D array, six as a cube, or sixes as a cube array: the slices
    // sit sliceBytes apart whichever of them names them, so the run starts BASE_SLICE slices in
    // -- every level of the run, or one level of it, whose rows and pitch are that level's; either way a layer apart as
    // the parent's are (sliceBytes holds every level of a layer)
    const bool square = p.width() == p.height();
    if (layered && ((baseLevel == 0 && levels == p.levels()) || levels == 1) &&
        (type == TextureType::k2DArray || (type == TextureType::kCube && slices == 6 && square) ||
         (type == TextureType::kCubeArray && slices % 6 == 0 && square))) {
        const TextureLevel L = p.level(baseLevel);
        d.depth = slices;
        d.mipLevels = levels;
        uint64_t pitch = p.pitch_;
        uint32_t pitchAlign = p.pitchAlign_;
        if (baseLevel != 0) {
            d.width = L.width;
            d.height = L.height;
            pitch = L.pitch;
            pitchAlign = 0;
            while (pitchAlign < log2u(info->bytesPerPixel) && L.pitch % (64u << (pitchAlign + 1)) == 0) pitchAlign++;
        }
        std::shared_ptr<Texture> t = adopt(new Texture(p.buffer_, d, info, pitch, p.offset_ + L.offset + uint64_t(baseSlice) * p.sliceBytes(), pitchAlign));
        t->layerPitch_ = p.sliceBytes();
        return t;
    }
    refuse(why, asked + ": served are every level from 0 in the texture's own type, one level (or one slice of a one-level array or cube) as 2D, "
                        "one level of a 2D texture as a one-slice 2D array, and a run of a one-level array's or cube's slices as a 2D array, six "
                        "as a cube or sixes as a cube array");
    return nullptr;
}

void writeBorderColors(uint8_t* table) {
    for (uint32_t e = 0; e < 3; e++) {
        // every channel 0 or 1: (0,0,0,0), (0,0,0,1), (1,1,1,1)
        const bool c[4] = {e == 2, e == 2, e == 2, e != 0};
        uint8_t* at = table + 128 * e;
        memset(at, 0, 128);
        auto put16 = [&](uint32_t off, uint16_t v) { memcpy(at + off, &v, 2); };
        auto put32 = [&](uint32_t off, uint32_t v) { memcpy(at + off, &v, 4); };
        uint16_t rgb565 = 0, rgb5a1 = 0, rgba4 = 0;
        uint32_t rgb10a2 = 0;
        for (uint32_t i = 0; i < 4; i++) {
            put32(4 * i, c[i] ? 0x3f800000u : 0);         // fp32
            put16(16 + 2 * i, c[i] ? 0xffff : 0);          // ui16, unorm
            put16(24 + 2 * i, c[i] ? 0x7fff : 0);          // si16, snorm
            put16(32 + 2 * i, c[i] ? 0x3c00 : 0);          // fp16
            at[48 + i] = c[i] ? 0xff : 0;                  // ui8, unorm
            at[52 + i] = c[i] ? 0x7f : 0;                  // si8, snorm
            put16(64 + 2 * i, c[i] ? 0x3c00 : 0);          // srgb, fp16 as turnip packs it
            static const uint32_t w565[3] = {5, 6, 5}, at565[3] = {0, 5, 11};
            if (i < 3 && c[i]) rgb565 |= uint16_t(((1u << w565[i]) - 1) << at565[i]);
            if (c[i]) rgb5a1 |= uint16_t((i < 3 ? 0x1fu : 1u) << (5 * i));
            if (c[i]) rgba4 |= uint16_t(0xfu << (4 * i));
            if (c[i]) rgb10a2 |= (i < 3 ? 0x3ffu : 3u) << (10 * i);
        }
        put16(40, rgb565);
        put16(42, rgb5a1);
        put16(44, rgba4);
        put32(56, rgb10a2);
        put32(60, c[0] ? 0xffffffu : 0);                   // z24, the depth from red
    }
}

bool makeSampler(const SamplerDesc& d, Sampler* out, std::string* why) {
    SamplerFields f;
    // MTLSamplerMinMagFilter: Nearest 0, Linear 1 (MTLSampler.h)
    if (d.minFilter > 2 || d.magFilter > 2) {
        return refuse(why, "sampler filters min " + n(d.minFilter) + " mag " + n(d.magFilter) + ": Nearest (0), Linear (1) or bicubic (2)");
    }
    // bicubic is the TP's own cubic filter, which this chip has (freedreno_devices.py a6xx_gen4 has_tex_filter_cubic;
    // turnip's VK_FILTER_CUBIC_EXT, tu6_tex_filter)
    auto filter = [](uint32_t m) { return m == 2 ? A6XX_TEX_CUBIC : m == 1 ? A6XX_TEX_LINEAR : A6XX_TEX_NEAREST; };
    f.min = filter(d.minFilter);
    f.mag = filter(d.magFilter);
    // MTLSamplerMipFilter: NotMipmapped 0 ("sampled as if it only had a single mipmap level", MTLSampler.h) is Gallium's
    // PIPE_TEX_MIPFILTER_NONE, which sets MIPFILTER_LINEAR_FAR (fd6_texture.cc:279-280; turnip: "disables mipmapping");
    // Nearest 1 sets neither bit; Linear 2 sets MIPFILTER_LINEAR_NEAR (fd6_texture.cc:265-270)
    switch (d.mipFilter) {
    case 0: f.mipLinearFar = true; break;
    case 1: break;
    case 2: f.mipLinearNear = true; break;
    default: return refuse(why, "sampler mip filter " + n(d.mipFilter) + ": MTLSamplerMipFilter is 0, 1 or 2");
    }
    // MTLSamplerAddressMode -> a6xx_tex_clamp. ClampToZero (4) and ClampToBorderColor (5) with TransparentBlack are
    // CLAMP_TO_BORDER with BCOLOR 0: entry 0 of the zero table every dispatch points the TP at, which with the alpha-less
    // formats' SWIZ_W = ONE (applied after the border, the XML) is Metal's "transparent zero with alpha, opaque zero
    // without" (MTLSampler.h:49-50). MirrorClampToEdge (1) is A6XX_TEX_MIRROR_CLAMP, which "only works for PoT" textures
    // (fd6_texture.cc:47) by Gallium's account; turnip maps Vulkan's mirror-clamp to it outright and offers the
    // extension unconditionally (tu_util.h:320, tu_device.cc:219), so it is taken, and measured on the phone over a
    // texture of no power-of-two size (probe 9mc). ClampToBorderColor names its colour's entry of the table
    // (writeBorderColors); ClampToZero is entry 0 whatever the colour, so the two with another colour on one sampler,
    // which has one BCOLOR, are refused.
    if (d.borderColor > 2) {
        return refuse(why, "sampler border colour " + n(d.borderColor) + ": MTLSamplerBorderColor is 0, 1 or 2");
    }
    bool toZero = false, toColour = false;
    auto clamp = [&](uint32_t mode, const char* axis, a6xx_tex_clamp* out_) -> bool {
        switch (mode) {
        case 0: *out_ = A6XX_TEX_CLAMP_TO_EDGE; return true;
        case 1: *out_ = A6XX_TEX_MIRROR_CLAMP; return true;
        case 2: *out_ = A6XX_TEX_REPEAT; return true;
        case 3: *out_ = A6XX_TEX_MIRROR_REPEAT; return true;
        case 4: *out_ = A6XX_TEX_CLAMP_TO_BORDER; toZero = true; return true;
        case 5: *out_ = A6XX_TEX_CLAMP_TO_BORDER; toColour = true; return true;
        default: return refuse(why, std::string("sampler ") + axis + " address mode " + n(mode) + ": MTLSamplerAddressMode is 0 to 5");
        }
    };
    if (!clamp(d.sAddress, "s", &f.wrapS) || !clamp(d.tAddress, "t", &f.wrapT) || !clamp(d.rAddress, "r", &f.wrapR)) {
        return false;
    }
    if (toZero && toColour && d.borderColor != 0) {
        return refuse(why, "a sampler clamping one axis to zero (4) and another to border colour " + n(d.borderColor) + ": its one BCOLOR entry cannot be both");
    }
    // Anisotropy as fd6_sampler_state_create takes it (fd6_texture.cc:256-273): ANISO the log2 of half the count, 8 at
    // most, and a linear filter becomes the anisotropic one under it (tex_filter)
    if (d.maxAnisotropy == 0 || d.maxAnisotropy > 16) {
        return refuse(why, "sampler anisotropy " + n(d.maxAnisotropy) + ": MTLSamplerDescriptor.maxAnisotropy is 1 to 16");
    }
    uint32_t aniso = 0;
    for (uint32_t half = std::min<uint32_t>(d.maxAnisotropy >> 1, 8); half != 0; half >>= 1) aniso++;   // util_last_bit
    f.aniso = a6xx_tex_aniso(aniso);
    if (aniso != 0) {
        if (f.min == A6XX_TEX_LINEAR) f.min = A6XX_TEX_ANISO;
        if (f.mag == A6XX_TEX_LINEAR) f.mag = A6XX_TEX_ANISO;
    }
    // MTLCompareFunction is adreno_compare_func number for number (Never 0 ... Always 7; Gallium's "maps 1:1"); the TP
    // compares only for an instruction that asks (sample_compare's shadow sam), so a plain sample through it is plain.
    // Never (0) is no comparison, as Gallium leaves COMPARE_FUNC unwritten without a compare mode.
    if (d.compareFunction > 7) {
        return refuse(why, "sampler compare function " + n(d.compareFunction) + ": MTLCompareFunction is 0 to 7");
    }
    f.compare = d.compareFunction != 0;
    f.compareFunc = adreno_compare_func(d.compareFunction);
    f.unnormCoords = !d.normalizedCoordinates;
    f.minLod88 = lodFixed(d.lodMinClamp);
    f.maxLod88 = lodFixed(d.lodMaxClamp);
    f.chromaLinear = (f.min == A6XX_TEX_LINEAR || f.min == A6XX_TEX_ANISO) && (f.mag == A6XX_TEX_LINEAR || f.mag == A6XX_TEX_ANISO);   // Gallium: both linear
    f.bcolor = toColour ? d.borderColor : 0;
    TexSamp s = texSamp(f);
    for (uint32_t i = 0; i < kTexSampDwords; i++) out->words[i] = s.dword[i];
    {
        std::lock_guard<std::mutex> g(gIdLock);
        out->id = gNextId++;
        gSamplers[out->id] = *out;
    }
    return true;
}

}  // namespace hakios::metal
