/*
 * HMPluginInternal.h — internal declarations shared across HakiosMetal.bundle modules.
 * Factorised from HakiosMetalCA.orig.m + redfin additions (GPU-38).
 */
#ifndef HM_PLUGIN_INTERNAL_H
#define HM_PLUGIN_INTERNAL_H

#import <Foundation/Foundation.h>
#include <sys/sysctl.h>
#include <sys/stat.h>
#include <fcntl.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <pthread.h>
#include <execinfo.h>
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "hakios-metal/hakios_metal.h"

/* --- printing ----------------------------------------------------------------------------------------------- */

#include <sys/time.h>   /* (redfin hmv8) HM_LOG_TIME */
#include <time.h>
#include <os/lock.h>

#define HM_ONCE(...)							\
	do {								\
		static BOOL hm_said_;					\
									\
		if (!hm_said_) {					\
			hm_said_ = YES;					\
			hm_print(__VA_ARGS__);				\
		}							\
	} while (0)

#define HM_REFUSES_OUT_LOUD								\
- (NSMethodSignature *)methodSignatureForSelector:(SEL)sel			\
{										\
	NSMethodSignature *s = [super methodSignatureForSelector:sel];		\
										\
	return s != nil ? s : hm_protocol_signature([self class], sel);		\
}										\
- (void)forwardInvocation:(NSInvocation *)invocation				\
{										\
	hm_forward(self, invocation);						\
}										\
- (void)doesNotRecognizeSelector:(SEL)sel					\
{										\
	hm_refusal(self, sel, "is declared by no protocol in this process and "	\
		   "implemented by nothing in its class chain; it raises");	\
	[super doesNotRecognizeSelector:sel];					\
}

#define HM_GMEM_AUTO 1000
enum { HM_CA_NEAREST = 0, HM_CA_EXACT = 1, HM_CA_OWN = 2 };


/* ---- (redfin hm-trace) HM_TRACE=1/2 (bench/plugin.py "hm-trace"): records, first-use events, hitches ---- */
enum { HMT_PASS, HMT_PSO, HMT_BIND, HMT_STATE, HMT_DRAW, HMT_BLIT, HMT_COMPUTE, HMT_COMMIT, HMT_PRESENT, HMT_WAIT, HMT_GROUPS };

static inline int64_t hmt_now(void) { return hakios_metal_trace_now_ns(); }

struct hmt_buf { char *p; size_t n, cap; };

struct hmt_cb {
	hakios_metal_cb *cb;
	unsigned long long id, frameNo;
	int64_t began, made, firstEnc, commitAt, doneAt, gpuNs;
	int64_t ns[HMT_GROUPS];
	unsigned n[HMT_GROUPS];
	double blockedMs, compileWaitMs, compileMs;
	unsigned passes, draws, dispatches, copies, clears;
	int frame, gates, status;
	struct hmt_buf tail;   /* its P and D lines, made at completion */
	int64_t commitCont, dqNs, dlNs, ksNs;   /* (ws-hm-defer) -commit (transport clock); the thread's time; commit -> core commit, -> kernel submit returned */
	unsigned dj, qd;                        /* (ws-hm-defer) its jobs on the thread; the queue's depth at its commit */
};

static int64_t hmt_t0;
static unsigned long long hmt_ids, hmt_frames;
extern __thread int hmt_depth;
extern __thread double hmt_tl_blocked;   /* ms this thread waited (waitUntil*) not yet given to a record */


@interface _MTLDevice : NSObject
- (instancetype)init;
@end

@interface _MTLObjectWithLabel : NSObject
- (instancetype)init;
- (NSString *)label;   /* the base's own: ivar _label under _labelLock */
- (void)setLabel:(NSString *)label;
@end

@interface _MTLResource : _MTLObjectWithLabel
@end

@interface _MTLCommandQueue : _MTLObjectWithLabel
- (instancetype)initWithDevice:(id)device descriptor:(id)descriptor;
- (NSUInteger)maxCommandBufferCount;
@end

@interface _MTLCommandBuffer : _MTLObjectWithLabel
- (instancetype)initWithQueue:(id)queue retainedReferences:(BOOL)retained synchronousDebugMode:(BOOL)synchronous;
@end

@interface _MTLCommandEncoder : _MTLObjectWithLabel
- (instancetype)initWithCommandBuffer:(id)commandBuffer;
- (void)endEncoding;
@end

@interface _MTLComputePipelineState : NSObject
- (instancetype)initWithDevice:(id)device pipelineStateDescriptor:(id)descriptor;
@end

/* The render pipeline state's base (what AGXA11FamilyRenderPipeline sends to super). It answers <MTLRenderPipelineState>
 * itself: -label and -device are ivars its initialiser fills, -gpuResourceID is -gpuHandle is the resourceIndex ivar,
 * and allocatedSize, imageblockSampleLength, imageblockMemoryLengthForDimensions:, maxTotalThreadsPerThreadgroup and
 * uniqueIdentifier are nil-stubs (tools/metal/absmeth.py over the class: 65 selectors, 5 nil-stubs, 21 ivars). The
 * initialiser asserts a non-nil _MTLDevice and a non-nil MTLRenderPipelineDescriptor (see the header) and reads six
 * properties none of which is a function or an attachment, so what is handed to it has been checked here first. */
@interface _MTLRenderPipelineState : NSObject
- (instancetype)initWithDevice:(id)device pipelineStateDescriptor:(id)descriptor;
@end

/* The sampler HAS a base class (ivars _device, _label, _pixelFormat, _resourceIndex, _gpuAddress; it answers its whole
 * protocol itself), and its designated initialiser -- what AGXA11FamilySampler sends to super -- VALIDATES: it opens Metal's
 * "New Sampler State Validation" context and records "device must not be nil.", "desc must not be nil.", "desc is not a
 * MTLSamplerDescriptor.", "filter is not a valid MTLSamplerMinMagFilter." (minFilter, magFilter, mipFilter each < 3),
 * "addressMode is not a valid MTLSamplerAddressMode." (s, t, r each < 7), the border colour (< 4) and the compare function;
 * the context's end is _MTLReportFailure, which aborts the process (the frame the earlier plug-in read as
 * _MTLReportFailure.cold.1 above abort). So every one of those is checked HERE before super is given the descriptor. */
@interface _MTLSamplerState : NSObject
- (instancetype)initWithDevice:(id)device samplerDescriptor:(id)descriptor;
@end

/*
 * The one struct Metal reads out of a device by raw pointer. Name and field types are Apple's own, from the type
 * encoding MTLDeviceSPI records for -targetDeviceInfo (r^{MTLTargetDeviceArch=QI*}16@0:8); which field means what was
 * read off its readers: +0x08 pairs with 1 into a pipeline cache version, +0x10 is formatted into
 * "<pipelinelib>/pipelines.%s" and must be a C string, +0x00 is read by nothing on that path.
 */
struct MTLTargetDeviceArch {
	uint64_t target;
	uint32_t version;
	char *name;
};

_Static_assert(sizeof(struct MTLTargetDeviceArch) == 24 && __builtin_offsetof(struct MTLTargetDeviceArch, version) == 8 &&
	       __builtin_offsetof(struct MTLTargetDeviceArch, name) == 16, "Metal reads the name at +0x10 and the version at +0x8");

/* Metal's buffer table has 31 entries per stage (profile 0's maxVertexBuffers); the compute encoder's is the same size */
#define HM_MAX_BUFFERS 31
/* The texture and sampler tables: 128 and 16 are what Apple's AIR modules declare for this phone (air.max_textures 128,
 * air.max_samplers 16 in every .metallib of the image) and what profile 0 gives samplers (16). hakios-metal serves the
 * first 16 texture indices (kernel.hpp: kMaxTextureSlots) and refuses a kernel declaring one beyond that by name at
 * dispatch; the encoder keeps Metal's full table so that a binding past 16 is stored, not dropped, and the dispatch says why. */
#define HM_MAX_TEXTURES 128
#define HM_MAX_SAMPLERS 16

/* --- the classes ------------------------------------------------------------------------------------------- */

@class HakiosMetalCommandQueue;
@class HakiosMetalCommandBuffer;

/* _MTLDevice answers this one itself (it sends the source to MTLCompilerService); the SDK's headers do not say so */
@interface _MTLDevice (HakiosMetalSource)
- (id)newLibraryWithSource:(NSString *)source options:(MTLCompileOptions *)options error:(NSError **)error;
@end

/* and this one (MTLPipelineLibraryBuilder::newLibraryWithFile), reading the .pipelinelib directory */
@interface _MTLDevice (HakiosMetalPipelineLibrary)
- (id)newPipelineLibraryWithFilePath:(NSString *)path error:(NSError **)error;
@end

@interface HakiosMetalDevice : _MTLDevice {
	io_service_t _acceleratorService;        /* the IOAcceleratorES service Metal handed us */
	hakios_metal_device *_gpu;               /* hakios-metal's device: the kernel's HakiosGPU client */
	struct MTLTargetDeviceArch _target;      /* answered by pointer: see -targetDeviceInfo */
	char _targetName[96];                    /* the bytes _target.name points at, inside the object */
	NSString *_name;
}
- (hakios_metal_device *)hakiosDevice;
@end

@interface HakiosMetalBuffer : _MTLResource {
	HakiosMetalDevice *_device;
	hakios_metal_buffer *_buffer;
	/* a no-copy buffer's own pages and the block Metal promises to call when the buffer goes (see
	 * -newBufferWithBytesNoCopy:...) */
	void (^_deallocator)(void *, NSUInteger);
	void *_callerBytes;
	NSUInteger _callerLength;
	BOOL _callerWritable;
	BOOL _zeroCopy;
	int _gpuInflight;
}
- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device length:(NSUInteger)length;
- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device existingBuffer:(hakios_metal_buffer *)buf callerBytes:(void *)bytes length:(NSUInteger)length writable:(BOOL)writable;
- (void)hakiosSetDeallocator:(void (^)(void *, NSUInteger))deallocator bytes:(void *)bytes length:(NSUInteger)length;
- (BOOL)hakiosHasCallerBytes;
- (void)hakiosBeginUseOn:(id)commandBuffer;
- (void)hakiosEndUse;
- (hakios_metal_buffer *)hakiosBuffer;
- (void *)contents;
@end

/*
 * A texture: hakios-metal's, one 2D level in GPU memory of its own, laid out as the GPU reads it (linear rows of
 * -bufferBytesPerRow bytes). Metal has no _MTLTexture base class to inherit from -- Apple's chain is AGXTexture :
 * IOGPUMetalTexture : IOGPUMetalResource : _MTLResource, and IOGPU never loads here -- so the class subclasses _MTLResource
 * directly and declares <MTLTexture>, <MTLTextureSPI>, <MTLTextureImplementation> and <MTLResourceSPI> at +load, the road
 * the other classes take. Metal reads no ivar of a texture: every fact about one is asked by selector, which is why every
 * member of those protocols that has a value here answers it below and none is left to the catch-all's zeros -- a width of
 * zero, pixel format 0 (Invalid), a swizzle of four zeros (every channel reads 0) and NO to isComplete would each be
 * wrong without a word.
 */
/* (GPU-36) completion reaper & cached telemetry guards */
static inline dispatch_queue_t
hm_reap_queue(void)
{
	static dispatch_queue_t q;
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		q = dispatch_queue_create("hakios.metal.reap",
					  dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0));
	});
	return q;
}

static inline BOOL
hm_pool_log_on(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = getenv("HM_POOL_LOG");
		on = (e != NULL && atof(e) > 0) ? 1 : 0;
	}
	return on != 0;
}

static volatile int hm_prewarm_active;

#define HM_FAST_PROG_N 16
struct hm_fast_prog {
	uint8_t valid;
	uint8_t masked;
	uint16_t len;
	unsigned char key[256];
	hakios_metal_program *prog;
};

static inline uint32_t
hm_fast_prog_slot(const unsigned char *kp, unsigned len, int masked)
{
	uint32_t h = 2166136261u ^ (uint32_t)masked;

	for (unsigned i = 0; i < len; i++) {
		h ^= kp[i];
		h *= 16777619u;
	}
	return (h ^ (h >> 4)) & (HM_FAST_PROG_N - 1);
}
@interface HakiosMetalTexture : _MTLResource {
	HakiosMetalDevice *_device;
	hakios_metal_texture *_texture;
	MTLTextureUsage _usage;             /* what hakios-metal was given: ShaderRead, ShaderWrite, or both */
	NSUInteger _hmMsWanted;             /* (ws-hm-camfix) HM_MSAA_FALLBACK: the samples asked for, made as one (0: as made) */
	MTLResourceOptions _askedOptions;   /* the descriptor's, for -unfilteredResourceOptions; what was GIVEN is shared memory */
	BOOL _allowGPUOptimizedContents;    /* the descriptor's word; the layout is linear either way */
	uint64_t _uniqueIdentifier;         /* from a counter, never 0 and never the object's address: see hm_next_resource_id */
	IOSurfaceRef _iosurface;            /* the surface whose pixels the texture's rows are (retained), NULL for one of its own */
	NSUInteger _iosurfacePlane;
	BOOL _hmPlaneShadow;   /* (ws-hm-photos) HM_PLANE_SHADOW: the shadow copies one plane's rows */
	BOOL _hmPlaneNative;   /* (ws-hm-planes) HM_PLANE_NATIVE: the rows are one plane of _iosurface, in place */
	void *_hmPlaneLastCb;  /* (ws-hm-planes) the last command buffer told to move the seed (compared, never sent to) */
	BOOL _shadow;                       /* the rows are a copy of _iosurface's, refreshed when its seed moves (see below) */
	uint32_t _shadowSeed;
	unsigned long long _shadowFrame;   /* (redfin hmv8) hm_tr_frame() at its last refresh */
	NSMutableArray *_shadowUsers;      /* (redfin hmv12) HM_SHADOW_WAIT: { command buffer, writer } using the copy */
	BOOL _blitWritten;                  /* (ws-hm-alib) HM_BLIT_WB: a blit wrote this copy: a base kept, written back as a writer's */
	uint8_t *_shadowBase;               /* ... and, for a copy something writes, the surface's rows as the copy last took them */
	hakios_metal_texture *_turnedSurface; /* a framebuffer with a rotation: the surface itself, upright, that _texture is turned into */
	uint32_t _turnGen;                  /* (redfin hmv4) the surface's write count when _texture last matched it (HM_ROTFIX) */
	BOOL _turnGenKnown;
	unsigned _directRot;                 /* (DSP-15) direct rotated rasterization (0..3) into upright _texture */
	hakios_metal_texture *_transposedTex; /* (DSP-15) lazy (H x W) companion for quarter-turn direct passes */
	unsigned _turn;                     /* ... by this a6xx_rotation (the 2D engine's, probe "2D rotation") */
	HakiosMetalTexture *_parent;        /* a view: _texture is the parent's and is freed with it, not with the view... */
	BOOL _ownsView;                     /* ...unless the view names a level or slices of it: then _texture is the core's
	                                     * own view of the parent's memory (Texture::view), and is the view's to free */
	NSUInteger _parentLevel, _parentSlice;
	BOOL _swizzled;                     /* a swizzled view: _texture is the core's, read through _swizzle */
	MTLTextureSwizzleChannels _swizzle;
	void (^_deallocator)(void *, NSUInteger);   /* a no-copy texture's: its caller's bytes are given back at dealloc */
	int _ycbcr;                         /* a two-plane surface read as RGBA8 converted from it: 0 not, 1 BT.601, 2 BT.709 */
	BOOL _ycbcrFull;                    /* ... '420f' (full range) rather than '420v' (video range) */
	MTLPixelFormat _ycbcrFormat;        /* ... and the private format it was asked as (500, 540), which it answers */
	BOOL _ycbcrNative;                  /* (redfin hmyc) HM_YCBCR=native: the core converts on the GPU (no copy here) */
	uint32_t _ycbcrSeed;                /* (redfin hmyc) ... the surface seed it was last told */
	uint32_t _xrSeed;                   /* (redfin xrreuse) HM_XR_REUSE: the seed the core was last told */
	BOOL _xrSeedKnown;
@public
	BOOL _hmIsXr;                       /* (GPU-36) XR10 pixel format: only these need IOSurfaceGetSeed in hakiosRefreshShadow */
	BOOL _hmPlainTex;                   /* (GPU-36) root non-shadow non-YCbCr non-XR texture: fast-skip bind hooks */
	void *_deallocBytes;
	NSUInteger _deallocLength;
}
- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device texture:(hakios_metal_texture *)texture
			  descriptor:(MTLTextureDescriptor *)descriptor usage:(MTLTextureUsage)usage;
- (hakios_metal_texture *)hakiosTexture;
- (void)hakiosSetIOSurface:(IOSurfaceRef)surface plane:(NSUInteger)plane;
- (void)hakiosShadow:(IOSurfaceRef)surface;
- (BOOL)hakiosIsShadow;
- (BOOL)hakiosIsTurned;
- (void)hakiosTurnInto:(hakios_metal_cb *)cb;
- (void)hakiosSetTurned:(hakios_metal_texture *)surface rotation:(unsigned)rotation;
- (void)hakiosRefreshTurned:(hakios_metal_cb *)cb;   /* (redfin hmv4) */
- (void)hakiosMarkTurnedCurrent;                     /* (DSP-14) */
- (hakios_metal_texture *)hakiosSampledTexture;      /* (DSP-14) */
- (uint32_t)hakiosSurfaceID;                         /* (DSP-14) */
- (void)hakiosSetDirectRotation:(unsigned)rotation;  /* (DSP-15) */
- (unsigned)hakiosDirectRotation;                    /* (DSP-15) */
- (hakios_metal_texture *)hakiosTransposedTexture;   /* (DSP-15) */
- (void)hakiosWriteBackShadow;
#define HM_CACHE_DIR  "/var/local/hmetal/cache"     /* (redfin hmbench) */     /* compiled stages, kept across boots by var_store */
#define HM_CACHE_SEED "/var/local/hmetal/cache-seed"     /* (redfin hmbench) */     /* the same, baked into the image (read-only) */
- (void)hakiosShadowYCbCr:(IOSurfaceRef)surface format:(MTLPixelFormat)format;
- (void)hakiosYCbCrNative:(IOSurfaceRef)surface format:(MTLPixelFormat)format;   /* (redfin hmyc) */
- (void)hmShadowPlane:(IOSurfaceRef)surface plane:(NSUInteger)plane;   /* (ws-hm-photos) */
- (void)hmSetPlaneNative;   /* (ws-hm-planes) */
- (void)hmPlaneWritten:(id)cb;   /* (ws-hm-planes) */
- (void)hakiosRefreshShadow;
- (void)hakiosShadowUse:(id)cb writer:(BOOL)writer;   /* (redfin hmv12) */
- (void)hakiosWriteBackShadowFrom:(id)cb;
- (void)hakiosSetDeallocator:(void (^)(void *, NSUInteger))deallocator bytes:(void *)bytes length:(NSUInteger)length;
- (unsigned)hakiosStorageKind;   /* metal_fps=timeline: 0 a surface's, else 1 + its storage mode */
@end

@interface HakiosMetalTexture (HMMsaa)
- (NSUInteger)hmMsWanted;
- (void)hmSetMsWanted:(NSUInteger)samples;
@end

@interface HakiosMetalTexture (HMBlitWB)
- (HakiosMetalTexture *)hmwbRoot;
- (void)hmwbBlitRead:(id)cb;
- (BOOL)hmwbBlitWrite:(id)cb level:(NSUInteger)level;
- (void)hmwbPutRegion:(MTLRegion)region level:(NSUInteger)level bytes:(const void *)bytes bytesPerRow:(NSUInteger)bytesPerRow;
- (void)hmwbNoteBlitWriteBack:(id)cb deferred:(BOOL)deferred seed:(uint32_t)seed ms:(double)ms;
@end

/* A sampler state: hakios-metal's four TEX_SAMP words, computed once from the descriptor, under Metal's own base class
 * (which keeps the device, the label and the pixel format and answers <MTLSamplerState> itself). The ivar names are
 * prefixed so that none can shadow the base's own _device/_label/_pixelFormat/_resourceIndex/_gpuAddress. */
/* A depth/stencil state: the descriptor's depth half as hakios-metal takes it (the compare function and the write), read
 * by this plug-in's render encoder alone. A plain object adopting <MTLDepthStencilState>: nothing in Metal's own code
 * looks inside one on this road (the encoder that binds it is ours), and _MTLDepthStencilState's initialiser is not one
 * this plug-in knows the contract of. */
/* A fence: a name for an ordering this device already keeps. Every encoder of a command buffer runs in the order it
 * was encoded and every command buffer of the queue in commit order, each dispatch and pass flushing what it wrote
 * before the next begins, so -updateFence: and -waitForFence: have nothing to add and the encoders take them as
 * no-ops. What Metal requires of the object is a device and a label. */
@interface HakiosMetalFence : NSObject <MTLFence> {
	id<MTLDevice> _device;
	NSString *_label;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device;
@end

@interface HakiosMetalEvent : NSObject <MTLSharedEvent> {
	id<MTLDevice> _device;
	NSString *_label;
	uint64_t _value;                     /* under _lock */
	NSCondition *_lock;
	NSMutableArray *_listeners;          /* { value, listener, block }, under _lock */
}
- (instancetype)initWithDevice:(id<MTLDevice>)device;
- (void)hakiosSignal:(uint64_t)value;
- (BOOL)hakiosReached:(uint64_t)value;
- (void)hakiosWaitFor:(uint64_t)value;
@end

@interface HakiosMetalTextureLayout : NSObject {
	unsigned _blockW, _blockH, _bytes;   /* hakios_metal_format_block's */
	NSUInteger _width, _height, _levels;
}
- (instancetype)initWithDescriptor:(MTLTextureDescriptor *)descriptor blockW:(unsigned)bw blockH:(unsigned)bh bytes:(unsigned)bytes;
@end

@interface HakiosMetalHeap : NSObject <MTLHeap> {
	id<MTLDevice> _device;
	NSString *_label;
	MTLHeapDescriptor *_descriptor;
	NSUInteger _used;
}
- (instancetype)initWithDevice:(id)device descriptor:(MTLHeapDescriptor *)descriptor;
@end

/* An argument encoder (MTLArgumentEncoder) over the layout the AIR front end reads back (nir_air.h, air_argbuf): eight
 * bytes a member, an array member eight bytes an element, the members in order of their [[id(n)]] -- a buffer's GPU
 * address plus its offset, a texture's or sampler's gpuResourceID. A draw or dispatch reads those words when it is
 * recorded (hakios-metal's bindArgumentBuffers) and binds what they name. What this layout cannot hold -- inlined
 * constant data, nested argument buffers, indirect command buffers -- is refused by name where it is asked for. */
@interface HakiosMetalArgumentEncoder : NSObject {
	id<MTLDevice> _device;
	NSString *_label;
	NSUInteger _count;
	NSUInteger *_ids, *_offsets, *_lengths;   /* by position, sorted by id: the member's id, byte offset, array length */
	NSUInteger _length;
	id _buffer;
	NSUInteger _base;
	char _source[96];                         /* where the layout came from, for a refusal to say */
}
- (instancetype)initWithDevice:(id)device arguments:(NSArray *)arguments;
- (void)hakiosSetSource:(const char *)source;
- (instancetype)initWithDevice:(id)device ids:(const unsigned *)ids offsets:(const unsigned *)offsets count:(NSUInteger)count;
@end

@interface HakiosMetalDepthStencilState : NSObject <MTLDepthStencilState> {
	id<MTLDevice> _device;
	NSString *_label;
	unsigned _compare;
	BOOL _write;
	BOOL _stencil;
	struct hakios_metal_stencil_face _front, _back;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(MTLDepthStencilDescriptor *)descriptor;
- (unsigned)hakiosDepthCompare;
- (BOOL)hakiosDepthWrite;
- (BOOL)hakiosStencil;
- (const struct hakios_metal_stencil_face *)hakiosStencilFront;
- (const struct hakios_metal_stencil_face *)hakiosStencilBack;
@end

@interface HakiosMetalSamplerState : _MTLSamplerState {
	hakios_metal_sampler *_hakiosSampler;
	uint64_t _hakiosUniqueIdentifier;   /* -[_MTLSamplerState uniqueIdentifier] is a nil-stub, and gpuResourceID is built on it */
}
- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device sampler:(hakios_metal_sampler *)sampler
			  descriptor:(MTLSamplerDescriptor *)descriptor;
- (hakios_metal_sampler *)hakiosSampler;
@end

@interface HakiosMetalComputePipelineState : _MTLComputePipelineState {
	HakiosMetalDevice *_device;
	hakios_metal_kernel *_kernel;
	NSString *_label;
}
- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device kernel:(hakios_metal_kernel *)kernel descriptor:(id)descriptor;
- (hakios_metal_kernel *)hakiosKernel;
@end

/* A render pipeline state: a vertex and a fragment function compiled and linked by hakios-metal for one colour
 * attachment (hakios_metal_program), under Metal's own base class. The ivar names are prefixed so that none shadows the
 * base's _device and _label, which its designated initialiser fills from the descriptor. */

/* (ws-hm-plugcpu) boot-arg metal_dump=cfg:NAME set (hm_dump_config does something) */
static inline BOOL
hm_dump_cfg_on(void)
{
	static int on = -1;

	if (on < 0) {
		char args[1024] = {0};
		size_t size = sizeof(args) - 1;
		const char *at;

		on = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && (at = strstr(args, "metal_dump=cfg:")) != NULL &&
		     at[strlen("metal_dump=cfg:")] != '\0' && at[strlen("metal_dump=cfg:")] != ' ';
	}
	return on != 0;
}

@interface HakiosMetalRenderPipelineState : _MTLRenderPipelineState {
	HakiosMetalDevice *_hakiosDevice;
	hakios_metal_program *_program;
	uint64_t _hakiosUniqueIdentifier;   /* the base's uniqueIdentifier is a nil-stub; see the sampler */
	/* an uber shader's specialisations (hakiosProgramFor:): its fragment bitcode and constants, the constant buffer
	 * whose bytes choose its path, and the programs compiled for each content seen (NSNull while one compiles) */
	NSData *_fsAir;
	hakios_metal_constant _fsConstants[64];
	unsigned _fsConstantCount;
	int _specBinding;
	unsigned _specLength;
	NSMutableDictionary *_specialised;
	unsigned char _specMask[256];   /* (redfin hm-int4) HM_SPEC_MASK: 1 for a byte of the buffer the fragment reads */
	int _specMaskRead;               /* how many it reads; -1: no mask (the whole buffer is the key) */
	unsigned _specSeen;              /* configurations specialised so far (the waited-for ones) */
	/* (ws-hm-plugcpu) HM_PLUG_FAST: the last configuration answered with a finished specialisation */
	os_unfair_lock _hmFastLock;
	struct hm_fast_prog _hmFastTbl[HM_FAST_PROG_N];   /* (GPU-36) 16-entry inline direct-mapped cache */
	int _hmFastWait;                 /* hm_v7_wait: 0 not asked, 1 yes (for good), 2 no when last asked */
}
- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device program:(hakios_metal_program *)program
			  descriptor:(MTLRenderPipelineDescriptor *)descriptor;
- (hakios_metal_program *)hakiosProgram;
- (void)hakiosKeepFragment:(NSData *)air constants:(const hakios_metal_constant *)constants count:(unsigned)count;
- (hakios_metal_program *)hakiosProgramFor:(hakios_metal_buffer *const *)buffers offsets:(const uint64_t *)offsets count:(unsigned)count;
@end

@interface HakiosMetalCommandQueue : _MTLCommandQueue {
	HakiosMetalDevice *_device;
	hakios_metal_queue *_queue;
	NSUInteger _gpuPriority, _backgroundGPUPriority;
	dispatch_queue_t _completionQueue;       /* only where Apple's own ivar is missing */
	dispatch_queue_t _deferred;              /* commits held for an event, in commit order; made on the first one */
	long _deferring;                         /* commits on _deferred not yet made (atomic) */
	BOOL _hmdDecided;                        /* (ws-hm-defer) HM_DEFER looked at, at the first command buffer */
}
- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device descriptor:(id)descriptor;
- (hakios_metal_queue *)hakiosQueue;
- (dispatch_queue_t)hakiosCompletionQueue;
- (BOOL)hakiosDeferring;
- (void)hakiosDefer:(dispatch_block_t)commit;
@end

@interface HakiosMetalCommandBuffer : _MTLCommandBuffer {
	HakiosMetalCommandQueue *_queue;
	hakios_metal_cb *_cb;
	NSMutableArray *_scheduled, *_completed; /* handler blocks, copied to the heap */
	NSError *_error;
	BOOL _committed;
	BOOL _owesSlot;                          /* holds one of the queue's maxCommandBufferCount slots */
	double _committedAt;                     /* host seconds, for the GPU times Metal reports */
	double _createdAt;                       /* ...and when it was made: metal_fps's encoding time */
	NSUInteger _protectionOptions;
	NSMutableArray *_signals, *_waits;       /* { HakiosMetalEvent, value }: applied at completion / met before the GPU sees it */
	dispatch_semaphore_t _sent;              /* a held commit: signalled once it has reached the GPU */
	NSMutableArray *_writeBacks;             /* (ws-hm-alib) { SHADOW texture, blit? }: written back at completion, before events and handlers */
	NSMutableArray *_arenas;                 /* (upstream 5c7defe71) 64 KB arenas for small constant payloads */
	NSUInteger _arenaUsed;
	os_unfair_lock _cbLock;                  /* (GPU-36) replaces @synchronized(self) */
	os_unfair_lock _arenaLock;               /* (GPU-36) dedicated lock for hakiosArenaBytes: */
@public
	NSMutableArray *_turned;                 /* HakiosMetalTexture: turned framebuffers drawn here, copied into their surfaces at commit */
@public
	int64_t _hmPfCommitNs;                   /* (redfin hm-int8) HM_PROF>=2 pace: a frame's commit (transport clock) */
	double _hmCommitSecs;                    /* (redfin hmv4) HM_TRACE: the commit call's time */
	void *_hmt;                              /* (redfin hm-trace) HM_TRACE's record (struct hmt_cb) */
	BOOL _hmFrame;                           /* (redfin hmv3, public: hm_completed is a C function) a render pass here drew the display's IOSurface (hm_frame_target) */
	BOOL _hmDeferred;                        /* (ws-hm-defer) recorded by its queue's deferred thread */
	int _hmDone, _hmWbDone;                  /* (ws-hm-defer) its completed handlers / write-backs taken (atomic) */
	int64_t _hmCallerNs;                     /* (ws-hm-defer) hm's time on the caller's thread for it (HM_PROF>=2, atomic) */
}
- (instancetype)initWithHakiosQueue:(HakiosMetalCommandQueue *)queue;
- (HakiosMetalBuffer *)hakiosArenaBytes:(const void *)bytes length:(NSUInteger)length offset:(NSUInteger *)offset;
- (void)hakiosTurnAtCommit:(id)texture;
- (void)hakiosFlushTurnedSurface:(uint32_t)surfaceId;   /* (DSP-14) */
- (hakios_metal_cb *)hakiosCommandBuffer;
- (double)hakiosCreatedAt;
- (BOOL)hakiosCommitted;   /* (redfin hmv12) */
- (BOOL)hmdCompleted;      /* (ws-hm-defer) completed, without waiting for a deferred thread */
- (void)hmdMarkSent;       /* (ws-hm-defer) */
- (BOOL)hakiosAddWriteBack:(id)texture blit:(BOOL)blit;   /* (ws-hm-alib) HM_BLIT_WB */
@end

/* A parallel render encoder: one pass whose draws come from several sub-encoders, filled on any thread in any order and
 * run in the order they were made. Each records into a core command buffer of its own; -endEncoding appends them to
 * this command buffer in that order (hakios_metal_cb_append). The first takes the pass's load actions and the rest load
 * what came before; every one stores, and the pass's resolves run once at the end, over the whole of it. */
@interface HakiosMetalParallelRenderCommandEncoder : _MTLCommandEncoder {
	HakiosMetalCommandBuffer *_commandBuffer;   /* not retained: the base class retains it until -endEncoding */
	struct hakios_metal_render_pass _pass;
	HakiosMetalTexture *_colorTexture;
	MTLRenderPassDescriptor *_descriptor;       /* copied: its resolves are read at -endEncoding */
	NSMutableArray *_subs;                      /* NSValue (pointer) of each sub-encoder's hakios_metal_cb, in creation order */
	NSLock *_lock;
}
- (instancetype)initWithHakiosCommandBuffer:(HakiosMetalCommandBuffer *)commandBuffer pass:(const struct hakios_metal_render_pass *)pass
			       colorTexture:(HakiosMetalTexture *)texture descriptor:(MTLRenderPassDescriptor *)descriptor;
@end

@interface HakiosMetalBlitCommandEncoder : _MTLCommandEncoder {
	HakiosMetalCommandBuffer *_commandBuffer;   /* not retained: the base class retains it until -endEncoding */
}
- (instancetype)initWithHakiosCommandBuffer:(HakiosMetalCommandBuffer *)commandBuffer;
@end

@interface HakiosMetalComputeCommandEncoder : _MTLCommandEncoder {
	HakiosMetalCommandBuffer *_commandBuffer;   /* not retained, as above */
	HakiosMetalComputePipelineState *_pipeline;
	HakiosMetalBuffer *_buffers[HM_MAX_BUFFERS];
	uint64_t _offsets[HM_MAX_BUFFERS];
	unsigned _highest;                          /* one past the highest index bound */
	HakiosMetalTexture *_textures[HM_MAX_TEXTURES];         /* by Metal texture index: a sampled texture or an image, the kernel decides */
	unsigned _highestTexture;
	HakiosMetalSamplerState *_samplers[HM_MAX_SAMPLERS];    /* by Metal sampler index */
	unsigned _highestSampler;
	NSMutableArray *_scratch;                   /* the buffers -setBytes: made, alive until -endEncoding */
	NSUInteger _threadgroupLength;              /* setThreadgroupMemoryLength: at index 0, given to each dispatch */
	char _refused[160];                         /* a binding this encoder could not take: the dispatch is failed by it */
}
- (instancetype)initWithHakiosCommandBuffer:(HakiosMetalCommandBuffer *)commandBuffer;
@end

/*
 * The render encoder: one colour attachment read off the pass descriptor at creation (Metal reads nothing of it
 * afterwards), the pipeline, viewport, scissor and per-stage buffer tables stored as the compute encoder stores its
 * bindings, and each -drawPrimitives: one whole pass of hakios-metal's (begin, state, draw, end: hakios_metal_cb_draw).
 * No _MTLRenderCommandEncoder exists to inherit from; the base is _MTLCommandEncoder, as for the compute encoder.
 */
@interface HakiosMetalRenderCommandEncoder : _MTLCommandEncoder {
	HakiosMetalCommandBuffer *_commandBuffer;   /* not retained: the base class retains it until -endEncoding */
	hakios_metal_cb *_sub;                      /* a parallel encoder's sub-encoder: its own core command buffer, which
	                                             * the parallel encoder appends in creation order; NULL otherwise */
	HakiosMetalTexture *_colorTexture;          /* colour attachment 0, retained until the encoder goes */
	HakiosMetalTexture *_resolveFrom[8], *_resolveTo[8];   /* each colour attachment's samples and its resolveTexture, retained */
	unsigned _resolveLevel[8];
	BOOL _resolving[8];                         /* the store action resolves (2, 3, or Unknown with a resolveTexture): at -endEncoding */
	struct hakios_metal_render_pass _pass;      /* its hakios texture, load and store actions, clear colour */
	HakiosMetalRenderPipelineState *_pipeline;
	struct hakios_metal_viewport _viewport;
	struct hakios_metal_scissor _scissor;
	BOOL _hasViewport, _hasScissor;             /* unset: hakios-metal takes the whole attachment (NULL) */
	id _indirectArgs;                           /* the next draw is indirect: its words at _indirectOffset of this buffer */
	NSUInteger _indirectOffset;
	HakiosMetalBuffer *_vsBuffers[HM_MAX_BUFFERS];
	HakiosMetalBuffer *_fsBuffers[HM_MAX_BUFFERS];
	uint64_t _vsOffsets[HM_MAX_BUFFERS], _fsOffsets[HM_MAX_BUFFERS];
	unsigned _vsHighest, _fsHighest;            /* one past the highest index bound, per stage */
	HakiosMetalTexture *_fsTextures[HM_MAX_TEXTURES];         /* the fragment stage's [[texture(n)]], retained */
	HakiosMetalSamplerState *_fsSamplers[HM_MAX_SAMPLERS];    /* ... and [[sampler(n)]] */
	unsigned _fsHighestTexture, _fsHighestSampler;
	HakiosMetalTexture *_vsTextures[HM_MAX_TEXTURES];         /* the vertex stage's, the same way */
	HakiosMetalSamplerState *_vsSamplers[HM_MAX_SAMPLERS];
	unsigned _vsHighestTexture, _vsHighestSampler;
	NSMutableArray *_scratch;                   /* the buffers -setVertexBytes:/-setFragmentBytes: made */
	MTLWinding _frontFacingWinding;             /* -setFrontFacingWinding:'s, also in _pass.winding for the draws */
	char _refused[160];                         /* a binding or state this encoder could not take: the next draw is failed by it */
	NSMutableIndexSet *_visibilityCounted;      /* the result words (offset / 8) a draw of this encoder has counted into */
	/* (ws-hm-plugcpu) HM_PLUG_FAST: each bound slot's hakios handle, taken by the setters; the switch and the hooks read
	 * at the encoder's making (bits: 1 HM_DD, 2 metal_trace/metal_skip, 4 metal_dump=cfg, 8 metal_fps=timeline);
	 * the bound pipeline's program a luma-boost one */
	hakios_metal_buffer *_hmVsH[HM_MAX_BUFFERS], *_hmFsH[HM_MAX_BUFFERS];
	hakios_metal_texture *_hmVsTexH[HM_MAX_TEXTURES], *_hmFsTexH[HM_MAX_TEXTURES];
	hakios_metal_sampler *_hmVsSampH[HM_MAX_SAMPLERS], *_hmFsSampH[HM_MAX_SAMPLERS];
	int _hmFast, _hmHooks;
	BOOL _hmPipeLuma, _vsTexSent;   /* (GPU-36) _vsTexSent tracks non-empty VS tex/sampler state */
}
- (instancetype)initWithHakiosCommandBuffer:(HakiosMetalCommandBuffer *)commandBuffer pass:(const struct hakios_metal_render_pass *)pass
			       colorTexture:(HakiosMetalTexture *)texture;
- (instancetype)initWithHakiosCommandBuffer:(HakiosMetalCommandBuffer *)commandBuffer pass:(const struct hakios_metal_render_pass *)pass
			       colorTexture:(HakiosMetalTexture *)texture sub:(hakios_metal_cb *)sub;
- (void)hakiosTakeResolves:(MTLRenderPassDescriptor *)descriptor;
@end


/* Cross-module Metal methods implemented on HakiosMetal* classes */
@interface HakiosMetalTexture (HMPluginCrossTU)
- (NSUInteger)width;
- (NSUInteger)height;
- (NSUInteger)depth;
- (NSUInteger)mipmapLevelCount;
- (NSUInteger)arrayLength;
- (NSUInteger)sampleCount;
- (MTLPixelFormat)pixelFormat;
- (MTLTextureType)textureType;
- (MTLTextureUsage)usage;
- (MTLStorageMode)storageMode;
- (IOSurfaceRef)iosurface;
- (NSUInteger)iosurfacePlane;
- (id)parentTexture;
- (NSUInteger)parentRelativeLevel;
- (NSUInteger)parentRelativeSlice;
- (id)buffer;
- (NSUInteger)bufferOffset;
- (NSUInteger)bufferBytesPerRow;
@end

@interface HakiosMetalBuffer (HMPluginCrossTU)
- (void *)contents;
- (NSUInteger)length;
- (id)device;
@end

@interface HakiosMetalCommandQueue (HMPluginCrossTU)
- (id)device;
@end

@interface HakiosMetalCommandBuffer (HMPluginCrossTU)
- (id)device;
- (id)commandQueue;
- (void)addCompletedHandler:(MTLCommandBufferHandler)block;
- (void)addScheduledHandler:(MTLCommandBufferHandler)block;
@end

@interface HakiosMetalDevice (HMPluginCrossTU)
- (id)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options;
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor;
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor iosurface:(IOSurfaceRef)iosurface plane:(NSUInteger)plane;
@end

/* Shared internal globals */
extern __thread char hm_ca_pick_of[2][192];
extern __thread double hm_tr_split_q, hm_tr_split_r;
extern __thread int hm_ca_force_nearest;
extern double hm_tr_last_done;
extern double hm_tr_last_enc;
extern double hm_tr_last_gpu;
extern int hm_presents_seen;
extern int hm_print_fd;
extern int64_t hmd_caller_done_ns;
extern uint64_t hmGpu16LastCommitStep;
extern volatile long hm_held_commits;
extern volatile long hm_sched_waits;
extern volatile long hm_shadow_copies;
extern volatile long hm_shadow_forced;
extern volatile long hm_shadow_fresh_put_off;
extern volatile long hm_shadow_wait_cut;
extern volatile long hm_shadow_wait_us;
extern volatile long hm_shadow_waits;
extern volatile long hm_shadow_wb_deferred;
extern volatile long hm_surf_live;
extern volatile long hm_surf_live_max;
extern volatile long hm_wb_blit;
extern volatile long hm_wb_blit_deferred;
extern volatile long hm_wb_blit_reads;
extern volatile long hm_wb_blit_skipped;
extern volatile long hm_wb_put;
extern volatile long hm_wb_sync_runs;
extern volatile mach_port_t hm_sample_thread;

/* Shared internal functions */
BOOL
hm_b3a8_surface(IOSurfaceRef s);
BOOL
hm_caller_is_quartzcore(const void *ra);
BOOL
hm_fps_on(void);
BOOL
hm_frame_target(id texture);
BOOL
hm_ms_substituted(id encoder, NSUInteger index);
BOOL
hm_owes_clear(const struct hakios_metal_render_pass *pass);
BOOL
hm_sampling(void);
BOOL
hm_strict(void);
BOOL
hm_timeline_on(void);
BOOL
hm_tracing(void);
BOOL
hm_ubwc_memless(MTLTextureDescriptor *descriptor, MTLTextureUsage usage);
BOOL
hm_ubwc_rt(MTLTextureDescriptor *descriptor, MTLTextureUsage usage);
BOOL hm_probe_writable(void *bytes, NSUInteger length);
Ivar
hm_ivar(const char *className, const char *ivarName);
MTLPixelFormat
hm_xr10_format(MTLPixelFormat f);
MTLTextureDescriptor *
hm_xr10_descriptor(MTLTextureDescriptor *d);
NSData *
hm_bitcode_for(id function, NSString *pipeline, BOOL vertex);
NSMethodSignature *
hm_protocol_signature(Class cls, SEL sel);
const char *
hm_ca_info_of(const void *program);
const char *
hm_compile_source(const double a[9], const double b[9]);
const char *
hm_defer_name(void);
const void *
hm_m2v_variant(const char *name, const char *label, const char *pipeline, int vertex, size_t *length);
double
hm_now(void);
double
hm_shadow_wait_secs(void);
hakios_metal_texture *
hm_new_iosurface_tex(hakios_metal_device *gpu, IOSurfaceRef surface, NSUInteger plane, MTLTextureDescriptor *d, MTLTextureUsage usage);
id
hm_spec_queued(void);
int
hm_blit_wb(void);
int
hm_ca_b3a8_on(void);
int
hm_ca_pick_mode(void);
int
hm_defer_mode(void);
int
hm_gmem_mode(unsigned *tiles);
int
hm_memless_lazy_on(void);
int
hm_memless_log_on(void);
int
hm_msaa_fallback(void);
int
hm_nonuniform_tg_on(void);
int
hm_perf_gpu_times(hakios_metal_cb *cb, double committedAt, double *start, double *end);
int
hm_plane_seed_on(void);
int
hm_plug_fast(void);
int
hm_prof_level(void);
int
hm_rot_direct_on(void);
int
hm_rotfix_on(void);
int
hm_shadow_fresh(void);
int
hm_shadow_wait(void);
int
hm_spec_async(void);
int
hm_spec_mask_on(void);
int
hm_spec_qos_on(void);
int
hm_spec_steal_on(void);
int
hm_trace_on(void);
int
hm_v7_blame_after(void);
int
hm_v7_wait(hakios_metal_program *program);
int
hm_wb_sync(void);
int
hm_xr10_on(void);
BOOL
hm_xr10_allow_cametallayer(void);
int
hmt_env_int(const char *name, int fallback);
int
hmt_level(void);
int64_t
hm_pf_commit(double at);
int64_t
hm_pf_cont_ns(void);
struct hmt_cb *
hmt_new(hakios_metal_cb *cb, double beganSecs, double madeSecs);
uint32_t
hm_surface_gen(uint32_t id, uint32_t bump);
uint64_t
hm_next_resource_id(void);
unsigned long long hm_tr_frame(void);
void
hm_adopt(Class cls, Protocol *protocol, const char *name);
void
hm_ca_log_pipeline(id descriptor, id vs, id fs, const hakios_metal_constant *vc, unsigned vn, const hakios_metal_constant *fc,
		   unsigned fn, const void *program, const char *why, BOOL retried);
void
hm_compile_note(const char *what, double wallMs, const double a[9], const double b[9]);
void
hm_compile_snap(double out[9]);
void
hm_completed(hakios_metal_cb *cb, void *context);
void
hm_dump_config(const char *program, hakios_metal_buffer *const *buffers, const uint64_t *offsets, unsigned count);
void
hm_dump_function(const char *label, id function, const char *key, const hakios_metal_constant *constants, unsigned count);
void
hm_dump_refused(const char *label, id function);
void
hm_fail_note(hakios_metal_cb *cb);
void
hm_forward(id self, NSInvocation *invocation);
void
hm_fps_core(double seconds);
void
hm_fps_drew(double seconds, unsigned cpu);
void
hm_fps_shadow(BOOL in, double seconds);
void
hm_note_constants(const void *program, NSString *constants);
void
hm_notice(const char *text);
void
hm_perf_begin(hakios_metal_cb *cb, unsigned kind);
void
hm_perf_end(hakios_metal_cb *cb, id encoder);
void
hm_pf_done(hakios_metal_cb *cb, int64_t commitNs);
void
hm_pf_made(double began, double made);
void
hm_pf_wait(double secs);
void
hm_pool_note(double now, int force);
void
hm_prewarm_start(id library, NSString *path);
void
hm_print(const char *fmt, ...);
void
hm_print_callers(const char *what);
void
hm_prof_note(hakios_metal_cb *cb, double gpu, BOOL present);
void
hm_refusal(id self, SEL sel, const char *how);
void
hm_spend_clears(struct hakios_metal_render_pass *pass);
void
hm_tight_level(NSUInteger width, NSUInteger height, NSUInteger levels, unsigned bw, unsigned bh, unsigned bytes, NSUInteger level,
	       NSUInteger *offset, NSUInteger *rowBytes, NSUInteger *rows);
void
hm_tr_buffer(double encode, double commit, double gpu, double total);
void
hm_tr_committed(double encode);
void
hm_tr_event(const char *fmt, ...);
void
hm_tr_made(void);
void
hm_tr_pipeline(NSString *label, double ms, double waitMs, double compileMs, unsigned compiled, unsigned cached);
void
hm_v7_left_out(hakios_metal_program *program, const char *why);
void
hm_ycbcr_kind(IOSurfaceRef surface, int *matrix, int *full);
void
hmt_commit_call(void *rp, hakios_metal_cb *cb, void (*done)(hakios_metal_cb *, void *), void *ctx);
void
hmt_committed(void *rp, BOOL frame);
void
hmt_done(void *rp, hakios_metal_cb *cb);
void
hmt_free(void *p);
void
hmt_prewarm_note(const unsigned n[5]);
void
hmt_start(void);
void *
hm_sampler(void *unused);
void hm_fps_note_sampled(unsigned kind, unsigned origin, unsigned w, unsigned h, double bytes);
void hm_fps_set_last_tpidr(uint64_t tpidr);

static inline BOOL
hm_layered(unsigned type)
{
	return type == MTLTextureType2DArray || type == MTLTextureTypeCube || type == MTLTextureType1DArray || type == MTLTextureTypeCubeArray;
}

/* Inline HM_TRACE / HM_PROF scope helpers (hot path) */
struct hmt_scope { struct hmt_cb *r; int g; int64_t t0; double w0, c0; int64_t *acc; };

static inline struct hmt_scope
hmt_enter(struct hmt_cb *r, int g, int64_t *acc)
{
	struct hmt_scope s = { NULL, -1, 0, 0, 0, NULL };

	if (r == NULL && acc == NULL) return s;
	s.g = g;
	if (hmt_depth++ == 0) {
		s.t0 = hmt_now();
		if (g != HMT_WAIT) s.acc = acc;   /* (ws-hm-defer) the caller's time, waits apart */
		if (r == NULL) return s;
		s.r = r;
		if (r->firstEnc == 0 && g != HMT_WAIT) r->firstEnc = s.t0;
		if (hmt_tl_blocked != 0 && r->commitAt == 0 && g != HMT_WAIT) {   /* waits on this thread since the last record */
			r->blockedMs += hmt_tl_blocked;
			hmt_tl_blocked = 0;
		}
		if (g == HMT_DRAW || g == HMT_PSO || g == HMT_COMPUTE) {
			unsigned h, m;

			hakios_metal_compile_stats(&s.w0, &s.c0, &h, &m);
		}
	}
	return s;
}

static inline void
hmt_leave(struct hmt_scope *s)
{
	if (s->g < 0) return;
	hmt_depth--;
	if (s->r == NULL && s->acc == NULL) return;
	const int64_t d = hmt_now() - s->t0;

	if (s->acc != NULL) __atomic_add_fetch(s->acc, d, __ATOMIC_RELAXED);   /* (ws-hm-defer) */
	if (s->r == NULL) return;
	struct hmt_cb *r = s->r;

	if (s->g == HMT_WAIT) {
		hmt_tl_blocked += d / 1e6;
		return;
	}
	r->ns[s->g] += d;
	r->n[s->g]++;
	if (s->g == HMT_DRAW || s->g == HMT_PSO || s->g == HMT_COMPUTE) {
		double w = 0, c = 0;
		unsigned h, m;

		hakios_metal_compile_stats(&w, &c, &h, &m);
		r->compileWaitMs += w - s->w0;
		r->compileMs += c - s->c0;
		r->blockedMs += w - s->w0;
	}
	if (s->g == HMT_DRAW && hmt_level() >= 2) hakios_metal_cb_trace_draw_cpu(r->cb, d / 1e3);
}

/* an entry point's scope: CBO the HakiosMetalCommandBuffer (an encoder's _commandBuffer, or self) */
static inline int hmt_any_active(void) {
	static int a = -1;
	if (__builtin_expect(a < 0, 0)) a = (hmt_level() > 0 || hm_prof_level() >= 2) ? 1 : 0;
	return a;
}
static inline void hmt_leave_fast(struct hmt_scope *s) {
	if (__builtin_expect(s->r != NULL || s->acc != NULL, 0)) hmt_leave(s);
}
#define HMT(g, cbo) struct hmt_scope hmt_s_ __attribute__((cleanup(hmt_leave_fast), unused)) = \
	__builtin_expect(hmt_any_active() == 0, 1) ? (struct hmt_scope){ 0 } : \
	hmt_enter((cbo) != nil ? (struct hmt_cb *)((HakiosMetalCommandBuffer *)(cbo))->_hmt : NULL, (g), \
		  (cbo) != nil && hm_prof_level() >= 2 ? &((HakiosMetalCommandBuffer *)(cbo))->_hmCallerNs : NULL)


#endif /* HM_PLUGIN_INTERNAL_H */
