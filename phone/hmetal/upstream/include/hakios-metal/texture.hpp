// hakios-metal: textures and samplers as the compute dispatch binds them.
//
// SPDX-License-Identifier: MIT
//
// A Texture is GPU memory in the layout the TP (the texture pipe) samples and the stib/ldib path stores and loads:
// linear, one level, one layer, rows of bytesPerRow() bytes, as Mesa's fdl6_layout lays an a6xx image out when the
// driver chooses the pitch (src/freedreno/fdl/fd6_layout.c:181-201): pitch = align(width * cpp, 64 * cpp), and
// align(align(height, 4) * pitch, 4096) bytes behind it (the last level's height is rounded to 4: "over-fetch on the
// last level", fd6_layout.c:249), the base aligned to 64. The descriptor a sam/isaml reads it through and the one a
// stib/ldib writes it through are made from the same fields (fd6_view.c: fdl6_view_init, the texture descriptor at
// 232-250 and the storage one at 383-397; they differ in PITCHALIGN, MIPLVLS and SAMPLES, which the storage one lacks).
//
// Why the core converts the caller's rows: Metal's -replaceRegion:... and -getBytes:... take the CALLER's stride for
// the caller's memory; the GPU's pitch is this layout's. Copying row by row here keeps the plug-in free of the layout,
// and the write-combined mapping is written in order, one row at a time.
//
// Metal's own numbers name types, formats and sampler fields (MTLTextureType, MTLPixelFormat, MTLSamplerMinMagFilter,
// MTLSamplerAddressMode, MTLCompareFunction), as hakios_metal.h copies MTLCommandBufferStatus: the plug-in passes them
// through and a test reads the same numbers the SDK headers show.
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "hakios-metal/a6xx.hpp"
#include "hakios-metal/command.hpp"
#include "hakios-metal/kernel.hpp"

namespace hakios::metal {
// (ws-hm-int6) compressed textures made, and compressed render targets whose flag buffer was zeroed, in this process
void ubwcMadeCounts(uint64_t out[2]);

// (ws-hm-ubwc2) which render targets HM_UBWC_RT may make compressed, how a compressed one is drawn when a draw reads it
// back (framebuffer fetch), and the UBWC log. Read from the environment at first use; setUbwcRules for the tests.
//   HM_UBWC_MIN=WxH   (default 512x512) a target narrower than W or lower than H stays linear: CoreAnimation's low-
//                     resolution blur intermediates (284x611, 146x310, 74x156, 128x64...) are where hm-ubwc's only
//                     visual defect was (the folder backdrop's white texels) and carry almost none of the bandwidth;
//                     the full-screen 1125x2436-class and half-size 565x1220-class targets stay eligible. Mesa's own
//                     floor (FDL_MIN_UBWC_WIDTH, 16 wide) holds whatever this says.
//   HM_UBWC_ALIGN=1   (default 0) also whole UBWC blocks only: width a multiple of 16, height of 4 (RGBA8)
//   HM_UBWC_FETCH=N   1 (default) a draw in sysmem whose fragment shader reads a compressed target it writes runs with
//                     GRAS_SC_CNTL.SINGLE_PRIM_MODE = FLUSH_PER_OVERLAP_AND_OVERWRITE, as turnip does for every sysmem
//                     feedback loop (tu6_emit_prim_mode_sysmem: "the main buffer and flags buffer can get out-of-sync if
//                     only one is flushed"); 2 every sysmem fetching draw so, linear targets too (turnip's exact rule);
//                     0 NO_FLUSH as int6 (the A/B control)
//   HM_UBWC_ZERO=KiB  (default 2048) a new compressed render target whose whole layout is at most this has its pixels
//                     zeroed with its flags (as a fresh GEM object is), not only the flags; 0 flags only (int6)
//   HM_UBWC_LOG=1     (default 0) one line per compressed target made or kept linear by these rules, per pass that
//                     fetches from a compressed target or draws part of one, per first use of one that is not a Clear,
//                     per copy into or out of one by a part or an unaligned rectangle (identical lines once, at most
//                     400 a process), to the plug-in's log
struct UbwcRules {
    uint32_t minWidth = 512, minHeight = 512;
    bool aligned = false;
    int fetch = 1;
    uint32_t zeroKiB = 2048;
    bool log = false;
};
const UbwcRules& ubwcRules();
void setUbwcRules(const UbwcRules& r);   // (tests; and the rules as the environment gave them come back with resetUbwcRules)
void resetUbwcRules();
// HM_UBWC_RT's question for a CoreAnimation render target of W x H with USAGE: may it be compressed? (false: *why)
bool ubwcRenderTargetEligible(uint32_t width, uint32_t height, uint32_t usage, std::string* why = nullptr);
// HM_UBWC_LOG's line (nothing when the log is off)
void ubwcLog(const std::string& line);

// The MTLPixelFormat values served (MTLPixelFormat.h); every other value is refused by name at creation.
enum class PixelFormat : uint32_t {
    kA8Unorm = 1,
    kB5G6R5Unorm = 40,     // packed in 16 bits, named from the low bits as Gallium names them: B in 0..4, R in 11..15
    kBGR5A1Unorm = 43,     // B in 0..4, G 5..9, R 10..14, A 15 (CoreAnimation backs some layers with it)
    kR8Unorm = 10,
    // the integer and signed-normalised colour formats, one to four channels: each one FMT6 to the TP, the RB and the
    // storage path alike (fd6_format_table.c's VTC rows), WZYX; an integer one is read as texture2d<uint> or <int>
    kR8Snorm = 12,
    kR8Uint = 13,
    kR8Sint = 14,
    kR16Snorm = 22,
    kRG8Snorm = 32,
    kRG8Uint = 33,
    kRG8Sint = 34,
    kR32Sint = 54,
    kRG16Unorm = 60,
    kRG16Snorm = 62,
    kRG16Uint = 63,
    kRG16Sint = 64,
    kRGBA8Snorm = 72,
    kRGBA8Uint = 73,
    kRGBA8Sint = 74,
    kRG32Uint = 103,
    kRG32Sint = 104,
    kRGBA16Unorm = 110,
    kRGBA16Snorm = 112,
    kRGBA16Uint = 113,
    kRGBA16Sint = 114,
    kRGBA32Sint = 124,
    kR16Float = 25,
    kR16Unorm = 20,
    kR16Uint = 23,         // CoreAnimation's 1D gamma tables (3072 x 1, read alone)
    kR16Sint = 24,
    kRG8Unorm = 30,
    kRG16Float = 65,
    kR32Uint = 53,
    kR32Float = 55,
    kRGBA8Unorm = 70,
    kRGBA8UnormSrgb = 71,
    kBGRA8Unorm = 80,
    kBGRA8UnormSrgb = 81,
    kRG32Float = 105,
    kRGBA16Float = 115,
    kRG11B10Float = 92,
    kRGB10A2Unorm = 90,    // red in the low 10 bits, alpha in the top 2 (Gallium's R10G10B10A2_UNORM)
    kBGR10A2Unorm = 94,    // blue in the low 10 bits (B10G10R10A2_UNORM): the same layout, the swap WXYZ    // three unsigned floats packed in 32 bits, red in the low 11 (Gallium's R11G11B10_FLOAT): an HDR target
    kRGBA32Uint = 123,
    kRGBA32Float = 125,
    kDepth16Unorm = 250,   // (redfin hm-int4) a depth attachment as Depth32Float is, 2 bytes a pixel: Z16 (DEPTH6_16, FMT6_16_UNORM)
    kDepth32Float = 252,   // a depth attachment only: tiled (TILE6_3), since the hardware has no linear depth buffer
    kDepth32FloatStencil8 = 260,
    kX32Stencil8 = 261,    // a view of a Depth32Float_Stencil8 texture's S8 plane, sampled as a uint: Texture::view alone   // the same depth plane and a separate S8 plane after it (turnip's D32_SFLOAT_S8_UINT)
    // Metal's private 500, the format CoreAnimation asks for over a '420f' or '420v' IOSurface (a decoded photo): both
    // planes as one texture, sampled as (Y, Cb, Cr) with no conversion -- the fragment function applies its own
    // ycbcr_matrix (fixed_frag's fc_has_ycbcr_matrix). The TP's NV12 format reads exactly that. Over a surface alone,
    // and for reading alone.
    kYCbCr8_420_2P = 500,
    // (redfin hmv2) Apple's extended-range formats, over an IOSurface alone and for reading alone ('w30r' surfaces: the
    // posters' wide-gamut layers): BGR10_XR is blue in bits 0-9, green, red, the top two bits zero; BGRA10_XR four
    // 16-bit words, blue, green, red, alpha, each code in the word's top 10 bits (metal2vulkan fill_value.rs). A colour
    // reads (code - 384) / 510, which no A6xx format decodes: a draw samples an RGBA16Float copy this processor decodes
    // (Texture::xrDecode, HM_XR=1, the default); HM_XR=2 samples the raw codes as unorm (wrong values, no copy)
    kRGB10A8_2P_XR10 = 550,
    kRGB10A8_2P_XR10_sRGB = 551,
    kBGRA10_XR = 552,
    kBGRA10_XR_sRGB = 553,
    kBGR10_XR = 554,
    kBGR10_XR_sRGB = 555,
    // ASTC, 128 bits a block of W x H texels: what an asset catalogue's images are on Apple's GPUs (ImageIO stages them
    // through -newTextureLayoutWithDescriptor:). Sampled alone; written by -replaceRegion: in whole blocks.
    // ETC2 and EAC, 4 x 4 blocks of 8 bytes (one or three channels, a 1-bit alpha) or 16 (two channels, or RGBA): sampled
    // alone, as ASTC is
    kEAC_R11Unorm = 170,
    kEAC_R11Snorm = 172,
    kEAC_RG11Unorm = 174,
    kEAC_RG11Snorm = 176,
    kEAC_RGBA8 = 178,
    kEAC_RGBA8_sRGB = 179,
    kETC2_RGB8 = 180,
    kETC2_RGB8_sRGB = 181,
    kETC2_RGB8A1 = 182,
    kETC2_RGB8A1_sRGB = 183,
    kASTC_4x4_sRGB = 186,
    kASTC_5x4_sRGB = 187,
    kASTC_5x5_sRGB = 188,
    kASTC_6x5_sRGB = 189,
    kASTC_6x6_sRGB = 190,
    kASTC_8x5_sRGB = 192,
    kASTC_8x6_sRGB = 193,
    kASTC_8x8_sRGB = 194,
    kASTC_10x5_sRGB = 195,
    kASTC_10x6_sRGB = 196,
    kASTC_10x8_sRGB = 197,
    kASTC_10x10_sRGB = 198,
    kASTC_12x10_sRGB = 199,
    kASTC_12x12_sRGB = 200,
    kASTC_4x4_LDR = 204,
    kASTC_5x4_LDR = 205,
    kASTC_5x5_LDR = 206,
    kASTC_6x5_LDR = 207,
    kASTC_6x6_LDR = 208,
    kASTC_8x5_LDR = 210,
    kASTC_8x6_LDR = 211,
    kASTC_8x8_LDR = 212,
    kASTC_10x5_LDR = 213,
    kASTC_10x6_LDR = 214,
    kASTC_10x8_LDR = 215,
    kASTC_10x10_LDR = 216,
    kASTC_12x10_LDR = 217,
    kASTC_12x12_LDR = 218,
    // the HDR forms: the same blocks and the same FMT6_ASTC_* (the probe measures whether the texture unit decodes HDR)
    // PVRTC, which the A6xx texture unit has no decoder for: stored as RGBA8 (Texture::replace decodes a whole level)
    kPVRTC_RGB_2BPP = 160,
    kPVRTC_RGB_2BPP_sRGB = 161,
    kPVRTC_RGB_4BPP = 162,
    kPVRTC_RGB_4BPP_sRGB = 163,
    kPVRTC_RGBA_2BPP = 164,
    kPVRTC_RGBA_2BPP_sRGB = 165,
    kPVRTC_RGBA_4BPP = 166,
    kPVRTC_RGBA_4BPP_sRGB = 167,
    kASTC_4x4_HDR = 222,
    kASTC_5x4_HDR = 223,
    kASTC_5x5_HDR = 224,
    kASTC_6x5_HDR = 225,
    kASTC_6x6_HDR = 226,
    kASTC_8x5_HDR = 228,
    kASTC_8x6_HDR = 229,
    kASTC_8x8_HDR = 230,
    kASTC_10x5_HDR = 231,
    kASTC_10x6_HDR = 232,
    kASTC_10x8_HDR = 233,
    kASTC_10x10_HDR = 234,
    kASTC_12x10_HDR = 235,
    kASTC_12x12_HDR = 236,
};

// MTLTextureType (MTLTexture.h). Only k2D is served; the others are named here so a refusal can name them back.
enum class TextureType : uint32_t { k1D = 0, k1DArray = 1, k2D = 2, k2DArray = 3, k2DMultisample = 4, kCube = 5, kCubeArray = 6, k3D = 7 };

// MTLTextureUsage bits
constexpr uint32_t kTextureUsageRead = 1;
constexpr uint32_t kTextureUsageWrite = 2;
constexpr uint32_t kTextureUsageRenderTarget = 4;   // MTLTextureUsageRenderTarget: a draw's colour target (render.hpp); the layout is the same linear one

struct FormatInfo {
    PixelFormat format;
    a6xx::a6xx_format fmt6;    // TEX_CONST_0.FMT: fd6_format_table.c's .tex column, which is also its storage format for every format here
    uint32_t bytesPerPixel;
    a6xx::a3xx_color_swap swap; // WZYX for RGBA-ordered formats, WXYZ for BGRA (fd6_format_table.c:163, 174)
    bool hasAlpha;             // without one SWIZ_W reads ONE (fdl6_format_swiz, fd6_view.c:117-120): Metal's (x, y, z, 1) for such formats
    bool srgb;                 // TEX_CONST_0.SRGB
    KernelElement element;     // the class a kernel may address it as: float for unorm/snorm/float/sRGB, uint for *Uint, int for *Sint
    const char* name;          // Metal's name, for messages
    bool depth = false;        // a depth format: TILE6_3, render-target usage alone, no CPU access (texture.cpp says why)
    bool stencil = false;      // ...with a stencil plane of its own (Texture::stencilPlane)
    bool twoPlane = false;     // luma and an interleaved half-size chroma plane, each with its own address (TEX_CONST_6..8)
    // (blockW and blockH below)
    // a block-compressed format: BLOCK_W x BLOCK_H texels in BYTES_PER_PIXEL bytes (a block's, 16 for ASTC), laid out as
    // fdl6 lays a block format: rows of blocks, the pitch the blocks across times cpp (fdl_set_pitchalign)
    uint32_t blockW = 1, blockH = 1;
    // what the RB and the 2D engine's destination are given where it is not FMT: fd6_format_table.c's colour column
    // (10_10_10_2_UNORM_DEST for RGB10A2); FMT6_NONE when it is the same
    a6xx::a6xx_format rbFmt = a6xx::FMT6_NONE;
    // PVRTC1 at 2 or 4 bits a texel: stored as the RGBA8 it decodes to, the processor decoding a whole level when it is
    // written (decodePvrtc), since no A6xx unit reads it; 0 for every other format
    uint32_t pvrtcBpp = 0;
    // (redfin hmv2) an extended-range format: 1 BGR10_XR, 2 its _sRGB twin, 3 BGRA10_XR, 4 its _sRGB twin; 0 for the rest
    uint8_t xr = 0;
};
// HM_XR (redfin hmv2): 0 the extended-range formats refused, 1 (default) decoded into a copy for each draw, 2 sampled raw
int xrMode();
// PVRTC1 data of a W x H level (BPP 2 or 4) into W x H RGBA8 texels, row after row
void decodePvrtc(const uint8_t* data, uint32_t w, uint32_t h, uint32_t bpp, uint8_t* rgba);
// how many bytes of PVRTC1 a W x H level is: blocks of 4 x 4 (8 x 4 at 2 bpp), at least two each way, eight bytes each
uint64_t pvrtcBytes(uint32_t w, uint32_t h, uint32_t bpp);
inline uint32_t blocksAcross(const FormatInfo& f, uint32_t width) { return (width + f.blockW - 1) / f.blockW; }
inline uint32_t blocksDown(const FormatInfo& f, uint32_t height) { return (height + f.blockH - 1) / f.blockH; }
// nullptr when the format is not served
const FormatInfo* formatInfo(PixelFormat format);

// the layout rule in one place, for the tests and for the plug-in's bufferBytesPerRow
// (redfin hm-int5) HM_DEPTH16=1 (default): Depth16Unorm served as a depth attachment end to end (its tiled pitch to 256
// bytes, PITCHALIGN 2, the RB's DEPTH6_16); 0: as hm-int4 (pitch to 128 bytes; the plug-in refuses 250 in a pipeline)
bool depth16On();
uint64_t texturePitch(const FormatInfo& format, uint32_t width);                    // align(width * cpp, 64 * cpp)
uint64_t textureBytes(const FormatInfo& format, uint32_t width, uint32_t height, uint32_t levels = 1);   // align(align(height, 4) * pitch, 4096) for one level

// Level L of a linear 2D texture as fdl6_layout lays it out (fd6_layout.c:181-201, 233-283; freedreno_layout.h:143
// fdl_pitch): the pitch the first level's pitch minified and aligned again to 64 * cpp, the rows the level's height,
// the last level's counted to a multiple of 4, the levels one after another, the whole layer 4096-aligned. The TP
// finds every level from the first one's pitch by this rule, so it is the rule here too, not a choice.
struct TextureLevel {
    uint64_t offset, pitch;
    uint32_t width, height;
};
TextureLevel textureLevel(const FormatInfo& format, uint32_t width, uint32_t height, uint32_t levels, uint32_t level);
// a depth texture's mip level: each level its own tiled layout, one after another (texture.cpp says why)
TextureLevel depthLevel(const FormatInfo& format, uint32_t width, uint32_t height, uint32_t level);

struct TextureDesc {
    TextureType type = TextureType::k2D;
    PixelFormat format = PixelFormat::kRGBA8Unorm;
    uint32_t width = 1;
    uint32_t height = 1;
    uint32_t mipLevels = 1;               // MTLTextureDescriptor.mipmapLevelCount: 1 to floor(log2(max(width, height))) + 1
    uint32_t usage = kTextureUsageRead;   // kTextureUsage* bits; a kernel that writes a texture made without kTextureUsageWrite is refused, a draw into one made without kTextureUsageRenderTarget too
    uint32_t depth = 1;                   // a 3D texture's slices (TextureType::k3D, one level); 1 for every other type
    uint32_t samples = 1;                 // MTLTextureDescriptor.sampleCount: 2 or 4 for TextureType::k2DMultisample, 1 for every other type
    // laid out for the GPU alone, tiled and compressed (UBWC, Mesa's fdl6_layout): no rows a CPU can address, its bytes
    // what the GPU reads compressed. A 2D, one-level, single-sample RGBA8 texture, in a build with Mesa
    bool compressed = false;
};

class Texture {
public:
    // nullptr with *why: a type, format or usage not served, a width or height outside 1..32767 (TEX_CONST_1's fields
    // are 15 bits), or no memory. The memory is a Buffer of textureBytes() bytes, so CommandBuffer::use()/keep() apply.
    static std::shared_ptr<Texture> make(Gpu& gpu, const TextureDesc& desc, std::string* why);
    // what make would lay DESC out as, allocating nothing: its format, pitch and bytes (the memory make asks for), or
    // false with make's own refusal. -heapTextureSizeAndAlignWithDescriptor: answers with these bytes so that a heap
    // sized from it holds the texture make then gives
    static bool plan(const TextureDesc& desc, const FormatInfo** info, uint64_t* pitch, uint64_t* bytes, std::string* why);
    // -newTextureWithDescriptor:iosurface:plane: for plane 0: a texture whose rows are IOSurface SURFACE_ID's pixels (the
    // kernel's surface buffer, command.hpp: surfaceBuffer), DESC's format, size and usage. nullptr with *why: no such
    // surface, more than one plane, a size past the surface's, rows the GPU cannot take (a pitch or a start that is not
    // a multiple of 64 bytes, or rows shorter than the width), a FourCC that is not the format's ('BGRA' for the BGRA8
    // pair, 'RGBA' for the RGBA8 pair; 0 is taken as any), a depth format.
    // A two-plane format (YCbCr8_420_2P) takes the surface's second plane too: CHROMA its offset in the surface's memory
    // and its row bytes, which the caller reads off the surface (the kernel describes plane 0 alone).
    struct SurfacePlane {
        uint64_t offset;
        uint32_t rowBytes;
    };
    static std::shared_ptr<Texture> wrapSurface(Gpu& gpu, uint32_t surfaceId, const TextureDesc& desc, std::string* why,
                                                const SurfacePlane* chroma = nullptr);
    // (ws-hm-planes) -newTextureWithDescriptor:iosurface:plane: for ONE plane of a multi-plane surface (VideoToolbox
    // writes a '420f' picture's Y plane as R32Uint, four luma bytes a texel, or R8Uint, and its CbCr plane as RG8): a
    // linear texture over that plane's rows inside the surface's buffer (the kernel imports the whole surface, so a
    // plane is a sub-range of it) -- GPU address the buffer's plus PLANE.offset, pitch PLANE.rowBytes, DESC's width and
    // height. What the caller reads off the surface: the plane's offset from the surface's base, its row bytes, its
    // width and height in elements and the bytes of an element (IOSurfaceGetBytesPerElementOfPlane). The texture's row
    // must fit the plane's (width x bytes a pixel <= the plane's width x bytes an element, and <= its row bytes), its
    // height the plane's. nullptr with *why where the GPU cannot address it in place (a pitch or a start that is not a
    // multiple of 64 bytes, rows past the surface): the caller then copies the plane (HM_PLANE_SHADOW).
    struct PlaneRows {
        uint64_t offset;
        uint32_t rowBytes, width, height, bytesPerElement;
    };
    static std::shared_ptr<Texture> wrapSurfacePlane(Gpu& gpu, uint32_t surfaceId, uint32_t plane, const TextureDesc& desc,
                                                     const PlaneRows& rows, std::string* why);
    // -[MTLBuffer newTextureWithDescriptor:offset:bytesPerRow:]: a texture whose rows are BUFFER's bytes from OFFSET,
    // BYTES_PER_ROW apart -- the same memory, so a write through either is seen through the other. One level of a
    // colour format, 1D or 2D; the rows the TP takes (a pitch and a start that are multiples of 64 bytes, as for a
    // surface), inside the buffer. nullptr with *why.
    static std::shared_ptr<Texture> overBuffer(std::shared_ptr<Buffer> buffer, uint64_t offset, uint64_t bytesPerRow, const TextureDesc& desc, std::string* why);
    // -newTextureViewWithPixelFormat:textureType:levels:slices:: a texture over PARENT's memory (a write through either
    // is seen through the other), in FORMAT -- PARENT's, or another colour format of the same bytes a pixel -- of TYPE,
    // levels BASE_LEVEL .. + LEVELS - 1 and slices BASE_SLICE .. + SLICES - 1 of PARENT. Served: every level from 0 in
    // PARENT's type (a prefix of its layout); one level L as a 2D texture (its rows are a 2D layout of their own); of
    // a one-level 2D array or cube, a slice as 2D, or a run of slices as a 2D array, or six as a cube. nullptr with *why.
    static std::shared_ptr<Texture> view(const std::shared_ptr<Texture>& parent, PixelFormat format, TextureType type, uint32_t baseLevel, uint32_t levels,
                                         uint32_t baseSlice, uint32_t slices, std::string* why);
    uint32_t surface() const { return surface_; }   // the IOSurface's ID, 0 for a texture of its own memory
    // what an argument buffer encodes for this texture (gpuResourceID), never 0, and the texture back from it while it
    // lives (nullptr after, or for an id no texture had)
    uint64_t resourceId() const { return id_; }
    static std::shared_ptr<Texture> byResourceId(uint64_t id);
    // -newTextureViewWithPixelFormat:...swizzle:: TEXTURE read through SWIZZLE (Metal's MTLTextureSwizzle numbers, red
    // to alpha: 0 zero, 1 one, 2 red, 3 green, 4 blue, 5 alpha), over what it already reads -- the format's own swizzle
    // and any of a view it is. Sampling alone: a store is not swizzled, in Metal either. nullptr with *why for a number
    // past 5.
    static std::shared_ptr<Texture> swizzled(const std::shared_ptr<Texture>& texture, const uint8_t swizzle[4], std::string* why);

    const TextureDesc& desc() const { return desc_; }
    uint32_t width() const { return desc_.width; }
    uint32_t height() const { return desc_.height; }
    uint32_t levels() const { return desc_.mipLevels; }
    // level L's place in the texture's memory (L < levels()); for an IOSurface's texture, its one level
    TextureLevel level(uint32_t l) const;
    uint64_t levelAddress(uint32_t l) const { return gpuAddress() + level(l).offset; }
    // a depth format's planes: the depth plane's bytes (its layer), and for Depth32Float_Stencil8 the S8 plane after it,
    // TILE6_3 as the depth one: fdl6_tile_alignment for cpp 1 (pitch to 128 bytes, rows to 32), 4096-aligned
    uint64_t depthPlaneBytes() const;
    uint64_t stencilOffset() const;
    uint64_t stencilPitch() const;
    uint64_t stencilPlaneBytes() const;
    PixelFormat format() const { return desc_.format; }
    TextureType type() const { return desc_.type; }
    uint32_t samples() const { return desc_.samples; }   // 1, or a multisample texture's 2 or 4 (each pixel's samples side by side)
    uint32_t depth() const { return desc_.depth; }
    uint32_t usage() const { return desc_.usage; }
    const FormatInfo& info() const { return *info_; }
    uint64_t bytesPerRow() const { return pitch_; }                  // the GPU's pitch
    const SurfacePlane& secondPlane() const { return chroma_; }      // two-plane format's second plane (offset in surface buffer, pitch)
    const std::shared_ptr<Buffer>& buffer() const { return buffer_; }
    uint64_t gpuAddress() const { return buffer_->gpuAddress() + offset_; }
    void* contents() const {                                          // the rows, write-combined (nullptr for a surface the driver maps nowhere, or a compressed texture)
        return buffer_->contents() != nullptr && !ubwc_ ? static_cast<uint8_t*>(buffer_->contents()) + offset_ : nullptr;
    }
    // TextureDesc::compressed: its flag buffer (the compression's metadata) in the GPU's memory, that buffer's pitch and
    // layer size in bytes, and its blocks across and down as log2 (fdl_layout's)
    bool compressed() const { return ubwc_; }
    // (redfin memless) made for MTLStorageModeMemoryless: its contents live only while a pass draws into it (Metal: a
    // memoryless attachment is never loaded nor stored). The plug-in says so (hakios_metal_texture_set_memoryless);
    // HM_MEMLESS decides what the render passes make of it (CommandBuffer::closePass)
    bool memoryless() const { return memoryless_.load(std::memory_order_relaxed); }
    void setMemoryless(bool on) const { memoryless_.store(on, std::memory_order_relaxed); }
    bool overBufferRows() const { return overBuffer_; }
    uint64_t flagAddress() const { return buffer_->gpuAddress() + ubwcOffset_; }
    uint32_t flagPitch() const { return ubwcPitch_; }
    uint32_t flagLayerSize() const { return ubwcLayerSize_; }

    // -replaceRegion:mipmapLevel:withBytes:bytesPerRow: for level 0: H rows of W pixels from BYTES, the caller's rows
    // BYTES_PER_ROW apart, into the texture's rows at (X, Y). False with *why when the region lies outside the texture
    // or the stride is shorter than W pixels.
    bool replace(uint32_t x, uint32_t y, uint32_t w, uint32_t h, const void* bytes, uint64_t bytesPerRow, std::string* why) {
        return replace(0, x, y, w, h, bytes, bytesPerRow, why);
    }
    // ...of mip level LEVEL, the region inside that level's size
    bool replace(uint32_t level, uint32_t x, uint32_t y, uint32_t w, uint32_t h, const void* bytes, uint64_t bytesPerRow, std::string* why);
    // -getBytes:bytesPerRow:fromRegion:mipmapLevel:, the other way (the write-combined rows are read once each)
    bool read(uint32_t x, uint32_t y, uint32_t w, uint32_t h, void* bytes, uint64_t bytesPerRow, std::string* why) const {
        return read(0, x, y, w, h, bytes, bytesPerRow, why);
    }
    bool read(uint32_t level, uint32_t x, uint32_t y, uint32_t w, uint32_t h, void* bytes, uint64_t bytesPerRow, std::string* why) const;
    // slices Z to Z + D - 1 of mip level LEVEL, each its rows (bytesPerRow apart) and the next BYTES_PER_IMAGE further on
    bool replaceSlices(uint32_t level, uint32_t x, uint32_t y, uint32_t z, uint32_t w, uint32_t h, uint32_t d, const void* bytes, uint64_t bytesPerRow,
                       uint64_t bytesPerImage, std::string* why);
    // (upstream d7170b7f) The bytes from its BYTES that replace (D 0) or replaceSlices (D slices) reads for a W x H
    // region at these strides, into *OUT: what a caller copying out of memory of a known length must check first.
    // False when the sum passes 2^64, which no memory holds.
    bool sourceBytes(uint32_t w, uint32_t h, uint32_t d, uint64_t bytesPerRow, uint64_t bytesPerImage, uint64_t* out) const;
    bool readSlices(uint32_t level, uint32_t x, uint32_t y, uint32_t z, uint32_t w, uint32_t h, uint32_t d, void* bytes, uint64_t bytesPerRow,
                    uint64_t bytesPerImage, std::string* why) const;
    // how far apart its slices are (ARRAY_PITCH): a 3D texture's depth slice (fd6_layout.c's size0 for level 0: the rows,
    // 4096-aligned); an array's or cube's layer, which holds every level of it (fdl6's layer_first: the 2D chain of its
    // levels, 4096-aligned) -- a view keeps its parent's; 0 for any other type
    uint64_t sliceBytes() const;

    // the descriptor a sam/isaml reads this texture through: TYPE 2D, PITCHALIGN log2(cpp), MIPLVLS 0, SAMPLES one,
    // DEPTH 1, ARRAY_PITCH the layer's bytes, the format's swap and swizzle (fd6_view.c:232-250)
    // (with mip levels: all of them, MIPLVLS levels - 1 and the layer the whole of them, fd6_view.c:232-250)
    a6xx::TexConst sampledDescriptor() const;
    // ...of mip level L alone: what a framebuffer fetch reads of an attachment drawn at that level
    a6xx::TexConst levelDescriptor(uint32_t level) const;
    // (redfin hmv3) a UBWC texture's fields into D (TILE6_3, WZYX, TILE_ALL, FLAG and the flag buffer): sampledDescriptor's and levelDescriptor's
    void ubwcDescriptor(a6xx::TexConst& d) const;
    // the descriptor a stib/ldib addresses it through, at IBO slot numSsbos + index: the same without PITCHALIGN,
    // MIPLVLS and SAMPLES (fd6_view.c:383-397)
    a6xx::TexConst storageDescriptor() const;
    // whether a shader that addresses a texture as T (its dim and array form) addresses this one as what it is: the
    // TP reads the descriptor's TYPE and DEPTH, not the instruction's dimension, so any other pairing reads wrong texels
    bool isShaped(const KernelTexture& t) const;
    // (redfin hmv2) an extended-range texture over a surface (FormatInfo::xr, HM_XR=1): the RGBA16Float texture a draw
    // samples in its place, its texels decoded now from the surface's rows by this processor -- a colour (code - 384) / 510,
    // the _sRGB twins' through the sRGB curve extended by symmetry, BGR10_XR's alpha 1. Two copies in turn, so that the
    // one a command buffer still on the GPU reads is not rewritten under it by the next. nullptr with *why
    // (redfin hmv10) NOW false: the copy alone, its texels decoded later by xrDecodeLate (HM_XR_LATE)
    std::shared_ptr<Texture> xrDecode(Gpu& gpu, std::string* why, bool now = true) const;
    // (redfin hmv10) HM_XR_LATE: xrDecode's copy (the slot's, or a new one) without its texels -- decoded later, at commit,
    // by xrDecodeLate; nullptr with *why
    std::shared_ptr<Texture> xrCopyFor(Gpu& gpu, std::string* why) const;
    // (redfin xrreuse) HM_XR_REUSE=1 (default 0): a surface's decoded copy is kept and drawn again, with no decode buffer,
    // while the IOSurface seed the plug-in saw at its last bind (xrTouch) and this process's own writes into extended-range
    // rows (xrLocalWrite: write-backs, xr_encode, replace) are those of the last decode sent, as ycbcrTouch / ycbcrCopyFor
    // for the YCbCr surfaces. HM_XR_REUSE=2 also wants a sum of every 16th row (xrRowsSum) unchanged, 3 of every row: a GPU
    // of another process writes the rows without moving the seed. No seed yet, a seed or a write since, a decode refused or failed,
    // HM_XR_CHECK's "changed after decode": decoded again, as before.
    using XrReuseKey = ::hakios::metal::XrReuseKey;   // (command.hpp)
    static int xrReuseMode();   // HM_XR_REUSE: 0 off (default), 1 seed, 2 seed and every 16th row's sum, 3 every row's
    void xrTouch(uint64_t seed) const;   // the surface's seed at a bind (the plug-in's IOSurfaceGetSeed)
    static void xrLocalWrite();          // this process wrote some extended-range rows (every kept copy decoded again)
    // xrDecode(now false)'s copy, with HM_XR_REUSE: the last one decoded if its key still holds (DECODE false), else one
    // no buffer in flight holds (DECODE true), KEY what it will hold once decoded (xrDone)
    std::shared_ptr<Texture> xrDecodeReuse(Gpu& gpu, bool* decode, XrReuseKey* key, std::string* why) const;
    // a decode of KEY into COPY was sent (GPU: the ring runs it before any later buffer) or done on the processor
    void xrDone(const std::shared_ptr<Texture>& copy, const XrReuseKey& key) const;
    void xrForget() const;   // the copy kept is not to be drawn again (a failed decode buffer, HM_XR_CHECK)
    // [0] decodes (copies to decode at commit), [1] draws that took the kept copy, [2] decodes with no seed known, [3] decodes
    // with the seed unmoved but the rows sum changed (HM_XR_REUSE=2), [4] kept copies forgotten, [5] decodes with HM_XR_REUSE
    // on and the seed or a local write moved
    static void xrReuseStats(uint64_t out[6]);
    static void xrReuseCount(int i);
    // the rows decoded now into COPY (xrCopyFor's); false when either is mapped nowhere. SUM: xrRowsSum's as decoded
    bool xrDecodeLate(Texture& copy, uint64_t* sum = nullptr) const;
    // (redfin hmv10) HM_XR_CHECK: a sum of every 16th row of the surface's codes (this processor's lines of them dropped
    // first): one taken at the decode and one at completion differ when another process's GPU wrote the rows after
    uint64_t xrRowsSum(uint32_t step = 16) const;   // (redfin xrreuse) STEP: every STEP-th row (HM_XR_REUSE=3: every row)
    // (redfin hmv11) HM_XR_GPU: the tables the xr_decode kernel reads, 3328 words each a half in its low 16 bits -- [0, 1024)
    // the codes' linear values, [1024, 2048) the _sRGB twins', [2048, 3072) BGRA10_XR alpha, [3072, 3328) 'b3a8' A8 alpha
    static const std::vector<uint32_t>& xrGpuTable();
    // (redfin hmv11) HM_XR_GPU_VERIFY: texels of COPY (an RGBA16Float copy the GPU decoded) that differ from this
    // surface's rows decoded on the processor now (every 8th row), out of *CHECKED
    uint64_t xrVerify(const Texture& copy, uint64_t* checked) const;
    // (redfin hmv4) HM_XR_RT=1 (default): an extended-range texture drawn into. No A6xx format writes the XR codes, so
    // a pass into one draws into an RGBA16Float companion of the same size (values as Metal's shader writes them, the
    // _sRGB twins' linear), shared by every Texture over the same IOSurface. LIVE while the companion holds what was
    // drawn last and the surface's rows do not yet: draws sample the companion then (xrLive), not a decoded copy of
    // stale rows. At the completion of a buffer that drew it the companion is written back into the rows as XR codes
    // (HM_XR_WB=1, default) and LIVE drops unless a later buffer drew it again (GEN). Before this a draw into an XR
    // target was refused: the snapshots CoreAnimation renders that way (rotation, app switcher, unlock) kept whatever
    // the surface held before -- an old landscape frame, or black.
    struct XrTarget {
        std::shared_ptr<Texture> tex;      // RGBA16Float, read | render target
        std::shared_ptr<Texture> sample;   // what a draw samples: tex, or (BGR10_XR) tex with alpha read as 1
        // bit 0 LIVE, above it GEN, the draws into it so far: a write-back drops LIVE only if no draw came after its own
        std::atomic<uint64_t> state{0};
        std::mutex wb;                     // one write-back (or decode into it) at a time
        mutable std::mutex views;          // (redfin hm-int5) a smaller texture's views of it being made
        bool live() const { return (state.load() & 1) != 0; }
        uint64_t drew() {                  // a draw into it: GEN + 1 and LIVE; the new state
            uint64_t old = state.load(), now;
            do now = (((old >> 1) + 1) << 1) | 1; while (!state.compare_exchange_weak(old, now));
            return now;
        }
        bool settled(uint64_t at) {        // after the write-back of what state AT drew: not live, unless drawn since
            return state.compare_exchange_strong(at, at & ~uint64_t(1));
        }
    };
    // the companion to draw into in this texture's place, its texels decoded first from the rows when LOAD and it is
    // not live (a pass that loads what the surface holds); nullptr with *why
    std::shared_ptr<XrTarget> xrTarget(Gpu& gpu, bool load, std::string* why) const;
    // the companion when it is live (holds newer texels than the rows), else nullptr
    std::shared_ptr<XrTarget> xrLive() const;
    // (redfin hm-int5) what a pass draws into and a draw samples in this texture's place: the companion itself, or, when
    // the companion is its surface's and larger than this texture (a texture over part of a surface), a view of this
    // texture's region of it (the same origin and rows)
    const Texture* xrRenderView(const XrTarget& t) const;
    std::shared_ptr<Texture> xrSampleView(const XrTarget& t) const;
    // (redfin hm-int5) HM_XR_WB=gpu: xr_encode's table, 196608 words: 10-bit code of each half (linear, sRGB), then [131072, 196608) A8 alpha (0..255)
    static const std::vector<uint32_t>& xrEncodeTable();
    // (redfin hm-int5) the region a write-back writes: this texture's size (0 0 when the companion is not its own size)
    uint32_t xrWidth() const { return desc_.width; }
    uint32_t xrHeight() const { return desc_.height; }
    // the companion's texels into this texture's rows as XR codes (the GPU is done with the buffer that drew them)
    // (redfin hm-int5) W x H from the start (0: this texture's size): a companion several textures drew through
    void xrWriteBack(const XrTarget& t, uint32_t w = 0, uint32_t h = 0) const;
    static int xrRenderMode();   // HM_XR_RT: 1 (default) draw through the companion, 0 refuse as before
    static void setXrWriteBackModeForTesting(int mode);   // (redfin hm-int5) -1: the environment's; 0, 1 (cpu), 2 (gpu)
    static int xrWriteBackMode();   // HM_XR_WB: 1 (default) write back at completion, 0 never (the companion stays live)

    // (redfin hmyc) HM_YCBCR=native (the default; cpu: the plug-in's processor copy, as before): a two-plane '420f' /
    // '420v' surface sampled as Metal's YCbCr8_420_2P (500, CoreAnimation's photos and video frames) or RGB8_420_2P (540,
    // VideoToolbox's live wallpaper frames). Apple's texture unit converts YCbCr to RGB as it samples and CoreAnimation's
    // fixed_frag takes a 500 sample as the colour (its own fc_has_ycbcr_matrix path is for two textures of the planes,
    // not for this format); the A6xx TP returns (Y, Cb, Cr) raw. So a draw samples, in the texture's place, an RGBA8
    // copy that the ycbcr_decode kernel (tools/kernels/ycbcr_decode.ll) converts on the GPU straight from the surface's
    // two planes, in a buffer of its own sent just before the drawing one (as HM_XR_GPU). The copy is kept and decoded
    // again only when the plug-in says the surface changed (ycbcrTouch, its seed): a still picture is converted once.
    struct Ycbcr {
        uint8_t matrix = 0;        // 1 BT.601, 2 BT.709, 3 BT.2020 (0: not such a texture)
        bool full = true;          // full range ('420f'/'xf20'), else video range ('420v'/'x420')
        uint8_t planes = 0;        // 0 (500 NV12 RGB), 1 (540 raw 8b), 2 (543 raw P010), 3 (505 P010 RGB)
        uint8_t chromaLoc = 0;     // bit 0: midpoint X, bit 1: midpoint Y (0 = TopLeft cosited)
        uint64_t lumaOffset = 0, chromaOffset = 0;   // in the surface's memory
        uint32_t lumaRow = 0, chromaRow = 0;
    };
    // the texture over surface SURFACEID's two planes; refused (WHY) unless both planes lie in the surface with rows and
    // starts that are multiples of 4 bytes (the kernel reads words) and rows that hold the width
    static std::shared_ptr<Texture> wrapSurfaceYcbcr(Gpu& gpu, uint32_t surfaceId, uint32_t width, uint32_t height, const Ycbcr& yc,
                                                     std::string* why);
    bool ycbcrDecoded() const { return yc_.matrix != 0 && ycbcrLowerMode_ == 0; }
    uint8_t ycbcrLowerMode() const { return ycbcrLowerMode_; }
    const std::shared_ptr<Texture>& p010Chroma() const { return p010Chroma_; }
    const Ycbcr& ycbcr() const { return yc_; }
    // the surface's contents are GEN now (the plug-in's IOSurface seed): the next draw decodes again if it moved
    void ycbcrTouch(uint64_t gen) const;
    // the copy a draw samples: the last one decoded, if it is of the surface's GEN (DECODE false), else one no buffer in
    // flight holds, to be decoded at commit (DECODE true, GEN the generation it will hold)
    std::shared_ptr<Texture> ycbcrCopyFor(Gpu& gpu, bool* decode, uint64_t* gen, std::string* why) const;
    // (DSP-14) return an idle decoded YCbCr copy to the per-Gpu reuse pool when its last ref drops
    static void recycleYcCopy(std::shared_ptr<Texture> copy);
    // a decode of GEN into COPY was sent (or done on the processor): later draws take COPY without decoding
    void ycbcrDone(const std::shared_ptr<Texture>& copy, uint64_t gen) const;
    // the processor's decode into COPY (the GPU's fallback): the same integers as the kernel, bit for bit
    bool ycbcrDecodeInto(Texture& copy) const;
    // 16.16 fixed point {Y scale, Cr->R, Cb->G, Cr->G, Cb->B, luma offset} of MATRIX (1 BT.601, 2 BT.709) and range
    static void ycbcrCoefficients(int matrix, bool full, int32_t k[6]);
    // the conversion itself, by rows (4:2:0, nearest chroma), into RGBA8 OUT: ycbcr_decode's arithmetic on the processor;
    // also the plug-in's HM_YCBCR=cpu copy, so both paths draw the same bytes
    static void ycbcrConvertRows(const uint8_t* luma, uint64_t lumaRow, const uint8_t* chroma, uint64_t chromaRow, uint32_t width,
                                 uint32_t height, int matrix, bool full, bool planes, uint8_t* out, uint64_t outRow);
    // HM_YCBCR: 1 native (default), 0 cpu (the plug-in reads it; the core serves wrapSurfaceYcbcr either way)
    static int ycbcrMode();
    // (GPU-23 part 2) HM_YCBCR_TP: 1 (default) a 540 (RGB8_420_2P) texture is the TP's two-plane read of the surface
    // in place (c_api hakios_metal_texture_new_ycbcr), 0 the decoded copy as before; ycbcrTpCount tallies both outcomes
    // and logs the first few refusals and a running count
    static int ycbcrTpMode();
    // (GPU-23 part 2) a 540 texture over a '420f'/'420v' surface's two planes, read by the TP in place: R Cr, G Y, B Cb, A one;
    // nullptr (and WHY) when the TP cannot take the planes, the caller then decodes as before
    static std::shared_ptr<Texture> wrapSurface540(Gpu& gpu, uint32_t surfaceId, uint32_t width, uint32_t height, const Ycbcr& yc, std::string* why);
    // (GPU-26) Native in-place format 500 (NV12 FMT6_R8_G8B8_2PLANE_420_UNORM + shader YUV->RGB lowering)
    static std::shared_ptr<Texture> wrapSurface500(Gpu& gpu, uint32_t surfaceId, uint32_t width, uint32_t height, const Ycbcr& yc, std::string* why);
    // (GPU-26) Native in-place P010 (x420/xf20: R16Unorm luma + RG16Unorm chroma view + shader lowering)
    static std::shared_ptr<Texture> wrapSurfaceP010(Gpu& gpu, uint32_t surfaceId, uint32_t width, uint32_t height, const Ycbcr& yc, std::string* why);
    static void ycbcrTpCount(bool inPlace, const std::string* why = nullptr, int kind = 540);
    static void setYcbcrTpModeForTesting(int mode);   // -1: environment's; 0: decode fallback; 1: native in-place
    // (redfin hm-ycsync) HM_YCBCR_SYNC (bits; 1 = 3 = both, 0 = as hmyc): 1 three RGBA8 copies by turns, each decoded
    // again in place once no buffer holds it, instead of a new buffer from the kernel whenever the other of two slots is
    // still in flight (a fresh copy every such frame); 2 a decode published (ycbcrDone: later draws take the copy undecoded) only once its decode buffer
    // is on the ring, after submit -- never before, where another thread's buffer could reach the ring first and sample
    // the copy undecoded. 'p' / 's' for one of them alone.
    static int ycbcrSync();
    static void setYcbcrSyncForTesting(int v);   // tests: 0 / 3, -1 the environment's again
    // [0] copies made (new buffers), [1] of them into an empty slot, [2] decodes into a copy reused in place, [3] 0
    static void ycbcrCopyStats(uint64_t out[4]);
    // (GPU-16) evict idle (use_count==1) decoded XR/YCbCr copies: budgetBytes==0 drops all idle,
    // budgetBytes>0 trims oldest-used idle copies until total cached decoded copy bytes <= budgetBytes.
    static uint64_t purgeDecodedCopies(uint64_t budgetBytes = 0, const Texture* keep = nullptr);
    uint64_t dropIdleDecodedCopies(bool forceAll = true) const;

private:
    // (redfin ws-hm-ubwc) a surface the kernel made compressed, as a compressed texture over it (HM_UBWC_DISPLAY=1)
    static std::shared_ptr<Texture> wrapUbwcSurface(Gpu& gpu, std::shared_ptr<Buffer> buffer, const SurfaceInfo& s, const HakiosSurfaceUbwc& u,
                                                    const std::string& name, const TextureDesc& desc, const FormatInfo* info, uint32_t surfaceId,
                                                    std::string* why);
    static std::shared_ptr<Texture> wrapTwoPlanes(std::shared_ptr<Buffer> buffer, const SurfaceInfo& s, const std::string& name, const TextureDesc& desc,
                                                  const FormatInfo* info, const SurfacePlane* chroma, std::string* why);
    Texture(std::shared_ptr<Buffer> buffer, const TextureDesc& desc, const FormatInfo* info, uint64_t pitch, uint64_t offset = 0,
            uint32_t pitchAlign = ~0u, uint32_t surface = 0)
        : buffer_(std::move(buffer)), desc_(desc), info_(info), pitch_(pitch), offset_(offset), pitchAlign_(pitchAlign), surface_(surface) {}
    std::shared_ptr<Buffer> buffer_;
    TextureDesc desc_;
    const FormatInfo* info_;
    uint64_t pitch_;
    uint64_t offset_;        // where the pixels start in the buffer (an IOSurface's offset; 0 for a texture of its own)
    uint32_t pitchAlign_;    // TEX_CONST_2.PITCHALIGN; ~0u: log2(cpp), the layout's own (texturePitch)
    uint32_t surface_;
    uint64_t layerPitch_ = 0;   // a view's: its parent's sliceBytes, which a level or a run of levels does not recompute
    uint8_t swizzle_[4] = {2, 3, 4, 5};   // Metal's numbers (swizzled): the identity unless a swizzled view
    uint32_t swizzleWord(uint32_t dword0) const;   // TEX_CONST_0 with this texture's swizzle over the format's
    uint64_t id_ = 0;
    static std::shared_ptr<Texture> adopt(Texture* t);   // every Texture is made through this: its id, and the registry
    SurfacePlane chroma_{0, 0};   // a two-plane format's second plane, in the buffer
    bool overBuffer_ = false;     // made by overBuffer: its rows a Buffer's, which the CPU writes as it likes
    bool ubwc_ = false;           // TextureDesc::compressed: TILE6_3 and a flag buffer
    mutable std::atomic<bool> memoryless_{false};   // (redfin memless) MTLStorageModeMemoryless
  public:
    // (ws-hm-ubwc2) HM_UBWC_LOG: whether anything has written this compressed texture yet (a draw, a fill, a copy)
    bool ubwcFirstUse() const { return !ubwcUsed_.exchange(true, std::memory_order_relaxed); }
    // (GPU-37) HM_UBWC_FASTZERO: defer full-surface CPU pixel memset to GPU CP_BLIT solid-zero (or skip on full Clear)
    bool needsUbwcZero() const { return ubwcNeedsZero_.load(std::memory_order_acquire); }
    bool takeUbwcZero() const { return ubwcNeedsZero_.exchange(false, std::memory_order_acq_rel); }
    void clearUbwcZero() const { ubwcNeedsZero_.store(false, std::memory_order_release); }
  private:
    mutable std::atomic<bool> ubwcUsed_{false};
    mutable std::atomic<bool> ubwcNeedsZero_{false};
    // ...and the linear rows this processor writes and reads (replace, read): copied into the compressed layout by the
    // GPU before a draw samples the texture after they changed (CommandBuffer::draw, freshen)
    std::shared_ptr<Texture> staging_;
    mutable std::atomic<bool> stale_{false};
    mutable std::shared_ptr<Texture> xrCopy_[2];
    mutable std::atomic<uint32_t> xrNext_{0};
    mutable std::mutex xrReuseLock_;      // (redfin xrreuse) HM_XR_REUSE: the slot decoded last and of what
    mutable int xrDoneSlot_ = -1;
    mutable XrReuseKey xrDone_;
    mutable std::shared_ptr<XrTarget> xrTarget_;   // (redfin hmv4) xrTarget's, under xrLock()
    void xrDecodeInto(uint8_t* out, uint64_t outPitch) const;
    // (redfin hm-int5) W x H of the rows from the texture's start (a companion's whole surface, not the texture's size)
    void xrDecodeRect(uint8_t* out, uint64_t outPitch, uint32_t w, uint32_t h) const;
    uint32_t surfaceW_ = 0, surfaceH_ = 0;   // (redfin hm-int5) wrapSurface's: the IOSurface's own size (0: not a surface)
    mutable std::shared_ptr<Texture> xrRtView_, xrSampleView_;   // (redfin hm-int5) this texture's region of a larger companion
    mutable const XrTarget* xrViewsOf_ = nullptr;
    mutable std::atomic<bool> xrSaid_{false};   // (redfin hm-int5) HM_XR_TRACE: said once a texture
    void xrCompanionSize(uint32_t* w, uint32_t* h) const;
    void xrTrace(const XrTarget& t, bool load) const;   // the rows decoded as RGBA16Float texels
    Ycbcr yc_;                                       // (redfin hmyc) wrapSurfaceYcbcr / wrapSurface500 / wrapSurfaceP010
    uint8_t ycbcrLowerMode_ = 0;                     // (GPU-26) YcbcrLowerMode (0 = none/decoded, 1 = 500, 2 = P010 raw, 3 = P010 RGB)
    std::shared_ptr<Texture> p010Chroma_;            // (GPU-26) RG16Unorm plane-1 view for in-place P010
    mutable std::mutex ycLock_;
    mutable uint64_t ycGen_ = 0;                     // the surface's contents (ycbcrTouch)
    static constexpr int kYcSlots = 3;               // (redfin hm-ycsync) HM_YCBCR_SYNC bit 1: three; else slots 0 and 1 alone
    mutable std::shared_ptr<Texture> ycCopy_[kYcSlots];   // the copies decoded into, by turns
    mutable int ycDoneSlot_ = -1;                    // the slot decoded last (sent), and of which generation
    mutable uint64_t ycDoneGen_ = 0;
    mutable std::atomic<uint64_t> xrUseSeq_{0};      // (GPU-16) LRU stamp for decoded XR copy eviction
    mutable std::atomic<uint64_t> ycUseSeq_{0};      // (GPU-16) LRU stamp for decoded YCbCr copy eviction
public:
    const Texture* staging() const { return staging_.get(); }
    bool takeStale() const { return stale_.exchange(false); }   // true once a draw is to copy the rows in
    void markStale() const { stale_ = true; }
    // (GPU-39) Lazy 8x8-block LRZ auxiliary buffer for 1x depth textures on Adreno 620
    std::shared_ptr<Buffer> ensureLrz(Gpu& gpu, uint32_t* outPitch, uint32_t* outHeight) const;
private:
    mutable std::mutex lrzLock_;
    mutable std::shared_ptr<Buffer> lrzBuf_;
    mutable uint32_t lrzPitch_ = 0, lrzHeight_ = 0;
    mutable std::atomic<bool> sampledDescReady_{false};   // (GPU-34) cached sampledDescriptor()
    mutable a6xx::TexConst sampledDesc_{};
    uint64_t ubwcOffset_ = 0;
    uint32_t ubwcPitch_ = 0, ubwcLayerSize_ = 0, ubwcLogW_ = 0, ubwcLogH_ = 0;
    void takeUbwc(const Texture& p) {
        ubwc_ = p.ubwc_, ubwcOffset_ = p.ubwcOffset_, ubwcPitch_ = p.ubwcPitch_, ubwcLayerSize_ = p.ubwcLayerSize_;
        ubwcLogW_ = p.ubwcLogW_, ubwcLogH_ = p.ubwcLogH_;
    }
};

// The border colour table a sampler's BCOLOR indexes, 128 bytes an entry: Metal's MTLSamplerBorderColor in its own
// numbering, TransparentBlack 0, OpaqueBlack 1, OpaqueWhite 2, each packed once per format family the TP may read the
// border as (fd6_bcolor_entry: fp32, unorm16, snorm16, fp16, 565, 5551, 4444, unorm8, snorm8, 10:10:10:2, z24, srgb),
// as turnip packs its built-in colours (tu_util.h: tu6_pack_border_color); the TP picks the field of the texture's format
void writeBorderColors(uint8_t* table);

// MTLSamplerDescriptor's fields in Metal's numbering (MTLSampler.h), with Metal's defaults
struct SamplerDesc {
    uint32_t minFilter = 0;              // MTLSamplerMinMagFilter: Nearest 0, Linear 1; 2 is bicubic, which Metal offers a constexpr sampler alone
    uint32_t magFilter = 0;
    uint32_t mipFilter = 0;              // MTLSamplerMipFilter: NotMipmapped 0, Nearest 1, Linear 2
    uint32_t sAddress = 0;               // MTLSamplerAddressMode: ClampToEdge 0, MirrorClampToEdge 1, Repeat 2, MirrorRepeat 3,
    uint32_t tAddress = 0;               //   ClampToZero 4, ClampToBorderColor 5
    uint32_t rAddress = 0;
    bool normalizedCoordinates = true;   // false: Metal's coord::pixel, TEX_SAMP_1.UNNORM_COORDS
    float lodMinClamp = 0.0f;
    float lodMaxClamp = 3.4028235e38f;   // FLT_MAX, Metal's default; clamped to the field's 4095/256 when encoded
    uint32_t maxAnisotropy = 1;
    uint32_t compareFunction = 0;        // MTLCompareFunction: Never 0, Less 1, Equal 2, LessEqual 3, Greater 4, NotEqual 5, GreaterEqual 6, Always 7
    uint32_t borderColor = 0;            // MTLSamplerBorderColor: TransparentBlack 0, OpaqueBlack 1, OpaqueWhite 2
};

// The four TEX_SAMP dwords, computed once at creation: a dispatch copies them into its own table, so a Sampler has no
// life of its own on the GPU and freeing one needs no in-flight case.
struct Sampler {
    uint32_t words[4] = {};
    uint64_t id = 0;   // makeSampler's: what an argument buffer encodes for it (gpuResourceID), never 0
};
// the sampler makeSampler made with ID, as it was made (a copy kept for the process: samplers are 24 bytes and few);
// nullptr for an id makeSampler never gave
const Sampler* samplerById(uint64_t id);

// Metal's descriptor as the a6xx sampler words, as Gallium's fd6_sampler_state_create encodes PIPE's (fd6_texture.cc:250-306):
// NotMipmapped sets MIPFILTER_LINEAR_FAR as Gallium does for PIPE_TEX_MIPFILTER_NONE; ClampToZero and ClampToBorderColor
// with TransparentBlack are CLAMP_TO_BORDER with border colour 0, the zero entry of the table every dispatch points the TP
// at (compute.hpp: kTableBorderColorAt), which with the alpha-less formats' SWIZ_W = ONE is exactly Metal's "transparent
// zero for formats with alpha, opaque zero without". False with *why for what is not served yet: OpaqueBlack/OpaqueWhite
// borders, MirrorClampToEdge (power-of-two sizes only on a6xx, and the sampler does not know the texture), anisotropy
// above 1, a compare function other than Never.
bool makeSampler(const SamplerDesc& desc, Sampler* out, std::string* why);

}  // namespace hakios::metal
