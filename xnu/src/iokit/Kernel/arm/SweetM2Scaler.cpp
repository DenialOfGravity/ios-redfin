/*
 * DSP-06: AppleM2ScalerCSCDriver — iOS IOSurfaceAccelerator hardware scaler/CSC
 * backed by Qualcomm SM7250 DPU 6.2 writeback pipeline:
 *   VIG1 (QSEED3LITE + CSC_10BIT) -> LM2 -> PP2 -> [CDM0 (CSC_10BIT + CDWN2)] -> CTL1 -> WB2
 *
 * Completely isolated from live 90 Hz display scanout on CTL0 (DMA0..2 + VIG0 + LM0/1 + PP0/1).
 * Uses RW dynamic 64 MB slots in MDP SMMU CB2 (sweet_mdpmmu_acquire_rw) so arbitrary scattered
 * IOSurfaces anywhere in 8 GB RAM can be scaled/converted zero-copy, and waits on real WB2_DONE
 * (MDP_SSPP_TOP0_INTR bit 4) for sub-millisecond completion.
 *
 * For formats/transforms outside DPU 6.2 hardware capabilities (rotation, flip, 4:2:2 packed
 * 2vuy/yuvs, L008, >4x downscale, tiny rects <16px, UBWC-live, or when VIG1 is staged on CTL0
 * during display-off), falls back transparently in-kernel to fixed-point CPU conversion so
 * VideoToolbox, AppleJPEG, and QuartzCore never hard-fail.
 *
 * Gated behind boot-arg `sweetm2scaler=0|1` (default 0 until validated) and runtime sysctl
 * `kern.sweet_m2scaler`:
 *   0 = disabled (refuses new IOServiceOpen; not published at boot unless boot-arg=1)
 *   1 = enabled (HW fast path + safe CPU fallback; writing 1 publishes service if not yet published)
 *   2 = force CPU fallback (for A/B correctness verification)
 *   bit 2 (4) = verbose per-call klog (first 64 calls)
 */
#include <pexpert/arm64/board_config.h>
#if defined(ARM64_BOARD_CONFIG_SWEET)

#include "SweetSurface.h"
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOKitKeys.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <string.h>

extern "C" {
uint32_t sweet_mdp_rd(uint32_t off);
void sweet_mdp_wr(uint32_t off, uint32_t v);
int sweet_mdpmmu_acquire(uint32_t surf_id, uint64_t mem_key, uint32_t *iova_out, int *slot_out);
int sweet_mdpmmu_acquire_rw(uint32_t surf_id, uint64_t mem_key, uint32_t *iova_out, int *slot_out);
void sweet_mdpmmu_release(int slot);
uint32_t sweet_mdpmmu_faults(void);
bool sweet_gpu_fence_done(uint32_t fence);
int sweet_gpu_wait_fence_ns(uint32_t fence, uint64_t timeout_ns);
void CleanPoC_DcacheRegion(vm_offset_t va, unsigned length);
void FlushPoC_DcacheRegion(vm_offset_t va, unsigned length);
void proc_selfname(char *buf, int size);
}

/* ---- SM7250 DPU 6.2 Register Offsets (from MDSS base 0x0ae00000) ---- */
#define M2_INTR_EN              0x01010u
#define M2_INTR_STATUS          0x01014u
#define M2_INTR_CLEAR           0x01018u
#define M2_INTR_WB2_DONE        (1u << 4)

#define M2_CTL(n)               (0x02000u + 0x200u * (n))
#define M2_CTL_LAYER(lm)        (0x000u + 4u * (lm))
#define M2_CTL_TOP              0x014u
#define M2_CTL_FLUSH            0x018u
#define M2_CTL_START            0x01cu
#define M2_CTL_SW_RESET         0x030u
#define M2_CTL_WB_ACTIVE        0x0ecu
#define M2_CTL_CDM_ACTIVE       0x0f8u
#define M2_CTL_WB_FLUSH         0x108u
#define M2_CTL_CDM_FLUSH        0x114u

#define M2_VIG1                 0x07000u
#define M2_SSPP_SRC_SIZE        0x000u
#define M2_SSPP_SRC_IMG         0x004u
#define M2_SSPP_SRC_XY          0x008u
#define M2_SSPP_OUT_SIZE        0x00cu
#define M2_SSPP_OUT_XY          0x010u
#define M2_SSPP_SRC0            0x014u
#define M2_SSPP_SRC1            0x018u
#define M2_SSPP_SRC2            0x01cu
#define M2_SSPP_YSTRIDE0        0x024u
#define M2_SSPP_YSTRIDE1        0x028u
#define M2_SSPP_FORMAT          0x030u
#define M2_SSPP_UNPACK          0x034u
#define M2_SSPP_OP_MODE         0x038u
#define M2_SSPP_PE(k, r)        (0x100u + 0x10u * (k) + 4u * (r))

#define M2_QS_BASE              0x00a00u
#define M2_QS_OP_MODE           (M2_QS_BASE + 0x004u)
#define M2_QS_STEP_Y_H          (M2_QS_BASE + 0x010u)
#define M2_QS_STEP_Y_V          (M2_QS_BASE + 0x014u)
#define M2_QS_STEP_UV_H         (M2_QS_BASE + 0x018u)
#define M2_QS_STEP_UV_V         (M2_QS_BASE + 0x01cu)
#define M2_QS_PRELOAD           (M2_QS_BASE + 0x020u)
#define M2_QS_SRC_SIZE          (M2_QS_BASE + 0x040u)
#define M2_QS_SRC_SIZE_UV       (M2_QS_BASE + 0x044u)
#define M2_QS_DST_SIZE          (M2_QS_BASE + 0x048u)
#define M2_QS_INIT_Y_H          (M2_QS_BASE + 0x090u)
#define M2_QS_INIT_Y_V          (M2_QS_BASE + 0x094u)
#define M2_QS_INIT_UV_H         (M2_QS_BASE + 0x098u)
#define M2_QS_INIT_UV_V         (M2_QS_BASE + 0x09cu)
#define M2_VIG_CSC_10           0x01a00u

#define M2_LM2                  0x47000u
#define M2_LM_OUT_SIZE          0x004u
#define M2_LM_BLEND0_OP         0x020u
#define M2_LM_BLEND0_ALPHA      0x024u
#define M2_BLEND_OPAQUE         0x00000400u

#define M2_WB2                  0x66000u
#define M2_WB_DST_FORMAT        0x000u
#define M2_WB_DST_OP_MODE       0x004u
#define M2_WB_DST_PACK_PATTERN  0x008u
#define M2_WB_DST0_ADDR         0x00cu
#define M2_WB_DST1_ADDR         0x010u
#define M2_WB_DST2_ADDR         0x014u
#define M2_WB_DST3_ADDR         0x018u
#define M2_WB_DST_YSTRIDE0      0x01cu
#define M2_WB_DST_YSTRIDE1      0x020u
#define M2_WB_DST_WRITE_CONFIG  0x048u
#define M2_WB_OUT_SIZE          0x074u
#define M2_WB_ALPHA_X_VALUE     0x078u
#define M2_WB_MUX               0x150u
#define M2_WB_CLK_CTRL          0x178u
#define M2_WB_DST_ADDR_SW_STAT  0x2b0u
#define M2_WB_OUT_IMAGE_SIZE    0x2c0u
#define M2_WB_OUT_XY            0x2c4u

/* NOTE: CDM0 ends at 0x0ae7a428 (len 0x228, CDM_MUX at +0x224). Never access past +0x224! */
#define M2_CDM0                 0x7a200u
#define M2_CDM_CSC_10_OPMODE    0x000u
#define M2_CDM_CSC_10_COEFF0    0x004u
#define M2_CDM_CDWN2_OP_MODE    0x100u
#define M2_CDM_CDWN2_CLAMP_OUT  0x104u
#define M2_CDM_CDWN2_OUT_SIZE   0x130u
#define M2_CDM_HDMI_PACK_OP     0x200u
#define M2_CDM_MUX              0x224u

/* DPU pixel format registers (verified on SM7250 DPU 6.2) */
#define M2_FMT_RGBA8            0x000237ffu     /* 8888 4bpp */
#define M2_FMT_RGBA8_ALPHAX     (0x000237ffu | (1u << 14)) /* WB2 DST_ALPHA_X fill */
#define M2_FMT_NV12             0x0192923fu     /* 2-plane 4:2:0 Y + interleaved CbCr */
#define M2_FMT_P010             0x0194d23fu     /* 10-bit 2-plane 4:2:0 MSB-aligned P010 */
#define M2_UNPACK_BGRA          0x03020001u     /* mem B,G,R,A -> C1=B,C0=G,C2=R,C3=A */
#define M2_UNPACK_RGBA          0x03010002u     /* mem R,G,B,A -> C2=R,C0=G,C1=B,C3=A */
#define M2_UNPACK_ARGB          0x02000103u     /* mem A,R,G,B */
#define M2_UNPACK_ABGR          0x01000203u     /* mem A,B,G,R */
#define M2_UNPACK_NV12          0x00000201u     /* Cb, Cr interleaved (NV12 / P010) */

/* Apple FourCC pixel formats */
#define FOURCC_BGRA             0x42475241u     /* 'BGRA' */
#define FOURCC_RGBA             0x52474241u     /* 'RGBA' */
#define FOURCC_ARGB             0x00000020u     /* kCVPixelFormatType_32ARGB = 32 */
#define FOURCC_ARGB_CC          0x41524742u     /* 'ARGB' */
#define FOURCC_ABGR             0x41424752u     /* 'ABGR' */
#define FOURCC_420V             0x34323076u     /* '420v' */
#define FOURCC_420F             0x34323066u     /* '420f' */
#define FOURCC_X420             0x78343230u     /* 'x420' (10-bit P010 video-range) */
#define FOURCC_XF20             0x78663230u     /* 'xf20' (10-bit P010 full-range) */
#define FOURCC_2VUY             0x32767579u     /* '2vuy' (UYVY) */
#define FOURCC_YUVS             0x79757673u     /* 'yuvs' (YUY2) */
#define FOURCC_L008             0x4c303038u     /* 'L008' */
#define FOURCC_W30R             0x77333072u     /* 'w30r' (BGR10_XR, 32 bits a pixel; GPU-23: raw copies/rotations only) */
#define FOURCC_422V             0x34323276u     /* '422v' */
#define FOURCC_422F             0x34323266u     /* '422f' */

/* Verified iOS 16.7.16 TransformSurfaceData (0x170 = 368 bytes, sel 1) */
struct __attribute__((packed)) m2_transform_req {
	uint32_t srcSurfaceID;          /* +0x00 */
	uint32_t dstSurfaceID;          /* +0x04 */
	uint64_t compCallback;          /* +0x08 */
	uint64_t compRefCon1;           /* +0x10 */
	uint64_t compRefCon2;           /* +0x18 */
	uint64_t options;               /* +0x20 */
	uint64_t srcX16;                /* +0x28 (16.16 fixed-point) */
	uint64_t srcY16;                /* +0x30 */
	uint64_t srcW16;                /* +0x38 */
	uint64_t srcH16;                /* +0x40 */
	uint64_t rsvd48;                /* +0x48 */
	uint64_t rsvd50;                /* +0x50 */
	uint32_t dstX;                  /* +0x58 */
	uint32_t dstY;                  /* +0x5c */
	uint32_t dstW;                  /* +0x60 */
	uint32_t dstH;                  /* +0x64 */
	uint32_t alphaOverride;         /* +0x68 (options & 0x40000) */
	uint32_t borderX;               /* +0x6c (options & 0x10000000) */
	uint32_t borderY;               /* +0x70 */
	uint32_t borderW;               /* +0x74 */
	uint32_t borderH;               /* +0x78 */
	uint32_t borderAlpha;           /* +0x7c */
	uint32_t borderRedY;            /* +0x80 */
	uint32_t borderGreenCb;         /* +0x84 */
	uint32_t borderBlueCr;          /* +0x88 */
	uint16_t writeOnlyAlpha;        /* +0x8c (options & (1ULL<<48)) */
	uint16_t writeOnlyRedY;         /* +0x8e */
	uint16_t writeOnlyGreenCb;      /* +0x90 */
	uint16_t writeOnlyBlueCr;       /* +0x92 */
};

#define M2_OPT_FLIP_V           (1ULL << 0)     /* verified VT 0x194ccdc48: FlipVerticalOrientation */
#define M2_OPT_FLIP_H           (1ULL << 1)     /* verified VT 0x194ccdc50: FlipHorizontalOrientation */
#define M2_OPT_ROT_MASK         (0x3cULL)       /* bit 2 (0x4) = RotationCW90; 180 = 0x3; 270CW = 0x7 */
#define M2_OPT_NEAREST          (1ULL << 7)
#define M2_OPT_SKIP_ASYNC       (1ULL << 10)
#define M2_OPT_ALPHA_OVERRIDE   (1ULL << 18)
#define M2_OPT_BORDER_FILL      (1ULL << 28)
#define M2_OPT_ZERO_FILL        (1ULL << 30)
#define M2_OPT_WRITE_ONLY       (1ULL << 48)

/* ---- Runtime state & stats ---- */
static int sweet_m2_mode = 1;           /* 0=off, 1=hw+cpu, 2=cpu-only; bit2(4)=verbose */
static bool sweet_m2_published = false;
static IOLock *sweet_m2_hw_lock = NULL;
static bool m2_cdm_was_active = true;

static struct {
	volatile uint64_t hw_calls;
	volatile uint64_t hw_stripes;
	volatile uint64_t hw_us_total;
	volatile uint64_t hw_us_max;
	volatile uint64_t hw_timeouts;
	volatile uint64_t cpu_calls;
	volatile uint64_t cpu_us_total;
	volatile uint64_t fb_vig1_busy;
	volatile uint64_t fb_fmt;
	volatile uint64_t fb_geom;
	volatile uint64_t fb_opts;
	volatile uint64_t fb_mmu;
	volatile uint64_t errs;
	volatile uint64_t async_sent;
	volatile uint32_t verbose_cnt;
} m2_st;

/* ---- Color space matrices (S4.9 13-bit signed packed pairs, verified against DPU 6.2) ---- */
enum m2_csc_kind {
	CSC_601_LIM = 0,
	CSC_601_FULL = 1,
	CSC_709_LIM = 2,
	CSC_709_FULL = 3,
	CSC_2020_LIM = 4,
	CSC_2020_FULL = 5,
};

static const uint32_t m2_vig_csc_mat[6][5] = {
	[CSC_601_LIM]   = { 0x00000254u, 0x02540331u, 0x1e601f37u, 0x04090254u, 0x00000000u },
	[CSC_601_FULL]  = { 0x00000200u, 0x020002ceu, 0x1e921f50u, 0x038b0200u, 0x00000000u },
	[CSC_709_LIM]   = { 0x00000254u, 0x02540395u, 0x1eef1f92u, 0x04390254u, 0x00000000u },
	[CSC_709_FULL]  = { 0x00000200u, 0x02000326u, 0x1f101fa0u, 0x03b60200u, 0x00000000u },
	[CSC_2020_LIM]  = { 0x00000254u, 0x0254035bu, 0x1eb31fa0u, 0x04490254u, 0x00000000u },
	[CSC_2020_FULL] = { 0x00000200u, 0x020002f3u, 0x1edb1facu, 0x03c30200u, 0x00000000u },
};

static const uint32_t m2_cdm_csc_mat[6][5] = {
	[CSC_601_LIM]   = { 0x01020083u, 0x1fb50032u, 0x00e11f6cu, 0x1f4500e1u, 0x00001fdcu },
	[CSC_601_FULL]  = { 0x012d0099u, 0x1faa003au, 0x01001f56u, 0x1f2a0100u, 0x00001fd6u },
	[CSC_709_LIM]   = { 0x013a005du, 0x1fcc0020u, 0x00e11f53u, 0x1f3400e1u, 0x00001febu },
	[CSC_709_FULL]  = { 0x016e006du, 0x1fc50025u, 0x01001f3bu, 0x1f170100u, 0x00001fe9u },
	[CSC_2020_LIM]  = { 0x013a005du, 0x1fcc0020u, 0x00e11f53u, 0x1f3400e1u, 0x00001febu },
	[CSC_2020_FULL] = { 0x016e006du, 0x1fc50025u, 0x01001f3bu, 0x1f170100u, 0x00001fe9u },
};

static inline bool
m2_fmt_is_full_yuv(uint32_t fmt)
{
	return fmt == FOURCC_420F || fmt == FOURCC_422F || fmt == FOURCC_XF20;
}

static inline enum m2_csc_kind
m2_pick_csc(uint32_t yuvFmt, uint32_t w, uint32_t h, const SweetSurface *s = NULL)
{
	bool full = m2_fmt_is_full_yuv(yuvFmt);
	uint8_t ym = s != NULL ? __atomic_load_n(&s->ycbcrMatrix, __ATOMIC_ACQUIRE) : 0u;
	if (ym == 9u || (ym == 0u && (yuvFmt == FOURCC_X420 || yuvFmt == FOURCC_XF20))) {
		return full ? CSC_2020_FULL : CSC_2020_LIM;
	}
	if (ym == 1u) {
		return full ? CSC_709_FULL : CSC_709_LIM;
	}
	if (ym == 5u || ym == 6u) {
		return full ? CSC_601_FULL : CSC_601_LIM;
	}
	/* AppleJPEG/Camera '420f' is BT.601 full; HD '420v' (>=720p) is BT.709 limited; SD '420v' is BT.601 limited */
	if (full) {
		return CSC_601_FULL;
	}
	return (w >= 1280u || h >= 720u) ? CSC_709_LIM : CSC_601_LIM;
}

static void
m2_write_vig_csc(bool enable, enum m2_csc_kind kind)
{
	uint32_t c = M2_VIG1 + M2_VIG_CSC_10;
	if (!enable) {
		sweet_mdp_wr(c, 0u);
		return;
	}
	bool full = (kind == CSC_601_FULL || kind == CSC_709_FULL || kind == CSC_2020_FULL);
	const uint32_t *m = m2_vig_csc_mat[kind];
	for (uint32_t i = 0; i < 5; i++) {
		sweet_mdp_wr(c + 0x04u + 4u * i, m[i]);
	}
	if (full) {
		sweet_mdp_wr(c + 0x18u, 0x000003ffu);
		sweet_mdp_wr(c + 0x1cu, 0x000003ffu);
		sweet_mdp_wr(c + 0x20u, 0x000003ffu);
	} else {
		sweet_mdp_wr(c + 0x18u, (0x040u << 16) | 0x3acu);
		sweet_mdp_wr(c + 0x1cu, (0x040u << 16) | 0x3c0u);
		sweet_mdp_wr(c + 0x20u, (0x040u << 16) | 0x3c0u);
	}
	sweet_mdp_wr(c + 0x24u, 0x000003ffu);
	sweet_mdp_wr(c + 0x28u, 0x000003ffu);
	sweet_mdp_wr(c + 0x2cu, 0x000003ffu);
	sweet_mdp_wr(c + 0x30u, full ? 0x0000u : 0xffc0u);
	sweet_mdp_wr(c + 0x34u, 0xfe00u);
	sweet_mdp_wr(c + 0x38u, 0xfe00u);
	sweet_mdp_wr(c + 0x3cu, 0u);
	sweet_mdp_wr(c + 0x40u, 0u);
	sweet_mdp_wr(c + 0x44u, 0u);
	sweet_mdp_wr(c + 0x00u, 3u); /* VIG_CSC_10_EN (bit 0) | SRC_DATAFMT_YUV (bit 1) */
}

static void
m2_write_cdm_csc(bool enable, enum m2_csc_kind kind)
{
	uint32_t cdm = M2_CDM0;
	if (!enable) {
		sweet_mdp_wr(cdm + M2_CDM_CSC_10_OPMODE, 0u);
		sweet_mdp_wr(cdm + M2_CDM_CDWN2_OP_MODE, 0u);
		sweet_mdp_wr(cdm + M2_CDM_MUX, (sweet_mdp_rd(cdm + M2_CDM_MUX) & ~0xfu) | 0xfu);
		return;
	}
	bool full = (kind == CSC_601_FULL || kind == CSC_709_FULL);
	const uint32_t *m = m2_cdm_csc_mat[kind];
	uint32_t c = cdm + M2_CDM_CSC_10_COEFF0;
	for (uint32_t i = 0; i < 5; i++) {
		sweet_mdp_wr(c + 4u * i, m[i]);
	}
	/* Pre-clamp [0..0x3ff] for R, G, B */
	sweet_mdp_wr(c + 0x14u, 0x000003ffu);
	sweet_mdp_wr(c + 0x18u, 0x000003ffu);
	sweet_mdp_wr(c + 0x1cu, 0x000003ffu);
	/* Post-clamp for Y, Cb, Cr */
	if (full) {
		sweet_mdp_wr(c + 0x20u, 0x000003ffu);
		sweet_mdp_wr(c + 0x24u, 0x000003ffu);
		sweet_mdp_wr(c + 0x28u, 0x000003ffu);
	} else {
		sweet_mdp_wr(c + 0x20u, (0x040u << 16) | 0x3acu);
		sweet_mdp_wr(c + 0x24u, (0x040u << 16) | 0x3c0u);
		sweet_mdp_wr(c + 0x28u, (0x040u << 16) | 0x3c0u);
	}
	/* Pre-bias: 0 */
	sweet_mdp_wr(c + 0x2cu, 0u);
	sweet_mdp_wr(c + 0x30u, 0u);
	sweet_mdp_wr(c + 0x34u, 0u);
	/* Post-bias: Y (+64 limited / 0 full), Cb (+512), Cr (+512) */
	sweet_mdp_wr(c + 0x38u, full ? 0x0000u : 0x0040u);
	sweet_mdp_wr(c + 0x3cu, 0x0200u);
	sweet_mdp_wr(c + 0x40u, 0x0200u);
	sweet_mdp_wr(cdm + M2_CDM_CSC_10_OPMODE, 0x5u); /* EN | DST_FMT_YUV */
}

/* ---- Cache & GPU fence synchronization ---- */
static void
m2_wait_gpu_fence(SweetSurface *s)
{
	uint32_t f = __atomic_load_n(&s->cohWriteFence, __ATOMIC_ACQUIRE);
	if (f != 0 && !sweet_gpu_fence_done(f)) {
		(void)sweet_gpu_wait_fence_ns(f, 500000000ULL);
	}
	uint32_t gf = __atomic_load_n(&s->gpuWriteFence, __ATOMIC_ACQUIRE);
	if (gf != 0 && gf != f && !sweet_gpu_fence_done(gf)) {
		(void)sweet_gpu_wait_fence_ns(gf, 500000000ULL);
	}
}

static void
m2_clean_surface_poc(SweetSurface *s)
{
	uintptr_t va = s->kernelAddress();
	uint64_t len = s->memory != NULL ? s->memory->getLength() : 0;
	if (va == 0 || len == 0) {
		return;
	}
	for (uint64_t off = 0; off < len;) {
		uint64_t n = (len - off > (1ULL << 30)) ? (1ULL << 30) : (len - off);
		CleanPoC_DcacheRegion((vm_offset_t)(va + off), (unsigned)n);
		off += n;
	}
}

static void
m2_flush_surface_poc(SweetSurface *s)
{
	uintptr_t va = s->kernelAddress();
	uint64_t len = s->memory != NULL ? s->memory->getLength() : 0;
	if (va == 0 || len == 0) {
		return;
	}
	for (uint64_t off = 0; off < len;) {
		uint64_t n = (len - off > (1ULL << 30)) ? (1ULL << 30) : (len - off);
		FlushPoC_DcacheRegion((vm_offset_t)(va + off), (unsigned)n);
		off += n;
	}
}

static inline void
m2_bump_seed(SweetSurface *s)
{
	if (s->state != NULL && s->state->getBytesNoCopy() != NULL) {
		volatile uint32_t *seed = (volatile uint32_t *)((uint8_t *)s->state->getBytesNoCopy() + 0xcu);
		__atomic_fetch_add(seed, 1u, __ATOMIC_RELEASE);
	}
}

/* ---- Surface plane geometry helpers ---- */
struct m2_surf_geom {
	uint32_t fmt;
	uint32_t w, h;
	uint32_t off0, stride0, h0;
	uint32_t off1, stride1, h1;
	uint64_t memLen;
	bool     isRgb32;
	bool     isNv12;
	bool     isP010;
	bool     isRaw32;       /* GPU-23: 'w30r', moved bit for bit (same-format 1:1 copy, flip or 90-degree turn) */
	uint32_t unpackPattern; /* for VIG1 / WB2 */
};

static bool
m2_get_geom(SweetSurface *s, struct m2_surf_geom *g)
{
	bzero(g, sizeof(*g));
	if (s == NULL || s->memory == NULL || s->width == 0 || s->height == 0) {
		return false;
	}
	g->fmt = s->pixelFormat;
	g->w = s->width;
	g->h = s->height;
	g->memLen = s->memory->getLength();

	if (g->fmt == FOURCC_BGRA || g->fmt == FOURCC_RGBA || g->fmt == FOURCC_ARGB ||
	    g->fmt == FOURCC_ARGB_CC || g->fmt == FOURCC_ABGR) {
		g->isRgb32 = true;
		g->off0 = (s->planeCount > 0) ? s->planes[0].offset : s->offset;
		g->stride0 = (s->planeCount > 0 && s->planes[0].bytesPerRow) ? s->planes[0].bytesPerRow : s->bytesPerRow;
		if (g->stride0 == 0) {
			g->stride0 = g->w * 4u;
		}
		g->h0 = g->h;
		if (g->fmt == FOURCC_BGRA) {
			g->unpackPattern = M2_UNPACK_BGRA;
		} else if (g->fmt == FOURCC_RGBA) {
			g->unpackPattern = M2_UNPACK_RGBA;
		} else if (g->fmt == FOURCC_ABGR) {
			g->unpackPattern = M2_UNPACK_ABGR;
		} else {
			g->unpackPattern = M2_UNPACK_ARGB;
		}
		return ((uint64_t)g->off0 + (uint64_t)g->stride0 * g->h0) <= g->memLen;
	}
	if (g->fmt == FOURCC_W30R) {
		/* GPU-23: CoreAnimation turns its HDR ('CA Forward DM') frames 90 degrees through the scaler for a portrait
		 * panel; refused here before, it fell back to a GPU pass every frame (931 refusals in one playback, rtr-0023) */
		g->isRaw32 = true;
		g->off0 = (s->planeCount > 0) ? s->planes[0].offset : s->offset;
		g->stride0 = (s->planeCount > 0 && s->planes[0].bytesPerRow) ? s->planes[0].bytesPerRow : s->bytesPerRow;
		if (g->stride0 == 0) {
			g->stride0 = g->w * 4u;
		}
		g->h0 = g->h;
		return g->stride0 >= g->w * 4u && ((uint64_t)g->off0 + (uint64_t)g->stride0 * g->h0) <= g->memLen;
	}
	if (g->fmt == FOURCC_420V || g->fmt == FOURCC_420F || g->fmt == FOURCC_X420 || g->fmt == FOURCC_XF20) {
		if (s->planeCount < 2) {
			return false;
		}
		bool p010 = (g->fmt == FOURCC_X420 || g->fmt == FOURCC_XF20);
		uint32_t defBpr = p010 ? (g->w * 2u) : g->w;
		g->isNv12 = true;
		g->isP010 = p010;
		g->off0 = s->planes[0].offset;
		g->stride0 = s->planes[0].bytesPerRow ? s->planes[0].bytesPerRow : defBpr;
		g->h0 = s->planes[0].height ? s->planes[0].height : g->h;
		g->off1 = s->planes[1].offset;
		g->stride1 = s->planes[1].bytesPerRow ? s->planes[1].bytesPerRow : defBpr;
		g->h1 = s->planes[1].height ? s->planes[1].height : ((g->h + 1u) >> 1);
		g->unpackPattern = M2_UNPACK_NV12;
		return ((uint64_t)g->off0 + (uint64_t)g->stride0 * g->h0 <= g->memLen) &&
		       ((uint64_t)g->off1 + (uint64_t)g->stride1 * g->h1 <= g->memLen);
	}
	if (g->fmt == FOURCC_422V || g->fmt == FOURCC_422F) {
		if (s->planeCount < 2) {
			return false;
		}
		g->off0 = s->planes[0].offset;
		g->stride0 = s->planes[0].bytesPerRow ? s->planes[0].bytesPerRow : g->w;
		g->h0 = s->planes[0].height ? s->planes[0].height : g->h;
		g->off1 = s->planes[1].offset;
		g->stride1 = s->planes[1].bytesPerRow ? s->planes[1].bytesPerRow : g->w;
		g->h1 = s->planes[1].height ? s->planes[1].height : g->h;
		return ((uint64_t)g->off0 + (uint64_t)g->stride0 * g->h0 <= g->memLen) &&
		       ((uint64_t)g->off1 + (uint64_t)g->stride1 * g->h1 <= g->memLen);
	}
	if (g->fmt == FOURCC_2VUY || g->fmt == FOURCC_YUVS) {
		g->off0 = (s->planeCount > 0) ? s->planes[0].offset : s->offset;
		g->stride0 = (s->planeCount > 0 && s->planes[0].bytesPerRow) ? s->planes[0].bytesPerRow : s->bytesPerRow;
		if (g->stride0 == 0) {
			g->stride0 = ((g->w + 1u) & ~1u) * 2u;
		}
		g->h0 = g->h;
		return ((uint64_t)g->off0 + (uint64_t)g->stride0 * g->h0) <= g->memLen;
	}
	if (g->fmt == FOURCC_L008) {
		g->off0 = (s->planeCount > 0) ? s->planes[0].offset : s->offset;
		g->stride0 = (s->planeCount > 0 && s->planes[0].bytesPerRow) ? s->planes[0].bytesPerRow : s->bytesPerRow;
		if (g->stride0 == 0) {
			g->stride0 = g->w;
		}
		g->h0 = g->h;
		return ((uint64_t)g->off0 + (uint64_t)g->stride0 * g->h0) <= g->memLen;
	}
	return false;
}

/* ---- Hardware Stripe Execution on VIG1 -> LM2 -> PP2 -> [CDM0] -> CTL1 -> WB2 ---- */
static bool
m2_hw_run_stripe(uint32_t srcIova, const struct m2_surf_geom *sg,
    uint32_t srcXInt, uint32_t srcYInt, uint32_t srcCropW, uint32_t srcCropH,
    int32_t initX, int32_t initY, uint32_t stepX, uint32_t stepY,
    uint32_t dstIova, const struct m2_surf_geom *dg,
    uint32_t dstX, uint32_t dstY, uint32_t dstW, uint32_t dstH,
    enum m2_csc_kind srcCsc, enum m2_csc_kind dstCsc, uint8_t alphaVal, bool nearest)
{
	uint32_t v = M2_VIG1, lm = M2_LM2, c = M2_CTL(1), wb = M2_WB2, cdm = M2_CDM0;
	bool srcYuv = sg->isNv12;
	bool dstYuv = dg->isNv12;

	uint32_t src_img = (sg->h << 16) | sg->w;
	uint32_t src_sz = (srcCropH << 16) | srcCropW;
	uint32_t src_xy = (srcYInt << 16) | srcXInt;
	uint32_t uv_sz = ((srcCropH >> 1) << 16) | (srcCropW >> 1);
	uint32_t dst_sz = (dstH << 16) | dstW;

	/* Program VIG1 */
	sweet_mdp_wr(v + M2_SSPP_SRC_IMG, src_img);
	sweet_mdp_wr(v + M2_SSPP_SRC_SIZE, src_sz);
	sweet_mdp_wr(v + M2_SSPP_SRC_XY, src_xy);
	sweet_mdp_wr(v + M2_SSPP_OUT_SIZE, dst_sz);
	sweet_mdp_wr(v + M2_SSPP_OUT_XY, 0u);
	sweet_mdp_wr(v + M2_SSPP_SRC0, srcIova + sg->off0);
	sweet_mdp_wr(v + M2_SSPP_SRC1, srcYuv ? (srcIova + sg->off1) : 0u);
	sweet_mdp_wr(v + M2_SSPP_SRC2, 0u);
	sweet_mdp_wr(v + M2_SSPP_YSTRIDE0, srcYuv ? ((sg->stride1 << 16) | sg->stride0) : sg->stride0);
	sweet_mdp_wr(v + M2_SSPP_YSTRIDE1, 0u);
	sweet_mdp_wr(v + M2_SSPP_FORMAT, sg->isP010 ? M2_FMT_P010 : (srcYuv ? M2_FMT_NV12 : M2_FMT_RGBA8));
	sweet_mdp_wr(v + M2_SSPP_UNPACK, sg->unpackPattern);
	sweet_mdp_wr(v + M2_SSPP_OP_MODE, 0u);
	for (uint32_t k = 0; k < 3; k++) {
		sweet_mdp_wr(v + M2_SSPP_PE(k, 0), 0u);
		sweet_mdp_wr(v + M2_SSPP_PE(k, 1), 0u);
		sweet_mdp_wr(v + M2_SSPP_PE(k, 2), (srcYuv && k == 1) ? uv_sz : src_sz);
	}
	m2_write_vig_csc(srcYuv, srcCsc);

	/* QSEED3LITE on VIG1 (bypass only on exact 1:1 RGB without subpixel phase) */
	uint32_t qop = 0u;
	if (srcYuv || srcCropW != dstW || srcCropH != dstH || initX != 0 || initY != 0) {
		uint32_t y_filt = nearest ? 1u : 3u;
		qop = 1u | (y_filt << 16) | (1u << 31);
		if (srcYuv) {
			qop |= (1u << 12) | (y_filt << 24);
		} else {
			qop |= (1u << 14) | (1u << 10) | (1u << 29);
		}
	}
	sweet_mdp_wr(v + M2_QS_STEP_Y_H, stepX & 0xffffffu);
	sweet_mdp_wr(v + M2_QS_STEP_UV_H, (srcYuv ? (stepX >> 1) : stepX) & 0xffffffu);
	sweet_mdp_wr(v + M2_QS_STEP_Y_V, stepY & 0xffffffu);
	sweet_mdp_wr(v + M2_QS_STEP_UV_V, (srcYuv ? (stepY >> 1) : stepY) & 0xffffffu);
	sweet_mdp_wr(v + M2_QS_INIT_Y_H, (uint32_t)initX & 0xffffffu);
	sweet_mdp_wr(v + M2_QS_INIT_UV_H, (uint32_t)(srcYuv ? (initX >> 1) : initX) & 0xffffffu);
	sweet_mdp_wr(v + M2_QS_INIT_Y_V, (uint32_t)initY & 0xffffffu);
	sweet_mdp_wr(v + M2_QS_INIT_UV_V, (uint32_t)(srcYuv ? (initY >> 1) : initY) & 0xffffffu);
	sweet_mdp_wr(v + M2_QS_PRELOAD, 0x03040304u);
	sweet_mdp_wr(v + M2_QS_SRC_SIZE, src_sz);
	sweet_mdp_wr(v + M2_QS_SRC_SIZE_UV, srcYuv ? uv_sz : src_sz);
	sweet_mdp_wr(v + M2_QS_DST_SIZE, dst_sz);
	sweet_mdp_wr(v + M2_QS_OP_MODE, qop);

	/* LM2: single opaque VIG1 stage */
	sweet_mdp_wr(lm + 0x00u, 0u);
	sweet_mdp_wr(lm + M2_LM_OUT_SIZE, dst_sz);
	sweet_mdp_wr(lm + M2_LM_BLEND0_OP, M2_BLEND_OPAQUE);
	sweet_mdp_wr(lm + M2_LM_BLEND0_ALPHA, 0x00ff0000u);

	/* CDM0 (optional RGB -> NV12 4:2:0) */
	if (dstYuv) {
		sweet_mdp_wr(cdm + M2_CDM_CDWN2_OUT_SIZE, dst_sz);
		sweet_mdp_wr(cdm + M2_CDM_CDWN2_CLAMP_OUT, 0x03ff0000u);
		/* EN(0) | H(1) | V(2) | H_AVG(1<<3) | V_AVG(1<<5) | 8BIT(7) = 0xaf */
		sweet_mdp_wr(cdm + M2_CDM_CDWN2_OP_MODE, 0xafu);
		sweet_mdp_wr(cdm + M2_CDM_HDMI_PACK_OP, 0u);
		sweet_mdp_wr(cdm + M2_CDM_MUX, (sweet_mdp_rd(cdm + M2_CDM_MUX) & ~0xfu) | 2u); /* PP2 */
		m2_write_cdm_csc(true, dstCsc);
	} else {
		m2_write_cdm_csc(false, dstCsc);
	}

	/* WB2 bound to PP2; advance destination pointers to (dstX, dstY) sub-rect */
	uint32_t wbAddr0, wbAddr1 = 0;
	if (dstYuv) {
		wbAddr0 = dstIova + dg->off0 + dstY * dg->stride0 + dstX;
		wbAddr1 = dstIova + dg->off1 + (dstY >> 1) * dg->stride1 + dstX;
	} else {
		wbAddr0 = dstIova + dg->off0 + dstY * dg->stride0 + dstX * 4u;
	}
	sweet_mdp_wr(wb + M2_WB_CLK_CTRL, 1u);
	sweet_mdp_wr(wb + M2_WB_MUX, (sweet_mdp_rd(wb + M2_WB_MUX) & ~0xfu) | 2u); /* PP2 */
	sweet_mdp_wr(wb + M2_WB_ALPHA_X_VALUE, (uint32_t)alphaVal);
	sweet_mdp_wr(wb + M2_WB_DST_FORMAT, dstYuv ? M2_FMT_NV12 : M2_FMT_RGBA8_ALPHAX);
	sweet_mdp_wr(wb + M2_WB_DST_OP_MODE, 0u);
	sweet_mdp_wr(wb + M2_WB_DST_PACK_PATTERN, dg->unpackPattern);
	sweet_mdp_wr(wb + M2_WB_DST0_ADDR, wbAddr0);
	sweet_mdp_wr(wb + M2_WB_DST1_ADDR, wbAddr1);
	sweet_mdp_wr(wb + M2_WB_DST2_ADDR, 0u);
	sweet_mdp_wr(wb + M2_WB_DST3_ADDR, 0u);
	sweet_mdp_wr(wb + M2_WB_DST_YSTRIDE0, dstYuv ? ((dg->stride1 << 16) | dg->stride0) : dg->stride0);
	sweet_mdp_wr(wb + M2_WB_DST_YSTRIDE1, 0u);
	sweet_mdp_wr(wb + M2_WB_DST_WRITE_CONFIG, 0u);
	sweet_mdp_wr(wb + M2_WB_DST_ADDR_SW_STAT, 0u);
	sweet_mdp_wr(wb + M2_WB_OUT_IMAGE_SIZE, dst_sz);
	sweet_mdp_wr(wb + M2_WB_OUT_XY, 0u);
	sweet_mdp_wr(wb + M2_WB_OUT_SIZE, dst_sz);

	/* CTL1: VIG1@STAGE_0 on LM2, active WB2 (+ CDM0 if dstYuv), CMD mode, flush & start */
	sweet_mdp_wr(c + M2_CTL_LAYER(0), 0u);
	sweet_mdp_wr(c + M2_CTL_LAYER(1), 0u);
	sweet_mdp_wr(c + M2_CTL_LAYER(2), 0x01000010u); /* BORDER_OUT | VIG1@STAGE_0 */
	sweet_mdp_wr(c + 0x48u, 0u);
	sweet_mdp_wr(c + 0x78u, 0u);
	sweet_mdp_wr(c + M2_CTL_TOP, (1u << 17));
	sweet_mdp_wr(c + M2_CTL_WB_ACTIVE, (1u << 2));
	bool needCdmFlush = dstYuv || m2_cdm_was_active;
	sweet_mdp_wr(c + M2_CTL_CDM_ACTIVE, dstYuv ? 1u : 0u);
	sweet_mdp_wr(c + M2_CTL_WB_FLUSH, (1u << 2));
	if (needCdmFlush) {
		sweet_mdp_wr(c + M2_CTL_CDM_FLUSH, 1u);
	}
	uint32_t flush = (1u << 1) | (1u << 8) | (1u << 16) | (1u << 17) | (needCdmFlush ? (1u << 26) : 0u);
	sweet_mdp_wr(M2_INTR_CLEAR, M2_INTR_WB2_DONE);
	__asm__ volatile ("dsb sy" ::: "memory");
	sweet_mdp_wr(c + M2_CTL_FLUSH, flush);
	sweet_mdp_wr(c + M2_CTL_START, 1u);

	/* Poll real WB2_DONE (MDP_INTR_STATUS bit 4) + CTL1_FLUSH == 0 (up to 50 ms).
	 * Short spin (300 us) keeps small thumbnails at 35-300 us; multi-ms 1080p/4K
	 * frames yield via IOSleep(1) instead of burning 100% CPU while DMA runs. */
	bool done = false;
	uint64_t deadline = 0;
	clock_interval_to_deadline(50, kMillisecondScale, &deadline);
	for (uint32_t i = 0; ; i++) {
		uint32_t ist = sweet_mdp_rd(M2_INTR_STATUS);
		uint32_t rem = sweet_mdp_rd(c + M2_CTL_FLUSH);
		if ((ist & M2_INTR_WB2_DONE) != 0 && rem == 0) {
			done = true;
			break;
		}
		if (mach_absolute_time() >= deadline) {
			break;
		}
		if (i < 30u) {
			IODelay(10);
		} else {
			IOSleep(1);
		}
	}
	if (done) {
		sweet_mdp_wr(M2_INTR_CLEAR, M2_INTR_WB2_DONE);
		m2_cdm_was_active = dstYuv;
		__asm__ volatile ("dsb sy" ::: "memory");
	} else {
		__atomic_fetch_add(&m2_st.hw_timeouts, 1, __ATOMIC_RELAXED);
		IOLog("SWEET M2: WB2_DONE timeout! ctl1_flush=%#x intr=%#x faults=%u (%ux%u->%ux%u dstYuv=%d prevCdm=%d)\n",
		    sweet_mdp_rd(c + M2_CTL_FLUSH), sweet_mdp_rd(M2_INTR_STATUS), sweet_mdpmmu_faults(),
		    srcCropW, srcCropH, dstW, dstH, dstYuv ? 1 : 0, m2_cdm_was_active ? 1 : 0);
		/* Reset CTL1 so one hung transfer cannot wedge subsequent WB2 frames */
		sweet_mdp_wr(c + M2_CTL_SW_RESET, 1u);
		for (uint32_t i = 0; i < 200 && (sweet_mdp_rd(c + M2_CTL_SW_RESET) & 1u); i++) {
			IODelay(10);
		}
		m2_cdm_was_active = true;
	}
	return done;
}

/* ---- BorderFill helper (CPU fill for narrow letterbox/pillarbox regions outside dstRect) ---- */
static void
m2_fill_rect_cpu(uint8_t *base, const struct m2_surf_geom *dg,
    uint32_t rx, uint32_t ry, uint32_t rw, uint32_t rh,
    uint8_t rY, uint8_t gCb, uint8_t bCr, uint8_t a)
{
	if (rw == 0 || rh == 0 || rx >= dg->w || ry >= dg->h) {
		return;
	}
	if (rx + rw > dg->w) {
		rw = dg->w - rx;
	}
	if (ry + rh > dg->h) {
		rh = dg->h - ry;
	}
	if (dg->isRgb32) {
		uint32_t px;
		if (dg->fmt == FOURCC_BGRA) {
			px = ((uint32_t)a << 24) | ((uint32_t)rY << 16) | ((uint32_t)gCb << 8) | bCr;
		} else if (dg->fmt == FOURCC_RGBA) {
			px = ((uint32_t)a << 24) | ((uint32_t)bCr << 16) | ((uint32_t)gCb << 8) | rY;
		} else if (dg->fmt == FOURCC_ABGR) {
			px = ((uint32_t)rY << 24) | ((uint32_t)gCb << 16) | ((uint32_t)bCr << 8) | a;
		} else {
			px = ((uint32_t)bCr << 24) | ((uint32_t)gCb << 16) | ((uint32_t)rY << 8) | a;
		}
		for (uint32_t y = ry; y < ry + rh; y++) {
			uint32_t *row = (uint32_t *)(base + dg->off0 + y * dg->stride0) + rx;
			for (uint32_t x = 0; x < rw; x++) {
				row[x] = px;
			}
		}
	} else if (dg->isP010) {
		uint16_t y16 = (uint16_t)rY << 8;
		uint16_t cb16 = (uint16_t)gCb << 8;
		uint16_t cr16 = (uint16_t)bCr << 8;
		for (uint32_t y = ry; y < ry + rh; y++) {
			uint16_t *row = (uint16_t *)(base + dg->off0 + y * dg->stride0) + rx;
			for (uint32_t x = 0; x < rw; x++) {
				row[x] = y16;
			}
		}
		uint32_t cy0 = ry >> 1, cy1 = (ry + rh + 1u) >> 1;
		uint32_t cx0 = rx & ~1u, cx1 = (rx + rw + 1u) & ~1u;
		if (cy1 > dg->h1) {
			cy1 = dg->h1;
		}
		uint32_t maxCx = dg->stride1 >> 1;
		if (cx1 > maxCx) {
			cx1 = maxCx;
		}
		for (uint32_t cy = cy0; cy < cy1; cy++) {
			uint16_t *uv = (uint16_t *)(base + dg->off1 + cy * dg->stride1);
			for (uint32_t cx = cx0; cx + 1u < cx1; cx += 2u) {
				uv[cx + 0] = cb16;
				uv[cx + 1] = cr16;
			}
		}
	} else if (dg->isNv12) {
		for (uint32_t y = ry; y < ry + rh; y++) {
			memset(base + dg->off0 + y * dg->stride0 + rx, rY, rw);
		}
		uint32_t cy0 = ry >> 1, cy1 = (ry + rh + 1u) >> 1;
		uint32_t cx0 = rx & ~1u, cx1 = (rx + rw + 1u) & ~1u;
		if (cy1 > dg->h1) {
			cy1 = dg->h1;
		}
		if (cx1 > dg->stride1) {
			cx1 = dg->stride1;
		}
		for (uint32_t cy = cy0; cy < cy1; cy++) {
			uint8_t *uv = base + dg->off1 + cy * dg->stride1;
			for (uint32_t cx = cx0; cx < cx1; cx += 2u) {
				uv[cx + 0] = gCb;
				uv[cx + 1] = bCr;
			}
		}
	} else if (dg->fmt == FOURCC_L008) {
		for (uint32_t y = ry; y < ry + rh; y++) {
			memset(base + dg->off0 + y * dg->stride0 + rx, rY, rw);
		}
	}
}

static void
m2_apply_border_fill(uint8_t *dstBase, const struct m2_surf_geom *dg, const struct m2_transform_req *req,
    uint32_t dstX, uint32_t dstY, uint32_t dstW, uint32_t dstH)
{
	bool doBorder = (req->options & M2_OPT_BORDER_FILL) != 0;
	bool doZero = (req->options & M2_OPT_ZERO_FILL) != 0;
	if (!doBorder && !doZero) {
		return;
	}
	if (!doBorder && dstX == 0 && dstY == 0 && dstW == dg->w && dstH == dg->h) {
		return; /* ZeroFill outside dstRect is a no-op when dstRect covers full surface */
	}
	uint32_t bx = doBorder ? req->borderX : 0u;
	uint32_t by = doBorder ? req->borderY : 0u;
	uint32_t bw = doBorder ? req->borderW : dg->w;
	uint32_t bh = doBorder ? req->borderH : dg->h;
	if (bw == 0 || bh == 0) {
		bx = 0;
		by = 0;
		bw = dg->w;
		bh = dg->h;
	}
	uint8_t rY = doBorder ? (uint8_t)(req->borderRedY & 0xffu) : (dg->isNv12 ? 16u : 0u);
	uint8_t gCb = doBorder ? (uint8_t)(req->borderGreenCb & 0xffu) : (dg->isNv12 ? 128u : 0u);
	uint8_t bCr = doBorder ? (uint8_t)(req->borderBlueCr & 0xffu) : (dg->isNv12 ? 128u : 0u);
	uint8_t a = doBorder ? (uint8_t)(req->borderAlpha & 0xffu) : 0u;
	if (dstY > by) {
		m2_fill_rect_cpu(dstBase, dg, bx, by, bw, dstY - by, rY, gCb, bCr, a);
	}
	if (by + bh > dstY + dstH) {
		m2_fill_rect_cpu(dstBase, dg, bx, dstY + dstH, bw, (by + bh) - (dstY + dstH), rY, gCb, bCr, a);
	}
	if (dstX > bx) {
		m2_fill_rect_cpu(dstBase, dg, bx, dstY, dstX - bx, dstH, rY, gCb, bCr, a);
	}
	if (bx + bw > dstX + dstW) {
		m2_fill_rect_cpu(dstBase, dg, dstX + dstW, dstY, (bx + bw) - (dstX + dstW), dstH, rY, gCb, bCr, a);
	}
}

/* ---- Hardware Fast Path Orchestrator (handles striping for >1920 px width) ---- */
#define M2_MAX_STRIPE_W         1920u

static bool
m2_try_hw(SweetSurface *src, const struct m2_surf_geom *sg,
    SweetSurface *dst, const struct m2_surf_geom *dg,
    const struct m2_transform_req *req,
    uint64_t srcX16, uint64_t srcY16, uint64_t srcW16, uint64_t srcH16,
    uint32_t dstX, uint32_t dstY, uint32_t dstW, uint32_t dstH)
{
	if ((sweet_m2_mode & 3) != 1) {
		return false;
	}
	if (src->id == dst->id || src->memory == dst->memory) {
		__atomic_fetch_add(&m2_st.fb_opts, 1, __ATOMIC_RELAXED);
		return false;
	}
	if (src->ubwcLive || dst->ubwcLive) {
		__atomic_fetch_add(&m2_st.fb_fmt, 1, __ATOMIC_RELAXED);
		return false;
	}
	if ((req->options & (M2_OPT_FLIP_H | M2_OPT_FLIP_V | M2_OPT_ROT_MASK | M2_OPT_WRITE_ONLY)) != 0) {
		__atomic_fetch_add(&m2_st.fb_opts, 1, __ATOMIC_RELAXED);
		return false;
	}
	if ((!sg->isRgb32 && !sg->isNv12) || (!dg->isRgb32 && (!dg->isNv12 || dg->isP010))) {
		__atomic_fetch_add(&m2_st.fb_fmt, 1, __ATOMIC_RELAXED);
		return false;
	}
	uint32_t srcWInt = (uint32_t)((srcW16 + 0x8000ULL) >> 16);
	uint32_t srcHInt = (uint32_t)((srcH16 + 0x8000ULL) >> 16);
	if (srcWInt < 16u || srcHInt < 16u || dstW < 16u || dstH < 16u) {
		__atomic_fetch_add(&m2_st.fb_geom, 1, __ATOMIC_RELAXED);
		return false;
	}
	if (dg->isNv12 && ((dstX & 1u) || (dstY & 1u) || (dstW & 1u) || (dstH & 1u))) {
		__atomic_fetch_add(&m2_st.fb_geom, 1, __ATOMIC_RELAXED);
		return false;
	}
	if ((uint64_t)dstW * 4ULL < srcWInt || (uint64_t)dstH * 4ULL < srcHInt ||
	    (uint64_t)srcWInt * 16ULL < dstW || (uint64_t)srcHInt * 16ULL < dstH) {
		__atomic_fetch_add(&m2_st.fb_geom, 1, __ATOMIC_RELAXED);
		return false;
	}
	if (srcHInt > 8192u || dstH > 8192u) {
		__atomic_fetch_add(&m2_st.fb_geom, 1, __ATOMIC_RELAXED);
		return false;
	}

	/* Acquire MDP SMMU IOVAs outside HW lock (pinning may sleep) */
	uint32_t srcIova = 0, dstIova = 0;
	int srcSlot = -1, dstSlot = -1;
	if (src->scanSlot != 0 && src->scanPA != 0 && src->scanPA < 0x100000000ULL) {
		srcIova = (uint32_t)src->scanPA;
	} else {
		if (sweet_mdpmmu_acquire(src->id, (uint64_t)(uintptr_t)src->memory, &srcIova, &srcSlot) != 0) {
			__atomic_fetch_add(&m2_st.fb_mmu, 1, __ATOMIC_RELAXED);
			return false;
		}
	}
	/* Always map dst RW via dynamic CB2 slot (scanSlot PAs are mapped RO!). */
	if (sweet_mdpmmu_acquire_rw(dst->id, (uint64_t)(uintptr_t)dst->memory, &dstIova, &dstSlot) != 0) {
		if (srcSlot >= 0) {
			sweet_mdpmmu_release(srcSlot);
		}
		__atomic_fetch_add(&m2_st.fb_mmu, 1, __ATOMIC_RELAXED);
		return false;
	}

	/* Wait for any in-flight GPU writes and synchronize CPU caches */
	m2_wait_gpu_fence(src);
	m2_wait_gpu_fence(dst);
	if (__atomic_exchange_n(&src->cohClean, 1, __ATOMIC_ACQ_REL) == 0) {
		m2_clean_surface_poc(src);
	}
	if (__atomic_exchange_n(&dst->cohClean, 1, __ATOMIC_ACQ_REL) == 0) {
		m2_flush_surface_poc(dst);
	}

	uint64_t t0 = mach_absolute_time();
	IOLockLock(sweet_m2_hw_lock);

	/* Ensure MDSS is alive and VIG1 is NOT staged on CTL0 (live panel or display-off splash) */
	uint32_t mdssRev = sweet_mdp_rd(0x0000u);
	uint32_t ctl0L0 = sweet_mdp_rd(M2_CTL(0) + M2_CTL_LAYER(0));
	uint32_t ctl0L1 = sweet_mdp_rd(M2_CTL(0) + M2_CTL_LAYER(1));
	if (mdssRev == 0u || mdssRev == 0xffffffffu || (((ctl0L0 | ctl0L1) & (7u << 3)) != 0)) {
		IOLockUnlock(sweet_m2_hw_lock);
		if (dstSlot >= 0) {
			sweet_mdpmmu_release(dstSlot);
		}
		if (srcSlot >= 0) {
			sweet_mdpmmu_release(srcSlot);
		}
		__atomic_fetch_add(&m2_st.fb_vig1_busy, 1, __ATOMIC_RELAXED);
		return false;
	}

	enum m2_csc_kind srcCsc = sg->isNv12 ? m2_pick_csc(sg->fmt, sg->w, sg->h, src) : CSC_709_LIM;
	enum m2_csc_kind dstCsc = dg->isNv12 ? m2_pick_csc(dg->fmt, dg->w, dg->h, dst) : CSC_601_LIM;
	uint8_t alphaVal = (req->options & M2_OPT_ALPHA_OVERRIDE) ? (uint8_t)(req->alphaOverride & 0xffu) : 0xffu;
	bool nearest = (req->options & M2_OPT_NEAREST) != 0;

	/* Exact vertical QSEED3LITE step & init phase */
	uint64_t stepY64 = ((srcH16 << 5) + (dstH >> 1)) / dstH;
	uint32_t srcYInt = (uint32_t)(srcY16 >> 16);
	uint32_t srcYFrac = (uint32_t)(srcY16 & 0xffffULL);
	if (sg->isNv12 && (srcYInt & 1u)) {
		srcYInt &= ~1u;
		srcYFrac += 0x10000u;
	}
	uint32_t srcCropH = (uint32_t)(((uint64_t)srcYFrac + srcH16 + 0xffffULL) >> 16);
	if (srcYInt + srcCropH > sg->h) {
		srcCropH = sg->h - srcYInt;
	}
	if (sg->isNv12) {
		srcCropH = (srcCropH + 1u) & ~1u;
		if (srcYInt + srcCropH > sg->h) {
			srcCropH = (sg->h - srcYInt) & ~1u;
		}
	}
	int32_t initY = (int32_t)(srcYFrac << 5);

	/* Exact horizontal step (Q21) */
	uint64_t stepX64 = ((srcW16 << 5) + (dstW >> 1)) / dstW;

	/* Horizontal striping when srcCropW or dstW > M2_MAX_STRIPE_W */
	uint32_t maxStripeDstW = M2_MAX_STRIPE_W;
	uint32_t maxDstForSrcLimit = (uint32_t)(((uint64_t)M2_MAX_STRIPE_W << 21) / (stepX64 ? stepX64 : 1ULL));
	if (maxDstForSrcLimit < maxStripeDstW) {
		maxStripeDstW = maxDstForSrcLimit;
	}
	maxStripeDstW &= ~1u;
	if (maxStripeDstW < 16u) {
		maxStripeDstW = 16u;
	}

	bool allOk = true;
	uint32_t stripes = 0;
	for (uint32_t dx = 0; dx < dstW && allOk;) {
		uint32_t sdw = dstW - dx;
		if (sdw > maxStripeDstW) {
			sdw = maxStripeDstW;
			if (dstW - (dx + sdw) < 16u) {
				sdw = ((dstW - dx) >> 1) & ~1u;
			}
		}
		uint64_t sX16 = srcX16 + ((uint64_t)dx * srcW16) / dstW;
		uint64_t sW16 = ((uint64_t)sdw * srcW16 + dstW - 1u) / dstW;
		uint32_t sXInt = (uint32_t)(sX16 >> 16);
		uint32_t sXFrac = (uint32_t)(sX16 & 0xffffULL);
		if (sg->isNv12 && (sXInt & 1u)) {
			sXInt &= ~1u;
			sXFrac += 0x10000u;
		}
		uint32_t sCropW = (uint32_t)(((uint64_t)sXFrac + sW16 + 0xffffULL) >> 16);
		if (sCropW < 16u) {
			sCropW = 16u;
		}
		if (sXInt + sCropW > sg->w) {
			sCropW = sg->w - sXInt;
		}
		if (sg->isNv12) {
			sCropW = (sCropW + 1u) & ~1u;
			if (sXInt + sCropW > sg->w) {
				sCropW = (sg->w - sXInt) & ~1u;
			}
		}
		if (sCropW < 16u || srcCropH < 16u) {
			allOk = false;
			break;
		}
		int32_t initX = (int32_t)(sXFrac << 5);
		allOk = m2_hw_run_stripe(srcIova, sg, sXInt, srcYInt, sCropW, srcCropH,
		    initX, initY, (uint32_t)stepX64, (uint32_t)stepY64,
		    dstIova, dg, dstX + dx, dstY, sdw, dstH,
		    srcCsc, dstCsc, alphaVal, nearest);
		stripes++;
		dx += sdw;
	}

	IOLockUnlock(sweet_m2_hw_lock);

	if (dstSlot >= 0) {
		sweet_mdpmmu_release(dstSlot);
	}
	if (srcSlot >= 0) {
		sweet_mdpmmu_release(srcSlot);
	}

	if (!allOk) {
		return false;
	}

	m2_flush_surface_poc(dst);

	if ((req->options & (M2_OPT_BORDER_FILL | M2_OPT_ZERO_FILL)) != 0 && ((req->options & M2_OPT_BORDER_FILL) || dstX != 0 || dstY != 0 || dstW != dg->w || dstH != dg->h)) {
		uint8_t *dstVa = (uint8_t *)dst->kernelAddress();
		if (dstVa != NULL) {
			m2_apply_border_fill(dstVa, dg, req, dstX, dstY, dstW, dstH);
			m2_flush_surface_poc(dst);
		}
	}
	__atomic_store_n(&dst->cohClean, 1, __ATOMIC_RELEASE);

	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	uint64_t us = ns / 1000ULL;
	__atomic_fetch_add(&m2_st.hw_calls, 1, __ATOMIC_RELAXED);
	__atomic_fetch_add(&m2_st.hw_stripes, stripes, __ATOMIC_RELAXED);
	__atomic_fetch_add(&m2_st.hw_us_total, us, __ATOMIC_RELAXED);
	uint64_t prevMax = __atomic_load_n(&m2_st.hw_us_max, __ATOMIC_RELAXED);
	while (us > prevMax && !__atomic_compare_exchange_n(&m2_st.hw_us_max, &prevMax, us, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
	}
	return true;
}

/* ---- Safe In-Driver Fixed-Point CPU Fallback (never hard-fails on exotic formats/transforms) ---- */
static inline uint8_t
m2_clamp8(int32_t v)
{
	return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
}

static inline void
m2_yuv_to_rgb(int32_t Y, int32_t Cb, int32_t Cr, enum m2_csc_kind kind, uint8_t *r, uint8_t *g, uint8_t *b)
{
	int32_t c = (kind == CSC_601_FULL || kind == CSC_709_FULL || kind == CSC_2020_FULL) ? Y : (Y - 16);
	int32_t d = Cb - 128;
	int32_t e = Cr - 128;
	int32_t rr, gg, bb;
	switch (kind) {
	case CSC_601_FULL:
		rr = (256 * c + 359 * e + 128) >> 8;
		gg = (256 * c - 88 * d - 183 * e + 128) >> 8;
		bb = (256 * c + 454 * d + 128) >> 8;
		break;
	case CSC_709_FULL:
		rr = (256 * c + 403 * e + 128) >> 8;
		gg = (256 * c - 48 * d - 120 * e + 128) >> 8;
		bb = (256 * c + 475 * d + 128) >> 8;
		break;
	case CSC_2020_FULL:
		rr = (256 * c + 377 * e + 128) >> 8;
		gg = (256 * c - 42 * d - 146 * e + 128) >> 8;
		bb = (256 * c + 482 * d + 128) >> 8;
		break;
	case CSC_2020_LIM:
		rr = (298 * c + 430 * e + 128) >> 8;
		gg = (298 * c - 48 * d - 167 * e + 128) >> 8;
		bb = (298 * c + 548 * d + 128) >> 8;
		break;
	case CSC_709_LIM:
		rr = (298 * c + 459 * e + 128) >> 8;
		gg = (298 * c - 55 * d - 136 * e + 128) >> 8;
		bb = (298 * c + 541 * d + 128) >> 8;
		break;
	default: /* CSC_601_LIM */
		rr = (298 * c + 409 * e + 128) >> 8;
		gg = (298 * c - 100 * d - 208 * e + 128) >> 8;
		bb = (298 * c + 516 * d + 128) >> 8;
		break;
	}
	*r = m2_clamp8(rr);
	*g = m2_clamp8(gg);
	*b = m2_clamp8(bb);
}

static inline void
m2_rgb_to_yuv(uint8_t R, uint8_t G, uint8_t B, enum m2_csc_kind kind, uint8_t *y, uint8_t *cb, uint8_t *cr)
{
	int32_t yy, u, v;
	switch (kind) {
	case CSC_601_FULL:
		yy = (77 * R + 150 * G + 29 * B + 128) >> 8;
		u  = ((-43 * R - 85 * G + 128 * B + 128) >> 8) + 128;
		v  = ((128 * R - 107 * G - 21 * B + 128) >> 8) + 128;
		break;
	case CSC_709_FULL:
		yy = (54 * R + 183 * G + 18 * B + 128) >> 8;
		u  = ((-29 * R - 99 * G + 128 * B + 128) >> 8) + 128;
		v  = ((128 * R - 116 * G - 12 * B + 128) >> 8) + 128;
		break;
	case CSC_709_LIM:
		yy = ((47 * R + 157 * G + 16 * B + 128) >> 8) + 16;
		u  = ((-26 * R - 87 * G + 112 * B + 128) >> 8) + 128;
		v  = ((112 * R - 102 * G - 10 * B + 128) >> 8) + 128;
		break;
	default: /* CSC_601_LIM */
		yy = ((66 * R + 129 * G + 25 * B + 128) >> 8) + 16;
		u  = ((-38 * R - 74 * G + 112 * B + 128) >> 8) + 128;
		v  = ((112 * R - 94 * G - 18 * B + 128) >> 8) + 128;
		break;
	}
	*y = m2_clamp8(yy);
	*cb = m2_clamp8(u);
	*cr = m2_clamp8(v);
}

/*
 * Full 10-bit YCbCr -> 8-bit non-linear RGB CSC (matches VIG1 CSC_10BIT without double HDR
 * tone-mapping; IOSurfaceAcceleratorCapabilitiesHDR=0 so VTPixelTransfer runs PQ/HLG->SDR itself).
 */
static inline void
m2_yuv10_to_rgb8(int32_t y10, int32_t cb10, int32_t cr10, enum m2_csc_kind csc,
    uint8_t *rOut, uint8_t *gOut, uint8_t *bOut)
{
	bool isFull = (csc == CSC_601_FULL || csc == CSC_709_FULL || csc == CSC_2020_FULL);
	int32_t c = isFull ? ((y10 << 10) + 512) : (1196 * (y10 - 64) + 512);
	int32_t d = cb10 - 512;
	int32_t e = cr10 - 512;
	int32_t r10, g10, b10;
	switch (csc) {
	case CSC_2020_FULL:
		r10 = (c + 1510 * e) >> 10;
		g10 = (c - 169 * d - 585 * e) >> 10;
		b10 = (c + 1927 * d) >> 10;
		break;
	case CSC_2020_LIM:
		r10 = (c + 1724 * e) >> 10;
		g10 = (c - 192 * d - 668 * e) >> 10;
		b10 = (c + 2199 * d) >> 10;
		break;
	case CSC_709_FULL:
		r10 = (c + 1613 * e) >> 10;
		g10 = (c - 192 * d - 479 * e) >> 10;
		b10 = (c + 1900 * d) >> 10;
		break;
	case CSC_709_LIM:
		r10 = (c + 1839 * e) >> 10;
		g10 = (c - 219 * d - 547 * e) >> 10;
		b10 = (c + 2169 * d) >> 10;
		break;
	case CSC_601_FULL:
		r10 = (c + 1436 * e) >> 10;
		g10 = (c - 352 * d - 731 * e) >> 10;
		b10 = (c + 1815 * d) >> 10;
		break;
	default: /* CSC_601_LIM */
		r10 = (c + 1639 * e) >> 10;
		g10 = (c - 402 * d - 835 * e) >> 10;
		b10 = (c + 2070 * d) >> 10;
		break;
	}
	*rOut = m2_clamp8((r10 + 2) >> 2);
	*gOut = m2_clamp8((g10 + 2) >> 2);
	*bOut = m2_clamp8((b10 + 2) >> 2);
}

static inline void
m2_sample_src(const uint8_t *base, const struct m2_surf_geom *sg, uint32_t sx, uint32_t sy,
    enum m2_csc_kind csc, uint8_t *r, uint8_t *g, uint8_t *b, uint8_t *a)
{
	if (sx >= sg->w) {
		sx = sg->w - 1u;
	}
	if (sy >= sg->h) {
		sy = sg->h - 1u;
	}
	if (sg->isRgb32) {
		uint32_t px = *(const uint32_t *)(base + sg->off0 + sy * sg->stride0 + sx * 4u);
		if (sg->fmt == FOURCC_BGRA) {
			*b = (uint8_t)(px & 0xffu);
			*g = (uint8_t)((px >> 8) & 0xffu);
			*r = (uint8_t)((px >> 16) & 0xffu);
			*a = (uint8_t)((px >> 24) & 0xffu);
		} else if (sg->fmt == FOURCC_RGBA) {
			*r = (uint8_t)(px & 0xffu);
			*g = (uint8_t)((px >> 8) & 0xffu);
			*b = (uint8_t)((px >> 16) & 0xffu);
			*a = (uint8_t)((px >> 24) & 0xffu);
		} else if (sg->fmt == FOURCC_ABGR) {
			*a = (uint8_t)(px & 0xffu);
			*b = (uint8_t)((px >> 8) & 0xffu);
			*g = (uint8_t)((px >> 16) & 0xffu);
			*r = (uint8_t)((px >> 24) & 0xffu);
		} else {
			*a = (uint8_t)(px & 0xffu);
			*r = (uint8_t)((px >> 8) & 0xffu);
			*g = (uint8_t)((px >> 16) & 0xffu);
			*b = (uint8_t)((px >> 24) & 0xffu);
		}
		return;
	}
	*a = 0xffu;
	if (sg->isP010) {
		uint16_t y16 = *(const uint16_t *)(base + sg->off0 + sy * sg->stride0 + sx * 2u);
		const uint16_t *uv16 = (const uint16_t *)(base + sg->off1 + (sy >> 1) * sg->stride1 + (sx & ~1u) * 2u);
		m2_yuv10_to_rgb8((int32_t)(y16 >> 6), (int32_t)(uv16[0] >> 6), (int32_t)(uv16[1] >> 6), csc, r, g, b);
	} else if (sg->isNv12) {
		uint8_t Y = base[sg->off0 + sy * sg->stride0 + sx];
		uint32_t uvOff = sg->off1 + (sy >> 1) * sg->stride1 + (sx & ~1u);
		m2_yuv_to_rgb(Y, base[uvOff], base[uvOff + 1], csc, r, g, b);
	} else if (sg->fmt == FOURCC_422V || sg->fmt == FOURCC_422F) {
		uint8_t Y = base[sg->off0 + sy * sg->stride0 + sx];
		uint32_t uvOff = sg->off1 + sy * sg->stride1 + (sx & ~1u);
		m2_yuv_to_rgb(Y, base[uvOff], base[uvOff + 1], csc, r, g, b);
	} else if (sg->fmt == FOURCC_2VUY) {
		const uint8_t *p = base + sg->off0 + sy * sg->stride0 + (sx & ~1u) * 2u;
		uint8_t Y = (sx & 1u) ? p[3] : p[1];
		m2_yuv_to_rgb(Y, p[0], p[2], csc, r, g, b);
	} else if (sg->fmt == FOURCC_YUVS) {
		const uint8_t *p = base + sg->off0 + sy * sg->stride0 + (sx & ~1u) * 2u;
		uint8_t Y = (sx & 1u) ? p[2] : p[0];
		m2_yuv_to_rgb(Y, p[1], p[3], csc, r, g, b);
	} else if (sg->fmt == FOURCC_L008) {
		uint8_t Y = base[sg->off0 + sy * sg->stride0 + sx];
		*r = *g = *b = Y;
	} else {
		*r = *g = *b = 0;
	}
}

static IOReturn
m2_cpu_fallback(SweetSurface *src, const struct m2_surf_geom *sg,
    SweetSurface *dst, const struct m2_surf_geom *dg,
    const struct m2_transform_req *req,
    uint64_t srcX16, uint64_t srcY16, uint64_t srcW16, uint64_t srcH16,
    uint32_t dstX, uint32_t dstY, uint32_t dstW, uint32_t dstH)
{
	uint64_t t0 = mach_absolute_time();
	m2_wait_gpu_fence(src);
	m2_wait_gpu_fence(dst);

	uint8_t *dstBase = (uint8_t *)dst->kernelAddress();
	if (dstBase == NULL) {
		return kIOReturnNoMemory;
	}

	if (req->options & M2_OPT_WRITE_ONLY) {
		m2_fill_rect_cpu(dstBase, dg, dstX, dstY, dstW, dstH,
		    (uint8_t)(req->writeOnlyRedY & 0xffu),
		    (uint8_t)(req->writeOnlyGreenCb & 0xffu),
		    (uint8_t)(req->writeOnlyBlueCr & 0xffu),
		    (uint8_t)(req->writeOnlyAlpha & 0xffu));
		m2_flush_surface_poc(dst);
		__atomic_store_n(&dst->cohClean, 1, __ATOMIC_RELEASE);
		__atomic_fetch_add(&m2_st.cpu_calls, 1, __ATOMIC_RELAXED);
		return kIOReturnSuccess;
	}

	const uint8_t *srcBase = (const uint8_t *)src->kernelAddress();
	if (srcBase == NULL) {
		return kIOReturnNoMemory;
	}
	/* Flush/invalidate src if written by GPU or non-coherent DMA (Venus/ISP/WB2). */
	if (__atomic_load_n(&src->cohWriteFence, __ATOMIC_ACQUIRE) != 0 ||
	    __atomic_load_n(&src->cohClean, __ATOMIC_ACQUIRE) != 0) {
		m2_flush_surface_poc(src);
	}

	enum m2_csc_kind srcCsc = m2_pick_csc(sg->fmt, sg->w, sg->h, src);
	enum m2_csc_kind dstCsc = m2_pick_csc(dg->fmt, dg->w, dg->h, dst);
	bool alphaOvr = (req->options & M2_OPT_ALPHA_OVERRIDE) != 0;
	uint8_t alphaVal = (uint8_t)(req->alphaOverride & 0xffu);
	bool flipV = (req->options & M2_OPT_FLIP_V) != 0;
	bool flipH = (req->options & M2_OPT_FLIP_H) != 0;
	bool rot90 = (req->options & (1ULL << 2)) != 0; /* 0x4 = CW90; 0x7 = CCW90 (CW90 + flipH + flipV) */

	/* Fast lossless 16-bit direct plane copy/scale/transpose for P010 -> P010 */
	uint32_t sxi = (uint32_t)(srcX16 >> 16), syi = (uint32_t)(srcY16 >> 16);
	uint32_t swi = (uint32_t)(srcW16 >> 16), shi = (uint32_t)(srcH16 >> 16);

	/* GPU-23: 'w30r' -> 'w30r' moved bit for bit: 1:1 copy, flips, 90-degree turns (16x16 tiles); nothing else */
	if (sg->isRaw32 || dg->isRaw32) {
		bool exact = sg->isRaw32 && dg->isRaw32 && sg->fmt == dg->fmt && !alphaOvr &&
		    (srcX16 & 0xffffULL) == 0 && (srcY16 & 0xffffULL) == 0 &&
		    (srcW16 & 0xffffULL) == 0 && (srcH16 & 0xffffULL) == 0 &&
		    ((rot90 && swi == dstH && shi == dstW) || (!rot90 && swi == dstW && shi == dstH)) &&
		    sxi + swi <= sg->w && syi + shi <= sg->h;
		if (!exact) {
			__atomic_fetch_add(&m2_st.fb_fmt, 1, __ATOMIC_RELAXED);
			return kIOReturnUnsupported;
		}
		const uint8_t *s0 = srcBase + sg->off0;
		uint8_t *d0 = dstBase + dg->off0;
		for (uint32_t ty = 0; ty < dstH; ty += 16u) {
			uint32_t ey = ty + 16u < dstH ? ty + 16u : dstH;
			for (uint32_t tx = 0; tx < dstW; tx += 16u) {
				uint32_t ex = tx + 16u < dstW ? tx + 16u : dstW;
				for (uint32_t dy = ty; dy < ey; dy++) {
					uint32_t uy = flipV ? (dstH - 1u - dy) : dy;
					uint32_t *drow = (uint32_t *)(d0 + (uint64_t)(dstY + dy) * dg->stride0) + dstX;
					for (uint32_t dx = tx; dx < ex; dx++) {
						uint32_t ux = flipH ? (dstW - 1u - dx) : dx;
						uint32_t sx = rot90 ? sxi + uy : sxi + ux;
						uint32_t sy = rot90 ? syi + (dstW - 1u - ux) : syi + uy;
						drow[dx] = *((const uint32_t *)(s0 + (uint64_t)sy * sg->stride0) + sx);
					}
				}
			}
		}
		m2_flush_surface_poc(dst);
		__atomic_store_n(&dst->cohClean, 1, __ATOMIC_RELEASE);
		if (__atomic_load_n(&src->edrLayer, __ATOMIC_ACQUIRE) == 1) {
			__atomic_store_n(&dst->edrLayer, 1, __ATOMIC_RELEASE);     /* the turned HDR frame stays HDR for the display */
		}
		uint64_t ns = 0;
		absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
		__atomic_fetch_add(&m2_st.cpu_calls, 1, __ATOMIC_RELAXED);
		__atomic_fetch_add(&m2_st.cpu_us_total, ns / 1000ULL, __ATOMIC_RELAXED);
		return kIOReturnSuccess;
	}
	if (sg->isP010 && dg->isP010 && sg->fmt == dg->fmt) {
		const uint8_t *sy0 = srcBase + sg->off0;
		uint8_t *dy0 = dstBase + dg->off0;
		const uint8_t *suv0 = srcBase + sg->off1;
		uint8_t *duv0 = dstBase + dg->off1;
		uint32_t ssy = sg->stride0, dsy = dg->stride0;
		uint32_t ssuv = sg->stride1, dsuv = dg->stride1;
		bool exact1to1 = ((srcX16 & 0xffffULL) == 0 && (srcY16 & 0xffffULL) == 0 &&
		    (srcW16 & 0xffffULL) == 0 && (srcH16 & 0xffffULL) == 0 &&
		    ((rot90 && swi == dstH && shi == dstW) || (!rot90 && swi == dstW && shi == dstH)) &&
		    ((sxi | syi | dstX | dstY | dstW | dstH) & 1u) == 0u &&
		    sxi + swi <= sg->w && syi + shi <= sg->h);
		if (exact1to1 && !rot90) {
			for (uint32_t dy = 0; dy < dstH; dy++) {
				uint32_t sy = syi + (flipV ? (dstH - 1u - dy) : dy);
				const uint16_t *srow = (const uint16_t *)(sy0 + sy * ssy) + sxi;
				uint16_t *drow = (uint16_t *)(dy0 + (dstY + dy) * dsy) + dstX;
				if (!flipH) {
					memcpy(drow, srow, (size_t)dstW * 2u);
				} else {
					for (uint32_t dx = 0; dx < dstW; dx++) {
						drow[dx] = srow[dstW - 1u - dx];
					}
				}
			}
			uint32_t cdw = dstW >> 1, cdh = dstH >> 1;
			uint32_t csxi = sxi >> 1, csyi = syi >> 1, cdx0 = dstX >> 1, cdy0 = dstY >> 1;
			for (uint32_t dy = 0; dy < cdh; dy++) {
				uint32_t sy = csyi + (flipV ? (cdh - 1u - dy) : dy);
				const uint32_t *srow = (const uint32_t *)(suv0 + sy * ssuv) + csxi;
				uint32_t *drow = (uint32_t *)(duv0 + (cdy0 + dy) * dsuv) + cdx0;
				if (!flipH) {
					memcpy(drow, srow, (size_t)cdw * 4u);
				} else {
					for (uint32_t dx = 0; dx < cdw; dx++) {
						drow[dx] = srow[cdw - 1u - dx];
					}
				}
			}
		} else {
			uint64_t stepU = rot90 ? (srcH16 / dstW) : (srcW16 / dstW);
			uint64_t stepV = rot90 ? (srcW16 / dstH) : (srcH16 / dstH);
			uint32_t maxSx = sg->w - 1u, maxSy = sg->h - 1u;
			uint32_t maxCpx = (sg->w >> 1) > 0 ? ((sg->w >> 1) - 1u) : 0u;
			uint32_t maxCpy = (sg->h >> 1) > 0 ? ((sg->h >> 1) - 1u) : 0u;
			for (uint32_t dy = 0; dy < dstH; dy++) {
				uint32_t uy = flipV ? (dstH - 1u - dy) : dy;
				uint64_t rowCoord = (rot90 ? srcX16 : srcY16) + (uint64_t)uy * stepV;
				uint16_t *drow = (uint16_t *)(dy0 + (dstY + dy) * dsy) + dstX;
				uint32_t *duvRow = (uint32_t *)(duv0 + ((dstY + dy) >> 1) * dsuv);
				bool writeUvY = ((dy & 1u) == 0u);
				for (uint32_t dx = 0; dx < dstW; dx++) {
					uint32_t ux = flipH ? (dstW - 1u - dx) : dx;
					uint32_t sx = (uint32_t)((rot90 ? rowCoord : (srcX16 + (uint64_t)ux * stepU)) >> 16);
					uint32_t sy = (uint32_t)((rot90 ? (srcY16 + (uint64_t)(dstW - 1u - ux) * stepU) : rowCoord) >> 16);
					if (sx > maxSx) sx = maxSx;
					if (sy > maxSy) sy = maxSy;
					drow[dx] = ((const uint16_t *)(sy0 + sy * ssy))[sx];
					if (writeUvY && (dx & 1u) == 0u) {
						uint32_t csx = sx >> 1, csy = sy >> 1;
						if (csx > maxCpx) csx = maxCpx;
						if (csy > maxCpy) csy = maxCpy;
						duvRow[(dstX + dx) >> 1] = ((const uint32_t *)(suv0 + csy * ssuv))[csx];
					}
				}
			}
		}
		m2_apply_border_fill(dstBase, dg, req, dstX, dstY, dstW, dstH);
		m2_flush_surface_poc(dst);
		__atomic_store_n(&dst->cohClean, 1, __ATOMIC_RELEASE);
		uint64_t ns = 0;
		absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
		__atomic_fetch_add(&m2_st.cpu_calls, 1, __ATOMIC_RELAXED);
		__atomic_fetch_add(&m2_st.cpu_us_total, ns / 1000ULL, __ATOMIC_RELAXED);
		return kIOReturnSuccess;
	}

	/* Fast cache-tiled direct plane transpose for 1:1 NV12->NV12 rotation/flip (e.g. Camera 30fps preview!) */
	if (sg->isNv12 && !sg->isP010 && dg->isNv12 && !dg->isP010 && sg->fmt == dg->fmt &&
	    (srcX16 & 0xffffULL) == 0 && (srcY16 & 0xffffULL) == 0 &&
	    (srcW16 & 0xffffULL) == 0 && (srcH16 & 0xffffULL) == 0 &&
	    ((rot90 && swi == dstH && shi == dstW) || (!rot90 && swi == dstW && shi == dstH)) &&
	    ((sxi | syi | dstX | dstY | dstW | dstH) & 1u) == 0u &&
	    sxi + swi <= sg->w && syi + shi <= sg->h) {
		const uint8_t *sy0 = srcBase + sg->off0;
		uint8_t *dy0 = dstBase + dg->off0;
		const uint8_t *suv0 = srcBase + sg->off1;
		uint8_t *duv0 = dstBase + dg->off1;
		uint32_t ssy = sg->stride0, dsy = dg->stride0;
		uint32_t ssuv = sg->stride1, dsuv = dg->stride1;
		if (rot90) {
			/* 16x16 tiled Y transpose: dst(dx, dy) = src(sxi + uy, syi + (dstW-1-ux)) */
			for (uint32_t ty = 0; ty < dstH; ty += 16u) {
				uint32_t tyEnd = (ty + 16u < dstH) ? (ty + 16u) : dstH;
				for (uint32_t tx = 0; tx < dstW; tx += 16u) {
					uint32_t txEnd = (tx + 16u < dstW) ? (tx + 16u) : dstW;
					for (uint32_t dy = ty; dy < tyEnd; dy++) {
						uint32_t sx = sxi + (flipV ? (dstH - 1u - dy) : dy);
						uint8_t *drow = dy0 + (dstY + dy) * dsy + dstX;
						for (uint32_t dx = tx; dx < txEnd; dx++) {
							uint32_t sy = syi + (flipH ? dx : (dstW - 1u - dx));
							drow[dx] = sy0[sy * ssy + sx];
						}
					}
				}
			}
			/* 8x8 tiled UV (uint16_t CbCr pair) transpose */
			uint32_t cdw = dstW >> 1, cdh = dstH >> 1;
			uint32_t csxi = sxi >> 1, csyi = syi >> 1, cdx0 = dstX >> 1, cdy0 = dstY >> 1;
			for (uint32_t ty = 0; ty < cdh; ty += 8u) {
				uint32_t tyEnd = (ty + 8u < cdh) ? (ty + 8u) : cdh;
				for (uint32_t tx = 0; tx < cdw; tx += 8u) {
					uint32_t txEnd = (tx + 8u < cdw) ? (tx + 8u) : cdw;
					for (uint32_t dy = ty; dy < tyEnd; dy++) {
						uint32_t sx = csxi + (flipV ? (cdh - 1u - dy) : dy);
						uint16_t *drow = (uint16_t *)(duv0 + (cdy0 + dy) * dsuv) + cdx0;
						for (uint32_t dx = tx; dx < txEnd; dx++) {
							uint32_t sy = csyi + (flipH ? dx : (cdw - 1u - dx));
							drow[dx] = ((const uint16_t *)(suv0 + sy * ssuv))[sx];
						}
					}
				}
			}
		} else {
			/* Direct flipH/flipV/180/copy on Y + UV planes */
			for (uint32_t dy = 0; dy < dstH; dy++) {
				uint32_t sy = syi + (flipV ? (dstH - 1u - dy) : dy);
				const uint8_t *srow = sy0 + sy * ssy + sxi;
				uint8_t *drow = dy0 + (dstY + dy) * dsy + dstX;
				if (!flipH) {
					memcpy(drow, srow, dstW);
				} else {
					for (uint32_t dx = 0; dx < dstW; dx++) {
						drow[dx] = srow[dstW - 1u - dx];
					}
				}
			}
			uint32_t cdw = dstW >> 1, cdh = dstH >> 1;
			uint32_t csxi = sxi >> 1, csyi = syi >> 1, cdx0 = dstX >> 1, cdy0 = dstY >> 1;
			for (uint32_t dy = 0; dy < cdh; dy++) {
				uint32_t sy = csyi + (flipV ? (cdh - 1u - dy) : dy);
				const uint16_t *srow = (const uint16_t *)(suv0 + sy * ssuv) + csxi;
				uint16_t *drow = (uint16_t *)(duv0 + (cdy0 + dy) * dsuv) + cdx0;
				if (!flipH) {
					memcpy(drow, srow, cdw * 2u);
				} else {
					for (uint32_t dx = 0; dx < cdw; dx++) {
						drow[dx] = srow[cdw - 1u - dx];
					}
				}
			}
		}
		m2_apply_border_fill(dstBase, dg, req, dstX, dstY, dstW, dstH);
		m2_flush_surface_poc(dst);
		__atomic_store_n(&dst->cohClean, 1, __ATOMIC_RELEASE);
		uint64_t ns = 0;
		absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
		__atomic_fetch_add(&m2_st.cpu_calls, 1, __ATOMIC_RELAXED);
		__atomic_fetch_add(&m2_st.cpu_us_total, ns / 1000ULL, __ATOMIC_RELAXED);
		return kIOReturnSuccess;
	}

	/* Fast row-hoisted NV12/P010 -> BGRA/RGBA without rotation (e.g. VideoToolbox fallback) */
	if (!rot90 && sg->isNv12 && (dg->fmt == FOURCC_BGRA || dg->fmt == FOURCC_RGBA)) {
		bool isFull = (srcCsc == CSC_601_FULL || srcCsc == CSC_709_FULL || srcCsc == CSC_2020_FULL);
		int32_t cY = isFull ? 256 : 298;
		int32_t yOffC = isFull ? 0 : 16;
		int32_t cRV = (srcCsc == CSC_601_FULL) ? 359 : (srcCsc == CSC_709_FULL) ? 403 :
		    (srcCsc == CSC_2020_FULL) ? 377 : (srcCsc == CSC_2020_LIM) ? 430 :
		    (srcCsc == CSC_709_LIM) ? 459 : 409;
		int32_t cGU = (srcCsc == CSC_601_FULL) ? -88 : (srcCsc == CSC_709_FULL) ? -48 :
		    (srcCsc == CSC_2020_FULL) ? -42 : (srcCsc == CSC_2020_LIM) ? -48 :
		    (srcCsc == CSC_709_LIM) ? -55 : -100;
		int32_t cGV = (srcCsc == CSC_601_FULL) ? -183 : (srcCsc == CSC_709_FULL) ? -120 :
		    (srcCsc == CSC_2020_FULL) ? -146 : (srcCsc == CSC_2020_LIM) ? -167 :
		    (srcCsc == CSC_709_LIM) ? -136 : -208;
		int32_t cBU = (srcCsc == CSC_601_FULL) ? 454 : (srcCsc == CSC_709_FULL) ? 475 :
		    (srcCsc == CSC_2020_FULL) ? 482 : (srcCsc == CSC_2020_LIM) ? 548 :
		    (srcCsc == CSC_709_LIM) ? 541 : 516;
		uint32_t aShift = ((uint32_t)(alphaOvr ? alphaVal : 0xffu)) << 24;
		bool isBgra = (dg->fmt == FOURCC_BGRA);
		bool p010 = sg->isP010;
		uint64_t stepX = srcW16 / dstW;
		uint64_t stepY = srcH16 / dstH;
		const uint8_t *syBase = srcBase + sg->off0;
		const uint8_t *suvBase = srcBase + sg->off1;
		uint32_t maxSx = sg->w - 1u, maxSy = sg->h - 1u;
		for (uint32_t dy = 0; dy < dstH; dy++) {
			uint32_t uy = flipV ? (dstH - 1u - dy) : dy;
			uint32_t sy = (uint32_t)((srcY16 + (uint64_t)uy * stepY) >> 16);
			if (sy > maxSy) sy = maxSy;
			const uint8_t *yRow = syBase + sy * sg->stride0;
			const uint8_t *uvRow = suvBase + (sy >> 1) * sg->stride1;
			uint32_t *dRow = (uint32_t *)(dstBase + dg->off0 + (dstY + dy) * dg->stride0) + dstX;
			int64_t fx = flipH ? (int64_t)(srcX16 + (uint64_t)(dstW - 1u) * stepX) : (int64_t)srcX16;
			int64_t dxStep = flipH ? -(int64_t)stepX : (int64_t)stepX;
			if (p010) {
				for (uint32_t dx = 0; dx < dstW; dx++, fx += dxStep) {
					uint32_t sx = (uint32_t)((uint64_t)fx >> 16);
					if (sx > maxSx) sx = maxSx;
					uint32_t uvx = sx & ~1u;
					uint8_t r, g, b;
					m2_yuv10_to_rgb8(
					    (int32_t)(((const uint16_t *)yRow)[sx] >> 6),
					    (int32_t)(((const uint16_t *)uvRow)[uvx] >> 6),
					    (int32_t)(((const uint16_t *)uvRow)[uvx + 1u] >> 6),
					    srcCsc, &r, &g, &b);
					dRow[dx] = isBgra
					    ? (aShift | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b)
					    : (aShift | ((uint32_t)b << 16) | ((uint32_t)g << 8) | r);
				}
			} else {
				for (uint32_t dx = 0; dx < dstW; dx++, fx += dxStep) {
					uint32_t sx = (uint32_t)((uint64_t)fx >> 16);
					if (sx > maxSx) sx = maxSx;
					uint32_t uvx = sx & ~1u;
					int32_t c = cY * ((int32_t)yRow[sx] - yOffC) + 128;
					int32_t d = (int32_t)uvRow[uvx] - 128;
					int32_t e = (int32_t)uvRow[uvx + 1u] - 128;
					uint8_t r = m2_clamp8((c + cRV * e) >> 8);
					uint8_t g = m2_clamp8((c + cGU * d + cGV * e) >> 8);
					uint8_t b = m2_clamp8((c + cBU * d) >> 8);
					dRow[dx] = isBgra
					    ? (aShift | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b)
					    : (aShift | ((uint32_t)b << 16) | ((uint32_t)g << 8) | r);
				}
			}
		}
		m2_apply_border_fill(dstBase, dg, req, dstX, dstY, dstW, dstH);
		m2_flush_surface_poc(dst);
		__atomic_store_n(&dst->cohClean, 1, __ATOMIC_RELEASE);
		uint64_t ns = 0;
		absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
		__atomic_fetch_add(&m2_st.cpu_calls, 1, __ATOMIC_RELAXED);
		__atomic_fetch_add(&m2_st.cpu_us_total, ns / 1000ULL, __ATOMIC_RELAXED);
		return kIOReturnSuccess;
	}

	/* Precompute 16.16 step increments outside the inner loop (eliminates 2x 64-bit divs/pixel) */
	uint64_t stepU = rot90 ? (srcH16 / dstW) : (srcW16 / dstW);
	uint64_t stepV = rot90 ? (srcW16 / dstH) : (srcH16 / dstH);
	for (uint32_t dy = 0; dy < dstH; dy++) {
		uint32_t uy = flipV ? (dstH - 1u - dy) : dy;
		uint64_t rowCoord = (rot90 ? srcX16 : srcY16) + (uint64_t)uy * stepV;
		for (uint32_t dx = 0; dx < dstW; dx++) {
			uint32_t ux = flipH ? (dstW - 1u - dx) : dx;
			uint64_t fx, fy;
			if (rot90) {
				fx = rowCoord;
				fy = srcY16 + (uint64_t)(dstW - 1u - ux) * stepU;
			} else {
				fx = srcX16 + (uint64_t)ux * stepU;
				fy = rowCoord;
			}
			uint32_t sx = (uint32_t)(fx >> 16);
			uint32_t sy = (uint32_t)(fy >> 16);
			uint8_t r, g, b, a;
			m2_sample_src(srcBase, sg, sx, sy, srcCsc, &r, &g, &b, &a);
			if (alphaOvr) {
				a = alphaVal;
			}

			uint32_t ox = dstX + dx, oy = dstY + dy;
			if (dg->isRgb32) {
				uint32_t px;
				if (dg->fmt == FOURCC_BGRA) {
					px = ((uint32_t)a << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
				} else if (dg->fmt == FOURCC_RGBA) {
					px = ((uint32_t)a << 24) | ((uint32_t)b << 16) | ((uint32_t)g << 8) | r;
				} else if (dg->fmt == FOURCC_ABGR) {
					px = ((uint32_t)r << 24) | ((uint32_t)g << 16) | ((uint32_t)b << 8) | a;
				} else {
					px = ((uint32_t)b << 24) | ((uint32_t)g << 16) | ((uint32_t)r << 8) | a;
				}
				*(uint32_t *)(dstBase + dg->off0 + oy * dg->stride0 + ox * 4u) = px;
			} else if (dg->isP010) {
				uint8_t Y, Cb, Cr;
				m2_rgb_to_yuv(r, g, b, dstCsc, &Y, &Cb, &Cr);
				((uint16_t *)(dstBase + dg->off0 + oy * dg->stride0))[ox] = (uint16_t)Y << 8;
				if (((dx | dy) & 1u) == 0u) {
					uint16_t *uv = (uint16_t *)(dstBase + dg->off1 + (oy >> 1) * dg->stride1) + (ox & ~1u);
					uv[0] = (uint16_t)Cb << 8;
					uv[1] = (uint16_t)Cr << 8;
				}
			} else if (dg->isNv12) {
				uint8_t Y, Cb, Cr;
				m2_rgb_to_yuv(r, g, b, dstCsc, &Y, &Cb, &Cr);
				dstBase[dg->off0 + oy * dg->stride0 + ox] = Y;
				if (((dx | dy) & 1u) == 0u) {
					uint32_t uvOff = dg->off1 + (oy >> 1) * dg->stride1 + (ox & ~1u);
					dstBase[uvOff + 0] = Cb;
					dstBase[uvOff + 1] = Cr;
				}
			} else if (dg->fmt == FOURCC_422V || dg->fmt == FOURCC_422F) {
				uint8_t Y, Cb, Cr;
				m2_rgb_to_yuv(r, g, b, dstCsc, &Y, &Cb, &Cr);
				dstBase[dg->off0 + oy * dg->stride0 + ox] = Y;
				if ((dx & 1u) == 0u) {
					uint32_t uvOff = dg->off1 + oy * dg->stride1 + (ox & ~1u);
					dstBase[uvOff + 0] = Cb;
					dstBase[uvOff + 1] = Cr;
				}
			} else if (dg->fmt == FOURCC_2VUY) {
				uint8_t Y, Cb, Cr;
				m2_rgb_to_yuv(r, g, b, dstCsc, &Y, &Cb, &Cr);
				uint8_t *p = dstBase + dg->off0 + oy * dg->stride0 + (ox & ~1u) * 2u;
				if (ox & 1u) {
					p[3] = Y;
				} else {
					p[0] = Cb;
					p[1] = Y;
					p[2] = Cr;
				}
			} else if (dg->fmt == FOURCC_YUVS) {
				uint8_t Y, Cb, Cr;
				m2_rgb_to_yuv(r, g, b, dstCsc, &Y, &Cb, &Cr);
				uint8_t *p = dstBase + dg->off0 + oy * dg->stride0 + (ox & ~1u) * 2u;
				if (ox & 1u) {
					p[2] = Y;
				} else {
					p[0] = Y;
					p[1] = Cb;
					p[3] = Cr;
				}
			} else if (dg->fmt == FOURCC_L008) {
				uint8_t Y, Cb, Cr;
				m2_rgb_to_yuv(r, g, b, dstCsc, &Y, &Cb, &Cr);
				dstBase[dg->off0 + oy * dg->stride0 + ox] = Y;
			}
		}
	}

	m2_apply_border_fill(dstBase, dg, req, dstX, dstY, dstW, dstH);
	m2_flush_surface_poc(dst);
	__atomic_store_n(&dst->cohClean, 1, __ATOMIC_RELEASE);

	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	__atomic_fetch_add(&m2_st.cpu_calls, 1, __ATOMIC_RELAXED);
	__atomic_fetch_add(&m2_st.cpu_us_total, ns / 1000ULL, __ATOMIC_RELAXED);
	return kIOReturnSuccess;
}

/* ---- IOService & IOUserClient matching AppleM2ScalerCSCDriver ABI ---- */
class AppleM2ScalerCSCDriver : public IOService {
	OSDeclareDefaultStructors(AppleM2ScalerCSCDriver);

public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(AppleM2ScalerCSCDriver, IOService);

static void
m2_dict_set_u64(OSDictionary *d, const char *key, uint64_t val)
{
	OSNumber *n = OSNumber::withNumber(val, 64);
	if (n != NULL) {
		d->setObject(key, n);
		n->release();
	}
}

bool
AppleM2ScalerCSCDriver::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setProperty(kIOUserClientClassKey, "AppleM2ScalerCSCUserClient");
	OSNumber *cores = OSNumber::withNumber(1ULL, 32);
	if (cores != NULL) {
		setProperty("NumberOfScalerCores", cores);
		cores->release();
	}

	OSDictionary *caps = OSDictionary::withCapacity(48);
	if (caps != NULL) {
		/* All entries MUST be OSNumber (64-bit) — AppleJPEG & VideoToolbox both use CFNumberGetValue! */
		m2_dict_set_u64(caps, "IOSurfaceAcceleratorScalerVersion", 5);
		m2_dict_set_u64(caps, "IOSurfaceAcceleratorFilterVerticalTapsCount", 9);
		m2_dict_set_u64(caps, "IOSurfaceAcceleratorFilterHorizontalTapsCount", 9);
		m2_dict_set_u64(caps, "IOSurfaceAcceleratorFilterVerticalPhasesCount", 64);
		m2_dict_set_u64(caps, "IOSurfaceAcceleratorFilterHorizontalPhasesCount", 64);
		m2_dict_set_u64(caps, "IOSurfaceAcceleratorFilterCoefficientsPrePointBits", 1);
		m2_dict_set_u64(caps, "IOSurfaceAcceleratorFilterCoefficientsPostPointBits", 15);

		m2_dict_set_u64(caps, "IOSurfaceAcceleratorCapabilitiesMinSourceWidth", 16);
		m2_dict_set_u64(caps, "IOSurfaceAcceleratorCapabilitiesMinSourceHeight", 16);
		m2_dict_set_u64(caps, "IOSurfaceAcceleratorCapabilitiesMaxSourceWidth", 8192);
		m2_dict_set_u64(caps, "IOSurfaceAcceleratorCapabilitiesMaxSourceHeight", 8192);
		m2_dict_set_u64(caps, "IOSurfaceAcceleratorCapabilitiesMinDestWidth", 16);
		m2_dict_set_u64(caps, "IOSurfaceAcceleratorCapabilitiesMinDestHeight", 16);
		m2_dict_set_u64(caps, "IOSurfaceAcceleratorCapabilitiesMaxDestWidth", 8192);
		m2_dict_set_u64(caps, "IOSurfaceAcceleratorCapabilitiesMaxDestHeight", 8192);

		/* Plain integer ratios (AppleJPEG computes MaxHDownscale * dstW >= srcW) */
		m2_dict_set_u64(caps, "IOSurfaceAcceleratorCapabilitiesMaxHUpscale", 16);
		m2_dict_set_u64(caps, "IOSurfaceAcceleratorCapabilitiesMaxHDownscale", 4);
		m2_dict_set_u64(caps, "IOSurfaceAcceleratorCapabilitiesMaxVUpscale", 16);
		m2_dict_set_u64(caps, "IOSurfaceAcceleratorCapabilitiesMaxVDownscale", 4);

		/* Supported 8-bit formats */
		m2_dict_set_u64(caps, "IOSurfaceAcceleratorFormatIn2Planes420", 1);
		m2_dict_set_u64(caps, "IOSurfaceAcceleratorFormatOut2Planes420", 1);
		m2_dict_set_u64(caps, "IOSurfaceAcceleratorFormatIn2Planes422", 0);
		m2_dict_set_u64(caps, "IOSurfaceAcceleratorFormatOut2Planes422", 0);
		m2_dict_set_u64(caps, "IOSurfaceAcceleratorFormatInRGBA8888", 1);
		m2_dict_set_u64(caps, "IOSurfaceAcceleratorFormatInInterleaved422", 1);
		m2_dict_set_u64(caps, "IOSurfaceAcceleratorFormatInLumaOnlyL008", 1);
		m2_dict_set_u64(caps, "IOSurfaceAcceleratorFormatOutLumaOnlyL008", 1);
		m2_dict_set_u64(caps, "IOSurfaceAcceleratorCapabilitiesIdentityCSC", 1);

		/* Explicitly NOT advertised (prevents QuartzCore HDR brk #1 and VT 10/12/16-bit/compressed paths) */
		m2_dict_set_u64(caps, "IOSurfaceAcceleratorCapabilitiesHDR", 0);
		m2_dict_set_u64(caps, "IOSurfaceAcceleratorCapabilities12bitYCbCr", 0);
		m2_dict_set_u64(caps, "IOSurfaceAcceleratorCapabilities16bitYCbCr", 0);
		m2_dict_set_u64(caps, "IOSurfaceAcceleratorCapabilitiesYCbCrAlpha", 0);
		m2_dict_set_u64(caps, "IOSurfaceAcceleratorCapabilitiesInterchangeCompression", 0);
		m2_dict_set_u64(caps, "IOSurfaceAcceleratorCapabilitiesInterchangeLossyCompression", 0);
		m2_dict_set_u64(caps, "IOSurfaceAcceleratorCapabilitiesDirectionalScaling", 0);
		m2_dict_set_u64(caps, "kSurfaceAcceleratorCapabilitiesMediaCompInput", 0);
		m2_dict_set_u64(caps, "kSurfaceAcceleratorCapabilitiesMediaCompOutput", 0);
		m2_dict_set_u64(caps, "IOSurfaceAcceleratorFormatIn2Planes42010", 0);
		m2_dict_set_u64(caps, "IOSurfaceAcceleratorFormatOut2Planes42010", 0);
		m2_dict_set_u64(caps, "IOSurfaceAcceleratorFormatIn2Planes42210", 0);
		m2_dict_set_u64(caps, "IOSurfaceAcceleratorFormatOut2Planes42210", 0);
		m2_dict_set_u64(caps, "IOSurfaceAcceleratorFormatIn2Planes44410", 0);
		m2_dict_set_u64(caps, "IOSurfaceAcceleratorFormatOut2Planes44410", 0);
		m2_dict_set_u64(caps, "IOSurfaceAcceleratorFormatInARGB2101010", 0);
		m2_dict_set_u64(caps, "IOSurfaceAcceleratorFormatOutARGB2101010", 0);
		m2_dict_set_u64(caps, "IOSurfaceAcceleratorFormatInARGB8101010", 0);
		m2_dict_set_u64(caps, "IOSurfaceAcceleratorFormatOutARGB8101010", 0);
		m2_dict_set_u64(caps, "IOSurfaceAcceleratorFormatIn1PlaneYCBCR10444", 0);
		m2_dict_set_u64(caps, "IOSurfaceAcceleratorFormatOut1PlaneYCBCR10444", 0);
		m2_dict_set_u64(caps, "IOSurfaceAcceleratorFormatInLumaOnlyL010", 0);
		m2_dict_set_u64(caps, "IOSurfaceAcceleratorFormatOutLumaOnlyL010", 0);

		setProperty("IOSurfaceAcceleratorCapabilitiesDict", caps);
		caps->release();
	}

	registerService();
	return true;
}

class AppleM2ScalerCSCUserClient : public IOUserClient {
	OSDeclareDefaultStructors(AppleM2ScalerCSCUserClient);
	task_t      fTask;
	mach_port_t fPort;
	IOLock     *fLock;

public:
	bool initWithTask(task_t owningTask, void *securityID, UInt32 type) APPLE_KEXT_OVERRIDE;
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	IOReturn registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon) APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(AppleM2ScalerCSCUserClient, IOUserClient);

bool
AppleM2ScalerCSCUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type)) {
		return false;
	}
	if ((sweet_m2_mode & 3) == 0) {
		return false;
	}
	fTask = owningTask;
	fPort = MACH_PORT_NULL;
	fLock = IOLockAlloc();
	if (fLock == NULL) {
		return false;
	}
	return true;
}

IOReturn
AppleM2ScalerCSCUserClient::clientClose(void)
{
	mach_port_t old = MACH_PORT_NULL;
	if (fLock != NULL) {
		IOLockLock(fLock);
		old = fPort;
		fPort = MACH_PORT_NULL;
		IOLockUnlock(fLock);
	}
	if (old != MACH_PORT_NULL) {
		releaseNotificationPort(old);
	}
	terminate();
	return kIOReturnSuccess;
}

void
AppleM2ScalerCSCUserClient::free(void)
{
	if (fPort != MACH_PORT_NULL) {
		releaseNotificationPort(fPort);
		fPort = MACH_PORT_NULL;
	}
	if (fLock != NULL) {
		IOLockFree(fLock);
		fLock = NULL;
	}
	IOUserClient::free();
}

IOReturn
AppleM2ScalerCSCUserClient::registerNotificationPort(mach_port_t port, __unused UInt32 type,
    __unused io_user_reference_t refCon)
{
	mach_port_t old = MACH_PORT_NULL;
	IOLockLock(fLock);
	old = fPort;
	fPort = port;
	IOLockUnlock(fLock);
	if (old != MACH_PORT_NULL) {
		releaseNotificationPort(old);
	}
	return kIOReturnSuccess;
}

IOReturn
AppleM2ScalerCSCUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    __unused IOExternalMethodDispatch *dispatch, __unused OSObject *target, __unused void *reference)
{
	switch (selector) {
	case 1: { /* TransformSurface / BlitSurface / TransferSurface (0x170 B in) */
		if (args->structureInput == NULL || args->structureInputSize < 0x68u) {
			__atomic_fetch_add(&m2_st.errs, 1, __ATOMIC_RELAXED);
			return kIOReturnBadArgument;
		}
		struct m2_transform_req req;
		bzero(&req, sizeof(req));
		size_t copyLen = args->structureInputSize < sizeof(req) ? args->structureInputSize : sizeof(req);
		memcpy(&req, args->structureInput, copyLen);

		SweetSurface *src = sweet_surface_copy(req.srcSurfaceID);
		SweetSurface *dst = sweet_surface_copy(req.dstSurfaceID);
		if (src == NULL || dst == NULL) {
			OSSafeReleaseNULL(src);
			OSSafeReleaseNULL(dst);
			__atomic_fetch_add(&m2_st.errs, 1, __ATOMIC_RELAXED);
			return kIOReturnBadArgument;
		}

		struct m2_surf_geom sg, dg;
		if (!m2_get_geom(src, &sg) || !m2_get_geom(dst, &dg)) {
			IOLog("SWEET M2: unsupported surface geom src(id=%u fmt=%#x %ux%u pl=%u) dst(id=%u fmt=%#x %ux%u pl=%u)\n",
			    src->id, src->pixelFormat, src->width, src->height, src->planeCount,
			    dst->id, dst->pixelFormat, dst->width, dst->height, dst->planeCount);
			src->release();
			dst->release();
			__atomic_fetch_add(&m2_st.errs, 1, __ATOMIC_RELAXED);
			return kIOReturnUnsupported;
		}

		uint64_t srcX16 = req.srcX16, srcY16 = req.srcY16;
		uint64_t srcW16 = req.srcW16, srcH16 = req.srcH16;
		if (srcW16 == 0 || srcH16 == 0) {
			srcX16 = 0;
			srcY16 = 0;
			srcW16 = (uint64_t)sg.w << 16;
			srcH16 = (uint64_t)sg.h << 16;
		}
		uint32_t dstX = req.dstX, dstY = req.dstY, dstW = req.dstW, dstH = req.dstH;
		if (dstW == 0 || dstH == 0) {
			dstX = 0;
			dstY = 0;
			dstW = dg.w;
			dstH = dg.h;
		}
		if (dstX >= dg.w || dstY >= dg.h) {
			src->release();
			dst->release();
			__atomic_fetch_add(&m2_st.errs, 1, __ATOMIC_RELAXED);
			return kIOReturnBadArgument;
		}
		if (dstX + dstW > dg.w) {
			dstW = dg.w - dstX;
		}
		if (dstY + dstH > dg.h) {
			dstH = dg.h - dstY;
		}

		bool usedHw = !sg.isRaw32 && !dg.isRaw32 &&     /* GPU-23: 'w30r' is the processor's alone */
		    m2_try_hw(src, &sg, dst, &dg, &req, srcX16, srcY16, srcW16, srcH16, dstX, dstY, dstW, dstH);
		IOReturn rc = kIOReturnSuccess;
		if (!usedHw) {
			rc = m2_cpu_fallback(src, &sg, dst, &dg, &req, srcX16, srcY16, srcW16, srcH16, dstX, dstY, dstW, dstH);
		}
		if (rc == kIOReturnSuccess) {
			m2_bump_seed(dst);
		} else {
			__atomic_fetch_add(&m2_st.errs, 1, __ATOMIC_RELAXED);
		}

		if ((sweet_m2_mode & 4) != 0 && __atomic_fetch_add(&m2_st.verbose_cnt, 1, __ATOMIC_RELAXED) < 64u) {
			char who[16] = { 0 };
			proc_selfname(who, sizeof(who));
			IOLog("SWEET M2: %s %s %#x(%ux%u ym=%u cp=%u tf=%u)->%#x(%ux%u) src16=(%llu,%llu %llux%llu) dst=(%u,%u %ux%u) opt=%#llx -> %#x\n",
			    who, usedHw ? "HW" : "CPU", sg.fmt, sg.w, sg.h,
			    src->ycbcrMatrix, src->colorPrimaries, src->transferFunction,
			    dg.fmt, dg.w, dg.h,
			    srcX16 >> 16, srcY16 >> 16, srcW16 >> 16, srcH16 >> 16,
			    dstX, dstY, dstW, dstH, req.options, rc);
		}

		/* Deliver async completion via IONotificationPort if requested */
		if (req.compCallback != 0 && !(req.options & M2_OPT_SKIP_ASYNC)) {
			IOLockLock(fLock);
			mach_port_t port = fPort;
			if (port != MACH_PORT_NULL) {
				OSAsyncReference64 ref;
				bzero(ref, sizeof(ref));
				setAsyncReference64(ref, port, (mach_vm_address_t)req.compCallback,
				    (io_user_reference_t)req.compRefCon1, fTask);
				io_user_reference_t a[1] = { (io_user_reference_t)req.compRefCon2 };
				(void)sendAsyncResult64(ref, rc, a, 1);
				__atomic_fetch_add(&m2_st.async_sent, 1, __ATOMIC_RELAXED);
			}
			IOLockUnlock(fLock);
		}

		src->release();
		dst->release();
		return rc;
	}
	case 2: /* AbortTransfers */
	case 3: /* AbortCaptures */
	case 4: /* SetCustomFilter */
	case 6: /* Profiler */
	case 7: /* ConfigurePerformanceStats */
	case 8: /* KernelTests */
		return kIOReturnSuccess;
	case 5: /* GetID */
		if (args->scalarOutput != NULL && args->scalarOutputCount >= 1) {
			args->scalarOutput[0] = 1ULL;
			args->scalarOutputCount = 1;
		}
		return kIOReturnSuccess;
	case 9: /* GetHistogram */
		if (args->structureOutput != NULL && args->structureOutputSize > 0) {
			bzero(args->structureOutput, args->structureOutputSize);
		}
		return kIOReturnSuccess;
	default:
		return kIOReturnUnsupported;
	}
}

static void
sweet_m2scaler_publish_now(void)
{
	if (sweet_m2_published) {
		return;
	}
	if (sweet_m2_hw_lock == NULL) {
		IOLock *l = IOLockAlloc();
		if (l != NULL && !OSCompareAndSwapPtr(NULL, l, (void * volatile *)&sweet_m2_hw_lock)) {
			IOLockFree(l);
		}
		if (sweet_m2_hw_lock == NULL) {
			return;
		}
	}
	IOService *res = IOService::getResourceService();
	AppleM2ScalerCSCDriver *drv = OSTypeAlloc(AppleM2ScalerCSCDriver);
	if (res == NULL || drv == NULL || !drv->init()) {
		OSSafeReleaseNULL(drv);
		return;
	}
	if (!drv->attach(res)) {
		drv->release();
		return;
	}
	if (!drv->start(res)) {
		drv->detach(res);
		drv->release();
		return;
	}
	sweet_m2_published = true;
	IOLog("SWEET M2: AppleM2ScalerCSCDriver published (mode=%d, VIG1->LM2->PP2->[CDM0]->CTL1->WB2)\n",
	    sweet_m2_mode);
}

extern "C" void
sweet_m2scaler_hw_lock(void)
{
	if (sweet_m2_hw_lock != NULL) {
		IOLockLock(sweet_m2_hw_lock);
	}
}

extern "C" void
sweet_m2scaler_hw_unlock(void)
{
	m2_cdm_was_active = true;       /* force CDM0 flush after any external VIG1/WB2/CDM0 user (e.g. p mdp wb) */
	if (sweet_m2_hw_lock != NULL) {
		IOLockUnlock(sweet_m2_hw_lock);
	}
}

extern "C" void
sweet_m2scaler_publish(void)
{
	int v = sweet_m2_mode;
	if (PE_parse_boot_argn("sweetm2scaler", &v, sizeof(v)) || PE_parse_boot_argn("sweetm2", &v, sizeof(v))) {
		sweet_m2_mode = v;
	}
	if (sweet_m2_hw_lock == NULL) {
		sweet_m2_hw_lock = IOLockAlloc();
	}
	if ((sweet_m2_mode & 3) != 0) {
		sweet_m2scaler_publish_now();
	} else {
		IOLog("SWEET M2: gated off (boot-arg sweetm2scaler=0; set kern.sweet_m2scaler=1 to publish)\n");
	}
}

static int
sysctl_sweet_m2scaler(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2,
    struct sysctl_req *req)
{
	int val = sweet_m2_mode;
	int err = sysctl_handle_int(oidp, &val, 0, req);
	if (err == 0 && req->newptr != USER_ADDR_NULL) {
		sweet_m2_mode = val;
		if ((val & 4) != 0) {
			__atomic_store_n(&m2_st.verbose_cnt, 0, __ATOMIC_RELAXED);
		}
		if ((val & 3) != 0 && !sweet_m2_published) {
			sweet_m2scaler_publish_now();
		}
	}
	return err;
}

static int
sysctl_sweet_m2scaler_stats(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2,
    struct sysctl_req *req)
{
	char buf[384];
	uint64_t hwc = m2_st.hw_calls;
	uint64_t cpuc = m2_st.cpu_calls;
	uint64_t hwAvg = hwc ? (m2_st.hw_us_total / hwc) : 0;
	uint64_t cpuAvg = cpuc ? (m2_st.cpu_us_total / cpuc) : 0;
	snprintf(buf, sizeof(buf),
	    "mode=%d pub=%d | hw=%llu (stripes=%llu avg=%lluus max=%lluus to=%llu) | "
	    "cpu=%llu (avg=%lluus fb: vig1=%llu fmt=%llu geom=%llu opts=%llu mmu=%llu) | "
	    "async=%llu err=%llu smmu_flt=%u",
	    sweet_m2_mode, sweet_m2_published ? 1 : 0,
	    hwc, m2_st.hw_stripes, hwAvg, m2_st.hw_us_max, m2_st.hw_timeouts,
	    cpuc, cpuAvg, m2_st.fb_vig1_busy, m2_st.fb_fmt, m2_st.fb_geom, m2_st.fb_opts, m2_st.fb_mmu,
	    m2_st.async_sent, m2_st.errs, sweet_mdpmmu_faults());
	return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}

SYSCTL_PROC(_kern, OID_AUTO, sweet_m2scaler, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_m2scaler, "I",
    "DSP-06: AppleM2ScalerCSCDriver mode (0=off, 1=HW+CPU, 2=CPU-only, +4=verbose)");

SYSCTL_PROC(_kern, OID_AUTO, sweet_m2scaler_stats, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_m2scaler_stats, "A",
    "DSP-06: AppleM2ScalerCSCDriver HW/CPU stats");

#endif /* ARM64_BOARD_CONFIG_SWEET */
