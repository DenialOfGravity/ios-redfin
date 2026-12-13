/*
 * hmbench: one Metal-API workload on either of the phone's two Metal implementations, in a process of its own.
 *
 *   hmbench --device m2v|hm [--frames N] [--warm N] [--only W1,W2,..] [--dump DIR] [--log FILE] [--lib FILE]
 *
 * The device is made the way Metal.framework makes it (MTLRegisterDevices): the IOAcceleratorES service's port goes
 * to -initWithAcceleratorPort: of the plug-in's device class, loaded from its bundle with NSBundle. Nothing of the
 * system is changed: backboardd keeps its own device; this is one more v2 client of the kernel's GPU service.
 *   m2v  /System/Library/Extensions/SweetMetal2.bundle, SweetMTL2Device (metal2vulkan + Turnip; read-only use, the
 *        process has to be listed in /var/local/mtl2-clients)
 *   hm   /var/local/hmetal/lib/HakiosMetal.bundle (HMB_BUNDLE=PATH: another), HakiosMetalDevice (hakios-metal on NativeAdreno; bench/build.sh)
 * Both plug-ins register Objective-C classes of their own, so one process loads one of them.
 *
 * Workloads, all into an offscreen BGRA8 1080x2340 IOSurface-backed render target (a CoreAnimation framebuffer's shape):
 *   W1 an empty command buffer, commit + wait
 *   W2 one render pass that clears the target and draws nothing
 *   W3 a cleared pass with 40 textured, alpha-blended quads (one draw each; 256x256 RGBA8 texture, linear sampler)
 *   W4 a cleared pass with 200 small vertex-coloured quads (one draw each): the CPU cost of a draw
 *   (GPU-01) full-screen layers, the home screen's shape (CoreAnimation draws 4+ of them a frame there):
 *   W5 a cleared pass with 4 full-screen vertex-coloured quads, opaque (no blending)
 *   W6 the same 4 quads alpha-blended (alpha 0.5, source-over): each reads and writes every pixel
 *   W7 4 full-screen textured quads, alpha-blended (the 256x256 texture stretched over the target)
 *   (GPU-04) W8 W5's 4 quads, opaque, their colour a constant (tri_cflat_fs: no varying interpolated per pixel)
 *   (GPU-04) W9 W8 alpha-blended; W10 W7 opaque (blending off): which of shader and blend state decides a layer's cost
 *   (GPU-04) W11 W7 sampled with a bias from a constant (tri_texb_fs: samb in the shader, as CoreAnimation's image
 *   layers; bias 0, so W7's pixels); W12 the same opaque (W10's twin)
 * (GPU-05) what the textured workloads (W3 W7 W10 W11 W12) sample and where every workload draws:
 *   --size WxH   the target's size (default 1080x2340; CoreAnimation's display pass is 1125x2436)
 *   --src KIND[:WxH]   the source texture (WxH default: the target's size, so sampled 1:1):
 *       t256   the 256x256 RGBA8 pattern stretched (default; shared + ShaderRead alone, so the plug-in makes it UBWC)
 *       ubwc   BGRA8, shared, ShaderRead alone: compressed by the plug-in (hm_compress; CA's g3 / u1 layers)
 *       lin    BGRA8 over an IOSurface of its own: linear rows (CA's g1 layers, e.g. 1326x1160)
 *       buf    BGRA8 over an MTLBuffer's rows (64-byte pitch): linear (CA's g2)
 *       astc   ASTC_4x4_LDR, shared, -replaceRegion: in whole blocks (CA's wallpaper: 1125x2436 ASTC); valid single-partition
 *              CEM-12 blocks, 2-bit 4x4 weights, endpoints from the pattern
 *     the BGRA8 pattern: smooth gradients with +-12 noise (a photo compresses about as badly), alpha 96..255
 *   --rt surf|priv   the target: an IOSurface (default, linear, checksummed) or a private BGRA8 render target
 *       (compressed under HM_UBWC_RT=1 in the environment, as CA's private targets would be; linear under 0; no checksum)
 * Per workload, after the warm-up: CPU encode us/frame (command buffer through -endEncoding) and us/draw, the commit
 * call's cost, commit->completed ms (completion handler), the GPU's own span (GPUStartTime/GPUEndTime where the
 * device gives both), frames/s with one frame in flight (commit, wait) and with three (a semaphore of 3), and the
 * final frame's FNV-1a checksum (rows of the surface, padding excluded) with 8 sample pixels, so that the two
 * devices can be shown to draw the same picture. --dump DIR writes the final frame (raw BGRA rows, 1080*4 bytes each).
 *
 * The shaders are hakios-metal's own hand-written AIR (tools/kernels/tri_attr_vs, tri_tex_fs, tri_color_fs; MIT),
 * put into a metallib by bench/mkmetallib.py: no Apple metallib anywhere. Ours, MIT.
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurfaceRef.h>
#include <IOKit/IOKitLib.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <mach/mach_time.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int W = 1080, H = 2340;   /* (GPU-05) --size */
#define TEX 256

/* what Metal.framework sends a plug-in's device class (MTLRegisterDevices) */
@interface NSObject (HMBenchPlugin)
- (id)initWithAcceleratorPort:(io_service_t)port;
@end

static FILE *gLog;
static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	fflush(stdout);
	if (gLog) {
		va_start(ap, fmt);
		vfprintf(gLog, fmt, ap);
		va_end(ap);
		fflush(gLog);
	}
}

static double gTick;
static double now_us(void) { return (double)mach_absolute_time() * gTick; }

struct vtx { float x, y; float a[4]; };   /* tri_attr_vs: position Float2 @0, attribute 1 Float4 @8; stride 24 */

static int cmp_d(const void *a, const void *b)
{
	double x = *(const double *)a, y = *(const double *)b;
	return x < y ? -1 : x > y;
}

/* (ws-hm-perf) the processor this thread is on: TPIDR_EL0's low bits on our kernel (set_thread_registers, cswitch.s;
 * the hakios plug-in's metal_fps reads the same). CPU6/7 are redfin's big cores (A77), 0-5 the little ones (A55). */
static unsigned cpu_now(void)
{
	uint64_t t = 0;
#if defined(__arm64__) || defined(__aarch64__)
	__asm__ volatile("mrs %0, TPIDR_EL0" : "=r"(t));
#endif
	return (unsigned)(t & 0xfff);
}

struct stat5 { double mean, p50, p90, min, max; };
static struct stat5 stats(double *v, int n)
{
	struct stat5 s = { 0 };
	if (n <= 0)
		return s;
	double sum = 0;
	for (int i = 0; i < n; i++)
		sum += v[i];
	qsort(v, n, sizeof(double), cmp_d);
	s.mean = sum / n;
	s.p50 = v[n / 2];
	s.p90 = v[(n * 9) / 10 < n ? (n * 9) / 10 : n - 1];
	s.min = v[0];
	s.max = v[n - 1];
	return s;
}

static void quad(struct vtx *v, float x0, float y0, float x1, float y1, const float c0[4], const float c1[4], int uv)
{
	/* two triangles; attribute 1 is the texture coordinate (uv=1: (u, v, 0, 1)) or the colour, per corner */
	float px[6] = { x0, x1, x0, x0, x1, x1 }, py[6] = { y0, y0, y1, y1, y0, y1 };
	float u[6] = { 0, 1, 0, 0, 1, 1 }, w[6] = { 1, 1, 0, 0, 1, 0 };
	for (int i = 0; i < 6; i++) {
		v[i].x = px[i];
		v[i].y = py[i];
		if (uv) {
			v[i].a[0] = u[i];
			v[i].a[1] = w[i];
			v[i].a[2] = 0;
			v[i].a[3] = 1;
		} else {
			float t = u[i] * 0.5f + (1 - w[i]) * 0.5f;
			for (int k = 0; k < 4; k++)
				v[i].a[k] = c0[k] + (c1[k] - c0[k]) * t;
		}
	}
}

static void dcivac(const void *p, size_t n)
{
#if defined(__arm64__) || defined(__aarch64__)
	uintptr_t a = (uintptr_t)p & ~(uintptr_t)63, e = (uintptr_t)p + n;
	for (; a < e; a += 64)
		__asm__ volatile("dc civac, %0" ::"r"(a) : "memory");
	__asm__ volatile("dsb sy" ::: "memory");
#else
	(void)p;
	(void)n;
#endif
}

/* (GPU-05) the full-size source pattern: smooth gradients plus +-12 of noise per channel, alpha 96..255 (BGRA order) */
static uint32_t hash32(uint32_t x)
{
	x ^= x >> 16;
	x *= 0x7feb352dU;
	x ^= x >> 15;
	x *= 0x846ca68bU;
	x ^= x >> 16;
	return x;
}
static uint8_t clamp8(int v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }
static void pattern_bgra(uint8_t *dst, size_t pitch, int w, int h)
{
	for (int y = 0; y < h; y++) {
		uint8_t *r = dst + (size_t)y * pitch;
		for (int x = 0; x < w; x++) {
			uint32_t n = hash32((uint32_t)(y * 4099 + x));
			int nb = (int)(n & 31) - 16, ng = (int)((n >> 5) & 31) - 16, nr = (int)((n >> 10) & 31) - 16;
			r[x * 4 + 0] = clamp8(40 + (190 * x) / (w > 1 ? w - 1 : 1) + (nb * 3) / 4);
			r[x * 4 + 1] = clamp8(30 + (200 * y) / (h > 1 ? h - 1 : 1) + (ng * 3) / 4);
			r[x * 4 + 2] = clamp8(128 + (((x >> 6) ^ (y >> 6)) & 1 ? 60 : -60) + (nr * 3) / 4);
			r[x * 4 + 3] = (uint8_t)(96 + ((x + y) * 159) / (w + h > 2 ? w + h - 2 : 1));
		}
	}
}
static void setbits(uint8_t *b, int at, int n, uint32_t v)
{
	for (int i = 0; i < n; i++) {
		int k = at + i;
		if ((v >> i) & 1)
			b[k >> 3] |= (uint8_t)(1u << (k & 7));
		else
			b[k >> 3] &= (uint8_t)~(1u << (k & 7));
	}
}
/* one ASTC 4x4 block: block mode 0x042 (4x4 weight grid, 2-bit weights, one plane), one partition, CEM 12 (LDR RGBA
 * direct; 8 endpoint values in 64 of the 79 free bits: range 0..255), endpoints (r0 r1 g0 g1 b0 b1 a0 a1) from the pattern
 * at the block's corners, the 32 weight bits from the top of the block down */
static void astc_block(uint8_t *b, const uint8_t lo[4], const uint8_t hi[4], uint32_t weights)
{
	memset(b, 0, 16);
	setbits(b, 0, 11, 0x042);
	setbits(b, 11, 2, 0);
	setbits(b, 13, 4, 12);
	const uint8_t v[8] = { lo[2], hi[2], lo[1], hi[1], lo[0], hi[0], lo[3], hi[3] };   /* BGRA in -> R G B A pairs */
	for (int i = 0; i < 8; i++)
		setbits(b, 17 + 8 * i, 8, v[i]);
	for (int k = 0; k < 32; k++)
		setbits(b, 127 - k, 1, (weights >> k) & 1);
}

/* (GPU-04) whether the comma-separated LIST names NAME exactly */
static int listHas(const char *list, const char *name)
{
	size_t n = strlen(name);
	for (const char *p = list; p && *p; ) {
		const char *c = strchr(p, ',');
		size_t l = c ? (size_t)(c - p) : strlen(p);
		if (l == n && !strncmp(p, name, n))
			return 1;
		p = c ? c + 1 : NULL;
	}
	return 0;
}

int main(int argc, char **argv)
{
	@autoreleasepool {
		const char *which = NULL, *only = NULL, *dump = NULL, *logpath = NULL;
		const char *libpath = "/var/local/hmetal/hmbench.metallib", *reg = NULL;
		const char *srcSpec = "t256", *rtSpec = "surf";   /* (GPU-05) */
		int frames = 300, warm = 30;
		for (int i = 1; i < argc; i++) {
			if (!strcmp(argv[i], "--device") && i + 1 < argc) which = argv[++i];
			else if (!strcmp(argv[i], "--frames") && i + 1 < argc) frames = atoi(argv[++i]);
			else if (!strcmp(argv[i], "--warm") && i + 1 < argc) warm = atoi(argv[++i]);
			else if (!strcmp(argv[i], "--only") && i + 1 < argc) only = argv[++i];
			else if (!strcmp(argv[i], "--dump") && i + 1 < argc) dump = argv[++i];
			else if (!strcmp(argv[i], "--log") && i + 1 < argc) logpath = argv[++i];
			else if (!strcmp(argv[i], "--lib") && i + 1 < argc) libpath = argv[++i];
			else if (!strcmp(argv[i], "--register") && i + 1 < argc) reg = argv[++i];
			else if (!strcmp(argv[i], "--size") && i + 1 < argc) {   /* (GPU-05) */
				if (sscanf(argv[++i], "%dx%d", &W, &H) != 2 || W < 64 || H < 64 || W > 4096 || H > 4096) { fprintf(stderr, "--size WxH\n"); return 2; }
			}
			else if (!strcmp(argv[i], "--src") && i + 1 < argc) srcSpec = argv[++i];   /* (GPU-05) */
			else if (!strcmp(argv[i], "--rt") && i + 1 < argc) rtSpec = argv[++i];   /* (GPU-05) */
			else { fprintf(stderr, "usage: hmbench --device m2v|hm [--frames N] [--warm N] [--only W1,..] [--dump DIR] [--log FILE] [--lib F] [--size WxH] [--src t256|ubwc|lin|buf|astc[:WxH]] [--rt surf|priv]\n"); return 2; }
		}
		if (!which || (strcmp(which, "m2v") && strcmp(which, "hm"))) {
			fprintf(stderr, "hmbench: --device m2v|hm\n");
			return 2;
		}
		if (frames < 1) frames = 1;
		char lp[256];
		if (!logpath) {
			snprintf(lp, sizeof(lp), "/var/local/hmetal/bench-%s.log", which);
			logpath = lp;
		}
		gLog = fopen(logpath, "w");
		mach_timebase_info_data_t tb;
		mach_timebase_info(&tb);
		gTick = (double)tb.numer / tb.denom / 1000.0;

		const char *bundlePath, *className;
		if (!strcmp(which, "m2v")) {
			bundlePath = getenv("HMB_M2V_BUNDLE") ? getenv("HMB_M2V_BUNDLE") : "/System/Library/Extensions/SweetMetal2.bundle";   /* (GPU-01) the system one is the dispatcher shim since ws-hm-fallback: /var/local/hmetal/lib/SweetMetal2.bundle is metal2vulkan itself */
			className = "SweetMTL2Device";
		} else {
			bundlePath = getenv("HMB_BUNDLE") ? getenv("HMB_BUNDLE") : "/var/local/hmetal/lib/HakiosMetal.bundle";   /* (GPU-01) where state/redfin.toml installs it */
			className = "HakiosMetalDevice";
			setenv("HAKIOS_METAL_ALL", "1", 1);     /* bench/plugin.py: the device for this process too, not backboardd alone */
			if (!getenv("HAKIOS_METAL_CACHE")) {
				mkdir("/var/local/hmetal/cache", 0777);
				setenv("HAKIOS_METAL_CACHE", "/var/local/hmetal/cache", 1);
			}
		}
		say("hmbench: device %s (%s, class %s), %d frames after %d warm-up, target BGRA8 %dx%d IOSurface\n", which,
		    bundlePath, className, frames, warm, W, H);

		io_service_t svc = IOServiceGetMatchingService(MACH_PORT_NULL, IOServiceMatching("IOAcceleratorES"));
		if (!svc) { say("hmbench: no IOAcceleratorES service\n"); return 1; }
		CFTypeRef pn = IORegistryEntryCreateCFProperty(svc, CFSTR("MetalPluginName"), kCFAllocatorDefault, 0);
		CFTypeRef pc = IORegistryEntryCreateCFProperty(svc, CFSTR("MetalPluginClassName"), kCFAllocatorDefault, 0);
		say("hmbench: IOAcceleratorES 0x%x advertises %s / %s (the system's device; not used here)\n", svc,
		    pn ? [(__bridge NSString *)pn UTF8String] : "-", pc ? [(__bridge NSString *)pc UTF8String] : "-");

		double t0 = now_us();
		NSBundle *bundle = [NSBundle bundleWithPath:@(bundlePath)];
		NSError *err = nil;
		if (!bundle || ![bundle loadAndReturnError:&err]) {
			say("hmbench: bundle %s does not load: %s\n", bundlePath, err ? err.description.UTF8String : "no bundle");
			return 1;
		}
		Class cls = NSClassFromString(@(className));
		if (!cls) { say("hmbench: no class %s in the bundle\n", className); return 1; }
		/* an init-family call, so that ARC hands the receiver over as the plug-ins expect (SweetMTL2Device returns
		 * another object and lets go of self: a plain objc_msgSend here released it a second time) */
		id<MTLDevice> dev = [[cls alloc] initWithAcceleratorPort:svc];
		double tDev = now_us() - t0;
		if (!dev) { say("hmbench: -initWithAcceleratorPort: gave nil (see the plug-in's log)\n"); return 1; }
		say("hmbench: device \"%s\" (%s) in %.1f ms\n", dev.name.UTF8String, object_getClassName(dev), tDev / 1000);
		/* What Metal.framework does next with a plug-in's device (MTLRegisterDevices -> MTLAddDevice): it checks the class
		 * and fills the base class's limits (supportsFamily: and friends read them; unfilled, a NULL read). Only for a
		 * device that is an _MTLDevice of the system's: SweetMetal2 hands out the frontend's own object and needs none.
		 * --register SEL,SEL.. | none (default: hm initLimits,initGPUFamilySupport,initFeatureQueries; m2v none) */
		{
			Class base = NSClassFromString(@"_MTLDevice");
			if (base && [(id)dev isKindOfClass:base]) {
				unsigned n = 0;
				Method *m = class_copyMethodList(base, &n);
				say("hmbench: _MTLDevice's init/limit/family/feature methods:");
				for (unsigned i = 0; i < n; i++) {
					const char *nm = sel_getName(method_getName(m[i]));
					if (strcasestr(nm, "limit") || strcasestr(nm, "famil") || strcasestr(nm, "feature") || !strncmp(nm, "init", 4) ||
					    !strncmp(nm, "_init", 5) || strcasestr(nm, "setup"))
						say(" %s", nm);
				}
				say("\n");
				free(m);
				/* MTLAddDevice itself asserts on Metal's device array, which only MTLCopyAllDevices makes (and that would
				 * open the system's SweetMetal2 device in this process too): its setup messages are sent instead */
				if (!reg)
					reg = strcmp(which, "hm") ? "none" : "initLimits,initGPUFamilySupport,initFeatureQueries";
				char list[256];
				snprintf(list, sizeof(list), "%s", reg);
				for (char *save = NULL, *nm = strtok_r(list, ",", &save); nm; nm = strtok_r(NULL, ",", &save)) {
					if (!strcmp(nm, "none"))
						break;
					SEL sel = sel_registerName(nm);
					if ([(id)dev respondsToSelector:sel]) {
						((void (*)(id, SEL))objc_msgSend)((id)dev, sel);
						say("hmbench: -[_MTLDevice %s] sent (MTLAddDevice's setup)\n", nm);
					} else
						say("hmbench: the device does not answer -%s\n", nm);
				}
			}
		}

		id<MTLCommandQueue> q = [dev newCommandQueue];
		if (!q) { say("hmbench: no command queue\n"); return 1; }

		/* the render target: an IOSurface as CoreAnimation's framebuffer is one, rows 64-byte aligned */
		NSDictionary *sp = @{ (__bridge NSString *)kIOSurfaceWidth: @(W), (__bridge NSString *)kIOSurfaceHeight: @(H),
				      (__bridge NSString *)kIOSurfaceBytesPerElement: @4,
				      (__bridge NSString *)kIOSurfaceBytesPerRow: @((W * 4 + 255) & ~255),
				      (__bridge NSString *)kIOSurfacePixelFormat: @((uint32_t)'BGRA') };
		IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)sp);
		if (!surf) { say("hmbench: IOSurfaceCreate failed\n"); return 1; }
		size_t rowBytes = IOSurfaceGetBytesPerRow(surf);
		MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
											   width:W height:H mipmapped:NO];
		td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
		td.storageMode = MTLStorageModeShared;
		id<MTLTexture> rt = [dev newTextureWithDescriptor:td iosurface:surf plane:0];
		if (!rt) { say("hmbench: no texture for the IOSurface\n"); return 1; }
		say("hmbench: target IOSurface %u, %zu bytes/row\n", IOSurfaceGetID(surf), rowBytes);

		/* the library and the pipelines */
		NSData *libData = [NSData dataWithContentsOfFile:@(libpath)];
		if (!libData) { say("hmbench: no %s\n", libpath); return 1; }
		dispatch_data_t dd = dispatch_data_create(libData.bytes, libData.length, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
		t0 = now_us();
		id<MTLLibrary> lib = [dev newLibraryWithData:dd error:&err];
		if (!lib) { say("hmbench: newLibraryWithData: %s\n", err.description.UTF8String); return 1; }
		say("hmbench: library: %s (%.1f ms)\n", [[lib.functionNames componentsJoinedByString:@" "] UTF8String], (now_us() - t0) / 1000);
		id<MTLFunction> vs = [lib newFunctionWithName:@"tri_attr_vs"], fsTex = [lib newFunctionWithName:@"tri_tex_fs"],
			fsCol = [lib newFunctionWithName:@"tri_color_fs"], fsFlat = [lib newFunctionWithName:@"tri_cflat_fs"],   /* (GPU-04) W8 */
			fsTexB = [lib newFunctionWithName:@"tri_texb_fs"];   /* (GPU-04) W11, W12 */
		if (!vs || !fsTex || !fsCol) { say("hmbench: a function is missing\n"); return 1; }

		MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
		vd.attributes[0].format = MTLVertexFormatFloat2;
		vd.attributes[0].offset = 0;
		vd.attributes[0].bufferIndex = 0;
		vd.attributes[1].format = MTLVertexFormatFloat4;
		vd.attributes[1].offset = 8;
		vd.attributes[1].bufferIndex = 0;
		vd.layouts[0].stride = sizeof(struct vtx);
		vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;

		id<MTLRenderPipelineState> pTex = nil, pCol = nil, pColB = nil, pFlat = nil, pFlatB = nil, pTexO = nil, pTexB = nil, pTexBO = nil;
		{
			MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
			d.vertexFunction = vs;
			d.fragmentFunction = fsTex;
			d.vertexDescriptor = vd;
			d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
			d.colorAttachments[0].blendingEnabled = YES;
			d.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
			d.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
			d.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
			d.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
			d.label = @"hmbench.tex";
			t0 = now_us();
			pTex = [dev newRenderPipelineStateWithDescriptor:d error:&err];
			say("hmbench: pipeline tri_attr_vs+tri_tex_fs (blend): %s (%.1f ms)\n",
			    pTex ? "ok" : err.description.UTF8String, (now_us() - t0) / 1000);
			d.fragmentFunction = fsCol;
			d.colorAttachments[0].blendingEnabled = NO;
			d.label = @"hmbench.color";
			t0 = now_us();
			pCol = [dev newRenderPipelineStateWithDescriptor:d error:&err];
			say("hmbench: pipeline tri_attr_vs+tri_color_fs: %s (%.1f ms)\n",
			    pCol ? "ok" : err.description.UTF8String, (now_us() - t0) / 1000);
			d.colorAttachments[0].blendingEnabled = YES;   /* (GPU-01) W6 */
			d.label = @"hmbench.color.blend";
			pColB = [dev newRenderPipelineStateWithDescriptor:d error:&err];
			say("hmbench: pipeline tri_attr_vs+tri_color_fs (blend): %s\n", pColB ? "ok" : err.description.UTF8String);
			if (fsFlat) {   /* (GPU-04) W8 */
				d.fragmentFunction = fsFlat;
				d.colorAttachments[0].blendingEnabled = NO;
				d.label = @"hmbench.flat";
				pFlat = [dev newRenderPipelineStateWithDescriptor:d error:&err];
				say("hmbench: pipeline tri_attr_vs+tri_cflat_fs: %s\n", pFlat ? "ok" : err.description.UTF8String);
				d.colorAttachments[0].blendingEnabled = YES;   /* W9 */
				pFlatB = [dev newRenderPipelineStateWithDescriptor:d error:&err];
			}
			{   /* (GPU-04) W10: tri_tex_fs, blending off */
				d.fragmentFunction = fsTex;
				d.colorAttachments[0].blendingEnabled = NO;
				pTexO = [dev newRenderPipelineStateWithDescriptor:d error:&err];
			}
			if (fsTexB) {   /* (GPU-04) W11 blended, W12 opaque */
				d.fragmentFunction = fsTexB;
				pTexBO = [dev newRenderPipelineStateWithDescriptor:d error:&err];
				d.colorAttachments[0].blendingEnabled = YES;
				pTexB = [dev newRenderPipelineStateWithDescriptor:d error:&err];
				say("hmbench: pipeline tri_attr_vs+tri_texb_fs: %s\n", pTexB && pTexBO ? "ok" : err.description.UTF8String);
			}
		}

		/* the source texture: 256x256 RGBA8, a pattern with alpha from 96 to 255 (default); (GPU-05) --src: full size */
		id<MTLTexture> src = nil;
		char srcKind[16] = "t256";
		int sw = W, sh = H;
		{
			const char *c = strchr(srcSpec, ':');
			size_t kl = c ? (size_t)(c - srcSpec) : strlen(srcSpec);
			if (kl >= sizeof(srcKind)) kl = sizeof(srcKind) - 1;
			memcpy(srcKind, srcSpec, kl);
			srcKind[kl] = 0;
			if (c && (sscanf(c + 1, "%dx%d", &sw, &sh) != 2 || sw < 16 || sh < 16 || sw > 4096 || sh > 4096)) {
				say("hmbench: --src KIND:WxH\n");
				return 2;
			}
		}
		if (!strcmp(srcKind, "t256")) {
			MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
												   width:TEX height:TEX mipmapped:NO];
			sd.usage = MTLTextureUsageShaderRead;
			sd.storageMode = MTLStorageModeShared;
			src = [dev newTextureWithDescriptor:sd];
			{
				static uint8_t px[TEX * TEX * 4];
				for (int y = 0; y < TEX; y++)
					for (int x = 0; x < TEX; x++) {
						uint8_t *p = px + (y * TEX + x) * 4;
						p[0] = (uint8_t)x;
						p[1] = (uint8_t)y;
						p[2] = (uint8_t)(((x >> 5) ^ (y >> 5)) & 1 ? 230 : 40);
						p[3] = (uint8_t)(96 + ((x + y) * 159) / (2 * (TEX - 1)));
					}
				[src replaceRegion:MTLRegionMake2D(0, 0, TEX, TEX) mipmapLevel:0 withBytes:px bytesPerRow:TEX * 4];
			}
		} else {
			size_t pitch = ((size_t)sw * 4 + 63) & ~(size_t)63;
			uint8_t *px = calloc(pitch, (size_t)sh);
			pattern_bgra(px, pitch, sw, sh);
			MTLTextureDescriptor *fd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
											   width:sw height:sh mipmapped:NO];
			fd.usage = MTLTextureUsageShaderRead;
			fd.storageMode = MTLStorageModeShared;
			if (!strcmp(srcKind, "ubwc")) {   /* shared + ShaderRead alone, RGBA8/BGRA8, >= 65536 px: hm_compress */
				src = [dev newTextureWithDescriptor:fd];
				[src replaceRegion:MTLRegionMake2D(0, 0, sw, sh) mipmapLevel:0 withBytes:px bytesPerRow:pitch];
			} else if (!strcmp(srcKind, "lin")) {   /* an IOSurface of its own: linear rows */
				NSDictionary *ssp = @{ (__bridge NSString *)kIOSurfaceWidth: @(sw), (__bridge NSString *)kIOSurfaceHeight: @(sh),
						       (__bridge NSString *)kIOSurfaceBytesPerElement: @4,
						       (__bridge NSString *)kIOSurfaceBytesPerRow: @((sw * 4 + 255) & ~255),
						       (__bridge NSString *)kIOSurfacePixelFormat: @((uint32_t)'BGRA') };
				IOSurfaceRef ss = IOSurfaceCreate((__bridge CFDictionaryRef)ssp);
				if (ss) {
					IOSurfaceLock(ss, 0, NULL);
					uint8_t *b = IOSurfaceGetBaseAddress(ss);
					size_t rb = IOSurfaceGetBytesPerRow(ss);
					for (int y = 0; y < sh; y++)
						memcpy(b + (size_t)y * rb, px + (size_t)y * pitch, (size_t)sw * 4);
					dcivac(b, rb * sh);
					IOSurfaceUnlock(ss, 0, NULL);
					src = [dev newTextureWithDescriptor:fd iosurface:ss plane:0];
				}
			} else if (!strcmp(srcKind, "buf")) {   /* rows over an MTLBuffer */
				id<MTLBuffer> sb = [dev newBufferWithBytes:px length:pitch * sh options:MTLResourceStorageModeShared];
				src = [sb newTextureWithDescriptor:fd offset:0 bytesPerRow:pitch];
			} else if (!strcmp(srcKind, "astc")) {   /* ASTC_4x4_LDR, shared, filled by -replaceRegion: in whole blocks (as ImageIO
								     * stages an asset catalogue's image; hm refuses ASTC over a buffer) */
				int bw = (sw + 3) / 4, bh = (sh + 3) / 4;
				size_t apitch = (size_t)bw * 16;
				uint8_t *a = calloc(apitch, (size_t)bh);
				for (int by = 0; by < bh; by++)
					for (int bx = 0; bx < bw; bx++) {
						int x0 = bx * 4, y0 = by * 4, x1 = x0 + 3 < sw ? x0 + 3 : sw - 1, y1 = y0 + 3 < sh ? y0 + 3 : sh - 1;
						astc_block(a + (size_t)by * apitch + (size_t)bx * 16, px + (size_t)y0 * pitch + (size_t)x0 * 4,
							   px + (size_t)y1 * pitch + (size_t)x1 * 4, hash32((uint32_t)(by * 977 + bx)));
					}
				MTLTextureDescriptor *ad = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatASTC_4x4_LDR
												   width:sw height:sh mipmapped:NO];
				ad.usage = MTLTextureUsageShaderRead;
				ad.storageMode = MTLStorageModeShared;
				src = [dev newTextureWithDescriptor:ad];
				[src replaceRegion:MTLRegionMake2D(0, 0, sw, sh) mipmapLevel:0 withBytes:a bytesPerRow:apitch];
				free(a);
			} else {
				say("hmbench: --src t256|ubwc|lin|buf|astc[:WxH]\n");
				return 2;
			}
			free(px);
			if (!src) {
				say("hmbench: no %s %dx%d source texture (see the plug-in's log)\n", srcKind, sw, sh);
				return 1;
			}
		}
		say("hmbench: source %s %dx%d (%s)\n", srcKind, (int)src.width, (int)src.height, object_getClassName(src));
		MTLSamplerDescriptor *smd = [MTLSamplerDescriptor new];
		smd.minFilter = MTLSamplerMinMagFilterLinear;
		smd.magFilter = MTLSamplerMinMagFilterLinear;
		smd.sAddressMode = MTLSamplerAddressModeClampToEdge;
		smd.tAddressMode = MTLSamplerAddressModeClampToEdge;
		id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:smd];

		/* geometry: W3 40 quads (5 x 8, overlapping), W4 200 small quads (10 x 20) */
		enum { N3 = 40, N4 = 200, N5 = 4 };
		id<MTLBuffer> vb3 = [dev newBufferWithLength:sizeof(struct vtx) * 6 * N3 options:MTLResourceStorageModeShared];
		id<MTLBuffer> vb4 = [dev newBufferWithLength:sizeof(struct vtx) * 6 * N4 options:MTLResourceStorageModeShared];
		id<MTLBuffer> vb5 = [dev newBufferWithLength:sizeof(struct vtx) * 6 * N5 options:MTLResourceStorageModeShared];
		id<MTLBuffer> vb7 = [dev newBufferWithLength:sizeof(struct vtx) * 6 * N5 options:MTLResourceStorageModeShared];
		{   /* (GPU-01) W5-W7: 4 full-screen quads; colours with alpha 0.5 (W5's pipeline does not blend) */
			struct vtx *v = vb5.contents, *t = vb7.contents;
			static const float z[4] = { 0 };
			for (int i = 0; i < N5; i++) {
				float c0[4] = { 0.2f * i, 0.5f, 1 - 0.2f * i, 0.5f }, c1[4] = { 0.9f, 0.1f * i, 0.3f, 0.5f };
				quad(v + 6 * i, -1, -1, 1, 1, c0, c1, 0);
				quad(t + 6 * i, -1, -1, 1, 1, z, z, 1);
			}
		}
		{
			struct vtx *v = vb3.contents;
			static const float z[4] = { 0 };
			for (int i = 0; i < N3; i++) {
				int cx = i % 5, cy = i / 5;
				float x0 = -1.0f + cx * 0.38f, y0 = -1.0f + cy * 0.235f;
				quad(v + 6 * i, x0, y0, x0 + 0.5f, y0 + 0.31f, z, z, 1);
			}
			v = vb4.contents;
			for (int i = 0; i < N4; i++) {
				int cx = i % 10, cy = i / 10;
				float x0 = -0.98f + cx * 0.196f, y0 = -0.98f + cy * 0.098f;
				float c0[4] = { cx / 9.0f, cy / 19.0f, 0.25f, 1 }, c1[4] = { 1 - cx / 9.0f, 0.5f, cy / 19.0f, 1 };
				quad(v + 6 * i, x0, y0, x0 + 0.15f, y0 + 0.07f, c0, c1, 0);
			}
		}

		MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
		/* (GPU-05) --rt priv: a private BGRA8 render target (UBWC under HM_UBWC_RT=1) instead of the IOSurface */
		int rtPriv = !strcmp(rtSpec, "priv");
		if (rtPriv) {
			MTLTextureDescriptor *pd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
											   width:W height:H mipmapped:NO];
			pd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
			pd.storageMode = MTLStorageModePrivate;
			id<MTLTexture> pt = [dev newTextureWithDescriptor:pd];
			if (!pt) { say("hmbench: no private render target\n"); return 1; }
			rt = pt;
		} else if (strcmp(rtSpec, "surf")) {
			say("hmbench: --rt surf|priv\n");
			return 2;
		}
		say("hmbench: target %s %dx%d (HM_UBWC_RT=%s)\n", rtPriv ? "private" : "IOSurface", W, H, getenv("HM_UBWC_RT") ? getenv("HM_UBWC_RT") : "unset");
		rp.colorAttachments[0].texture = rt;
		rp.colorAttachments[0].loadAction = MTLLoadActionClear;
		rp.colorAttachments[0].storeAction = MTLStoreActionStore;
		rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.2, 0.3, 1.0);

		say("hmbench: setup done; workloads follow\n");
		say("RESULT  dev  wl  draws  enc_us(mean/p50/p90)  us/draw  commit_us  done_ms(mean/p50/p90)  gpu_ms(mean/p50)  fps1  fps3  checksum\n");

		const char *names[12] = { "W1", "W2", "W3", "W4", "W5", "W6", "W7", "W8", "W9", "W10", "W11", "W12" };
		for (int wl = 0; wl < 12; wl++) {
			if (only && !listHas(only, names[wl]))   /* (GPU-04: by whole name: W1 is not W10) */
				continue;
			int draws = wl == 2 ? N3 : wl == 3 ? N4 : wl >= 4 ? N5 : 0;
			id<MTLRenderPipelineState> pso = wl == 2 ? pTex : wl == 3 ? pCol : wl == 4 ? pCol : wl == 5 ? pColB : wl == 6 ? pTex : wl == 7 ? pFlat : wl == 8 ? pFlatB : wl == 9 ? pTexO : wl == 10 ? pTexB : wl == 11 ? pTexBO : nil;
			if (wl >= 2 && !pso) {
				say("RESULT  %s  %s  skipped: no pipeline\n", which, names[wl]);
				continue;
			}
			id<MTLBuffer> vb = wl == 2 ? vb3 : wl == 3 ? vb4 : wl == 6 || wl == 9 || wl == 10 || wl == 11 ? vb7 : vb5;
			double *enc = calloc(frames, sizeof(double)), *com = calloc(frames, sizeof(double)),
			       *done = calloc(frames, sizeof(double)), *gpu = calloc(frames, sizeof(double));
			/* (ws-hm-perf) each 1-in-flight frame's encode and commit by the core it ran on, start to end on one kind:
			 * big (CPU6/7), little (0-5), or mixed (moved between the kinds; left out of both) */
			double *encBig = calloc(frames, sizeof(double)), *encLit = calloc(frames, sizeof(double));
			double *comBig = calloc(frames, sizeof(double)), *comLit = calloc(frames, sizeof(double));
			__block int nEncBig = 0, nEncLit = 0, nComBig = 0, nComLit = 0;
			__block unsigned cpuA = 0, cpuB = 0, cpuC = 0;
			__block int ngpu = 0;
			__block int errors = 0;
			__block NSString *firstErr = nil;
			/* one frame: returns the command buffer, committed; tEnc, tCommit filled */
			id<MTLCommandBuffer> (^frame)(double *, double *) = ^id<MTLCommandBuffer>(double *tEnc, double *tCommit) {
				cpuA = cpu_now();
				double a = now_us();
				id<MTLCommandBuffer> cb = [q commandBuffer];
				if (wl >= 1) {
					id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
					if (pso) {
						[e setRenderPipelineState:pso];
						[e setVertexBuffer:vb offset:0 atIndex:0];
						if (wl == 7 || wl == 8) {   /* (GPU-04) W8, W9: the constant colour */
							const float flat[4] = { 0.3f, 0.6f, 0.9f, 1.0f };
							[e setFragmentBytes:flat length:sizeof(flat) atIndex:0];
						}
						if (wl == 10 || wl == 11) {   /* (GPU-04) W11, W12: the bias, 0 */
							const float bias[4] = { 0, 0, 0, 0 };
							[e setFragmentBytes:bias length:sizeof(bias) atIndex:0];
						}
						if (wl == 2 || wl == 6 || wl == 9 || wl == 10 || wl == 11) {
							[e setFragmentTexture:src atIndex:0];
							[e setFragmentSamplerState:smp atIndex:0];
						}
						for (int d = 0; d < draws; d++)
							[e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:6 * d vertexCount:6];
					}
					[e endEncoding];
				}
				double b = now_us();
				cpuB = cpu_now();
				[cb commit];
				double c = now_us();
				cpuC = cpu_now();
				if (tEnc) *tEnc = b - a;
				if (tCommit) *tCommit = c - b;
				return cb;
			};
			int bad = 0;
			for (int i = 0; i < warm; i++) {
				id<MTLCommandBuffer> cb = frame(NULL, NULL);
				[cb waitUntilCompleted];
				if (cb.status == MTLCommandBufferStatusError)
					bad++;
			}
			/* one frame in flight: commit, wait */
			double s1 = now_us();
			for (int i = 0; i < frames; i++) {
				double te, tc;
				id<MTLCommandBuffer> cb = frame(&te, &tc);
				double c = now_us();
				__block double fin = 0;
				dispatch_semaphore_t sem = dispatch_semaphore_create(0);
				[cb addCompletedHandler:^(id<MTLCommandBuffer> b) { (void)b; fin = now_us(); dispatch_semaphore_signal(sem); }];
				[cb waitUntilCompleted];
				dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 5LL * NSEC_PER_SEC));
				enc[i] = te;
				com[i] = tc;
				if ((cpuA >= 6) == (cpuB >= 6)) {
					if (cpuA >= 6) encBig[nEncBig++] = te;
					else encLit[nEncLit++] = te;
				}
				if ((cpuB >= 6) == (cpuC >= 6)) {
					if (cpuB >= 6) comBig[nComBig++] = tc;
					else comLit[nComLit++] = tc;
				}
				done[i] = ((fin > 0 ? fin : now_us()) - c) / 1000.0;
				CFTimeInterval g0 = cb.GPUStartTime, g1 = cb.GPUEndTime;
				if (g0 > 0 && g1 > g0)
					gpu[ngpu++] = (g1 - g0) * 1000.0;
				if (cb.status == MTLCommandBufferStatusError) {
					errors++;
					if (!firstErr)
						firstErr = cb.error.description;
				}
			}
			double fps1 = frames / ((now_us() - s1) / 1e6);
			/* three frames in flight */
			dispatch_semaphore_t inflight = dispatch_semaphore_create(3);
			double s3 = now_us();
			id<MTLCommandBuffer> last = nil;
			for (int i = 0; i < frames; i++) {
				dispatch_semaphore_wait(inflight, DISPATCH_TIME_FOREVER);
				double a = now_us();
				id<MTLCommandBuffer> cb = [q commandBuffer];
				[cb addCompletedHandler:^(id<MTLCommandBuffer> b) { (void)b; dispatch_semaphore_signal(inflight); }];
				(void)a;
				if (wl >= 1) {
					id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
					if (pso) {
						[e setRenderPipelineState:pso];
						[e setVertexBuffer:vb offset:0 atIndex:0];
						if (wl == 7 || wl == 8) {   /* (GPU-04) W8, W9: the constant colour */
							const float flat[4] = { 0.3f, 0.6f, 0.9f, 1.0f };
							[e setFragmentBytes:flat length:sizeof(flat) atIndex:0];
						}
						if (wl == 10 || wl == 11) {   /* (GPU-04) W11, W12: the bias, 0 */
							const float bias[4] = { 0, 0, 0, 0 };
							[e setFragmentBytes:bias length:sizeof(bias) atIndex:0];
						}
						if (wl == 2 || wl == 6 || wl == 9 || wl == 10 || wl == 11) {
							[e setFragmentTexture:src atIndex:0];
							[e setFragmentSamplerState:smp atIndex:0];
						}
						for (int d = 0; d < draws; d++)
							[e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:6 * d vertexCount:6];
					}
					[e endEncoding];
				}
				[cb commit];
				last = cb;
			}
			[last waitUntilCompleted];
			for (int i = 0; i < 3; i++)
				dispatch_semaphore_wait(inflight, dispatch_time(DISPATCH_TIME_NOW, 5LL * NSEC_PER_SEC));
			double fps3 = frames / ((now_us() - s3) / 1e6);
			for (int i = 0; i < 3; i++)
				dispatch_semaphore_signal(inflight);

			/* the final frame's picture: rows of the surface, padding excluded */
			char sum[160] = "-";
			if (wl >= 1 && !rtPriv) {   /* (GPU-05: a private target has no rows to read) */
				IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL);
				const uint8_t *base = IOSurfaceGetBaseAddress(surf);
				dcivac(base, rowBytes * H);
				uint64_t h = 0xcbf29ce484222325ULL;
				for (int y = 0; y < H; y++) {
					const uint8_t *r = base + (size_t)y * rowBytes;
					for (int x = 0; x < W * 4; x++) {
						h ^= r[x];
						h *= 0x100000001b3ULL;
					}
				}
				int pts[8][2] = { { 10, 10 }, { 540, 1170 }, { 100, 300 }, { 700, 900 }, { 300, 2000 }, { 1000, 2300 }, { 270, 1500 }, { 800, 120 } };
				int n = snprintf(sum, sizeof(sum), "%016llx", (unsigned long long)h);
				for (int k = 0; k < 8 && W > 0 && H > 0 && n < (int)sizeof(sum) - 10; k++) {
					int px = (int)((int64_t)pts[k][0] * W / 1080);
					int py = (int)((int64_t)pts[k][1] * H / 2340);
					if (px < 0) px = 0; else if (px >= W) px = W - 1;
					if (py < 0) py = 0; else if (py >= H) py = H - 1;
					const uint8_t *p = base + (size_t)py * rowBytes + (size_t)px * 4;
					n += snprintf(sum + n, sizeof(sum) - n, " %02x%02x%02x%02x", p[2], p[1], p[0], p[3]);   /* RGBA */
				}
				if (dump) {
					char path[300];
					snprintf(path, sizeof(path), "%s/bench-%s-%s.bgra", dump, which, names[wl]);
					FILE *f = fopen(path, "wb");
					if (f) {
						for (int y = 0; y < H; y++)
							fwrite(base + (size_t)y * rowBytes, 1, W * 4, f);
						fclose(f);
					}
				}
				IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
			}
			struct stat5 se = stats(enc, frames), sc = stats(com, frames), sd5 = stats(done, frames), sg = stats(gpu, ngpu);
			char gs[48] = "n/a";
			if (ngpu > 0)
				snprintf(gs, sizeof(gs), "%.3f/%.3f", sg.mean, sg.p50);
			say("RESULT  %s  %s  %d  %.1f/%.1f/%.1f  %.2f  %.1f  %.3f/%.3f/%.3f  %s  %.1f  %.1f  %s\n", which, names[wl], draws,
			    se.mean, se.p50, se.p90, draws ? se.mean / draws : 0.0, sc.mean, sd5.mean, sd5.p50, sd5.p90, gs, fps1, fps3, sum);
			{
				struct stat5 eb = stats(encBig, nEncBig), el = stats(encLit, nEncLit), cbg = stats(comBig, nComBig), cl = stats(comLit, nComLit);
				say("CORES  %s  %s  %d  encode big %d frames %.1f/%.1f us (%.2f/draw), little %d frames %.1f/%.1f us (%.2f/draw);  "
				    "commit big %d %.1f/%.1f us, little %d %.1f/%.1f us  (mean/p50)\n", which, names[wl], draws,
				    nEncBig, eb.mean, eb.p50, draws ? eb.p50 / draws : 0.0, nEncLit, el.mean, el.p50, draws ? el.p50 / draws : 0.0,
				    nComBig, cbg.mean, cbg.p50, nComLit, cl.mean, cl.p50);
			}
			if (errors || bad)
				say("hmbench: %s: %d of %d measured frames and %d warm-up frames ended in error (first: %s)\n", names[wl], errors,
				    frames, bad, firstErr ? firstErr.UTF8String : "-");
			free(encBig);
			free(encLit);
			free(comBig);
			free(comLit);
			free(enc);
			free(com);
			free(done);
			free(gpu);
		}
		say("hmbench: done\n");
	}
	return 0;
}
