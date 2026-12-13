/*
 * The driver's core as C, for hakios's Metal plug-in (userland/src/HakiosMetal.m), which is C and Objective-C and does
 * not take C++ classes. Every object is an opaque pointer, every call says by its result whether it worked, and a
 * failure leaves its reason for hakios_metal_error().
 *
 *   device          the GPU, or NULL when the kernel has none to give (no gpu=1, no firmware, QEMU)
 *   buffer          GPU memory with its CPU mapping (write-combined) and its GPU address
 *   library         a .metallib taken apart: its functions by name, each one's AIR
 *   kernel          a compute function compiled for this GPU, in this process (the compiler is built in with MESA=1)
 *   queue           command buffers complete in commit order; their callbacks run on the queue's own thread
 *   command buffer  copy and fill, done by the GPU's command processor; a kernel dispatched over a grid; commit; wait
 */
#ifndef HAKIOS_METAL_H
#define HAKIOS_METAL_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct hakios_metal_device hakios_metal_device;
typedef struct hakios_metal_buffer hakios_metal_buffer;
typedef struct hakios_metal_library hakios_metal_library;
typedef struct hakios_metal_kernel hakios_metal_kernel;
typedef struct hakios_metal_queue hakios_metal_queue;
typedef struct hakios_metal_cb hakios_metal_cb;

enum hakios_metal_status {
	HAKIOS_METAL_NOT_ENQUEUED = 0,  /* as MTLCommandBufferStatus numbers them */
	HAKIOS_METAL_ENQUEUED = 1,
	HAKIOS_METAL_COMMITTED = 2,
	HAKIOS_METAL_SCHEDULED = 3,
	HAKIOS_METAL_COMPLETED = 4,
	HAKIOS_METAL_ERROR = 5,
};

/* a function's type in a .metallib, as the container's TYPE tag numbers them (MTLFunctionType is these plus one) */
enum hakios_metal_function_type {
	HAKIOS_METAL_FUNCTION_VERTEX = 0,
	HAKIOS_METAL_FUNCTION_FRAGMENT = 1,
	HAKIOS_METAL_FUNCTION_KERNEL = 2,
};

/* what a compiled kernel binds (the plug-in's reflection, and what the encoder must be given) */
enum hakios_metal_resource_kind {
	HAKIOS_METAL_RESOURCE_CONSTANT_BUFFER = 0,   /* [[buffer(n)]] of constant address space */
	HAKIOS_METAL_RESOURCE_DEVICE_BUFFER = 1,     /* [[buffer(n)]] of device address space */
	HAKIOS_METAL_RESOURCE_THREADGROUP_BUFFER = 2,
	HAKIOS_METAL_RESOURCE_TEXTURE = 3,           /* [[texture(n)]] declared read or sample: sampled through the texture table */
	HAKIOS_METAL_RESOURCE_IMAGE = 4,             /* [[texture(n)]] declared write or read_write: stored through an IBO slot */
	HAKIOS_METAL_RESOURCE_SAMPLER = 5,           /* [[sampler(m)]] */
};

/* Textures: MTLTextureType, MTLPixelFormat, MTLTextureUsage and MTLSamplerDescriptor's fields are passed as Metal's own
 * numbers (MTLTexture.h, MTLPixelFormat.h, MTLSampler.h, MTLDepthStencil.h), so the plug-in hands them through. What
 * is served: type 2 (2D), one level, one slice, formats 10 (R8Unorm), 30 (RG8Unorm), 53 (R32Uint), 55 (R32Float),
 * 70 (RGBA8Unorm), 71 (RGBA8Unorm_sRGB), 80 (BGRA8Unorm), 81 (BGRA8Unorm_sRGB), 115 (RGBA16Float), 123 (RGBA32Uint),
 * 125 (RGBA32Float); usage bits 1 (shader read) and 2 (shader write). Anything else: NULL with the reason. */
typedef struct hakios_metal_texture hakios_metal_texture;
typedef struct hakios_metal_sampler hakios_metal_sampler;

/* the last failure on this thread, in words */
const char *hakios_metal_error(void);

hakios_metal_device *hakios_metal_open(void);
/* whether this driver's tables are for a GPU of that chip ID (hakios_metal_open() refuses any other, with hakios_metal_error()) */
bool hakios_metal_chip_known(uint32_t chip);
/* (for the tests: a device on the fake GPU, which runs the packets in this process) */
hakios_metal_device *hakios_metal_open_fake(void);
void hakios_metal_close(hakios_metal_device *device);
/* the chip id (0x06030500 on the phone: the kernel's GPU_ID is 0, the chip id is what names the GPU) */
uint64_t hakios_metal_gpu_id(hakios_metal_device *device);
/* (redfin) UBWC as the driver says the kernel programmed it (highest bank bit, swizzle levels, macrotile mode); returns 1
 * when those are the driver's words, 0 when they are the chip table's */
int hakios_metal_ubwc(hakios_metal_device *device, unsigned *highest_bank_bit, unsigned *swizzle_levels, unsigned *macrotile_mode);
/* (ws-hm-int6) before a CPU read or write of IOSurface SURFACE's pages in this process: an invalidate the transport left
 * pending after a GPU write (HM_FLUSH_AFTER=lazy) is done now. 0, or ENOENT (not imported here), EINVAL (no transport
 * support: nothing is ever pending there) */
int hakios_metal_surface_cpu_access(hakios_metal_device *device, uint32_t surface);
/* (ws-hm-int6) process-wide running totals: [0] blends HM_BLEND_OPT encoded as plain writes (blendsMadeWrites), [1]
 * compressed textures made, [2] of them render targets whose flag buffer was zeroed at creation */
void hakios_metal_ubwc_counts(unsigned long long out[3]);
/* (ws-hm-sbar) process-wide running totals: [0] framebuffer-fetch barriers encoded in sysmem passes, [1] fetching draws
 * ordered by GRAS_SC_CNTL alone without one (HM_FETCH_ORDER=1/2), [2] HM_FETCH_ORDER's value */
void hakios_metal_fetch_counts(unsigned long long out[3]);
/* (ws-hm-ubwc2) HM_UBWC_RT's rule set (HM_UBWC_MIN, HM_UBWC_ALIGN; Mesa's 16-wide floor): 1 when a render target of
 * WIDTH x HEIGHT with USAGE may be made compressed, 0 when it stays linear (the reason in the HM_UBWC_LOG line) */
int hakios_metal_ubwc_rt_ok(unsigned width, unsigned height, unsigned usage);
/* whether kernels can be compiled in this build (MESA=1); without it hakios_metal_kernel_compile* refuse by name */
int hakios_metal_has_compiler(void);
/* (redfin hmv4) this thread's compiles so far: ms waiting for the compiler, ms compiling, stages read from the disk cache
 * and stages compiled (any pointer may be NULL); and a thread marked background (1) compiles only while no other thread
 * waits for the compiler (HM_COMPILE_PRIO=0: first come) */
void hakios_metal_compile_stats(double *wait_ms, double *compile_ms, unsigned *hits, unsigned *misses);
void hakios_metal_compile_background(int on);
/* (redfin hm-cache) this thread's compile figures beyond hakios_metal_compile_stats, in OUT (any count of them, up to
 * 8): [0] CPU ms in compiles (wall ms is compile_ms: the difference is time spent waiting for a core), [1] the front
 * end's ms, [2] the known buffer's folding's ms (specialisations), [3] hits from the process's memo, [4] hits from a
 * seed directory, [5] hits in all, [6] misses (compiled); the number filled is returned */
unsigned hakios_metal_compile_stats_more(double *out, unsigned count);
/* (redfin hm-trace) HM_TRACE's first-use events: the core calls SINK (from whatever thread did the work) for each stage
 * compiled or read from the disk cache or a seed, read mask taken or read back, program linked or specialised, GEM
 * object of HM_TRACE_ALLOC_KB (64) KB or more made, IOSurface mapped, texture made and upload of that size: its kind,
 * a name, when it began and how long it took (hakios_metal_trace_now_ns's clock), and its bytes. NULL: none (the
 * default; every site is then one load). */
typedef void (*hakios_metal_trace_sink)(const char *kind, const char *what, int64_t start_ns, int64_t dur_ns,
    unsigned long long bytes, void *ctx);
void hakios_metal_trace_set_sink(hakios_metal_trace_sink sink, void *ctx);
int64_t hakios_metal_trace_now_ns(void);
/* (redfin hm-trace) the process's stage-cache counts since it started (all threads): [0] stages and kernels compiled,
 * [1] their ns, [2] read from the writable disk cache, [3] their ns, [4] read from a seed, [5] their ns, [6] memo hits,
 * [7] read masks translated, [8] their ns, [9] read masks read from disk, [10] masks written, [11] stages written */
void hakios_metal_cache_totals(unsigned long long out[12]);
/* (redfin hm-cache) the text the stage cache's key starts from: "hm-stage-format N mesa ..." (HM_CACHE_KEY=format,
 * the default) or the build's hash (HM_CACHE_KEY=build) */
const char *hakios_metal_cache_key(void);
/* (redfin hm-cache) the pre-warm: the stages the writable cache's manifests name that are missing under this build's
 * key compiled again, one at a time, waiting while BUSY(CTX) answers non-zero; OUT (may be NULL): [0] manifests,
 * [1] present already, [2] made, [3] failed, [4] unreadable. Call it from a background thread
 * (hakios_metal_compile_background(1)). */
void hakios_metal_cache_rewarm(int (*busy)(void *), void *ctx, unsigned out[5]);
/* (redfin hmv4) draw passes opened on the same colour target as the pass before them, by why they did not join it:
 * [0] a Clear asked, [1] store/options/attachments differ, [2] GMEM ended it, [3] a copy/dispatch/clear/blit between */
void hakios_metal_pass_splits(unsigned long long out[4]);
/* (redfin hmv8) extended-range copies: [0] decoded on the processor, [1] of them over an IOSurface, [2] ring barriers before
 * such a decode (HM_XR_SYNC), [3] microseconds waited in them, [4] barriers that timed out */
void hakios_metal_xr_stats(unsigned long long out[10]);   /* (redfin hmv10) 10: [5]-[9] HM_XR_LATE/CHECK/WB_SYNC */
/* (redfin hmv11) HM_XR_GPU: [0] surfaces decoded on the GPU, [1] decode buffers sent, [2] fallbacks to the processor,
 * [3] GPU decodes verified (HM_XR_GPU_VERIFY), [4] of them that differed, [5] microseconds encoding the decode buffers */
void hakios_metal_xr_gpu_stats(unsigned long long out[6]);
/* (redfin hmyc) HM_YCBCR=native: [0] GPU decodes of two-plane YCbCr surfaces, [1] decode buffers, [2] processor
 * conversions (fallback), [3] GPU decodes verified (HM_YCBCR_VERIFY), [4] of them that differed, [5] microseconds encoding,
 * [6] draws that sampled a copy decoded before, [7] copies left undecoded */
void hakios_metal_ycbcr_stats(unsigned long long out[8]);
/* (redfin hmyc) HM_YCBCR: 1 native (default), 0 cpu (the plug-in's own RGBA8 copy, as before) */
int hakios_metal_ycbcr_mode(void);
/* (redfin hmyc) a texture over a two-plane '420f' / '420v' surface that draws sample as RGBA8, converted on the GPU from
 * both planes (LUMA_* / CHROMA_*: each plane's start in the surface's memory and its row bytes, multiples of 4); MATRIX 1
 * BT.601, 2 BT.709; FULL 1 '420f' range, 0 video range; PLANES 1: Metal's RGB8_420_2P (540), the planes as they are
 * (R Cr, G Y, B Cb). NULL with the reason (hakios_metal_error): rows or starts the kernel cannot read, a plane outside the
 * surface, a surface that is not two-plane 420f / 420v. Its pixel format reads as YCbCr8_420_2P (500). */
hakios_metal_texture *hakios_metal_texture_new_ycbcr(hakios_metal_device *device, unsigned surface_id, unsigned width, unsigned height,
    uint64_t luma_offset, unsigned luma_row_bytes, uint64_t chroma_offset, unsigned chroma_row_bytes, unsigned matrix, int full, int planes);
/* (redfin hmyc) the surface under such a texture changed (GEN: its IOSurface seed): the next draw converts it again */
void hakios_metal_texture_ycbcr_touch(hakios_metal_texture *texture, uint64_t gen);
/* (redfin xrreuse) HM_XR_REUSE: the IOSurface seed of an extended-range texture at a bind (ignored with HM_XR_REUSE=0 or
 * any other texture); the mode; [0] decodes, [1] draws that took the kept copy, [2] decodes with no seed known, [3] seed
 * unmoved but the rows sum changed (mode 2), [4] kept copies forgotten, [5] decodes after the seed or a local write moved */
void hakios_metal_texture_xr_touch(hakios_metal_texture *texture, uint64_t seed);
int hakios_metal_xr_reuse_mode(void);
void hakios_metal_xr_reuse_stats(unsigned long long out[6]);
/* (redfin hmyc) the same conversion on the processor (the HM_YCBCR=cpu copy): RGBA8 rows into OUT, bit for bit the GPU's */
void hakios_metal_ycbcr_convert(const void *luma, uint64_t luma_row_bytes, const void *chroma, uint64_t chroma_row_bytes, unsigned width,
    unsigned height, unsigned matrix, int full, int planes, void *out, uint64_t out_row_bytes);
/* (redfin hmv2) the encoder's one-time notices (a short constant binding padded, HM_CB_PAD) to FN instead of stderr */
void hakios_metal_set_notice(void (*fn)(const char *text));

hakios_metal_buffer *hakios_metal_buffer_new(hakios_metal_device *device, uint64_t length);
/* (GPU-25) zero-copy SMMU-mapped user memory buffer (flags bit 0 = read-only). on_free(ctx) runs only after GPU BoFree. */
hakios_metal_buffer *hakios_metal_buffer_new_user_memory(hakios_metal_device *device, void *bytes, uint64_t length,
    unsigned flags, void (*on_free)(void *), void *ctx);
void hakios_metal_buffer_free(hakios_metal_buffer *buffer);
void *hakios_metal_buffer_contents(hakios_metal_buffer *buffer);
uint64_t hakios_metal_buffer_length(hakios_metal_buffer *buffer);
uint64_t hakios_metal_buffer_gpu_address(hakios_metal_buffer *buffer);
/* (ws-hm-int12) HM_NOUC=1 (default 0): the CPU reads no buffer's write-combined (on the phone non-cacheable) mapping
 * load by load on a draw's path. hakios_metal_nouc: the switch (read once). hakios_metal_buffer_set_shadow: LENGTH bytes
 * the caller has just written at the buffer's start and will never write again (setBytes' scratch), kept in cacheable
 * memory for the CPU's reads; 0, or -1 when LENGTH is 0 or past the buffer. hakios_metal_buffer_read: LENGTH bytes at
 * OFFSET for the CPU to read -- the shadow's, or under HM_NOUC=1 one copy into SCRATCH (at least LENGTH bytes), or
 * (HM_NOUC=0) the mapping itself; NULL when the range lies outside the buffer. hakios_metal_uc_stats: the process's CPU
 * reads of buffer memory, [0] in place [1] their bytes [2] bulk copies [3] their bytes [4] from shadows [5] their bytes. */
int hakios_metal_nouc(void);
int hakios_metal_buffer_set_shadow(hakios_metal_buffer *buffer, const void *bytes, uint64_t length);
int hakios_metal_buffer_set_shadow_at(hakios_metal_buffer *buffer, uint64_t offset, const void *bytes, uint64_t length);
const void *hakios_metal_buffer_read(hakios_metal_buffer *buffer, uint64_t offset, uint64_t length, void *scratch);
void hakios_metal_uc_stats(uint64_t out[6]);

/* a .metallib's bytes (thin or universal), copied; NULL when the file does not hold together, with the reason */
hakios_metal_library *hakios_metal_library_open(const void *data, size_t size);
void hakios_metal_library_free(hakios_metal_library *library);
unsigned hakios_metal_library_count(hakios_metal_library *library);
const char *hakios_metal_library_name(hakios_metal_library *library, unsigned i);
int hakios_metal_library_type(hakios_metal_library *library, unsigned i);   /* enum hakios_metal_function_type */

/* FUNCTION of LIBRARY compiled for this GPU (AIR to NIR to ir3, here); NULL with the reason: no such function, not a
 * compute kernel, the front end's or ir3's refusal by name, or no compiler in this build */
hakios_metal_kernel *hakios_metal_kernel_compile(hakios_metal_library *library, const char *function);
/* the same from a module's bitcode (a .bc, or a function's AIR as Metal hands it out: -[_MTLFunction bitcodeData]) */
hakios_metal_kernel *hakios_metal_kernel_compile_bitcode(const void *bitcode, size_t size);
/* A function constant the pipeline supplies (MTLFunctionConstantValues): INDEX the [[function_constant(n)]], BITS the
 * value as the bits of its type -- a bool 0 or 1, an integer or float its own bits in the low end, a vector's
 * component i at bit i * its width. A constant the module declares and the array does not name is not defined to it
 * (is_function_constant_defined) and reads as zero; an index it does not declare is ignored. */
typedef struct hakios_metal_constant {
    unsigned index;
    uint64_t bits;
} hakios_metal_constant;
hakios_metal_kernel *hakios_metal_kernel_compile_bitcode_constants(const void *bitcode, size_t size,
    const hakios_metal_constant *constants, unsigned count);
void hakios_metal_kernel_free(hakios_metal_kernel *kernel);
const char *hakios_metal_kernel_name(hakios_metal_kernel *kernel);
/* the argument buffer at [[buffer(SET)]] of the function in BITCODE, as MTLFunction's -newArgumentEncoderWithBufferIndex:
 * lays it out: every member the set declares, in id order, its [[id(n)]] into IDS and its byte offset into OFFSETS (at
 * most MAX of them). Returns how many members the set has -- more than MAX means the arrays were too short -- or -1 with
 * hakios_metal_error(): the front end refused the function, or there is no set at that index. Only the front end runs. */
int hakios_metal_argument_buffer_layout(const void *bitcode, size_t size, unsigned set, unsigned *ids, unsigned *offsets, unsigned max);
/* the bytes of GPU memory DEVICE has allocated and not given back: buffers, textures and the driver's own (command
 * streams, tables); not an IOSurface's, which is its owner's. MTLDevice's currentAllocatedSize. */
uint64_t hakios_metal_device_allocated_bytes(hakios_metal_device *device);
/* (GPU-11) MTLPurgeableState (1 KeepCurrent, 2 NonVolatile, 3 Volatile, 4 Empty) for buffers and textures, plus
 * memory-pressure purge (discards idle sole-owner Volatile resources and trims cached BOs / empty heap slabs).
 * Returns the previous MTLPurgeableState (2/3/4). HM_PURGE=0 keeps the legacy no-op NonVolatile behaviour. */
unsigned hakios_metal_buffer_set_purgeable(hakios_metal_buffer *buffer, unsigned state);
unsigned hakios_metal_texture_set_purgeable(hakios_metal_texture *texture, unsigned state);
uint64_t hakios_metal_device_purge(hakios_metal_device *device, unsigned *purged_count, uint64_t *trimmed_bytes);
uint64_t hakios_metal_device_trim(hakios_metal_device *device);
unsigned hakios_metal_kernel_resource_count(hakios_metal_kernel *kernel);
/* resource I: its kind, Metal index and declared size in bytes (0 when the metadata gives none); -1 past the count */
int hakios_metal_kernel_resource(hakios_metal_kernel *kernel, unsigned i, unsigned *kind, unsigned *index, unsigned *size_bytes);
/* the threadgroup size the kernel fixed, or 0 0 0 when it is the dispatch's to choose (every Metal kernel so far) */
void hakios_metal_kernel_threadgroup_size(hakios_metal_kernel *kernel, unsigned size[3]);
/* MTLComputePipelineState's numbers: the most threads a threadgroup may have, and a SIMD group's width */
unsigned hakios_metal_kernel_max_threads(hakios_metal_kernel *kernel);
unsigned hakios_metal_kernel_execution_width(hakios_metal_kernel *kernel);
unsigned hakios_metal_kernel_threadgroup_memory(hakios_metal_kernel *kernel);   /* bytes it declares statically */

/* a texture of the GPU's own layout (linear rows of hakios_metal_texture_bytes_per_row bytes, the memory behind them a
 * buffer the command buffers keep alive while they use it) */
hakios_metal_texture *hakios_metal_texture_new(hakios_metal_device *device, unsigned type, unsigned pixel_format,
    unsigned width, unsigned height, unsigned usage);
/* a 2D, one-level RGBA8Unorm (70) or BGRA8Unorm (80) texture the GPU reads compressed (UBWC): what replace and read see
 * are its rows, copied in by the GPU before a draw or a dispatch samples it after they changed. For a texture that is
 * sampled and never drawn into or written by a kernel. NULL with the reason. */
hakios_metal_texture *hakios_metal_texture_new_compressed(hakios_metal_device *device, unsigned pixel_format, unsigned width, unsigned height,
    unsigned usage);
/* where a texture's pixels live: 0 its own memory, 1 an IOSurface, 2 a buffer's rows, 3 compressed (with rows of its own) */
unsigned hakios_metal_texture_origin(hakios_metal_texture *texture);
/* ...of LEVELS mip levels (MTLTextureDescriptor.mipmapLevelCount: 1 to floor(log2(max(width, height))) + 1) */
hakios_metal_texture *hakios_metal_texture_new_levels(hakios_metal_device *device, unsigned type, unsigned pixel_format,
    unsigned width, unsigned height, unsigned levels, unsigned usage);
unsigned hakios_metal_texture_levels(hakios_metal_texture *texture);
/* a 2D multisample texture (MTLTextureType2DMultisample) of SAMPLES (2 or 4) samples a pixel, a render target; it is
 * drawn into by a program of the same count (hakios_metal_program_set_samples) and resolved by hakios_metal_cb_blit
 * into a texture of one sample, pixel for pixel */
hakios_metal_texture *hakios_metal_texture_new_multisample(hakios_metal_device *device, unsigned pixel_format, unsigned width,
    unsigned height, unsigned samples, unsigned usage);
unsigned hakios_metal_texture_samples(hakios_metal_texture *texture);   /* 1, or a multisample texture's count */
/* -newTextureWithDescriptor:iosurface:plane: -- the texture's rows are IOSurface SURFACE_ID's pixels (the kernel's
 * surface buffer: drawing into it draws into what the display or another program reads), PIXEL_FORMAT, WIDTH, HEIGHT
 * and USAGE as for hakios_metal_texture_new. NULL with the reason: no such surface, a plane other than 0, a size past
 * the surface's, rows the GPU cannot take (pitch or start not a multiple of 64 bytes), a FourCC that is not the format's,
 * a depth format. */
hakios_metal_texture *hakios_metal_texture_new_iosurface(hakios_metal_device *device, unsigned surface_id, unsigned plane,
    unsigned pixel_format, unsigned width, unsigned height, unsigned usage);
/* the same for a two-plane format (YCbCr8_420_2P, 500) over a '420f' or '420v' surface: CHROMA_OFFSET where the surface's
 * second plane starts in its memory (IOSurfaceGetBaseAddressOfPlane(s, 1) less IOSurfaceGetBaseAddress(s)) and
 * CHROMA_ROW_BYTES its rows; both planes are sampled as one texture. */
hakios_metal_texture *hakios_metal_texture_new_iosurface2(hakios_metal_device *device, unsigned surface_id, unsigned plane,
    unsigned pixel_format, unsigned width, unsigned height, unsigned usage, uint64_t chroma_offset, unsigned chroma_row_bytes);
/* (ws-hm-planes) -newTextureWithDescriptor:iosurface:plane: over PLANE of a multi-plane surface, in place: its rows from
 * PLANE_OFFSET (IOSurfaceGetBaseAddressOfPlane less IOSurfaceGetBaseAddress), PLANE_ROW_BYTES apart; PLANE_WIDTH and
 * PLANE_HEIGHT in elements of PLANE_ELEMENT_BYTES. NULL with the reason where the GPU cannot take the rows in place
 * (a pitch or start that is not a multiple of 64 bytes), or the texture's rows do not fit the plane's. */
hakios_metal_texture *hakios_metal_texture_new_iosurface_plane(hakios_metal_device *device, unsigned surface_id, unsigned plane,
    unsigned pixel_format, unsigned width, unsigned height, unsigned usage, uint64_t plane_offset, unsigned plane_row_bytes,
    unsigned plane_width, unsigned plane_height, unsigned plane_element_bytes);
/* -[MTLBuffer newTextureWithDescriptor:offset:bytesPerRow:]: a texture over BUFFER's bytes from OFFSET, BYTES_PER_ROW apart
 * (the same memory). NULL with the reason: a pitch or start that is not a multiple of 64 bytes, rows past the buffer, a
 * format, type or level count a buffer does not take. */
hakios_metal_texture *hakios_metal_texture_new_buffer(hakios_metal_buffer *buffer, unsigned type, unsigned pixel_format,
    unsigned width, unsigned height, unsigned usage, uint64_t offset, uint64_t bytes_per_row);
/* -newTextureViewWithPixelFormat:textureType:levels:slices:: a texture over TEXTURE's memory, of PIXEL_FORMAT and TYPE,
 * TEXTURE's levels BASE_LEVEL .. + LEVELS - 1 and slices BASE_SLICE .. + SLICES - 1 (texture.hpp: Texture::view says
 * which are served). Freed on its own; the memory lives while either does. NULL with the reason. */
/* TEXTURE sampled through a swizzle: RED..ALPHA are MTLTextureSwizzle numbers (0 zero, 1 one, 2 red, 3 green, 4 blue,
 * 5 alpha), over what TEXTURE already reads. NULL with the reason for a number past 5 */
hakios_metal_texture *hakios_metal_texture_new_swizzled(hakios_metal_texture *texture, unsigned red, unsigned green, unsigned blue, unsigned alpha);
hakios_metal_texture *hakios_metal_texture_new_view(hakios_metal_texture *texture, unsigned pixel_format, unsigned type, unsigned base_level,
    unsigned levels, unsigned base_slice, unsigned slices);
/* -heapTextureSizeAndAlignWithDescriptor:: the bytes a texture of these fields would take (TYPE and PIXEL_FORMAT
 * Metal's numbers, DEPTH a 3D texture's slices or an array's layers, 1 otherwise), allocating nothing -- the same
 * plan the texture's creation follows, so a heap sized by it holds the texture. -1 with the reason creation gives. */
int hakios_metal_texture_plan_bytes(unsigned type, unsigned pixel_format, unsigned width, unsigned height, unsigned depth, unsigned levels,
    unsigned samples, unsigned usage, uint64_t *bytes);
/* the bytes of memory TEXTURE's layout takes (MTLResource.allocatedSize); a view answers with its parent's memory */
uint64_t hakios_metal_texture_allocated_bytes(hakios_metal_texture *texture);
unsigned hakios_metal_texture_iosurface(hakios_metal_texture *texture);   /* its IOSurface's ID, 0 for a texture of its own */
/* (redfin memless) TEXTURE was asked for with MTLStorageModeMemoryless (ON 1): its contents live only while a pass draws
 * into it (HM_MEMLESS, HM_MEMLESS_LOG) */
void hakios_metal_texture_set_memoryless(hakios_metal_texture *texture, int on);
/* (GPU-12) HM_MEMLESS_LAZY: create a MTLStorageModeMemoryless 2D or 2DMultisample texture without
 * allocating a GPU BO until first bind (render pass / copy / view). Returns NULL on invalid shape/format. */
hakios_metal_texture *hakios_metal_texture_new_memoryless(hakios_metal_device *d, unsigned type, unsigned pixelFormat,
                                                          unsigned width, unsigned height, unsigned mipLevels,
                                                          unsigned samples, unsigned usage, int compressed);
int hakios_metal_texture_memoryless(hakios_metal_texture *texture);
/* what an argument buffer holds for TEXTURE or SAMPLER (MTLTexture/MTLSamplerState.gpuResourceID): never 0, and found
 * again by a draw or dispatch reading the argument buffer while the object lives. A buffer's is its GPU address. */
uint64_t hakios_metal_texture_resource_id(hakios_metal_texture *texture);
uint64_t hakios_metal_sampler_resource_id(hakios_metal_sampler *sampler);
void hakios_metal_texture_free(hakios_metal_texture *texture);
void *hakios_metal_texture_contents(hakios_metal_texture *texture);        /* the GPU's rows, write-combined */
uint64_t hakios_metal_texture_bytes_per_row(hakios_metal_texture *texture); /* the GPU's pitch (MTLTexture.bufferBytesPerRow) */
uint64_t hakios_metal_texture_gpu_address(hakios_metal_texture *texture);
unsigned hakios_metal_texture_width(hakios_metal_texture *texture);
unsigned hakios_metal_texture_height(hakios_metal_texture *texture);
unsigned hakios_metal_texture_format(hakios_metal_texture *texture);
unsigned hakios_metal_texture_type(hakios_metal_texture *texture);
unsigned hakios_metal_texture_usage(hakios_metal_texture *texture);
/* one pixel's bytes in its rows (the luma plane's for a two-plane format): the bytes a copy of W pixels of a row moves */
unsigned hakios_metal_texture_bytes_per_pixel(hakios_metal_texture *texture);
/* PIXEL_FORMAT's element as the core lays it out: BLOCK_W x BLOCK_H texels (1 x 1 but for a compressed format) in BYTES
 * bytes. 0 with the reason when the format is not served. */
int hakios_metal_format_block(unsigned pixel_format, unsigned *block_w, unsigned *block_h, unsigned *bytes);
/* (redfin hm-int5) 1 when Depth16Unorm (250) is served as a depth attachment (HM_DEPTH16, default 1), else 0 */
int hakios_metal_depth16_on(void);
/* a 3D texture (MTLTextureType3D) of DEPTH slices, one level, sampled alone (usage 1); its slices written and read as
 * -replaceRegion:...slice:withBytes:bytesPerRow:bytesPerImage: has them, Z to Z + D - 1 */
hakios_metal_texture *hakios_metal_texture_new_3d(hakios_metal_device *device, unsigned pixel_format, unsigned width, unsigned height,
    unsigned depth, unsigned usage);
/* a 2D array (MTLTextureType2DArray) of LAYERS, one level, sampled alone; its layers are the slices the _3d copies move,
 * Z the layer (-replaceRegion:...slice:'s slice) */
hakios_metal_texture *hakios_metal_texture_new_array(hakios_metal_device *device, unsigned pixel_format, unsigned width, unsigned height,
    unsigned layers, unsigned usage);
/* a layered texture of TYPE (MTLTextureType: 1DArray 1, 2DArray 3, Cube 5, CubeArray 6, 3D 7) and LAYERS slices --
 * a cube array's are its faces, six a cube, in Metal's slice order; a 1D array is HEIGHT 1. One level. */
hakios_metal_texture *hakios_metal_texture_new_layers(hakios_metal_device *device, unsigned type, unsigned pixel_format, unsigned width,
    unsigned height, unsigned layers, unsigned usage);
/* a cube (MTLTextureTypeCube) of SIZE x SIZE faces, one level, sampled alone; face f (Metal's slice) is the slice copies' Z */
hakios_metal_texture *hakios_metal_texture_new_cube(hakios_metal_device *device, unsigned pixel_format, unsigned size, unsigned usage);
/* a layered texture of TYPE (MTLTextureType: 1DArray 1, 2DArray 3, Cube 5, CubeArray 6) with LEVELS mip levels: each
 * layer the chain of them, as fdl6 lays it (hakios_metal_texture_new_layers is LEVELS 1); LAYERS counts faces for a
 * cube or cube array, six a cube */
hakios_metal_texture *hakios_metal_texture_new_layered(hakios_metal_device *device, unsigned type, unsigned pixel_format, unsigned width,
    unsigned height, unsigned layers, unsigned levels, unsigned usage);
unsigned hakios_metal_texture_depth(hakios_metal_texture *texture);   /* a 3D texture's slices, a 2D array's layers, else 1 */
/* slices Z to Z + D - 1 of mip level LEVEL (a layered texture's levels are each layer's own; a 3D texture has one) */
int hakios_metal_texture_replace_3d(hakios_metal_texture *texture, unsigned level, unsigned x, unsigned y, unsigned z, unsigned w, unsigned h,
    unsigned d, const void *bytes, uint64_t bytes_per_row, uint64_t bytes_per_image);
int hakios_metal_texture_read_3d(hakios_metal_texture *texture, unsigned level, unsigned x, unsigned y, unsigned z, unsigned w, unsigned h,
    unsigned d, void *bytes, uint64_t bytes_per_row, uint64_t bytes_per_image);
/* -replaceRegion:mipmapLevel:withBytes:bytesPerRow: for level 0: H rows of W pixels from BYTES, the caller's rows
 * BYTES_PER_ROW apart, into the texture at (X, Y); the pitch conversion happens here. -1 with the reason: a region outside
 * the texture, a stride shorter than W pixels. */
int hakios_metal_texture_replace(hakios_metal_texture *texture, unsigned x, unsigned y, unsigned w, unsigned h,
    const void *bytes, uint64_t bytes_per_row);
/* -getBytes:bytesPerRow:fromRegion:mipmapLevel:, the other way */
int hakios_metal_texture_read(hakios_metal_texture *texture, unsigned x, unsigned y, unsigned w, unsigned h,
    void *bytes, uint64_t bytes_per_row);
/* the two of mip level LEVEL (the region inside that level's size) */
int hakios_metal_texture_replace_level(hakios_metal_texture *texture, unsigned level, unsigned x, unsigned y, unsigned w,
    unsigned h, const void *bytes, uint64_t bytes_per_row);
/* (upstream d7170b7f) 0 when BUFFER holds the bytes a CPU replace (D 0) or replace_3d (D slices) would read from
 * OFFSET at these strides; -1 with hakios_metal_error() when it would read past the buffer or overflow 64 bits. */
int hakios_metal_buffer_holds_region(hakios_metal_buffer *buffer, uint64_t offset, hakios_metal_texture *texture,
    unsigned w, unsigned h, unsigned d, uint64_t bytes_per_row, uint64_t bytes_per_image);
int hakios_metal_texture_read_level(hakios_metal_texture *texture, unsigned level, unsigned x, unsigned y, unsigned w,
    unsigned h, void *bytes, uint64_t bytes_per_row);

/* MTLSamplerDescriptor's fields, Metal's numbering and defaults (zero everywhere but normalized_coordinates 1,
 * lod_max_clamp FLT_MAX, max_anisotropy 1) */
struct hakios_metal_sampler_desc {
	unsigned min_filter, mag_filter;      /* MTLSamplerMinMagFilter: Nearest 0, Linear 1 */
	unsigned mip_filter;                  /* MTLSamplerMipFilter: NotMipmapped 0, Nearest 1, Linear 2 */
	unsigned s_address, t_address, r_address;   /* MTLSamplerAddressMode: ClampToEdge 0, MirrorClampToEdge 1, Repeat 2, MirrorRepeat 3, ClampToZero 4, ClampToBorderColor 5 */
	int normalized_coordinates;
	float lod_min_clamp, lod_max_clamp;
	unsigned max_anisotropy;
	unsigned compare_function;            /* MTLCompareFunction: Never 0 .. Always 7 */
	unsigned border_color;                /* MTLSamplerBorderColor: TransparentBlack 0, OpaqueBlack 1, OpaqueWhite 2 */
};
/* NULL with the reason for a mode not served (texture.hpp: makeSampler) */
hakios_metal_sampler *hakios_metal_sampler_new(hakios_metal_device *device, const struct hakios_metal_sampler_desc *desc);
void hakios_metal_sampler_free(hakios_metal_sampler *sampler);
const uint32_t *hakios_metal_sampler_words(hakios_metal_sampler *sampler);   /* the four TEX_SAMP dwords, for the tests */

/* resource I of a kernel when it is a texture, image or sampler: the dimension (MTLTextureType numbering, 2 for 2D),
 * the element class the kernel addresses it as (0 float, 1 uint, 2 int) and the access it makes (bit 1 read, bit 2 write);
 * -1 for a buffer */
int hakios_metal_kernel_resource_texture(hakios_metal_kernel *kernel, unsigned i, unsigned *texture_type, unsigned *element,
    unsigned *access);

/* Rendering (render.hpp): a vertex function and a fragment function compiled and linked for one colour attachment, and
 * draws of them into it, in SYSMEM mode, with no depth yet. Metal's numbers are passed through as everywhere in this
 * header. */
typedef struct hakios_metal_program hakios_metal_program;

#define HAKIOS_METAL_TEXTURE_USAGE_RENDER_TARGET 4   /* MTLTextureUsageRenderTarget: hakios_metal_texture_new accepts it; a draw needs it */

/* VS of VS_LIBRARY and FS of FS_LIBRARY (the same library is fine) compiled here and linked, for a colour attachment of
 * COLOR_PIXEL_FORMAT (MTLPixelFormat, one of the served formats). NULL with the reason: not a vertex / fragment
 * function, the front end's or ir3's refusal by name, a fragment stage with more than one colour output, a depth/stencil/sample-mask output, framebuffer fetch, a varying the
 * vertex stage does not write, a vertex stage with textures, an image in either stage, a format whose element class
 * the fragment output does not match, no compiler in this build. */
hakios_metal_program *hakios_metal_program_new(hakios_metal_library *vs_library, const char *vs,
    hakios_metal_library *fs_library, const char *fs, unsigned color_pixel_format);
/* the same from two modules' bitcode (-[_MTLFunction bitcodeData] of each) */
hakios_metal_program *hakios_metal_program_new_bitcode(const void *vs_bitcode, size_t vs_size,
    const void *fs_bitcode, size_t fs_size, unsigned color_pixel_format);
/* ...each function specialised by its own constants, as each MTLFunction of a pipeline carries its own. FS_BITCODE
 * NULL (or FS_SIZE 0) is a pipeline with no fragment function: a built-in one that writes nothing is drawn, so only
 * depth and stencil come out (a depth-only pass's pipeline). */
hakios_metal_program *hakios_metal_program_new_bitcode_constants(const void *vs_bitcode, size_t vs_size,
    const hakios_metal_constant *vs_constants, unsigned vs_count, const void *fs_bitcode, size_t fs_size,
    const hakios_metal_constant *fs_constants, unsigned fs_count, unsigned color_pixel_format);
/* BASE again with its fragment stage (FS_BITCODE and FS_CONSTANTS, as BASE was made) compiled for the LENGTH BYTES its
 * constant buffer at [[buffer(BINDING)]] holds (compileStage's KnownBuffer): the branches those bytes decide are decided
 * at compile time. Draws whose buffer holds exactly these bytes may use it in BASE's place; BASE's blending, vertex
 * descriptor and sample count come with it. NULL with the reason. */
hakios_metal_program *hakios_metal_program_specialize(hakios_metal_program *base, const void *fs_bitcode, size_t fs_size,
    const hakios_metal_constant *fs_constants, unsigned fs_count, unsigned binding, const void *bytes, size_t length);
/* (GPU-34) cache-only variant of hakios_metal_program_specialize: checks memo/disk/seed stage cache without compiling; returns NULL on miss */
hakios_metal_program *hakios_metal_program_specialize_cached(hakios_metal_program *base, const void *fs_bitcode, size_t fs_size,
    const hakios_metal_constant *fs_constants, unsigned fs_count, unsigned binding, const void *bytes, size_t length);
/* (redfin hm-int4) which of the first LENGTH bytes of the fragment function's constant buffer at [[buffer(BINDING)]] it
 * reads (MASK[i] 1 or 0; all 1 when it reads that buffer at an offset known only at run time): how many, or -1 with the
 * reason. A byte it does not read decides nothing hakios_metal_program_specialize folds: a configuration's key may
 * leave it out and its value may be given as 0. Translates the function once (kept in the front-end memo, HM_FE_MEMO). */
int hakios_metal_known_read_mask(const void *fs_bitcode, size_t fs_size, const hakios_metal_constant *fs_constants,
    unsigned fs_count, unsigned binding, unsigned char *mask, size_t length);
/* (redfin hm-trace) HM_SPEC_MASK_DISK=1 (default): the same mask as a hakios_metal_known_read_mask of an earlier process
 * (or this one) filed in the stage cache, read back without translating anything: the count, or -2 when it is on no
 * disk (then hakios_metal_known_read_mask takes it, and files it) */
int hakios_metal_known_read_mask_cached(const void *fs_bitcode, size_t fs_size, const hakios_metal_constant *fs_constants,
    unsigned fs_count, unsigned binding, unsigned char *mask, size_t length);
/* (upstream 1ed4bc4c0) control-flow-only variant of the read mask (HM_SPEC_CTRL_ONLY=1 default; 0 falls back to read mask) */
int hakios_metal_known_control_mask(const void *fs_bitcode, size_t fs_size, const hakios_metal_constant *fs_constants,
    unsigned fs_count, unsigned binding, unsigned char *mask, size_t length);
int hakios_metal_known_control_mask_cached(const void *fs_bitcode, size_t fs_size, const hakios_metal_constant *fs_constants,
    unsigned fs_count, unsigned binding, unsigned char *mask, size_t length);
/* (redfin hm-int4) this process's GPU memory in bytes: [0] the app's buffers, [1] textures, [2] the queues' pieces and slabs
 * (held or in their reuse pools), [3] program words, [4] private memory (spills), [5] tables (VSC, kernel tables), [6] of [2]
 * the reuse pools' free bytes, [7] every GEM object the process made (the rest of it: command streams). And the queues'
 * idle memory let go now (FORCE 1: all of it; 0: what HM_POOL_IDLE_S says): the bytes freed. */
void hakios_metal_pool_stats(unsigned long long out[8]);
unsigned long long hakios_metal_pool_trim(int force);
/* (ws-hm-pool) HM_RT_CACHE: the render-target reuse cache's counters for this process, since it began: [0] hits, [1] misses,
 * [2] bytes handed out again, [3] bytes held now, [4] objects held, [5] evicted past the limit, [6] let go by a trim or a
 * refused allocation, [7] too big to keep, [8] GEM objects asked of the kernel (every one, any size), [9] their ns,
 * [10] allocations retried after the cache was let go, [11] the limit in bytes (0: off). A forced pool trim lets it go. */
void hakios_metal_rt_cache_stats(unsigned long long out[12]);
/* (ws-hm-pool) the cache's limit (bytes, 0 off and emptied), slack (% bigger an object may be than asked) and zeroing
 * (a reused object of ZERO_BYTES or less zeroed), as HM_RT_CACHE / _SLACK / _ZERO_KB set them when the device opens */
void hakios_metal_rt_cache_set(hakios_metal_device *device, unsigned long long limit_bytes, unsigned slack_pct,
    unsigned long long zero_bytes);
/* (redfin ui90) HM_HEAP: small buffers and textures as blocks of 2-4 MB slabs. ON 0: every buffer a GEM object of its own
 * (the slabs held let go), 1 on; MAX_KB the largest block (0: as it was). Stats OUT[10]: slabs, slab bytes, bytes in live
 * blocks, live blocks, blocks taken, given back, slabs made, closed, blocks never handed out before, slabs refused */
void hakios_metal_heap_set(hakios_metal_device *device, int on, unsigned max_kb);
void hakios_metal_heap_stats(hakios_metal_device *device, unsigned long long out[10]);
/* (redfin hm-int4) HM_DEADFILL: the draws taken back in this process so far (a pass's draw that the next draw of the
 * same geometry overwrote opaquely) */
unsigned long long hakios_metal_fills_dropped(void);
/* (ws-hm-cull) HM_CULL / HM_DEADFILL=2 counts so far (OUT[8]: draws culled, their pixels, passes resolved, culled under a
 * full-target cover, under a part cover, draws a reader kept, HM_DEADFILL=2 full-cover take-backs, their pixels) */
void hakios_metal_cull_stats(unsigned long long out[8]);
/* STAGE 0 = vertex, 1 = fragment: how many instruction words that stage compiled to */
unsigned hakios_metal_program_stage_words(hakios_metal_program *program, unsigned stage);
/* (redfin hmv7) HM_HANG_BLAME: how many hung command buffers drew with PROGRAM (only programs of at least
 * HM_HANG_BLAME_WORDS fragment words, default 1024, are counted; 0 otherwise) */
unsigned hakios_metal_program_hangs(hakios_metal_program *program);
void hakios_metal_program_free(hakios_metal_program *program);
/* the buffers made from the kernel and those taken again from a queue's pool since the last call, and the bytes made */
void hakios_metal_buffer_counts(unsigned *made, unsigned *reused, unsigned long long *bytes);
const char *hakios_metal_program_name(hakios_metal_program *program);   /* "vs+fs" */
/* STAGE 0 = vertex, 1 = fragment: the resources that stage binds, as hakios_metal_kernel_resource reports a kernel's */
unsigned hakios_metal_program_resource_count(hakios_metal_program *program, unsigned stage);
int hakios_metal_program_resource(hakios_metal_program *program, unsigned stage, unsigned i,
    unsigned *kind, unsigned *index, unsigned *size_bytes);

/* the program's vertex descriptor (MTLRenderPipelineDescriptor.vertexDescriptor), Metal's numbers: [[attribute(INDEX)]]
 * is FORMAT (MTLVertexFormat; Float..Float4, Half2, Half4, UChar4Normalized served) at OFFSET bytes into each vertex of
 * [[buffer(BUFFER_INDEX)]]; that buffer's layout is STRIDE bytes a vertex and STEP_FUNCTION (MTLVertexStepFunction;
 * PerVertex 1 served). -1 with the reason for an index past 30. What is not served is refused by the draw, by name. */
int hakios_metal_program_set_vertex_attribute(hakios_metal_program *program, unsigned index, unsigned format, unsigned offset,
    unsigned buffer_index);
int hakios_metal_program_set_vertex_layout(hakios_metal_program *program, unsigned buffer_index, unsigned stride,
    unsigned step_function, unsigned step_rate);
/* colour attachment 0's blend (MTLRenderPipelineColorAttachmentDescriptor), Metal's numbers: ENABLED (blendingEnabled),
 * RGB_OP / ALPHA_OP (MTLBlendOperation), the four factors (MTLBlendFactor; the Source1 ones refused at the draw: no
 * dual-source blending), WRITE_MASK (MTLColorWriteMask: Red 8, Green 4, Blue 2, Alpha 1). Off with the mask 0xf until
 * this is called. What a draw cannot serve (blending into an integer format, say) it refuses by name. */
void hakios_metal_program_set_blend(hakios_metal_program *program, int enabled, unsigned rgb_op, unsigned alpha_op,
    unsigned src_rgb, unsigned dst_rgb, unsigned src_alpha, unsigned dst_alpha, unsigned write_mask);
/* MTLRenderPipelineDescriptor.rasterSampleCount: 1 (the default), 2 or 4; a draw refuses attachments of another count.
 * -1 for any other count */
int hakios_metal_program_set_samples(hakios_metal_program *program, unsigned samples);
/* ...the same for colour attachment INDEX (0 to 7; 0 is the call above): -1 past 7 */
int hakios_metal_program_set_blend_at(hakios_metal_program *program, unsigned index, int enabled, unsigned rgb_op, unsigned alpha_op,
    unsigned src_rgb, unsigned dst_rgb, unsigned src_alpha, unsigned dst_alpha, unsigned write_mask);

struct hakios_metal_viewport { double x, y, width, height, znear, zfar; };   /* MTLViewport: origin top left, NDC y up */
struct hakios_metal_scissor { unsigned x, y, width, height; };              /* MTLScissorRect */

/* MTLRenderPassDescriptor's colour attachment 0, as the plug-in reads it */
struct hakios_metal_render_pass {
	hakios_metal_texture *color0;     /* made with usage bit 4 */
	unsigned load_action;             /* MTLLoadAction: DontCare 0, Load 1, Clear 2 (the whole attachment filled before the draw) */
	unsigned store_action;            /* MTLStoreAction: DontCare 0, Store 1; others refused */
	double clear_color[4];            /* MTLClearColor, read only for Clear: RGBA; whole numbers 0..2^32-1 for a Uint attachment */
	float blend_color[4];             /* -setBlendColorRed:green:blue:alpha:, the encoder's state each draw reads (0 by default) */
	/* the depth attachment (a Depth32Float texture, 252, made with render-target usage alone) or NULL, its MTLLoadAction
	 * and MTLStoreAction, and the clear depth (0 to 1) read for a Clear */
	hakios_metal_texture *depth;
	unsigned depth_load_action, depth_store_action;
	double clear_depth;
	/* -setDepthStencilState:'s depth half, each draw reads it: when DEPTH_STATE_SET is 0 Metal's default (compare Always,
	 * no write: no test), so that a zeroed struct is Metal's default; else DEPTH_COMPARE (MTLCompareFunction, Never 0 ..
	 * Always 7) and DEPTH_WRITE */
	int depth_state_set;
	unsigned depth_compare;
	int depth_write;
	/* colour attachments 1 to 7 (colorAttachments[1..7]), each the size of color0, TEXTURE NULL when not set, with
	 * color0's rules for the actions and the clear colour. One the fragment function writes ([[color(n)]]) is drawn
	 * into; one it does not write is cleared by a Clear and otherwise left as it is. */
	struct hakios_metal_color_attachment {
		hakios_metal_texture *texture;
		unsigned load_action, store_action;
		double clear_color[4];
		unsigned level;                   /* the mip level drawn into */
		unsigned slice;                   /* the 2D array's layer, cube's face or 3D texture's plane drawn into */
	} more[7];
	unsigned color0_level;                    /* color0's mip level drawn into (MTLRenderPassAttachmentDescriptor.level) */
	/* the stencil attachment: the depth texture itself when it is Depth32Float_Stencil8 (260), or NULL; its MTLLoadAction,
	 * MTLStoreAction and clear value (read for a Clear) */
	hakios_metal_texture *stencil;
	unsigned stencil_load_action, stencil_store_action;
	unsigned clear_stencil;
	/* -setDepthStencilState:'s stencil half and -setStencilReferenceValue:, each draw reads them: STENCIL_STATE_SET 0 is
	 * no test (Metal's default, a descriptor with no stencil faces); each face an MTLCompareFunction, three
	 * MTLStencilOperations (stencil fail, depth fail, both pass) and the read and write masks */
	int stencil_state_set;
	struct hakios_metal_stencil_face {
		unsigned compare, stencil_fail, depth_fail, pass, read_mask, write_mask;
	} stencil_front, stencil_back;
	unsigned stencil_front_reference, stencil_back_reference;
	/* the pass's visibilityResultBuffer and -setVisibilityResultMode:offset:, each draw reads them: VISIBILITY_MODE an
	 * MTLVisibilityResultMode (Disabled 0, Boolean 1, Counting 2); a kept mode adds the samples the draw lets through to
	 * the 64-bit word at VISIBILITY_OFFSET, zeroed first when VISIBILITY_RESET (the encoder's first draw into it) */
	hakios_metal_buffer *visibility;
	unsigned visibility_mode;
	uint64_t visibility_offset;
	int visibility_reset;
	/* -setCullMode: and -setFrontFacingWinding:, each draw reads them: CULL_MODE an MTLCullMode (None 0, Front 1, Back 2),
	 * WINDING the front face's MTLWinding (Clockwise 0, Metal's default; CounterClockwise 1). Zero is Metal's default for both */
	unsigned cull_mode, winding;
	unsigned color0_slice;                    /* color0's layer, face or plane drawn into (MTLRenderPassAttachmentDescriptor.slice) */
	unsigned depth_level;                     /* the depth attachment's mip level drawn into */
	unsigned depth_slice;                     /* a depth 2D array's layer drawn into (MTLRenderPassDepthAttachmentDescriptor.slice) */
	/* (redfin hm-int5) -setDepthBias:slopeScale:clamp:, each draw reads them; 0 0 0 (a zeroed struct) is no bias */
	float depth_bias, depth_slope_scale, depth_bias_clamp;
	/* (DSP-15) direct rotated rasterization into an upright surface (0: none, 1..3: a6xx_rotation) */
	unsigned rotation;
};

/* One draw: PROGRAM over VERTEX_COUNT vertices from VERTEX_START, PRIMITIVE an MTLPrimitiveType (Point 0, Line 1,
 * LineStrip 2, Triangle 3, TriangleStrip 4; 3 and 4 are served), INSTANCE_COUNT (1 or more), into PASS's
 * attachment through VIEWPORT and SCISSOR (NULL: the whole attachment), with the two stages' [[buffer(n)]] tables (step
 * one: counts of 0 only). -1 with the reason when the program, the pass and the draw do not fit together; everything
 * stays alive until the command buffer completes. Each call is one complete pass (begin, state, draw, end). */
int hakios_metal_cb_draw(hakios_metal_cb *cb, hakios_metal_program *program,
    const struct hakios_metal_render_pass *pass, const struct hakios_metal_viewport *viewport,
    const struct hakios_metal_scissor *scissor, unsigned primitive, unsigned vertex_start, unsigned vertex_count,
    unsigned instance_count,
    hakios_metal_buffer *const *vs_buffers, const uint64_t *vs_offsets, unsigned vs_count,
    hakios_metal_buffer *const *fs_buffers, const uint64_t *fs_offsets, unsigned fs_count);
/* the same with the fragment stage's FS_TEXTURES[n] at [[texture(n)]] for n < FS_TEXTURE_COUNT and FS_SAMPLERS[m] at
 * [[sampler(m)]] (NULL: nothing there). -1 with the reason: a texture or sampler the fragment function samples and
 * nothing bound there, a texture whose element class is not the function's, one made without read usage.
 * hakios_metal_cb_draw is this with neither. */
int hakios_metal_cb_draw2(hakios_metal_cb *cb, hakios_metal_program *program,
    const struct hakios_metal_render_pass *pass, const struct hakios_metal_viewport *viewport,
    const struct hakios_metal_scissor *scissor, unsigned primitive, unsigned vertex_start, unsigned vertex_count,
    unsigned instance_count,
    hakios_metal_buffer *const *vs_buffers, const uint64_t *vs_offsets, unsigned vs_count,
    hakios_metal_buffer *const *fs_buffers, const uint64_t *fs_offsets, unsigned fs_count,
    hakios_metal_texture *const *fs_textures, unsigned fs_texture_count,
    hakios_metal_sampler *const *fs_samplers, unsigned fs_sampler_count);
/* -drawPrimitives:vertexStart:vertexCount:instanceCount:baseInstance:: hakios_metal_cb_draw2 with BASE_INSTANCE, the first
 * instance [[instance_id]] counts from and per-instance attributes are fetched from */
int hakios_metal_cb_draw3(hakios_metal_cb *cb, hakios_metal_program *program,
    const struct hakios_metal_render_pass *pass, const struct hakios_metal_viewport *viewport,
    const struct hakios_metal_scissor *scissor, unsigned primitive, unsigned vertex_start, unsigned vertex_count,
    unsigned instance_count, unsigned base_instance,
    hakios_metal_buffer *const *vs_buffers, const uint64_t *vs_offsets, unsigned vs_count,
    hakios_metal_buffer *const *fs_buffers, const uint64_t *fs_offsets, unsigned fs_count,
    hakios_metal_texture *const *fs_textures, unsigned fs_texture_count,
    hakios_metal_sampler *const *fs_samplers, unsigned fs_sampler_count);
/* -drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:instanceCount:baseVertex:baseInstance:, the
 * tables as hakios_metal_cb_draw2's: INDEX_COUNT indices of INDEX_TYPE (MTLIndexType: UInt16 0, UInt32 1) from
 * INDEX_BUFFER at INDEX_OFFSET, BASE_VERTEX added to each (a negative one refused), primitive restart at the type's
 * all-ones as Metal has it; BASE_INSTANCE the first instance [[instance_id]] counts from. The index buffer stays alive until the command buffer completes. */
int hakios_metal_cb_draw_indexed(hakios_metal_cb *cb, hakios_metal_program *program,
    const struct hakios_metal_render_pass *pass, const struct hakios_metal_viewport *viewport,
    const struct hakios_metal_scissor *scissor, unsigned primitive, unsigned index_count, unsigned index_type,
    hakios_metal_buffer *index_buffer, uint64_t index_offset, unsigned instance_count, int base_vertex, unsigned base_instance,
    hakios_metal_buffer *const *vs_buffers, const uint64_t *vs_offsets, unsigned vs_count,
    hakios_metal_buffer *const *fs_buffers, const uint64_t *fs_offsets, unsigned fs_count,
    hakios_metal_texture *const *fs_textures, unsigned fs_texture_count,
    hakios_metal_sampler *const *fs_samplers, unsigned fs_sampler_count);
/* The vertex stage's [[texture(n)]] and [[sampler(m)]] for the draws that follow on CB (setVertexTexture /
 * setVertexSamplerState): TEXTURES[n] for n < TEXTURE_COUNT and SAMPLERS[m] for m < SAMPLER_COUNT, NULL nothing
 * there; the tables are copied, and stay until the next call (counts of 0 clear them). The draws judge them as they
 * judge the fragment stage's. Every draw call above takes them. */
void hakios_metal_cb_set_vertex_textures(hakios_metal_cb *cb, hakios_metal_texture *const *textures, unsigned texture_count,
    hakios_metal_sampler *const *samplers, unsigned sampler_count);
/* A pass with no draw, as an encoder that recorded none ends: only a Clear writes anything then (PASS's load action
 * must be 2), and the attachment is filled with its clear colour. -1 with the reason otherwise. With draws, each
 * hakios_metal_cb_draw is a whole pass of its own: the caller passes the Clear to the first and Load to the rest. */
int hakios_metal_cb_clear(hakios_metal_cb *cb, const struct hakios_metal_render_pass *pass);
/* (redfin memless) the render encoder whose draws CB holds has ended (-endEncoding): its memoryless attachments' contents
 * are dead from here on (HM_MEMLESS). In order with the draws (deferred with them). */
void hakios_metal_cb_encoder_end(hakios_metal_cb *cb);

hakios_metal_queue *hakios_metal_queue_new(hakios_metal_device *device);
void hakios_metal_queue_free(hakios_metal_queue *queue);
/* Deferred recording, off by default: with ON, what each command buffer of this queue is told to record (draws, clears,
 * the state the draws read, the commit) is done by a thread of the queue's own, in the order it was told, and the call
 * returns at once -- a draw's encoding then runs beside the caller's next work. A refused draw or clear is reported
 * there (stderr) and fails its command buffer, as hakios_metal_cb_refuse would; the call itself returns 0. Copies,
 * fills, blits, dispatches and anything asked back wait for what was told before them. Set it with no command buffer
 * of the queue being recorded. */
void hakios_metal_queue_set_deferred(hakios_metal_queue *queue, int on);
/* (redfin ws-hm-defer) the same, the thread named NAME (NULL: "hakios.metal.defer"; Linux keeps 15 bytes of it). The
 * thread takes the scheduling (pthread policy and priority; QoS class on Darwin) of the thread that posts to it, read at
 * the first post and at each commit. A refusal on it is also said through hakios_metal_set_notice's sink. */
void hakios_metal_queue_set_deferred2(hakios_metal_queue *queue, int on, const char *name);
/* 1 when QUEUE records deferred */
int hakios_metal_queue_deferred(hakios_metal_queue *queue);
/* the deferred thread's name and the scheduling it follows (APPLIED 1 taken, 0 not yet, -1 refused by the system); -1
 * when QUEUE does not record deferred. Any pointer may be NULL. */
int hakios_metal_queue_defer_thread(hakios_metal_queue *queue, char *name, unsigned long size, int *policy, int *priority, int *qos,
				    int *applied);
/* (DSP-15) the same from a live command buffer (safe after its queue is freed; -1 when CB does not record deferred) */
int hakios_metal_cb_defer_thread(hakios_metal_cb *cb, char *name, unsigned long size, int *policy, int *priority, int *qos,
				 int *applied);
/* 1 when CB records deferred (its queue did when it was made) */
int hakios_metal_cb_deferred(hakios_metal_cb *cb);
/* CB's jobs posted to the deferred thread and not yet done, without waiting (0 when not deferred) */
int hakios_metal_cb_pending(hakios_metal_cb *cb);
/* FN(CONTEXT) in CB's order: on the deferred thread after everything told before it (a commit included), or here and now
 * when CB does not record deferred (or this is that thread) */
void hakios_metal_cb_post(hakios_metal_cb *cb, void (*fn)(void *context), void *context);
/* CB's deferred tally, once its jobs are done (waits for them): the thread's time on them, how many, and the jobs queued
 * (every buffer's, the running one included) when its commit was posted. -1 (zeros) when CB does not record deferred. */
int hakios_metal_cb_defer_stats(hakios_metal_cb *cb, int64_t *work_ns, unsigned *jobs, unsigned *depth_at_commit);
/* the process's deferred threads, running totals: [0] busy ns, [1] jobs run, [2] the callers' waits for a thread (a query,
 * a copy, a blit, a dispatch, a wait), [3] their ns, [4] jobs posted; [5] the deepest queue since the last call */
void hakios_metal_defer_counts(unsigned long long out[6]);

hakios_metal_cb *hakios_metal_cb_new(hakios_metal_queue *queue);
/* the command buffer is released by its owner; one still in flight is waited for first. It may be freed inside its
 * own callback (the callback is the last thing to use the pointer). */
void hakios_metal_cb_free(hakios_metal_cb *cb);
int hakios_metal_cb_copy(hakios_metal_cb *cb, hakios_metal_buffer *from, uint64_t from_offset, hakios_metal_buffer *to,
    uint64_t to_offset, uint64_t length);
int hakios_metal_cb_fill(hakios_metal_cb *cb, hakios_metal_buffer *buffer, uint64_t offset, uint64_t length, uint8_t value);
/* -copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toTexture:...: SW x SH at (SX, SY) of FROM's level
 * FROM_LEVEL into DW x DH at (DX, DY) of TO's level TO_LEVEL, one pixel format; another size is a scale, LINEAR filtered.
 * -1 with the reason (the command buffer ends in error). */
int hakios_metal_cb_blit(hakios_metal_cb *cb, hakios_metal_texture *from, unsigned from_level, unsigned sx, unsigned sy,
    unsigned sw, unsigned sh, hakios_metal_texture *to, unsigned to_level, unsigned dx, unsigned dy, unsigned dw,
    unsigned dh, int linear);
/* FROM's level 0 into TO's level 0 turned by the 2D engine (a6xx_rotation ROTATION: 1 and 3 quarter turns, which take
 * a TO of FROM's sides swapped, 2 a half turn, 4 and 5 the flips): one pixel format, copied pixel for pixel. A
 * framebuffer CoreAnimation renders landscape over the portrait display surface goes into it so. -1 with the reason. */
int hakios_metal_cb_blit_rotated(hakios_metal_cb *cb, hakios_metal_texture *from, hakios_metal_texture *to, unsigned rotation);
/* What a refused draw, dispatch, copy or clear does to CB (CommandBuffer::setSkipRefused): 0, the default, ends CB in
 * error with the reason; 1 leaves that piece of work out and runs the rest, as Apple's driver runs a frame whatever is
 * wrong in it. hakios_metal_cb_refuse is the caller's own refusal of a piece of work, by the same rule; it returns -1,
 * and hakios_metal_cb_skipped how many were left out and the last reason. */
void hakios_metal_cb_skip_refused(hakios_metal_cb *cb, int on);
/* CB's passes timed by the GPU's own counter (CommandBuffer::setProfile, before anything is recorded) and, once it has
 * completed, pass I's kind (0 draw, 1 copy, 2 clear, 3 dispatch), target size, draws and microseconds; the count of
 * passes timed is returned, -1 for an I past them (any pointer may be NULL) */
void hakios_metal_cb_set_profile(hakios_metal_cb *cb, int on);
int hakios_metal_cb_pass_time(hakios_metal_cb *cb, unsigned i, unsigned *kind, unsigned *width, unsigned *height, unsigned *draws, double *us);
/* what CB holds so far (CommandBuffer::counts): passes opened, draws, dispatches, copies and clears; any pointer NULL */
void hakios_metal_cb_counts(hakios_metal_cb *cb, unsigned *passes, unsigned *draws, unsigned *dispatches, unsigned *copies, unsigned *clears);
/* tiled rendering (render::Options::gmem) for CB's passes from now on, on by default; and of what CB holds, the passes
 * drawn in GMEM and their tiles, and pass I's tiles as profiled (0: in sysmem, -1 past them) */
void hakios_metal_cb_set_gmem(hakios_metal_cb *cb, int on);
/* GMEM's refinements turned off (CommandBuffer::setGmemOff's bits: 1 whole area, 2 every attachment, 4 fetch barrier) */
void hakios_metal_cb_set_gmem_off(hakios_metal_cb *cb, unsigned bits);
/* GMEM or sysmem for each of CB's passes by what such passes cost the queue before (CommandBuffer::setGmemTuned) */
void hakios_metal_cb_set_gmem_tuned(hakios_metal_cb *cb, int on);
/* GMEM only for a pass whose like had at least DRAWS draws the last time (CommandBuffer::setGmemMinDraws); 0: off */
void hakios_metal_cb_set_gmem_min_draws(hakios_metal_cb *cb, unsigned draws);
/* (redfin hmv3) GMEM only for a pass of at most TILES tiles (CommandBuffer::setGmemMaxTiles); 0: no limit */
void hakios_metal_cb_set_gmem_max_tiles(hakios_metal_cb *cb, unsigned tiles);
/* (redfin ws-hm-ubwc) HM_GMEM=auto: with the tuner on, a pass whose like had 5 draws or fewer stays in sysmem unmeasured
 * (turnip's fallback_use_bypass); the rest measured both ways, the cheaper kept (CommandBuffer::setGmemAuto) */
void hakios_metal_cb_set_gmem_auto(hakios_metal_cb *cb, int on);
/* CB's GMEM passes binned by the hardware first, each tile drawing only the draws that reach it (CommandBuffer::setGmemBinning) */
void hakios_metal_cb_set_gmem_binning(hakios_metal_cb *cb, int on);
/* every fragment texture of CB's draws the null texture (CommandBuffer::setNullFsTextures): for measuring only */
void hakios_metal_cb_set_null_fs_textures(hakios_metal_cb *cb, int on);
/* each draw of CB's sysmem passes timed alone (CommandBuffer::setProfileDraws, before anything is recorded) and, once it
 * has completed, draw I's program name (valid while CB lives) and microseconds; the count is returned, -1 past them */
void hakios_metal_cb_set_profile_draws(hakios_metal_cb *cb, int on);
/* (redfin hm-trace) HM_TRACE=2: this buffer's draws named for the trace (MODE 1: nothing else changes) or also stamped
 * by the GPU after each (MODE 2: a CP_EVENT_WRITE RB_DONE_TS with the TIMESTAMP bit, no wait for idle; sysmem passes
 * only). After completion, draw I: its program's name, fragment words, its pass among the pass times (0xffffffff: none),
 * where it lies (x, y, w, h), whether its pass ran in GMEM, and the GPU microseconds it added at the end of the pipe
 * (< 0: not stamped). Returns how many draws were recorded, -1 past the end. */
void hakios_metal_cb_set_trace_draws(hakios_metal_cb *cb, int mode);
int hakios_metal_cb_trace_draw(hakios_metal_cb *cb, unsigned i, const char **name, unsigned *fs_words, unsigned *pass,
    unsigned area[4], int *gmem, double *gpu_us, double *cpu_us);
/* the caller's CPU microseconds for the draw it just recorded (kept with the draw when it has none yet; in order with
 * the draws when the queue records deferred) */
void hakios_metal_cb_trace_draw_cpu(hakios_metal_cb *cb, double us);
int hakios_metal_cb_draw_time(hakios_metal_cb *cb, unsigned i, const char **name, double *us);
/* draw I's pass (an index of hakios_metal_cb_pass_time's) and the pixels it can touch, X0 Y0 X1 Y1; -1 past them */
int hakios_metal_cb_draw_place(hakios_metal_cb *cb, unsigned i, unsigned *pass, unsigned area[4]);
void hakios_metal_cb_gmem_counts(hakios_metal_cb *cb, unsigned *passes, unsigned *tiles);
/* pass I's colour attachments as a mask, and those its draws wrote or read (a GMEM pass's; 0 for a sysmem one): -1 past the passes */
int hakios_metal_cb_pass_attachments(hakios_metal_cb *cb, unsigned i, unsigned *attached, unsigned *touched);
int hakios_metal_cb_pass_tiles(hakios_metal_cb *cb, unsigned i);
/* (redfin hmv2) profiled pass I's colour attachment 0 (MTLPixelFormat, layout 0 linear / 1 UBWC) and the bytes its colour
 * attachments had cleared, loaded into GMEM and stored from it; the count of passes, -1 past them (any pointer NULL) */
int hakios_metal_cb_pass_info(hakios_metal_cb *cb, unsigned i, unsigned *format, unsigned *tiling, unsigned long long *cleared,
    unsigned long long *loaded, unsigned long long *stored);
/* (redfin hmv3) profiled pass I's colour attachment 0 load and store actions (MTLLoadAction 0 DontCare 1 Load 2 Clear,
 * MTLStoreAction 0 DontCare 1 Store; 255 no colour attachment); the count of passes, -1 past them (either pointer NULL) */
int hakios_metal_cb_pass_actions(hakios_metal_cb *cb, unsigned i, unsigned *load, unsigned *store);
/* why CB's last pass refused for GMEM was refused ("" when none was); valid while CB lives */
const char *hakios_metal_cb_gmem_refusal(hakios_metal_cb *cb);
/* why profiled pass I (hakios_metal_cb_pass_time's) of draws was drawn in sysmem, "" for a GMEM pass or past the passes;
 * valid while CB lives */
const char *hakios_metal_cb_pass_sysmem_why(hakios_metal_cb *cb, unsigned i);
int hakios_metal_cb_refuse(hakios_metal_cb *cb, const char *why);
unsigned hakios_metal_cb_skipped(hakios_metal_cb *cb, const char **last);
/* -generateMipmapsForTexture: */
int hakios_metal_cb_generate_mipmaps(hakios_metal_cb *cb, hakios_metal_texture *texture);
/* KERNEL over GROUPS threadgroups of THREADS threads each (MTLComputeCommandEncoder's dispatchThreadgroups:
 * threadsPerThreadgroup:), with BUFFERS[i] at OFFSETS[i] bound at Metal index i for i < COUNT (NULL: nothing there).
 * -1 with the reason when the kernel and the bindings do not fit together; the kernel and the buffers stay alive
 * until the command buffer completes, whatever the caller frees meanwhile. */
int hakios_metal_cb_dispatch(hakios_metal_cb *cb, hakios_metal_kernel *kernel, const unsigned groups[3], const unsigned threads[3],
    hakios_metal_buffer *const *buffers, const uint64_t *offsets, unsigned count);
/* the same with TEXTURES[n] at Metal texture index n for n < TEXTURE_COUNT (a sampled texture or an image, whichever the
 * kernel declared at n; NULL: nothing there) and SAMPLERS[m] at sampler index m for m < SAMPLER_COUNT. -1 with the reason:
 * a declared texture or sampler missing, a texture whose dimension or element class is not the kernel's, one made without
 * write usage where the kernel writes. hakios_metal_cb_dispatch is this with no textures and no samplers. */
int hakios_metal_cb_dispatch2(hakios_metal_cb *cb, hakios_metal_kernel *kernel, const unsigned groups[3], const unsigned threads[3],
    hakios_metal_buffer *const *buffers, const uint64_t *offsets, unsigned count,
    hakios_metal_texture *const *textures, unsigned texture_count,
    hakios_metal_sampler *const *samplers, unsigned sampler_count);
/* (GPU-08) HM_NONUNIFORM_TG: dispatchThreads:threadsPerThreadgroup: supporting arbitrary non-multiple grid sizes. */
int hakios_metal_cb_dispatch_threads(hakios_metal_cb *cb, hakios_metal_kernel *kernel, const unsigned grid_threads[3], const unsigned threads[3],
    hakios_metal_buffer *const *buffers, const uint64_t *offsets, unsigned count,
    hakios_metal_texture *const *textures, unsigned texture_count,
    hakios_metal_sampler *const *samplers, unsigned sampler_count);
/* dispatchThreadgroupsWithIndirectBuffer:indirectBufferOffset:threadsPerThreadgroup:: as hakios_metal_cb_dispatch2
 * with the group counts three 32-bit words in ARGS at ARGS_OFFSET (a multiple of 4), read by the GPU when the dispatch
 * runs -- an earlier dispatch on the queue may write them. -1 with the reason, as the direct form. */
int hakios_metal_cb_dispatch_indirect(hakios_metal_cb *cb, hakios_metal_kernel *kernel, hakios_metal_buffer *args, uint64_t args_offset,
    const unsigned threads[3], hakios_metal_buffer *const *buffers, const uint64_t *offsets, unsigned count,
    hakios_metal_texture *const *textures, unsigned texture_count, hakios_metal_sampler *const *samplers, unsigned sampler_count);
/* the next draw on CB (hakios_metal_cb_draw2/3 or _draw_indexed) is indirect: its counts, starts and bases are the
 * words at OFFSET of ARGS when the GPU runs it (MTLDrawPrimitivesIndirectArguments, or the indexed form for an indexed
 * draw), and the call's own counts are not read; the index buffer, type and offset still are. That draw alone. */
void hakios_metal_cb_set_indirect(hakios_metal_cb *cb, hakios_metal_buffer *args, uint64_t offset);
/* OTHER's recorded work after CB's, as if recorded on CB (a parallel render encoder's sub-encoders, appended in the
 * order they were made): OTHER is left empty, to be freed uncommitted. -1 with the reason, the error OTHER ended in
 * among them (CB ends in it too). */
int hakios_metal_cb_append(hakios_metal_cb *cb, hakios_metal_cb *other);
/* setThreadgroupMemoryLength:atIndex: 0 for the dispatches that follow on CB: LENGTH bytes for a kernel's
 * [[threadgroup(0)]] argument, given past its static threadgroup arrays (a kernel without the argument ignores it) */
void hakios_metal_cb_set_threadgroup_length(hakios_metal_cb *cb, unsigned length);
/* something the caller could not record: the command buffer will end in HAKIOS_METAL_ERROR, saying WHY */
void hakios_metal_cb_fail(hakios_metal_cb *cb, const char *why);
/* CALLBACK(CB, CONTEXT) runs once, after completion or error, on the queue's thread; may be NULL */
void hakios_metal_cb_commit(hakios_metal_cb *cb, void (*callback)(hakios_metal_cb *cb, void *context), void *context);
void hakios_metal_cb_wait(hakios_metal_cb *cb);
enum hakios_metal_status hakios_metal_cb_status(hakios_metal_cb *cb);
/* why it ended in HAKIOS_METAL_ERROR, or "" */
const char *hakios_metal_cb_error(hakios_metal_cb *cb);
/* how long the GPU had it, in nanoseconds (commit to fence), once completed */
int64_t hakios_metal_cb_gpu_nanoseconds(hakios_metal_cb *cb);
/* (redfin hm-cache) that time split: queued behind the buffers before it on the ring (commit to the completion of the
 * one before), and running (from then to its fence); either pointer may be NULL */
void hakios_metal_cb_gpu_split(hakios_metal_cb *cb, int64_t *queued, int64_t *running);
/* (redfin) the GPU's own start and end of a completed buffer (CP_ALWAYS_ON_COUNTER stamps), as nanoseconds after its
 * commit (*start_ns may be negative by the calibration's error): 0, or -1 when there are none (not completed, HM_GPU_STAMPS=0) */
int hakios_metal_cb_gpu_times(hakios_metal_cb *cb, int64_t *start_ns, int64_t *end_ns);
/* (ws-hm-perf) HM_PERF's bits (include/hakios-metal/perf.hpp; 0 off), and a Metal encoder's start (KIND 1 render,
 * 2 compute, 3 blit) and end (LABEL: its label, NULL none) in CB: stamps and kdebug events, nothing with HM_PERF 0 */
unsigned hakios_metal_perf(void);
void hakios_metal_cb_perf_begin(hakios_metal_cb *cb, unsigned kind);
void hakios_metal_cb_perf_end(hakios_metal_cb *cb, const char *label);
/* (redfin hm-int8) the core's commit (CommandQueue::submit's entry) and the kernel submit call's entry and return, in the
 * transport's clock (on the phone mach_continuous_time in ns): 0, or -1 when it never reached the kernel (any may be NULL) */
int hakios_metal_cb_submit_times(hakios_metal_cb *cb, int64_t *committed_ns, int64_t *kernel_in_ns, int64_t *kernel_out_ns);
/* (ws-hm-perf2) a completed buffer's sync line for HM_PROF, into OUT[0..N-1] (N at most 24; the count filled is returned):
 * [0] the GPU's own time for it, ns (its CP_ALWAYS_ON_COUNTER stamps; 0 none), [1] the same for the decode buffers sent
 * just before it, [2] stream words, [3] of them register writes, [4] CP_WAIT_FOR_IDLE, [5] PC_CCU_FLUSH_COLOR_TS,
 * [6] PC_CCU_FLUSH_DEPTH_TS, [7] CACHE_FLUSH_TS, [8] waits on memory (CP_WAIT_REG_MEM, CP_WAIT_MEM_GTE),
 * [9] CACHE_INVALIDATE, [10] CCU invalidates, [11] words the command processor copied (CP_MEMCPY), [12] pass
 * tails left out (HM_PASS_FLUSH=lazy), [13] full barriers, [14] invalidate-only barriers, [15] full tails for lazily
 * ended passes, [16] heads that went on from the pass before (HM_PASS_STATIC), [17] joins across store actions
 * (HM_PASS_MERGE), [18] copies and fills by the command processor (unstamped), [19] their bytes, [20] passes,
 * [21] draws, [22] CP_BLIT packets, [23] CP_SET_MARKER packets. The census ([2]-[11], [22], [23]) is made only for a
 * profiled buffer (hakios_metal_cb_set_profile). (ws-hm-int6, N at most 28) the UBWC pass classes: [24] draw passes with a
 * compressed colour attachment, [25] of them drawn in GMEM, [26] 2D copies with a compressed source or destination,
 * [27] draw passes whose class (compressed or linear) differs from the draw pass before in the buffer. */
int hakios_metal_cb_sync_counts(hakios_metal_cb *cb, unsigned long long *out, int n);

#ifdef __cplusplus
}
#endif

#endif
