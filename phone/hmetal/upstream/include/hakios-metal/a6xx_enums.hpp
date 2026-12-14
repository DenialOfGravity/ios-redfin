// Adreno A6xx chip constants, enums, and field encoder (split from a6xx.hpp, GPU-38)
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace hakios::metal::a6xx {

// --- this chip -----------------------------------------------------------------------------------------------------
// From Mesa's src/freedreno/common/freedreno_devices.py: the entry for chip_id ...06030500 ("Adreno 7c+ Gen 3", every
// speedbin of the A635) is a6xx_base + a6xx_gen4 with num_ccu = 2.

inline constexpr uint32_t kChipId = 0x06030500;             // not-in-headers: freedreno_devices.py GPUId(chip_id=0x..06030500)
inline constexpr bool kHasLpac = true;                       // not-in-headers: freedreno_devices.py a6xx_gen4.has_lpac
inline constexpr bool kSupportsDoubleThreadsize = true;      // not-in-headers: freedreno_devices.py a6xx_base.supports_double_threadsize
// CP_LOAD_STATE6_0_NUM_UNIT for a shader (ST6_SHADER) is capped at this many instruction groups: Mesa's comment says
// the blob allows 128 but 128 hangs this generation, so 127 it is (a longer shader is fetched past the preload).
inline constexpr uint32_t kInstrCacheSize = 127;             // not-in-headers: freedreno_devices.py a6xx_gen4.instr_cache_size
inline constexpr uint32_t kFibersPerSp = 128 * 2 * 16;       // not-in-headers: freedreno_devices.py, the A635 entry (fibers_per_sp)
inline constexpr uint32_t kNumSpCores = 2;                   // not-in-headers: freedreno_devices.py num_sp_cores = num_ccu for the A635
inline constexpr uint32_t kCsSharedMemSize = 32 * 1024;      // not-in-headers: freedreno_devices.py, the A635 entry (cs_shared_mem_size)
inline constexpr uint32_t kThreadsizeBase = 64;              // not-in-headers: freedreno_devices.py A6xxGPUInfo default threadsize_base
inline constexpr uint32_t kMaxWaves = 16;                    // not-in-headers: freedreno_devices.py A6xxGPUInfo default max_waves
inline constexpr uint32_t kWaveGranularity = 2;              // not-in-headers: freedreno_devices.py, the A635 entry (wave_granularity)
// ir3's "no register": regid(63, 0) = 63 << 2 | 0. The *CONSTID / *REGID fields take it for a value the shader does
// not read (the work group size and offset constants, the linear local id), and it is what Mesa writes there.
inline constexpr uint32_t kRegidNone = 0xfc;                 // not-in-headers: ir3/instr-a3xx.h INVALID_REG = regid(63, 0)
// The alignments the XML gives the 64-bit address registers (reg64 align="..."); the generated header drops them.
inline constexpr uint32_t kSpCsObjStartAlign = 32;           // not-in-headers: a6xx.xml SP_CS_OBJ_START align="32"
inline constexpr uint32_t kSpCsPvtMemAddrAlign = 32;         // not-in-headers: a6xx.xml SP_CS_PVT_MEM_ADDR align="32"
inline constexpr uint32_t kSpCsIboAlign = 16;                // not-in-headers: a6xx.xml SP_CS_IBO align="16"
inline constexpr uint32_t kSpCsTexConstAlign = 64;           // not-in-headers: a6xx.xml SP_CS_TEX_CONST align="64"
inline constexpr uint32_t kSpCsTexSampAlign = 16;            // not-in-headers: a6xx.xml SP_CS_TEX_SAMP align="16"
// What both Mesa emitters give CP_WAIT_REG_MEM_5_DELAY_LOOP_CYCLES when waiting for a timestamp (a choice, not a fact)
inline constexpr uint32_t kDelayLoopCycles = 16;             // not-in-headers: a6xx.cc cache_flush and fd6_emit.h fd6_cache_flush both pass 16

// --- enums ----------------------------------------------------------------------------------------------------------

enum a3xx_threadmode : uint32_t {
    MULTI = 0,                     // adreno_common.xml.h:174
    SINGLE = 1,                    // adreno_common.xml.h:175  one wave per SP at a time
};

enum a6xx_threadsize : uint32_t {
    THREAD64 = 0,                  // a6xx.xml.h:2299
    THREAD128 = 1,                 // a6xx.xml.h:2300  ir3's double_threadsize; this chip supports it
};

// The split of the local buffer between constants and shared memory; must be at least the shader's CONSTLEN.
enum a6xx_const_ram_mode : uint32_t {
    CONSTLEN_128 = 0,              // a6xx.xml.h:2304
    CONSTLEN_192 = 1,              // a6xx.xml.h:2305
    CONSTLEN_256 = 2,              // a6xx.xml.h:2306
    CONSTLEN_512 = 3,              // a6xx.xml.h:2307  the XML says a7xx only; a6xx.cc's ladder still picks it above 256
};

enum a6xx_isam_mode : uint32_t {
    ISAMMODE_CL = 1,               // a6xx.xml.h:2321
    ISAMMODE_GL = 2,               // a6xx.xml.h:2322  what computerator and Gallium set in SP_MODE_CONTROL
};

enum a6xx_tile_mode : uint32_t {
    TILE6_LINEAR = 0,              // a6xx.xml.h:57
    TILE6_2 = 2,                   // a6xx.xml.h:58  GMEM's own layout: a fetch from a GMEM attachment reads through it (tu_emit_input_attachments)
    TILE6_3 = 3,                   // a6xx.xml.h:59  the depth buffer's layout: the hardware has no linear one (fd6_layout.c:157-164)
};

// The texture formats served (texture.hpp's table), as fd6_format_table.c's .tex column names them for the Metal
// pixel formats: the sRGB ones are the UNORM format plus TEX_CONST_0_SRGB, BGRA8 is 8_8_8_8_UNORM with SWAP WXYZ.
enum a6xx_format : uint32_t {
    FMT6_A8_UNORM = 2,             // a6xx.xml.h:63   A8Unorm: the TP returns (0, 0, 0, a) and the RB writes alpha (fd6_format_table.c:53 _TC)
    FMT6_8_UNORM = 3,              // a6xx.xml.h:64   R8Unorm
    FMT6_5_5_5_1_UNORM = 10,       // a6xx.xml.h:69   BGR5A1Unorm with SWAP = WXYZ (fd6_format_table.c:111 _TC(B5G5R5A1_UNORM))
    FMT6_5_6_5_UNORM = 14,         // a6xx.xml.h:71   B5G6R5Unorm with SWAP = WXYZ (fd6_format_table.c:108 _TC(B5G6R5_UNORM))
    FMT6_8_UINT = 5,               // a6xx.xml.h:66   a stencil plane (S8_UINT: fd6_format_table.c, the 2D engine's clear of it)
    FMT6_16_UNORM = 21,            // a6xx.xml.h:77   R16Unorm (fd6_format_table.c:70 VTC)
    FMT6_16_UINT = 24,             // a6xx.xml.h:80   R16Uint (:72 VTC)
    FMT6_16_SINT = 25,             // a6xx.xml.h:81   R16Sint (:73 VTC)
    FMT6_16_FLOAT = 23,            // a6xx.xml.h:79   R16Float (fd6_format_table.c:76 VTC)
    FMT6_8_8_UNORM = 15,           // a6xx.xml.h:72   RG8Unorm
    FMT6_8_8_8_8_UNORM = 48,       // a6xx.xml.h:86   RGBA8Unorm, RGBA8Unorm_sRGB, and with SWAP = WXYZ the BGRA8 pair
    FMT6_32_FLOAT = 74,            // a6xx.xml.h:105  R32Float
    FMT6_32_UINT = 75,             // a6xx.xml.h:106  a raw buffer: one dword per element; R32Uint
    FMT6_10_10_10_2_UNORM = 54,    // a6xx.xml.h:92  RGB10A2 to the TP (fd6_format_table.c:202 FMT(R10G10B10A2_UNORM, ..., 10_10_10_2_UNORM_DEST))
    FMT6_10_10_10_2_UNORM_DEST = 55,   // a6xx.xml.h:93  ...and to the RB and the 2D engine's destination: the colour column
    FMT6_11_11_10_FLOAT = 66,      // a6xx.xml.h:97  R11G11B10 float, red in the low bits (fd6_format_table.c:216 VTC(R11G11B10_FLOAT, 11_11_10_FLOAT, WZYX))
    FMT6_16_16_FLOAT = 69,         // a6xx.xml.h:100  a half2 vertex attribute (fd6_format_table.c:155 VTC(R16G16_FLOAT, 16_16_FLOAT, WZYX))
    FMT6_16_16_16_16_FLOAT = 98,   // a6xx.xml.h:116  RGBA16Float
    FMT6_32_32_FLOAT = 103,        // a6xx.xml.h:121  a float2 vertex attribute (fd6_format_table.c:258 VTC(R32G32_FLOAT, 32_32_FLOAT, WZYX))
    FMT6_32_32_UINT = 104,         // a6xx.xml.h:122
    FMT6_32_32_32_FLOAT = 116,     // a6xx.xml.h:129  a float3 attribute
    FMT6_32_32_32_32_FLOAT = 130,  // a6xx.xml.h:133  RGBA32Float
    FMT6_R8_G8B8_2PLANE_420_UNORM = 142,   // a6xx.xml.h:139  NV12: Y and an interleaved CbCr plane at half size (fd6_format_table.c:357-358)
    FMT6_32_32_32_32_UINT = 131,   // a6xx.xml.h:134  RGBA32Uint
    // vertex attribute formats (render.cpp's kVertexFormats; fd6_format_table.c's V column)
    FMT6_8_SNORM = 4,              // a6xx.xml.h:65
    FMT6_8_SINT = 6,               // a6xx.xml.h:67
    FMT6_8_8_SNORM = 16,           // a6xx.xml.h:73
    FMT6_8_8_UINT = 17,            // a6xx.xml.h:74
    FMT6_8_8_SINT = 18,            // a6xx.xml.h:75
    FMT6_8_8_8_UNORM = 33,         // a6xx.xml.h:82
    FMT6_8_8_8_SNORM = 34,         // a6xx.xml.h:83
    FMT6_8_8_8_UINT = 35,          // a6xx.xml.h:84
    FMT6_8_8_8_SINT = 36,          // a6xx.xml.h:85
    FMT6_8_8_8_8_SNORM = 50,       // a6xx.xml.h:88
    FMT6_8_8_8_8_UINT = 51,        // a6xx.xml.h:89
    FMT6_8_8_8_8_SINT = 52,        // a6xx.xml.h:90
    FMT6_16_SNORM = 22,            // a6xx.xml.h:78
    FMT6_16_16_UNORM = 67,         // a6xx.xml.h:98
    FMT6_16_16_SNORM = 68,         // a6xx.xml.h:99
    FMT6_16_16_UINT = 70,          // a6xx.xml.h:101
    FMT6_16_16_SINT = 71,          // a6xx.xml.h:102
    FMT6_16_16_16_UNORM = 88,      // a6xx.xml.h:109
    FMT6_16_16_16_SNORM = 89,      // a6xx.xml.h:110
    FMT6_16_16_16_FLOAT = 90,      // a6xx.xml.h:111
    FMT6_16_16_16_UINT = 91,       // a6xx.xml.h:112
    FMT6_16_16_16_SINT = 92,       // a6xx.xml.h:113
    FMT6_16_16_16_16_UNORM = 96,   // a6xx.xml.h:114
    FMT6_16_16_16_16_SNORM = 97,   // a6xx.xml.h:115
    FMT6_16_16_16_16_UINT = 99,    // a6xx.xml.h:117
    FMT6_16_16_16_16_SINT = 100,   // a6xx.xml.h:118
    FMT6_32_SINT = 76,             // a6xx.xml.h:107
    FMT6_32_32_SINT = 105,         // a6xx.xml.h:123
    FMT6_32_32_32_UINT = 114,      // a6xx.xml.h:127
    FMT6_32_32_32_SINT = 115,      // a6xx.xml.h:128
    FMT6_32_32_32_32_SINT = 132,   // a6xx.xml.h:135
    // ASTC (LDR and sRGB alike: TEX_CONST_0.SRGB tells them apart), sampled only (fd6_format_table.c's _T_ rows)
    // ETC2 and EAC, 4 x 4 blocks of 8 or 16 bytes: sampled alone (fd6_format_table.c:290-299, _T_ rows)
    FMT6_ETC2_RG11_UNORM = 171,    // a6xx.xml.h:156
    FMT6_ETC2_RG11_SNORM = 172,
    FMT6_ETC2_R11_UNORM = 173,
    FMT6_ETC2_R11_SNORM = 174,
    FMT6_ETC2_RGB8 = 176,          // a6xx.xml.h:161
    FMT6_ETC2_RGBA8 = 177,
    FMT6_ETC2_RGB8A1 = 178,
    FMT6_ASTC_4x4 = 193,           // a6xx.xml.h:174
    FMT6_ASTC_5x4 = 194,           // a6xx.xml.h:175
    FMT6_ASTC_5x5 = 195,           // a6xx.xml.h:176
    FMT6_ASTC_6x5 = 196,           // a6xx.xml.h:177
    FMT6_ASTC_6x6 = 197,           // a6xx.xml.h:178
    FMT6_ASTC_8x5 = 198,           // a6xx.xml.h:179
    FMT6_ASTC_8x6 = 199,           // a6xx.xml.h:180
    FMT6_ASTC_8x8 = 200,           // a6xx.xml.h:181
    FMT6_ASTC_10x5 = 201,          // a6xx.xml.h:182
    FMT6_ASTC_10x6 = 202,          // a6xx.xml.h:183
    FMT6_ASTC_10x8 = 203,          // a6xx.xml.h:184
    FMT6_ASTC_10x10 = 204,         // a6xx.xml.h:185
    FMT6_ASTC_12x10 = 205,         // a6xx.xml.h:186
    FMT6_ASTC_12x12 = 206,         // a6xx.xml.h:187
    FMT6_NONE = 255,               // a6xx.xml.h:189  what the fake GPU's bytes-per-pixel table answers for a format it does not know
};

// TEX_CONST_0.SWAP: the component order in memory, applied before the border colour (the XML); the swizzle after
enum a3xx_color_swap : uint32_t {
    WZYX = 0,                      // adreno_common.xml.h:189  RGBA order in memory: every served format but BGRA
    WXYZ = 1,                      // adreno_common.xml.h:190  BGRA order (fd6_format_table.c:174)
    ZYXW = 2,                      // adreno_common.xml.h:191
    XYZW = 3,                      // adreno_common.xml.h:192
};

enum a3xx_msaa_samples : uint32_t {
    MSAA_ONE = 0,                  // adreno_common.xml.h:167  TEX_CONST_0.SAMPLES of every texture served (no MSAA)
    MSAA_TWO = 1,                  // adreno_common.xml.h:168
    MSAA_FOUR = 2,                 // adreno_common.xml.h:169
    MSAA_EIGHT = 3,                // adreno_common.xml.h:170
};

// TEX_SAMP_1.COMPARE_FUNC. MTLCompareFunction (MTLDepthStencil.h: Never 0, Less, Equal, LessEqual, Greater, NotEqual,
// GreaterEqual, Always 7) has the same order, as PIPE_FUNC and VkCompareOp do (Gallium and turnip cast 1:1).
enum adreno_compare_func : uint32_t {
    FUNC_NEVER = 0,                // adreno_common.xml.h:70
    FUNC_LESS = 1,                 // adreno_common.xml.h:71
    FUNC_EQUAL = 2,                // adreno_common.xml.h:72
    FUNC_LEQUAL = 3,               // adreno_common.xml.h:73
    FUNC_GREATER = 4,              // adreno_common.xml.h:74
    FUNC_NOTEQUAL = 5,             // adreno_common.xml.h:75
    FUNC_GEQUAL = 6,               // adreno_common.xml.h:76
    FUNC_ALWAYS = 7,               // adreno_common.xml.h:77
};

enum a6xx_tex_type : uint32_t {
    A6XX_TEX_1D = 0,               // a6xx.xml.h:1130
    A6XX_TEX_2D = 1,               // a6xx.xml.h:1131
    A6XX_TEX_CUBE = 2,             // a6xx.xml.h:1132
    A6XX_TEX_3D = 3,               // a6xx.xml.h:1133
    A6XX_TEX_BUFFER = 4,           // a6xx.xml.h:1134  a buffer view: WIDTH/HEIGHT hold the element count
    A6XX_TEX_IMG_BUFFER = 5,       // a6xx.xml.h:1135
};

enum a6xx_tex_swiz : uint32_t {
    A6XX_TEX_X = 0,                // a6xx.xml.h:2362
    A6XX_TEX_Y = 1,                // a6xx.xml.h:2363
    A6XX_TEX_Z = 2,                // a6xx.xml.h:2364
    A6XX_TEX_W = 3,                // a6xx.xml.h:2365
    A6XX_TEX_ZERO = 4,             // a6xx.xml.h:2366
    A6XX_TEX_ONE = 5,              // a6xx.xml.h:2367  what SWIZ_W reads for a format without alpha (fdl6_format_swiz, fd6_view.c:117-120)
};

// TEX_SAMP_0.XY_MAG / XY_MIN. Gallium (fd6_texture.cc tex_filter): nearest -> NEAREST, linear -> LINEAR, or ANISO when
// the anisotropy field is not ANISO_1.
enum a6xx_tex_filter : uint32_t {
    A6XX_TEX_NEAREST = 0,          // a6xx.xml.h:2333
    A6XX_TEX_LINEAR = 1,           // a6xx.xml.h:2334
    A6XX_TEX_ANISO = 2,            // a6xx.xml.h:2335
    A6XX_TEX_CUBIC = 3,            // a6xx.xml.h:2336  "a650 only" (the XML)
};

// TEX_SAMP_0.WRAP_S/T/R. Not MTLSamplerAddressMode's order (ClampToEdge 0, MirrorClampToEdge 1, Repeat 2, MirrorRepeat 3,
// ClampToZero 4, ClampToBorderColor 5): texture.cpp maps. MIRROR_CLAMP "only works for PoT" (fd6_texture.cc:47).
enum a6xx_tex_clamp : uint32_t {
    A6XX_TEX_REPEAT = 0,           // a6xx.xml.h:2340
    A6XX_TEX_CLAMP_TO_EDGE = 1,    // a6xx.xml.h:2341
    A6XX_TEX_MIRROR_REPEAT = 2,    // a6xx.xml.h:2342
    A6XX_TEX_CLAMP_TO_BORDER = 3,  // a6xx.xml.h:2343  Metal's ClampToZero: border entry 0 of the zero table (TEX_SAMP_2.BCOLOR 0)
    A6XX_TEX_MIRROR_CLAMP = 4,     // a6xx.xml.h:2344
};

// TEX_SAMP_0.ANISO: Gallium's util_last_bit(MIN2(max_anisotropy >> 1, 8)) maps 1, 2, 4, 8, 16 to these in order
enum a6xx_tex_aniso : uint32_t {
    A6XX_TEX_ANISO_1 = 0,          // a6xx.xml.h:2348
    A6XX_TEX_ANISO_2 = 1,          // a6xx.xml.h:2349
    A6XX_TEX_ANISO_4 = 2,          // a6xx.xml.h:2350
    A6XX_TEX_ANISO_8 = 3,          // a6xx.xml.h:2351
    A6XX_TEX_ANISO_16 = 4,         // a6xx.xml.h:2352
};

enum a6xx_reduction_mode : uint32_t {
    A6XX_REDUCTION_MODE_AVERAGE = 0,   // a6xx.xml.h:2356  the filter's weighted mean: every Metal sampler
    A6XX_REDUCTION_MODE_MIN = 1,       // a6xx.xml.h:2357
    A6XX_REDUCTION_MODE_MAX = 2,       // a6xx.xml.h:2358
};

// CP_LOAD_STATE6: what is loaded, from where, and for which stage
enum a6xx_state_block : uint32_t {
    SB6_VS_TEX = 0,                // adreno_pm4.xml.h:405
    SB6_FS_TEX = 4,                // adreno_pm4.xml.h:409
    SB6_CS_TEX = 5,                // adreno_pm4.xml.h:410  compute textures and samplers
    SB6_VS_SHADER = 8,             // adreno_pm4.xml.h:411
    SB6_FS_SHADER = 12,            // adreno_pm4.xml.h:415
    SB6_CS_SHADER = 13,            // adreno_pm4.xml.h:416  the compute program, its constants, and (with ST6_IBO) its IBOs
    SB6_IBO = 14,                  // adreno_pm4.xml.h:417  the 3D pipeline's IBOs (CP_LOAD_STATE6, not _FRAG)
    SB6_CS_IBO = 15,               // adreno_pm4.xml.h:418
};

enum a6xx_state_type : uint32_t {
    ST6_SHADER = 0,                // adreno_pm4.xml.h:422  NUM_UNIT in instruction groups (ir3's instrlen)
    ST6_CONSTANTS = 1,             // adreno_pm4.xml.h:423  NUM_UNIT and DST_OFF in vec4
    ST6_UBO = 2,                   // adreno_pm4.xml.h:424
    ST6_IBO = 3,                   // adreno_pm4.xml.h:425  NUM_UNIT in 16-dword descriptors
};

enum a6xx_state_src : uint32_t {
    SS6_DIRECT = 0,                // adreno_pm4.xml.h:429  the data follows in the packet
    SS6_BINDLESS = 1,              // adreno_pm4.xml.h:430
    SS6_INDIRECT = 2,              // adreno_pm4.xml.h:431  the data is at EXT_SRC_ADDR
    SS6_UBO = 3,                   // adreno_pm4.xml.h:432
};

// CP_EVENT_WRITE's event. Several names share a value because the XML gives each generation its own name for the
// same number; only the A6XX ones a compute dispatch, a draw and their barriers use are here. turnip gives the
// 4-word form (an address and a value, no TIMESTAMP bit) to the events that complete asynchronously: RB_DONE_TS,
// CACHE_FLUSH_TS, PC_CCU_RESOLVE_TS, PC_CCU_FLUSH_DEPTH_TS, PC_CCU_FLUSH_COLOR_TS (freedreno_gpu_event.h:60-85
// needs_seqno); the invalidates, LRZ_FLUSH, LRZ_CLEAR, BLIT, LABEL and ZPASS_DONE are 1-word events.
enum vgt_event_type : uint32_t {
    CACHE_FLUSH_TS = 4,            // adreno_pm4.xml.h:60   flush the caches, then write the timestamp (Gallium's FD_CACHE_CLEAN)
    CACHE_FLUSH = 6,               // adreno_pm4.xml.h:62
    START_COMPUTE_CTRS = 15,       // adreno_pm4.xml.h:85
    STOP_COMPUTE_CTRS = 16,        // adreno_pm4.xml.h:86
    ZPASS_DONE = 21,               // adreno_pm4.xml.h:75
    CACHE_FLUSH_AND_INV_EVENT = 22, // adreno_pm4.xml.h:76  the A2xx name of the same value
    RB_DONE_TS = 22,               // adreno_pm4.xml.h:77   the GPU is done with everything before it; timestamp (FD_RB_DONE)
    PC_CCU_INVALIDATE_DEPTH = 24,  // adreno_pm4.xml.h:91
    PC_CCU_INVALIDATE_COLOR = 25,  // adreno_pm4.xml.h:92
    PC_CCU_RESOLVE_TS = 26,        // adreno_pm4.xml.h:93
    PC_CCU_FLUSH_DEPTH_TS = 28,    // adreno_pm4.xml.h:94
    PC_CCU_FLUSH_COLOR_TS = 29,    // adreno_pm4.xml.h:95   the colour CCU cache to memory: what puts a draw's pixels where the CPU reads them
    BLIT = 30,                     // adreno_pm4.xml.h:96
    LRZ_CLEAR = 37,                // adreno_pm4.xml.h:98
    UNK_2C = 44,                   // adreno_pm4.xml.h:106  before the binning pass's draws (emit_binning_pass)
    UNK_2D = 45,                   // adreno_pm4.xml.h:107  ...and after them
    LRZ_FLUSH = 38,                // adreno_pm4.xml.h:99   both witnesses end a sysmem pass with it (tu_lrz.cc:465; fd6_gmem.cc:2114)
    CACHE_INVALIDATE = 49,         // adreno_pm4.xml.h:108  invalidate UCHE: before reading what the CPU or a blit wrote
    LABEL = 63,                    // adreno_pm4.xml.h:109  a no-op event; Gallium's dummy to roll the register context
};

// CP_SET_MARKER's MODE: RM6_DIRECT_RENDER before a sysmem pass (tu_cmd_buffer.cc:2130-2131; fd6_gmem.cc:2041-2042);
// there is no RM6_BYPASS in this Mesa, value 1 is this name (adreno_pm4.xml:1797-1798)
enum a6xx_marker : uint32_t {
    RM6_DIRECT_RENDER = 1,         // adreno_pm4.xml.h:519
    RM6_BIN_VISIBILITY = 2,        // adreno_pm4.xml.h:520  the binning pass (emit_binning_pass)
    RM6_BIN_RENDER_START = 4,      // adreno_pm4.xml.h:522  a GMEM tile's draws begin (tu6_emit_tile_select)
    RM6_BIN_END_OF_DRAWS = 5,      // adreno_pm4.xml:1802  a binned tile's draws done (tu6_render_tile, under hw binning)
    RM6_BIN_RESOLVE = 6,           // adreno_pm4.xml.h:524  the tile's store to memory (tu6_emit_tile_store)
    RM6_BIN_RENDER_END = 7,        // adreno_pm4.xml.h:525
    RM6_COMPUTE = 8,               // adreno_pm4.xml.h:526
};

enum cp_cond_function : uint32_t {
    WRITE_ALWAYS = 0,              // adreno_pm4.xml.h:464
    WRITE_LT = 1,                  // adreno_pm4.xml.h:465
    WRITE_LE = 2,                  // adreno_pm4.xml.h:466
    WRITE_EQ = 3,                  // adreno_pm4.xml.h:467
    WRITE_NE = 4,                  // adreno_pm4.xml.h:468
    WRITE_GE = 5,                  // adreno_pm4.xml.h:469
    WRITE_GT = 6,                  // adreno_pm4.xml.h:470
};

enum poll_memory_type : uint32_t {
    POLL_REGISTER = 0,             // adreno_pm4.xml.h:474
    POLL_MEMORY = 1,               // adreno_pm4.xml.h:475
    POLL_SCRATCH = 2,              // adreno_pm4.xml.h:476
    POLL_ON_CHIP = 3,              // adreno_pm4.xml.h:477
};

// The type-7 opcodes a dispatch and a draw use (pm4.hpp has the ones every stream uses, under its own names).
enum Opcode : uint32_t {
    CP_WAIT_MEM_WRITES = 0x12,     // adreno_pm4.xml.h:283  in turnip's flush order, after CACHE_INVALIDATE (tu_cmd_buffer.cc:194-250)
    CP_WAIT_FOR_ME = 0x13,         // adreno_pm4.xml.h:270
    CP_SET_BIN_DATA5 = 0x2f,       // adreno_pm4.xml.h:227  a tile's visibility streams by address, 7 words (fd6_emit_tile_prep)
    CP_SET_BIN_DATA5_OFFSET = 0x2e,   // adreno_pm4.xml.h:329  ...by offsets from the VSC_*_ADDRESS registers, 4 words (tu6_emit_tile_select)
    CP_COND_WRITE5 = 0x45,         // adreno_pm4.xml:308  a word written where a register or word compares true (emit_vsc_overflow_test)
    CP_WAIT_MEM_GTE = 0x14,        // adreno_pm4.xml.h:326  wait until a memory word >= REF (signed)
    CP_SKIP_IB2_ENABLE_GLOBAL = 0x1d,  // adreno_pm4.xml.h:294  1 word, 0 at pass begin and end (tu_cmd_buffer.cc:2134-2135, 2161-2162); undocumented
    CP_SKIP_IB2_ENABLE_LOCAL = 0x23,   // adreno_pm4.xml.h:295  1 word, 1: fd6 only ("I think that is not required", fd6_gmem.cc:2048)
    CP_WAIT_FOR_IDLE = 0x26,       // adreno_pm4.xml.h:219
    CP_BLIT = 0x2c,                // adreno_pm4.xml.h:305  the 2D engine's run: a loadAction Clear's solid fill (r2d_run, tu_clear_blit.cc:551-570)
    CP_LOAD_STATE6_GEOM = 0x32,    // adreno_pm4.xml.h:308  the VS's loads (tu6_stage2opcode: VS -> GEOM, FS -> FRAG, tu_shader.cc:1349)
    CP_EXEC_CS = 0x33,             // adreno_pm4.xml.h:287
    CP_LOAD_STATE6_FRAG = 0x34,    // adreno_pm4.xml.h:309  what compute uses, for its shader, constants, IBOs and textures
    CP_LOAD_STATE6 = 0x36,         // adreno_pm4.xml.h:310
    CP_DRAW_INDX_OFFSET = 0x38,    // adreno_pm4.xml.h:272  the draw: 3 words without an index buffer (adreno_pm4.xml:906-916)
    CP_DRAW_INDIRECT_MULTI = 0x2a, // adreno_pm4.xml.h:275  an indirect draw, its words read from memory as it runs
    CP_WAIT_REG_MEM = 0x3c,        // adreno_pm4.xml.h:220
    CP_REG_TO_MEM = 0x3e,          // adreno_pm4.xml.h:228
    CP_INDIRECT_BUFFER = 0x3f,     // adreno_pm4.xml.h:216  (pm4.hpp's kIndirectBuffer; here for the batch-start sequence)
    CP_EXEC_CS_INDIRECT = 0x41,    // adreno_pm4.xml.h:286
    CP_MEM_TO_REG = 0x42,          // adreno_pm4.xml.h:285
    CP_SET_DRAW_STATE = 0x43,      // adreno_pm4.xml.h:271
    CP_EVENT_WRITE = 0x46,         // adreno_pm4.xml.h:234
    CP_SET_AMBLE = 0x55,           // adreno_pm4.xml.h:332  the IBs the CP runs around a context switch
    CP_CONTEXT_REG_BUNCH = 0x5c,   // adreno_pm4.xml.h:292  (register, value) pairs: turnip's stream-out disable and VFD_FETCH strides use it; not needed with type4
    CP_SET_MODE = 0x63,            // adreno_pm4.xml.h:307  Gallium writes 1 so that CP_SET_DRAW_STATE runs at once, 0 at batch start and pass begin
    CP_SET_VISIBILITY_OVERRIDE = 0x64,  // adreno_pm4.xml.h:298  1 word, 1 at a sysmem pass begin (tu_cmd_buffer.cc:2138-2139); undocumented
    CP_SET_MARKER = 0x65,          // adreno_pm4.xml.h:290
    CP_MEM_TO_MEM = 0x73,          // adreno_pm4.xml.h:304
};

// --- the draw's enums ----------------------------------------------------------------------------------------------------

// CP_DRAW_INDX_OFFSET's PRIM_TYPE (MTLPrimitiveType maps through fd6_screen.cc:132's table: triangles -> TRILIST,
// strips -> TRISTRIP, points -> POINTLIST, lines -> LINELIST/LINESTRIP; RECTLIST is r3d's)
enum pc_di_primtype : uint32_t {
    DI_PT_NONE = 0,            // adreno_pm4.xml.h:127
    DI_PT_POINTLIST_PSIZE = 1, // adreno_pm4.xml.h:128
    DI_PT_LINELIST = 2,        // adreno_pm4.xml.h:129
    DI_PT_LINESTRIP = 3,       // adreno_pm4.xml.h:130
    DI_PT_TRILIST = 4,         // adreno_pm4.xml.h:131
    DI_PT_TRIFAN = 5,          // adreno_pm4.xml.h:132
    DI_PT_TRISTRIP = 6,        // adreno_pm4.xml.h:133
    DI_PT_RECTLIST = 8,        // adreno_pm4.xml.h:135
    DI_PT_POINTLIST = 9,       // adreno_pm4.xml.h:136
};

// SOURCE_SELECT: AUTO_INDEX for a non-indexed draw (the VFD counts), DMA for an index buffer
enum pc_di_src_sel : uint32_t {
    DI_SRC_SEL_DMA = 0,        // adreno_pm4.xml.h:176
    DI_SRC_SEL_IMMEDIATE = 1,  // adreno_pm4.xml.h:177
    DI_SRC_SEL_AUTO_INDEX = 2, // adreno_pm4.xml.h:178
    DI_SRC_SEL_AUTO_XFB = 3,   // adreno_pm4.xml.h:179
};

// VIS_CULL: whether the draw consults a visibility stream; none exists in a sysmem pass (CP_SET_VISIBILITY_OVERRIDE 1)
enum pc_di_vis_cull_mode : uint32_t {
    IGNORE_VISIBILITY = 0,     // adreno_pm4.xml.h:198
    USE_VISIBILITY = 1,        // adreno_pm4.xml.h:199
};

enum a4xx_index_size : uint32_t {
    INDEX4_SIZE_8_BIT = 0,     // adreno_pm4.xml.h:436
    INDEX4_SIZE_16_BIT = 1,    // adreno_pm4.xml.h:437
    INDEX4_SIZE_32_BIT = 2,    // adreno_pm4.xml.h:438
};

enum a6xx_patch_type : uint32_t {
    TESS_QUADS = 0,            // adreno_pm4.xml.h:442
    TESS_TRIANGLES = 1,        // adreno_pm4.xml.h:443
    TESS_ISOLINES = 2,         // adreno_pm4.xml.h:444
};

// GRAS/RB_BIN_CONTROL.BUFFERS_LOCATION: the colour and depth buffers of a sysmem pass are in memory, not in GMEM
enum a6xx_buffers_location : uint32_t {
    BUFFERS_IN_GMEM = 0,       // a6xx.xml.h:2213
    BUFFERS_IN_SYSMEM = 3,     // a6xx.xml.h:2214
};

// GRAS/RB_BIN_CONTROL.LRZ_FEEDBACK_ZMODE_MASK: turnip writes EARLY_Z_OR_EARLY_LRZ_LATE_Z on a chip with lrz feedback
// (this one), fd6 and r3d NONE
enum a6xx_lrz_feedback_mask : uint32_t {
    LRZ_FEEDBACK_NONE = 0,     // a6xx.xml.h:2218
    LRZ_FEEDBACK_EARLY_Z = 1,  // a6xx.xml.h:2219
    LRZ_FEEDBACK_EARLY_LRZ_LATE_Z = 2, // a6xx.xml.h:2220
    LRZ_FEEDBACK_EARLY_Z_OR_EARLY_LRZ_LATE_Z = 3, // a6xx.xml.h:2221
    LRZ_FEEDBACK_LATE_Z = 4,   // a6xx.xml.h:2222
};

// RB_DEPTH_BUFFER_INFO / GRAS_SU_DEPTH_BUFFER_INFO.DEPTH_FORMAT: NONE for a pass without a depth attachment
enum a6xx_depth_format : uint32_t {
    DEPTH6_NONE = 0,           // a6xx.xml.h:199
    DEPTH6_16 = 1,             // a6xx.xml.h:200
    DEPTH6_24_8 = 2,           // a6xx.xml.h:201
    DEPTH6_32 = 4,             // a6xx.xml.h:202
};

// VPC_POLYGON_MODE / PC_POLYGON_MODE: filled triangles
enum a6xx_polygon_mode : uint32_t {
    POLYMODE6_POINTS = 1,      // a6xx.xml.h:193
    POLYMODE6_LINES = 2,       // a6xx.xml.h:194
    POLYMODE6_TRIANGLES = 3,   // a6xx.xml.h:195
};

// VPC_VARYING_INTERP_MODE[i]: two bits per varying component
enum a6xx_varying_interp_mode : uint32_t {
    INTERP_SMOOTH = 0,         // a6xx.xml.h:2285
    INTERP_FLAT = 1,           // a6xx.xml.h:2286
    INTERP_ZERO = 2,           // a6xx.xml.h:2287
    INTERP_ONE = 3,            // a6xx.xml.h:2288
};

// VPC_VARYING_PS_REPL_MODE[i]: point sprite coordinate replacement, none for a triangle
enum a6xx_varying_ps_repl_mode : uint32_t {
    PS_REPL_NONE = 0,          // a6xx.xml.h:2292
    PS_REPL_S = 1,             // a6xx.xml.h:2293
    PS_REPL_T = 2,             // a6xx.xml.h:2294
    PS_REPL_ONE_MINUS_T = 3,   // a6xx.xml.h:2295
};

// RB/GRAS_SU_DEPTH_PLANE_CNTL.Z_MODE: when the depth test runs relative to the FS; pipelines with the test off write
// LATE_Z (tu_cmd_buffer.cc:5569-5571), r3d EARLY_Z
enum a6xx_ztest_mode : uint32_t {
    A6XX_EARLY_Z = 0,          // a6xx.xml.h:1139
    A6XX_LATE_Z = 1,           // a6xx.xml.h:1140
    A6XX_EARLY_LRZ_LATE_Z = 2, // a6xx.xml.h:1141
    A6XX_INVALID_ZTEST = 3,    // a6xx.xml.h:1142
};

// GRAS_SC_CNTL.SINGLE_PRIM_MODE: NO_FLUSH for a sysmem pass without feedback loops (tu_pipeline.cc:3351-3380)
enum a6xx_single_prim_mode : uint32_t {
    NO_FLUSH = 0,              // a6xx.xml.h:2190
    FLUSH_PER_OVERLAP_AND_OVERWRITE = 1, // a6xx.xml.h:2191
    FLUSH_PER_OVERLAP = 3,     // a6xx.xml.h:2192
};

// RB_RENDER_CONTROL1 / GRAS_LRZ_PS_INPUT_CNTL.FRAGCOORDSAMPLEMODE: CENTER without sample shading
enum a6xx_fragcoord_sample_mode : uint32_t {
    FRAGCOORD_CENTER = 0,      // a6xx.xml.h:2240
    FRAGCOORD_SAMPLE = 3,      // a6xx.xml.h:2241
};

// RB_MRT_CONTROL.ROP_CODE: turnip leaves ROP_CLEAR (VK_LOGIC_OP_CLEAR's) when the ROP is off, fd6 ROP_COPY; inert either way
enum a3xx_rop_code : uint32_t {
    ROP_CLEAR = 0,             // adreno_common.xml.h:141
    ROP_NOR = 1,               // adreno_common.xml.h:142
    ROP_AND_INVERTED = 2,      // adreno_common.xml.h:143
    ROP_COPY_INVERTED = 3,     // adreno_common.xml.h:144
    ROP_AND_REVERSE = 4,       // adreno_common.xml.h:145
    ROP_INVERT = 5,            // adreno_common.xml.h:146
    ROP_XOR = 6,               // adreno_common.xml.h:147
    ROP_NAND = 7,              // adreno_common.xml.h:148
    ROP_AND = 8,               // adreno_common.xml.h:149
    ROP_EQUIV = 9,             // adreno_common.xml.h:150
    ROP_NOOP = 10,             // adreno_common.xml.h:151
    ROP_OR_INVERTED = 11,      // adreno_common.xml.h:152
    ROP_COPY = 12,             // adreno_common.xml.h:153
    ROP_OR_REVERSE = 13,       // adreno_common.xml.h:154
    ROP_OR = 14,               // adreno_common.xml.h:155
    ROP_SET = 15,              // adreno_common.xml.h:156
};

// GRAS_SU_CNTL.LINE_MODE: turnip RECTANGULAR, fd6 BRESENHAM unless multisampled; lines only
enum a5xx_line_mode : uint32_t {
    BRESENHAM = 0,             // adreno_common.xml.h:215
    RECTANGULAR = 1,           // adreno_common.xml.h:216
};

// RB_MRT_BLEND_CONTROL's opcodes and factors (MTLBlendOperation / MTLBlendFactor map onto them: a later step), the
// dither modes and stencil ops
enum a3xx_rb_blend_opcode : uint32_t {
    BLEND_DST_PLUS_SRC = 0,    // adreno_common.xml.h:196
    BLEND_SRC_MINUS_DST = 1,   // adreno_common.xml.h:197
    BLEND_DST_MINUS_SRC = 2,   // adreno_common.xml.h:198
    BLEND_MIN_DST_SRC = 3,     // adreno_common.xml.h:199
    BLEND_MAX_DST_SRC = 4,     // adreno_common.xml.h:200
};

enum adreno_rb_blend_factor : uint32_t {
    FACTOR_ZERO = 0,           // adreno_common.xml.h:92
    FACTOR_ONE = 1,            // adreno_common.xml.h:93
    FACTOR_SRC_COLOR = 4,      // adreno_common.xml.h:94
    FACTOR_ONE_MINUS_SRC_COLOR = 5, // adreno_common.xml.h:95
    FACTOR_SRC_ALPHA = 6,      // adreno_common.xml.h:96
    FACTOR_ONE_MINUS_SRC_ALPHA = 7, // adreno_common.xml.h:97
    FACTOR_DST_COLOR = 8,      // adreno_common.xml.h:98
    FACTOR_ONE_MINUS_DST_COLOR = 9, // adreno_common.xml.h:99
    FACTOR_DST_ALPHA = 10,     // adreno_common.xml.h:100
    FACTOR_ONE_MINUS_DST_ALPHA = 11, // adreno_common.xml.h:101
    FACTOR_CONSTANT_COLOR = 12, // adreno_common.xml.h:102
    FACTOR_ONE_MINUS_CONSTANT_COLOR = 13, // adreno_common.xml.h:103
    FACTOR_CONSTANT_ALPHA = 14, // adreno_common.xml.h:104
    FACTOR_ONE_MINUS_CONSTANT_ALPHA = 15, // adreno_common.xml.h:105
    FACTOR_SRC_ALPHA_SATURATE = 16, // adreno_common.xml.h:106
    FACTOR_SRC1_COLOR = 20,    // adreno_common.xml.h:107
    FACTOR_ONE_MINUS_SRC1_COLOR = 21, // adreno_common.xml.h:108
    FACTOR_SRC1_ALPHA = 22,    // adreno_common.xml.h:109
    FACTOR_ONE_MINUS_SRC1_ALPHA = 23, // adreno_common.xml.h:110
};

enum adreno_rb_dither_mode : uint32_t {
    DITHER_DISABLE = 0,        // adreno_common.xml.h:123
    DITHER_ALWAYS = 1,         // adreno_common.xml.h:124
    DITHER_IF_ALPHA_OFF = 2,   // adreno_common.xml.h:125
};

enum adreno_stencil_op : uint32_t {
    STENCIL_KEEP = 0,          // adreno_common.xml.h:81
    STENCIL_ZERO = 1,          // adreno_common.xml.h:82
    STENCIL_REPLACE = 2,       // adreno_common.xml.h:83
    STENCIL_INCR_CLAMP = 3,    // adreno_common.xml.h:84
    STENCIL_DECR_CLAMP = 4,    // adreno_common.xml.h:85
    STENCIL_INVERT = 5,        // adreno_common.xml.h:86
    STENCIL_INCR_WRAP = 6,     // adreno_common.xml.h:87
    STENCIL_DECR_WRAP = 7,     // adreno_common.xml.h:88
};

// --- a field encoder, as Mesa's generated ones work ---------------------------------------------------------------------

constexpr uint32_t field(uint32_t value, uint32_t shift, uint32_t mask) { return (value << shift) & mask; }


}  // namespace hakios::metal::a6xx
