/*
 * KMV-01: In-kernel Qualcomm Venus / IRIS1 (SM7250 lito) video codec driver.
 *
 * Replaces userland venusd (phone/video/venusd.c + venus_core.c + venus_enc.inc
 * + venus_rails.c + smmu.c). Owns hardware clocks/PLL/GDSCs/RPMh rails/BCMs,
 * Apps SMMU window & non-pixel secure banks, VFS firmware loading + TZ PAS
 * auth/shutdown/power-collapse, HFI command/msg/debug queues, H.264 & HEVC
 * decode/encode sessions, direct SweetSurface zero-copy / placement, watchdog,
 * and error recovery.
 *
 * Paired with iokit/Kernel/arm/SweetVenus.cpp (IOService "SweetVenus" +
 * SweetVenusUserClient). Kill-safe: clientClose() tears down any owned session
 * and releases VMMU/SweetSurface references before recycling the slot.
 *
 * Switch: kern.sweet_venus_kernel (RW int, default 1; boot-arg sweetvenusk=0
 * falls back to userland venusd). Reuses KMV-05 sysctls kern.sweet_venus_on,
 * kern.sweet_venus_hwrc, kern.sweet_venus_rpmh_soft, kern.sweet_venus_hevc.
 */
#if defined(ARM64_BOARD_CONFIG_SWEET)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <sys/vnode_internal.h>
#include <sys/mount.h>
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <vm/pmap.h>
#include <vm/vm_kern.h>
#include <arm/caches_internal.h>
#include "sweet_stall.h"
#include "sweet_venus_abi.h"

/* External XNU / SWEET helpers */
extern kern_return_t kernel_thread_start(thread_continue_t, void *, thread_t *);
extern void thread_deallocate(thread_t);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern void ml_io_unmap(vm_offset_t addr, vm_size_t sz);
extern ppnum_t pmap_find_phys(pmap_t pmap, addr64_t va);
extern void sweet_smc(uint64_t x[8]);
extern int sweet_rpmh_write(const char *res, unsigned n, const uint32_t *offsets, const uint32_t *values);
extern int sweet_rpmh_vote(unsigned client, const char *res, unsigned n, const uint32_t *offsets, const uint32_t *values);
extern int sweet_rpmh_find(const char *res, uint32_t *address);
extern int sweet_rpmh_last_vote(uint32_t addr, uint32_t *val_out);
extern int sweet_rpmh_tcs_peek(unsigned t, uint32_t *enable, uint32_t *addr, uint32_t *data, unsigned max, unsigned *ncmd);
extern uint32_t sweet_rpmh_agg_get(void);

/* bsd/dev/sweet_flags.c (KMV-05) */
extern int sweet_flag_venus_on(void);
extern int sweet_flag_venus_hwrc(void);
extern int sweet_flag_venus_rpmh_soft(void);
extern int sweet_flag_venus_hevc(void);

/* bsd/dev/sweet_vmmu.c + iokit/Kernel/arm/SweetVideoMMU.cpp */
extern int      sweet_vmmu_k_attach(uint32_t cb, uint64_t l1);
extern uint32_t sweet_vmmu_k_alloc(uint32_t size, uint32_t fixed_iova, void **kva_out, uint32_t *plen_out);
extern uint32_t sweet_vmmu_k_map_surface(uint32_t surf_id, uint32_t *plen_out, uint32_t info[4]);
extern uint32_t sweet_vmmu_k_map_phys(uint64_t pa, uint32_t len, uint32_t fixed_iova);
extern int      sweet_vmmu_k_unmap(uint32_t iova);
extern int      sweet_vmmu_k_sync(uint64_t iova, uint64_t len, uint32_t op);
extern void     sweet_vmmu_k_reset(const char *why);
extern void     sweet_vmmu_k_detach(void);
extern void     sweet_vmmu_k_status(uint32_t *maps, uint64_t *bytes, uint32_t *fsr, uint64_t *far, uint32_t *sid);

struct sweet_venus_surf_info {
	void    *handle;
	uint8_t *kva;
	uint32_t width, height, pixel_format, alloc_size, plane_count;
	struct {
		uint32_t width, height, bytes_per_row, offset, size;
	} plane[2];
};
extern int  sweet_venus_surf_acquire(uint32_t id, struct sweet_venus_surf_info *out);
extern void sweet_venus_surf_lock(void *handle, bool read_only);
extern void sweet_venus_surf_unlock(void *handle, bool read_only);
extern void sweet_venus_surf_release(void *handle);

#define SV_SAY(fmt, ...) printf("SWEET VENUS: " fmt, ##__VA_ARGS__)
#define SV_DBG(fmt, ...) do { if (sv_verbose) printf("SWEET VENUS: " fmt, ##__VA_ARGS__); } while (0)

/* ---- Sysctls & tunables ---- */
static int      sv_kernel_on   = 1;     /* kern.sweet_venus_kernel (default 1; boot-arg sweetvenusk=0 for venusd fallback) */
static uint32_t sv_pc_ms       = 1500;  /* power collapse idle delay ms (0 = off) */
static uint32_t sv_idle_s      = 0;     /* full PAS shutdown idle delay s (0 = collapse only) */
static uint32_t sv_debug_mask  = 0x18;  /* HFI firmware debug mask (error | fatal) */
static int      sv_verbose     = 0;     /* verbose per-buffer/register logging */
static int      sv_bus_on      = 1;     /* RPMh BCM client-4 voting */
static int      sv_hevc10_on   = 1;     /* DSP-10: HEVC Main10 10-bit P010 decode (0/1, default 1) */
static uint32_t sv_in_kb       = 1024;  /* decoder input buffer floor in KB */
static uint32_t sv_tick_ms     = 4;     /* HFI poll tick while session active */
static uint32_t sv_pc_skip_max = 10;    /* max consecutive PC_PREP skips before full down */

SYSCTL_UINT(_kern, OID_AUTO, sweet_venus_pc_ms, CTLFLAG_RW | CTLFLAG_LOCKED, &sv_pc_ms, 0,
    "KMV-01: Venus power collapse idle delay in ms (0=off, default 1500)");
SYSCTL_UINT(_kern, OID_AUTO, sweet_venus_idle_s, CTLFLAG_RW | CTLFLAG_LOCKED, &sv_idle_s, 0,
    "KMV-01: Venus full PAS shutdown idle delay in s (0=collapse only)");
SYSCTL_UINT(_kern, OID_AUTO, sweet_venus_debug, CTLFLAG_RW | CTLFLAG_LOCKED, &sv_debug_mask, 0,
    "KMV-01: Venus firmware HFI debug mask (default 0x18)");
SYSCTL_INT(_kern, OID_AUTO, sweet_venus_verbose, CTLFLAG_RW | CTLFLAG_LOCKED, &sv_verbose, 0,
    "KMV-01: Venus verbose kernel logging (0/1)");
SYSCTL_INT(_kern, OID_AUTO, sweet_venus_bus, CTLFLAG_RW | CTLFLAG_LOCKED, &sv_bus_on, 0,
    "KMV-01: Venus RPMh BCM client-4 bus voting (0/1, default 1)");
SYSCTL_INT(_kern, OID_AUTO, sweet_venus_hevc10, CTLFLAG_RW | CTLFLAG_LOCKED, &sv_hevc10_on, 0,
    "DSP-10: Venus 10-bit HEVC Main10 P010 decode (0/1, default 1)");

/* ---- Hardware addresses & constants (SM7250 lito / IRIS1) ---- */
#define SV_GCC_PA         0x00100000ULL
#define SV_GCC_SZ         0x00180000ULL /* covers 0x10b004..0x17d054 */
#define SV_GCC_AHB        0x0010b004u
#define SV_GCC_XO         0x0010b038u
#define SV_GCC_AXI        0x0010b080u
#define SV_GCC_TBU_VOTE   0x0017d054u
#define SV_GCC_HW_CTL     (1u << 1)
#define SV_TBU_COLLAPSE   (1u << 0)

#define SV_EFUSE_PA       0x00786000ULL
#define SV_EFUSE_SZ       0x00004000ULL
#define SV_EFUSE_VIDEO    0x00786008u
#define SV_EFUSE_NO_MPIPE (1u << 21)
#define SV_EFUSE_NO_FMAX  (1u << 27)

#define SV_CORE_PA        0x0aa00000ULL
#define SV_CORE_SZ        0x000e4000ULL
#define SV_CORE_BASE      0x0aa00000u
#define SV_CORE_END       0x0aae4000u
#define SV_CS             (SV_CORE_BASE + 0xd2000u)
#define SV_CS_VMIMSG      (SV_CS + 0x34u)
#define SV_CS_VMIMSGAG0   (SV_CS + 0x38u)
#define SV_CS_VMIMSGAG1   (SV_CS + 0x3cu)
#define SV_CTRL_INIT      (SV_CS + 0x48u)
#define SV_CTRL_STATUS    (SV_CS + 0x4cu)
#define SV_QTBL_INFO      (SV_CS + 0x50u)
#define SV_QTBL_ADDR      (SV_CS + 0x54u)
#define SV_VERSION_INFO   (SV_CS + 0x58u)
#define SV_SFR_ADDR       (SV_CS + 0x5cu)
#define SV_UC_ADDR        (SV_CS + 0x64u)
#define SV_UC_SIZE        (SV_CS + 0x68u)
#define SV_IC_SOFTINT     (SV_CORE_BASE + 0xdf018u)
#define SV_SOFTINT_H2A    (1u << 15)
#define SV_WRAP_HW_VER    0x0aae0000u
#define SV_WRAP_INTR_ST   (SV_CORE_BASE + 0xe000cu)
#define SV_WRAP_CLKCFG    (SV_CORE_BASE + 0xe2000u)
#define SV_WRAP_CGCDIS    (SV_CORE_BASE + 0xe2010u)
#define SV_WRAP_CPU_ST    (SV_CORE_BASE + 0xe2014u)
#define SV_INTR_A2HWD     0x10u
#define SV_INTR_A2H       0x4u
#define SV_ST_INIT        1u
#define SV_ST_ERROR       0xfeu
#define SV_ST_PC_READY    (1u << 8)
#define SV_ST_IDLE        (1u << 30)
#define SV_CPU_WFI        1u

#define SV_VCC_PA         0x0ab00000ULL
#define SV_VCC_SZ         0x00004000ULL
#define SV_VCC_BASE       0x0ab00000u
#define SV_VCC_END        (SV_VCC_BASE + 0xb94u)
#define SV_PLL0           (SV_VCC_BASE + 0x42cu)
#define SV_PLL_MODE       (SV_PLL0 + 0x00u)
#define SV_PLL_L          (SV_PLL0 + 0x04u)
#define SV_PLL_CAL_L      (SV_PLL0 + 0x08u)
#define SV_PLL_USER       (SV_PLL0 + 0x0cu)
#define SV_PLL_USER_U     (SV_PLL0 + 0x10u)
#define SV_PLL_CONFIG     (SV_PLL0 + 0x18u)
#define SV_PLL_CONFIG_U   (SV_PLL0 + 0x1cu)
#define SV_PLL_CONFIG_U1  (SV_PLL0 + 0x20u)
#define SV_PLL_TEST_U1    (SV_PLL0 + 0x2cu)
#define SV_PLL_OPMODE     (SV_PLL0 + 0x38u)
#define SV_PLL_FRAC       (SV_PLL0 + 0x40u)
#define SV_OUTCTRL        (1u << 0)
#define SV_RESET_N        (1u << 2)
#define SV_VOTE_FSM_ENA   (1u << 20)
#define SV_UPDATE_BYPASS  (1u << 23)
#define SV_PCAL_DONE      (1u << 27)
#define SV_LOCK_DET       (1u << 31)
#define SV_PLL_RUN        1u
#define SV_PLL_OUT_MASK   7u
#define SV_IRIS_RCG       (SV_VCC_BASE + 0x7f0u)
#define SV_IRIS_CFG       (SV_IRIS_RCG + 4u)
#define SV_GDSC_MVSC      (SV_VCC_BASE + 0x814u)
#define SV_GDSC_MVS0      (SV_VCC_BASE + 0x874u)
#define SV_GDSC_MVS1      (SV_VCC_BASE + 0x8b4u)
#define SV_VIDEO_CC_XO    (SV_VCC_BASE + 0x980u)
#define SV_SW_COLLAPSE    (1u << 0)
#define SV_HW_CONTROL     (1u << 1)
#define SV_PWR_ON         (1u << 31)
#define SV_CBCR_EN        (1u << 0)
#define SV_CLK_OFF        (1u << 31)

#define SV_SMMU_PA        0x15000000ULL
#define SV_SMMU_SZ        0x00100000ULL
#define SV_TBU_PA         0x15182000ULL
#define SV_TBU_SZ         0x00004000ULL
#define SV_TBU_STATUS     0x15182220u
#define SV_CMDDB_PA       0x80860000ULL
#define SV_CMDDB_SZ       0x00040000ULL

#define SV_FW_PA          0x86a00000ULL
#define SV_FW_SZ          0x00500000ULL
#define SV_QBLK_PA        0xa2600000ULL
#define SV_QBLK_SZ        0x00400000ULL /* 3 MB queues + SFR + SMMU L1/L2 at +0x3fe000 */
#define SV_FIXED_LO       0xa2600000ULL
#define SV_FIXED_HI       0xa2a00000ULL /* SYS-06: 4 MB queue/SFR block only; buffers use sweet_vmmu */
#define SV_SMMU_TBL_PA    0xa29fe000ULL
#define SV_NP_SLOT_PA     0xa2a00000ULL /* SYS-06: 1 MB in 2 MB-aligned 0xa2a00000..0xa2c00000 slot */
#define SV_NP_SLOT_SZ     0x00100000ULL

#define SV_QSHARED        0x300000u
#define SV_QTBL_SIZE      0x1c8u
#define SV_QHDR0          0x120u
#define SV_QHDR_SIZE      0x38u
#define SV_QSIZE          0xc8000u
#define SV_QWORDS         (SV_QSIZE / 4u)
#define SV_SFR_OFF        0x2fe000u
#define SV_SFR_SIZE       0x1000u
#define SV_QH_RX_REQ      0x20u
#define SV_QH_TX_REQ      0x24u
#define SV_QH_READ        0x30u
#define SV_QH_WRITE       0x34u

#define SV_PAS_VENUS      9u
#define SV_SCM_PIL(cmd)   (0x42000000ULL | (2ULL << 8) | (cmd))
#define SV_SCM_MP_VVAR    0x42000c08ULL
#define SV_SCM_HYP_ASSIGN 0x42000c16ULL
#define SV_SCM_VID_STATE  0x4200010aULL
#define SV_CP_SIZE        0x25800000u
#define SV_CP_NP_START    0x01000000u
#define SV_CP_NP_SIZE     0x24800000u
#define SV_MDT_RELOC      (1u << 27)
#define SV_VMID_HLOS      3u
#define SV_VMID_CP_NP     0xbu

/* RPMh BCM client id (sweet_rpmh.c: client 4 = "venus") */
#define SV_RPMH_CLIENT    4u
#define SV_BCM_ON         (1u << 30 | 1u << 29 | 1u << 14 | 1u)
#define SV_BCM_OFF        (1u << 30)

/* SMMU bank programming constants (identical to phone/video/smmu.c R_*) */
#define SV_CB_CBA2R       1u
#define SV_CB_CBAR        0x00010000u
#define SV_R_SCTLR        0x00001127u
#define SV_R_TCR          (25u | (1u << 8) | (1u << 10) | (3u << 12) | (1u << 23))
#define SV_R_TCR2         (1u | (1u << 4) | (7u << 15))
#define SV_R_MAIR0        0xf404ff44u
#define SV_R_CBAR         ((1u << 16) | (3u << 8) | (0xfu << 12))
#define SV_R_PAGE         (3ULL | (1ULL << 6) | (2ULL << 8) | (1ULL << 10) | (1ULL << 11))

/* HFI packet / property / event IDs */
#define SV_SESSION_ID     0x76656e75u   /* "venu" */
#define SV_HFI_SYS_INIT   0x10001u
#define SV_HFI_PC_PREP    0x10002u
#define SV_HFI_SYS_SPROP  0x10005u
#define SV_HFI_SYS_GPROP  0x10006u
#define SV_HFI_SESS_INIT  0x10007u
#define SV_HFI_SESS_END   0x10008u
#define SV_HFI_M_SYS_INIT 0x20001u
#define SV_HFI_M_SINIT    0x20006u
#define SV_HFI_M_SEND     0x20007u
#define SV_HFI_M_SYS_PROP 0x2000au
#define SV_HFI_S_SET_PROP 0x11001u
#define SV_HFI_S_SET_BUFS 0x11002u
#define SV_HFI_S_ABORT    0x210001u
#define SV_HFI_M_ABORT    0x220004u
#define SV_HFI_S_LOAD     0x211001u
#define SV_HFI_S_START    0x211002u
#define SV_HFI_S_STOP     0x211003u
#define SV_HFI_S_ETB      0x211004u
#define SV_HFI_S_FTB      0x211005u
#define SV_HFI_S_FLUSH    0x211008u
#define SV_HFI_S_GET_PROP 0x211009u
#define SV_HFI_S_REL_BUFS 0x21100bu
#define SV_HFI_S_REL_RES  0x21100cu
#define SV_HFI_S_CONTINUE 0x21100du
#define SV_HFI_M_EVENT    0x21001u
#define SV_HFI_M_LOAD     0x221001u
#define SV_HFI_M_START    0x221002u
#define SV_HFI_M_STOP     0x221003u
#define SV_HFI_M_FLUSH    0x221006u
#define SV_HFI_M_EBD      0x221007u
#define SV_HFI_M_FBD      0x221008u
#define SV_HFI_M_PROP     0x221009u
#define SV_HFI_M_RELRES   0x22100au
#define SV_HFI_M_RELBUF   0x22100cu

#define SV_P_FRAME_SIZE   0x1001u
#define SV_P_FMT_SEL      0x1003u
#define SV_P_PROFILE      0x1005u
#define SV_P_WORK_MODE    0x1015u
#define SV_P_WORK_ROUTE   0x1017u
#define SV_P_MULTI_STREAM 0x1003001u
#define SV_P_BITDEPTH     0x1003007u
#define SV_P_PICSTRUCT    0x1003009u
#define SV_P_COLOUR       0x100300au
#define SV_P_DPB_COUNTS   0x100300bu
#define SV_P_ENTROPY      0x1204004u
#define SV_P_BUF_COUNT    0x201001u
#define SV_P_BUF_SIZE_MIN 0x20100cu
#define SV_P_BUF_REQ      0x202001u
#define SV_P_CROP         0x0700000eu

#define SV_VE_DOMAIN_ENC  1u
#define SV_VD_DOMAIN_DEC  2u
#define SV_HFI_CODEC_H264 2u
#define SV_HFI_CODEC_HEVC 0x2000u
#define SV_VE_P_FPS       0x2001u
#define SV_VE_P_OPRATE    0x2003u
#define SV_VE_P_NALFMT    0x100bu
#define SV_VE_P_REALTIME  0x202002u
#define SV_VE_P_ENTROPY   0x2005002u
#define SV_VE_P_RC        0x2005004u
#define SV_VE_P_SIGNAL    0x200501du
#define SV_VE_P_8X8       0x2005025u
#define SV_VE_P_RC_TS     0x2005027u
#define SV_VE_P_BR_TYPE   0x2005031u
#define SV_VE_P_CAC       0x2005038u
#define SV_VE_P_BITRATE   0x2006001u
#define SV_VE_P_IDR       0x2006002u
#define SV_VE_P_INTRA     0x2006003u
#define SV_VE_P_SYNCREQ   0x2006004u
#define SV_VE_P_SEQHDR    0x2006008u
#define SV_VE_P_PERF      0x200600eu
#define SV_VE_P_BLUR      0x2006010u
#define SV_VE_P_FRAMEQP   0x2006012u
#define SV_VE_RC_OFF      0x1000001u
#define SV_VE_RC_VBR_CFR  0x1000003u
#define SV_VE_RC_CBR_CFR  0x1000005u

#define SV_EV_SYS_ERR     1u
#define SV_EV_SESS_ERR    2u
#define SV_EV_SEQ_CHG     0x1000003u
#define SV_EV_INSUFF      0x1000002u
#define SV_EV_REL_REF     0x1000006u
#define SV_B_INPUT        1u
#define SV_B_OUTPUT       2u
#define SV_B_OUTPUT2      3u
#define SV_F_EOS          0x1u
#define SV_F_EOF          0x10u
#define SV_F_SYNC         0x20u
#define SV_F_CODECCFG     0x80u
#define SV_F_READONLY     0x200u
#define SV_F_DROP         0x20000000u
#define SV_FLUSH_OUT      0x1000002u
#define SV_FLUSH_ALL      0x1000004u
#define SV_CF_NV12        2u
#define SV_CF_P010        0x4003u       /* DSP-10: HFI_COLOR_FORMAT_P010 (10-bit linear OPB) */
#define SV_CF_NV12_UBWC   0x8002u
#define SV_CF_TP10_UBWC   0xc002u       /* DSP-10: HFI_COLOR_FORMAT_YUV420_TP10_UBWC (10-bit UBWC DPB) */
#define SV_BITDEPTH_10    0x20002u      /* DSP-10: VIDC_BITDEPTH_10 in SV_P_BITDEPTH */
#define SV_ERR_SCALE      0x1012u
#define SV_ERR_UPSCALE    0x1013u

#define SV_FCC(a, b, c, d) (((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | ((uint32_t)(c) << 8) | (uint32_t)(d))

static const uint16_t sv_venus_sids[] = { 0x1380, 0x13a0, 0x13c0, 0x13e0, 0x1360 };
#define SV_NSID 5u

struct sv_branch {
	const char *name;
	uint32_t    pa;
	int         voted;
};
static const struct sv_branch sv_branches[] = {
	{ "mvsc_ctl_axi", SV_VCC_BASE + 0x9ccu, 0 },
	{ "mvs0_axi",     SV_VCC_BASE + 0x9ecu, 0 },
	{ "mvs1_axi",     SV_VCC_BASE + 0xa0cu, 0 },
	{ "mvsc_core",    SV_VCC_BASE + 0x850u, 0 },
	{ "mvs0_core",    SV_VCC_BASE + 0x890u, 1 },
	{ "mvs1_core",    SV_VCC_BASE + 0x8d0u, 1 },
	{ "venus_ahb",    SV_VCC_BASE + 0xa6cu, 0 },
};
#define SV_NBR (sizeof(sv_branches) / sizeof(sv_branches[0]))

/* ---- Client & session state ---- */
#define SV_MAXCL     16
#define SV_RXQ_MAX   64
#define SV_EMAP_MAX  24
#define SV_ETAG_N    64

enum sv_sstate { SV_S_NONE = 0, SV_S_OPEN = 1, SV_S_RUN = 2, SV_S_EOS = 3, SV_S_DONE = 4, SV_S_FAILED = 5 };

struct sv_rx_item {
	struct sweet_venus_msg msg;
	uint8_t               *data;
	uint32_t               data_len;
};

struct sv_client {
	bool                   used;
	bool                   closing;
	bool                   owner_drop_pending;
	int                    active_calls;
	uint64_t               last_msg_ms;

	/* Pending TX command (at most one in flight per client) */
	bool                   tx_pending;
	struct sweet_venus_msg tx_msg;
	uint8_t               *tx_data;
	uint32_t               tx_data_len;

	/* RX ring (driver -> client) */
	struct sv_rx_item      rxq[SV_RXQ_MAX];
	uint32_t               rx_head;
	uint32_t               rx_count;
};

struct sv_smmu_saved {
	int      slot;
	int      cb;
	uint32_t sid;
	uint32_t smr, s2cr, cbar, cba2r, sctlr;
};

struct sv_vbuf {
	uint32_t iova;
	uint32_t size;
	uint8_t *kva;
	int      fw;
};

struct sv_sps {
	int w, h, cx, cy, cw, ch;
};

struct sv_hevc_sps {
	int w, h, cx, cy, cw, ch;
	int profile, compat, chroma, depth_y, depth_c;
};

static LCK_GRP_DECLARE(sv_lck_grp, "sweet_venus");
static LCK_MTX_DECLARE(sv_lock, &sv_lck_grp);

static struct sv_client sv_cl[SV_MAXCL];
static int              sv_worker_wq;
static bool             sv_worker_started;
static bool             sv_initialized;

/* Hardware & session state (owned exclusively by worker thread after init) */
static struct {
	/* MMIO virtual bases */
	bool        mapped;
	vm_offset_t gcc, efuse, core, vcc, smmu, tbu, cmddb, fw, qblk;
	uint32_t    smmu_psize, smmu_npage, smmu_nsmr, smmu_ncb;

	/* Power / firmware lifecycle */
	bool                 hw_up;
	bool                 pc_down;
	bool                 fault;          /* LEFT POWERED or unrecoverable collapsed fault */
	bool                 pas_loaded;
	bool                 hfi_init;
	bool                 sys_init;
	bool                 fw_dead;
	bool                 gate_failed;
	bool                 ahb_hwctl_cleared;
	bool                 tbu_voted;
	bool                 cx_voted;
	bool                 cx_known;
	uint32_t             cx_addr, cx_prev, cx_val;
	bool                 resume_failed_off;
	struct sv_smmu_saved smrs[8];
	int                  nsmr;
	int                  win_cb;
	char                 fw_ver[129];
	uint64_t             pc_up_ms;
	uint64_t             idle_since_ms;
	uint32_t             pc_skips;
	uint32_t             pc_count;
	uint64_t             wdog_last_ms;
	uint32_t             txdb_epoch;
	uint32_t             txdb_rung[3];
	uint32_t             pkt[3072];

	/* Non-pixel secure persist bank (CVP / firmware RC) */
	bool                 np_assigned;
	bool                 np_tbl_assigned;
	bool                 np_bank_on;
	uint64_t             np_pa, np_len;
	vm_offset_t          np_tbl_va;
	uint64_t             np_tbl_pa;
	struct sv_smmu_saved np_saved;

	/* Session state (one active session at a time) */
	int                  owner;          /* client index or -1 */
	enum sv_sstate       sess;
	bool                 sess_enc;
	bool                 sess_hevc;
	bool                 hfi_open;
	uint32_t             nsess;
	uint32_t             frames_total;
	int32_t              last_err;
	uint32_t             sent;
	uint32_t             hint_w, hint_h;
	uint64_t             t_open_ms, t_first_ms, t_eos_ms, t_prog_ms;
	uint32_t             eos_acts;

	/* Decode credits (IOSurface IDs) */
	uint32_t             cred[SV_MAX_CREDITS];
	uint32_t             cred_h, cred_n;
	uint32_t             n_placed, n_copied, n_returned;

	/* Active codec HFI buffers & params */
	uint32_t             req[16][8];
	int                  nreq;
	struct sv_vbuf       in[8], dpb[32], opb[32], intl[16];
	uint32_t             intl_type[16];
	int                  nin, ndpb, nopb, nintl;
	int                  w, h, cx, cy, cw, ch;
	uint32_t             ystride, yscan, isz, osz;
	bool                 bit10, rbit10;  /* DSP-10: 10-bit HEVC Main10 (TP10_UBWC DPB + P010 OPB) */
	int                  frames, eos, err, hold, stopping, reconfig, rw, rh, rcount;
	int                  started;
	uint32_t             acts, ebds;

	/* Encoder state */
	struct {
		uint32_t iova, len;
		uint8_t *kva;
	} enc_own[8];
	struct {
		uint32_t id, iova, len;
		int      busy;
		uint64_t use;
	} emap[SV_EMAP_MAX];
	uint64_t             emap_clock;
	struct {
		uint32_t tag, seq, surface;
		uint64_t pts;
		int      zc, done_fbd;
	} etag[SV_ETAG_N];
	uint32_t             etag_next;
	uint32_t             enc_fps_q16, enc_bitrate, enc_qi, enc_qp;
	int                  enc_rc;         /* 0 off, 1 VBR, 2 CBR */
	bool                 enc_zc_on;
	uint32_t             enc_zc, enc_copy, enc_out, enc_cfg;
} sv;

/* ---- Time & sleep helpers ---- */
static uint64_t
sv_now_ms(void)
{
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000000ULL;
}

static uint64_t
sv_now_us(void)
{
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000ULL;
}

static void
sv_sleep_ms(uint32_t ms)
{
	if (!ms) {
		return;
	}
	delay_for_interval(ms, NSEC_PER_MSEC);
}

static uint32_t
sv_align_up(uint32_t v, uint32_t a)
{
	return (v + a - 1u) / a * a;
}

/* ---- MMIO mapping & access ---- */
static int
sv_map_mmio(void)
{
	if (sv.mapped) {
		return 0;
	}
	sv.gcc   = ml_io_map_unmappable((vm_offset_t)SV_GCC_PA,   SV_GCC_SZ,   VM_WIMG_IO);
	sv.efuse = ml_io_map_unmappable((vm_offset_t)SV_EFUSE_PA, SV_EFUSE_SZ, VM_WIMG_IO);
	sv.core  = ml_io_map_unmappable((vm_offset_t)SV_CORE_PA,  SV_CORE_SZ,  VM_WIMG_IO);
	sv.vcc   = ml_io_map_unmappable((vm_offset_t)SV_VCC_PA,   SV_VCC_SZ,   VM_WIMG_IO);
	sv.smmu  = ml_io_map_unmappable((vm_offset_t)SV_SMMU_PA,  SV_SMMU_SZ,  VM_WIMG_IO);
	sv.tbu   = ml_io_map_unmappable((vm_offset_t)SV_TBU_PA,   SV_TBU_SZ,   VM_WIMG_IO);
	sv.cmddb = ml_io_map_unmappable((vm_offset_t)SV_CMDDB_PA, SV_CMDDB_SZ, VM_WIMG_IO);
	sv.fw    = ml_io_map_unmappable((vm_offset_t)SV_FW_PA,    SV_FW_SZ,    VM_WIMG_IO);
	sv.qblk  = ml_io_map_unmappable((vm_offset_t)SV_QBLK_PA,  SV_QBLK_SZ,  VM_WIMG_IO);
	if (!sv.gcc || !sv.efuse || !sv.core || !sv.vcc || !sv.smmu || !sv.tbu ||
	    !sv.cmddb || !sv.fw || !sv.qblk) {
		SV_SAY("MMIO mapping failed\n");
		return ENOMEM;
	}
	uint32_t id0 = *(volatile uint32_t *)(sv.smmu + 0x20);
	uint32_t id1 = *(volatile uint32_t *)(sv.smmu + 0x24);
	sv.smmu_nsmr  = id0 & 0xffu;
	sv.smmu_ncb   = id1 & 0xffu;
	sv.smmu_psize = (id1 >> 31) ? 0x10000u : 0x1000u;
	sv.smmu_npage = 1u << (((id1 >> 28) & 7u) + 1u);
	sv.mapped = true;
	return 0;
}

static volatile uint32_t *
sv_ptr32(uint64_t pa)
{
	if (pa >= SV_GCC_PA && pa + 4 <= SV_GCC_PA + SV_GCC_SZ)
		return (volatile uint32_t *)(sv.gcc + (pa - SV_GCC_PA));
	if (pa >= SV_EFUSE_PA && pa + 4 <= SV_EFUSE_PA + SV_EFUSE_SZ)
		return (volatile uint32_t *)(sv.efuse + (pa - SV_EFUSE_PA));
	if (pa >= SV_CORE_PA && pa + 4 <= SV_CORE_PA + SV_CORE_SZ)
		return (volatile uint32_t *)(sv.core + (pa - SV_CORE_PA));
	if (pa >= SV_VCC_PA && pa + 4 <= SV_VCC_PA + SV_VCC_SZ)
		return (volatile uint32_t *)(sv.vcc + (pa - SV_VCC_PA));
	if (pa >= SV_SMMU_PA && pa + 4 <= SV_SMMU_PA + SV_SMMU_SZ)
		return (volatile uint32_t *)(sv.smmu + (pa - SV_SMMU_PA));
	if (pa >= SV_TBU_PA && pa + 4 <= SV_TBU_PA + SV_TBU_SZ)
		return (volatile uint32_t *)(sv.tbu + (pa - SV_TBU_PA));
	if (pa >= SV_CMDDB_PA && pa + 4 <= SV_CMDDB_PA + SV_CMDDB_SZ)
		return (volatile uint32_t *)(sv.cmddb + (pa - SV_CMDDB_PA));
	if (pa >= SV_QBLK_PA && pa + 4 <= SV_QBLK_PA + SV_QBLK_SZ)
		return (volatile uint32_t *)(sv.qblk + (pa - SV_QBLK_PA));
	return NULL;
}

static uint32_t
sv_rd32(uint64_t pa)
{
	volatile uint32_t *p = sv_ptr32(pa);
	if (!p) {
		return 0;
	}
	uint32_t v = *p;
	__builtin_arm_dsb(0xf);
	return v;
}

static void
sv_wr32(uint64_t pa, uint32_t v)
{
	volatile uint32_t *p = sv_ptr32(pa);
	if (!p) {
		return;
	}
	*p = v;
	__builtin_arm_dsb(0xf);
}

static void
sv_wr64(uint64_t pa, uint64_t v)
{
	sv_wr32(pa, (uint32_t)v);
	sv_wr32(pa + 4, (uint32_t)(v >> 32));
}

static void
sv_qblk_rd(uint32_t off, void *dst, size_t len)
{
	volatile uint32_t *src = (volatile uint32_t *)(sv.qblk + off);
	uint32_t *d = (uint32_t *)dst;
	size_t n = len / 4;
	for (size_t i = 0; i < n; i++) {
		d[i] = src[i];
	}
	__builtin_arm_dsb(0xf);
}

static void
sv_qblk_wr(uint32_t off, const void *src, size_t len)
{
	volatile uint32_t *dst = (volatile uint32_t *)(sv.qblk + off);
	const uint32_t *s = (const uint32_t *)src;
	size_t n = len / 4;
	for (size_t i = 0; i < n; i++) {
		dst[i] = s[i];
	}
	__builtin_arm_dsb(0xf);
}

/* ---- Clock / GDSC safety gates (never hang the bus) ---- */
static bool
sv_ahb_on(void)
{
	return (sv_rd32(SV_GCC_AHB) & SV_CLK_OFF) == 0;
}

static int
sv_vcc_gate(uint32_t pa, const char *what)
{
	if (pa < SV_VCC_BASE || pa > SV_VCC_END) {
		return 0;
	}
	for (unsigned i = 1; i <= 3; i++) {
		if (sv_ahb_on()) {
			return 0;
		}
		SV_SAY("clock check: gcc_video_ahb 0x%08x off (%u/3, %s 0x%x)\n",
		    sv_rd32(SV_GCC_AHB), i, what, pa);
		if (i < 3) {
			sv_sleep_ms(1);
		}
	}
	sv.gate_failed = true;
	SV_SAY("STOP at %s (0x%x): gcc_video_ahb off\n", what, pa);
	return -EIO;
}

static uint32_t
sv_vrd(uint32_t pa)
{
	if (sv_vcc_gate(pa, "read") != 0) {
		return 0;
	}
	return sv_rd32(pa);
}

static bool
sv_core_ok(void)
{
	if (!sv_ahb_on() || (sv_rd32(SV_GCC_AXI) & SV_CLK_OFF)) {
		return false;
	}
	if (!(sv_rd32(SV_GDSC_MVSC) & SV_PWR_ON) || !(sv_rd32(SV_GDSC_MVS0) & SV_PWR_ON)) {
		return false;
	}
	for (unsigned i = 0; i < SV_NBR; i++) {
		if (sv_rd32(sv_branches[i].pa) & SV_CLK_OFF) {
			return false;
		}
	}
	return true;
}

static int
sv_core_gate(uint32_t pa, const char *what)
{
	if (pa < SV_CORE_BASE || pa >= SV_CORE_END) {
		return 0;
	}
	for (unsigned i = 1; i <= 3; i++) {
		if (sv_core_ok()) {
			return 0;
		}
		SV_SAY("core clock check failed (%u/3, %s 0x%x): ahb=0x%x axi=0x%x mvsc=0x%x mvs0=0x%x\n",
		    i, what, pa, sv_rd32(SV_GCC_AHB), sv_rd32(SV_GCC_AXI),
		    sv_ahb_on() ? sv_rd32(SV_GDSC_MVSC) : 0,
		    sv_ahb_on() ? sv_rd32(SV_GDSC_MVS0) : 0);
		if (i < 3) {
			sv_sleep_ms(1);
		}
	}
	sv.gate_failed = true;
	SV_SAY("STOP at %s (0x%x): core clock/GDSC off\n", what, pa);
	return -EIO;
}

static uint32_t
sv_crd(uint32_t pa)
{
	if (sv_core_gate(pa, "read") != 0) {
		return 0;
	}
	return sv_rd32(pa);
}

static int
sv_wr(uint32_t pa, uint32_t v, const char *why)
{
	if (sv_vcc_gate(pa, why) != 0 || sv_core_gate(pa, why) != 0) {
		return -EIO;
	}
	sv_wr32(pa, v);
	return 0;
}

static int
sv_upd(uint32_t pa, uint32_t mask, uint32_t val, const char *why)
{
	if (sv_vcc_gate(pa, why) != 0 || sv_core_gate(pa, why) != 0) {
		return -EIO;
	}
	uint32_t cur = sv_rd32(pa);
	sv_wr32(pa, (cur & ~mask) | (val & mask));
	return 0;
}

static int
sv_poll_reg(uint32_t pa, uint32_t mask, uint32_t want, uint32_t ms)
{
	uint64_t t0 = sv_now_ms();
	for (;;) {
		if (sv_vcc_gate(pa, "poll") != 0 || sv_core_gate(pa, "poll") != 0) {
			return -EIO;
		}
		if ((sv_rd32(pa) & mask) == want) {
			return 0;
		}
		if (sv_now_ms() - t0 >= ms) {
			return -ETIMEDOUT;
		}
		sv_sleep_ms(1);
	}
}

static int
sv_tbu_ok(const char *when)
{
	uint32_t v = sv_rd32(SV_GCC_TBU_VOTE);
	if (v & SV_PWR_ON) {
		return 0;
	}
	SV_SAY("STOP at %s: mnoc_sf_0_tbu is OFF (hlos1 vote 0x%08x)\n", when, v);
	sv.gate_failed = true;
	return -EIO;
}

/* ---- cmd-db lookup, cx.lvl raise-only rail, TBU vote, RPMh BCM voting ---- */
static int
sv_cmddb_aux(const char *id, uint32_t *addr_out, uint64_t *aux_pa_out, uint32_t *aux_len_out)
{
	if (sv_rd32(SV_CMDDB_PA + 4) != 0x0c0330dbu) {
		return -ENODEV;
	}
	for (unsigned i = 0; i < 8; i++) {
		uint64_t h = SV_CMDDB_PA + 8 + 16 * i;
		uint32_t w0 = sv_rd32(h), w1 = sv_rd32(h + 4);
		uint32_t slave = w0 & 0xffffu, h_off = w0 >> 16, cnt = w1 >> 16;
		if (!slave) {
			break;
		}
		uint64_t base = SV_CMDDB_PA + 0x88 + h_off;
		for (unsigned j = 0; j < cnt; j++) {
			uint64_t e = base + 24ULL * j;
			uint32_t k0 = sv_rd32(e), k1 = sv_rd32(e + 4);
			char name[9];
			for (int c = 0; c < 8; c++) {
				name[c] = (char)((c < 4 ? k0 : k1) >> (8 * (c % 4)));
			}
			name[8] = 0;
			if (!strncmp(name, id, 8)) {
				uint32_t w3 = sv_rd32(e + 12);
				if (addr_out) *addr_out = sv_rd32(e + 16);
				if (aux_pa_out) *aux_pa_out = base + 24ULL * cnt + (w3 & 0xffffu);
				if (aux_len_out) *aux_len_out = w3 >> 16;
				return 0;
			}
		}
	}
	return -ENOENT;
}

static int
sv_rails_raise_cx(uint32_t corner)
{
	uint32_t addr = 0, aux_len = 0;
	uint64_t aux_pa = 0;
	if (sv_cmddb_aux("cx.lvl", &addr, &aux_pa, &aux_len) != 0 || aux_len < 2) {
		return 0;
	}
	uint16_t vl[32];
	unsigned n = aux_len / 2;
	if (n > 32) n = 32;
	for (unsigned i = 0; i < n; i++) {
		uint32_t w = sv_rd32(aux_pa + (i & ~1u) * 2ULL);
		vl[i] = (uint16_t)((i & 1u) ? (w >> 16) : (w & 0xffffu));
	}
	int top = -1, target = -1;
	for (unsigned i = 0; i < n; i++) {
		if (vl[i] != 0) {
			top = (int)i;
			if (target < 0 && vl[i] >= corner) {
				target = (int)i;
			}
		}
	}
	if (top < 0) {
		return 0;
	}
	if (target < 0) {
		target = top;
	}
	uint32_t prev = 0;
	bool known = (sweet_rpmh_last_vote(addr, &prev) == 0);
	if (!known) {
		for (unsigned t = 0; t < 8 && !known; t++) {
			if (t >= 2 && t < 5) continue;
			uint32_t en = 0, addrs[16], datas[16];
			unsigned nc = 0;
			if (sweet_rpmh_tcs_peek(t, &en, addrs, datas, 16, &nc) == 0) {
				for (unsigned c = 0; c < nc; c++) {
					if (addrs[c] == addr) {
						prev = datas[c];
						known = true;
						break;
					}
				}
			}
		}
	}
	if (known && prev > 0 && (prev >= n || vl[prev] == 0)) {
		known = false;
	}
	if (known && prev >= (uint32_t)target) {
		return 0;
	}
	uint32_t want = known ? (uint32_t)target : (uint32_t)top;
	if (want == 0) {
		return 0;
	}
	uint32_t off = 0;
	int err = sweet_rpmh_write("cx.lvl", 1, &off, &want);
	if (err) {
		SV_SAY("cx.lvl vote %u failed (%d)\n", want, err);
		return -err;
	}
	sv.cx_voted = true;
	sv.cx_known = known;
	sv.cx_addr = addr;
	sv.cx_prev = prev;
	sv.cx_val = want;
	SV_SAY("cx.lvl raised to %u (prev %s%u)\n", want, known ? "" : "unknown/", prev);
	return 0;
}

static void
sv_rails_restore_cx(void)
{
	if (!sv.cx_voted) {
		return;
	}
	sv.cx_voted = false;
	if (!sv.cx_known || sv.cx_prev == 0) {
		return;
	}
	uint32_t cur = 0;
	if (sweet_rpmh_last_vote(sv.cx_addr, &cur) == 0 && cur == sv.cx_val) {
		uint32_t off = 0;
		(void)sweet_rpmh_write("cx.lvl", 1, &off, &sv.cx_prev);
	}
}

static int
sv_tbu_vote_on(void)
{
	uint32_t v = sv_rd32(SV_GCC_TBU_VOTE);
	if (!(v & SV_TBU_COLLAPSE)) {
		return (v & SV_PWR_ON) ? 0 : -ETIMEDOUT;
	}
	sv_wr32(SV_GCC_TBU_VOTE, v & ~SV_TBU_COLLAPSE);
	sv.tbu_voted = true;
	uint64_t t0 = sv_now_ms();
	while (!(sv_rd32(SV_GCC_TBU_VOTE) & SV_PWR_ON)) {
		if (sv_now_ms() - t0 >= 100) {
			SV_SAY("tbu vote timeout (0x%08x)\n", sv_rd32(SV_GCC_TBU_VOTE));
			sv_wr32(SV_GCC_TBU_VOTE, v);
			sv.tbu_voted = false;
			return -ETIMEDOUT;
		}
		sv_sleep_ms(1);
	}
	return 0;
}

static void
sv_tbu_vote_off(void)
{
	if (!sv.tbu_voted) {
		return;
	}
	sv.tbu_voted = false;
	uint32_t v = sv_rd32(SV_GCC_TBU_VOTE);
	sv_wr32(SV_GCC_TBU_VOTE, v | SV_TBU_COLLAPSE);
}

static uint32_t
sv_bcm_cmd(const char *res, uint64_t kbps, unsigned bw, unsigned ports, bool abib)
{
	if (!kbps) {
		return SV_BCM_OFF;
	}
	uint64_t aux_pa = 0;
	uint32_t aux_len = 0;
	if (sv_cmddb_aux(res, NULL, &aux_pa, &aux_len) != 0 || aux_len < 6) {
		return SV_BCM_ON;
	}
	uint32_t unit = sv_rd32(aux_pa), width = sv_rd32(aux_pa + 4) & 0xffffu;
	if (!unit || !width) {
		return SV_BCM_ON;
	}
	uint64_t x = (kbps * 1000ULL * width) / ((uint64_t)bw * ports) / unit;
	uint64_t y = abib ? ((kbps * 1000ULL * width) / bw / unit) : x;
	if (!x) x = 1;
	if (!y) y = 1;
	if (x > 0x3fffULL) x = 0x3fffULL;
	if (y > 0x3fffULL) y = 0x3fffULL;
	return (1u << 30) | (1u << 29) | ((uint32_t)x << 14) | (uint32_t)y;
}

static int
sv_bcm_send(const char *res, uint32_t val)
{
	uint32_t off = 0;
	int err;
	if (sv_bus_on && sweet_rpmh_agg_get() != 0) {
		err = sweet_rpmh_vote(SV_RPMH_CLIENT, res, 1, &off, &val);
	} else {
		err = sweet_rpmh_write(res, 1, &off, &val);
	}
	if (err) {
		SV_SAY("BCM %s=0x%08x failed (%d)\n", res, val, err);
	}
	return err ? -err : 0;
}

static int
sv_bus_vote_kbps(uint64_t kbps)
{
	int rc = 0;
	if (sv_bus_on && sweet_rpmh_agg_get() != 0) {
		static const struct { const char *res; unsigned bw, ports, kind; } full[] = {
			{ "MM3", 32, 1, 0 }, { "MM2", 32, 1, 0 }, { "SH0", 16, 2, 0 },
			{ "MC0",  4, 2, 0 }, { "ACV",  0, 0, 1 }, { "CN0",  4, 1, 2 },
		};
		unsigned nf = (unsigned)(sizeof(full) / sizeof(full[0]));
		for (unsigned k = 0; k < nf; k++) {
			unsigned i = kbps ? k : (nf - 1u - k);
			uint32_t v;
			if (full[i].kind == 1) {
				v = kbps ? ((1u << 30) | (1u << 29) | 0x8u) : SV_BCM_OFF;
			} else {
				uint64_t r = (full[i].kind == 2) ? (kbps ? 1000ULL : 0ULL) : kbps;
				v = sv_bcm_cmd(full[i].res, r, full[i].bw, full[i].ports, true);
			}
			rc |= sv_bcm_send(full[i].res, v);
		}
		return rc;
	}
	if (kbps) {
		rc |= sv_bcm_send("MM3", SV_BCM_ON);
		rc |= sv_bcm_send("MM2", SV_BCM_ON);
	} else {
		rc |= sv_bcm_send("MM2", SV_BCM_OFF);
		rc |= sv_bcm_send("MM3", SV_BCM_OFF);
	}
	return rc;
}

static uint64_t
sv_bus_kbps_for(unsigned w, unsigned h, unsigned fps)
{
	uint64_t mbs = (uint64_t)((w + 15u) / 16u) * ((h + 15u) / 16u) * (fps ? fps : 30u);
	uint64_t k = 143000ULL + (mbs > 11880ULL ? (mbs - 11880ULL) * 850ULL / 1000ULL : 0ULL);
	return k > 6533000ULL ? 6533000ULL : k;
}

/* ---- SMMU window bank + non-pixel secure bank + hyp_assign ---- */
static uint64_t
sv_smmu_cbp(int cb)
{
	return SV_SMMU_PA + (uint64_t)sv.smmu_npage * sv.smmu_psize + (uint64_t)cb * sv.smmu_psize;
}

static bool
sv_sid_match(uint32_t smr, uint32_t sid, uint32_t mask)
{
	uint32_t sm = (smr >> 16) & 0x7fffu, id = smr & 0x7fffu;
	return ((id ^ sid) & ~(sm | mask) & 0x7fffu) == 0;
}

static int
sv_smmu_release_one(const struct sv_smmu_saved *m)
{
	if (m->slot < 0) {
		return 0;
	}
	uint64_t s = SV_SMMU_PA;
	uint32_t smr = sv_rd32(s + 0x800 + 4ULL * m->slot);
	uint32_t s2cr = sv_rd32(s + 0xc00 + 4ULL * m->slot);
	if (m->sid && ((smr & 0x80007fffu) != (0x80000000u | (m->sid & 0x7fffu)) ||
	    ((s2cr >> 16) & 3u) != 0 || (s2cr & 0xffu) != (uint32_t)m->cb)) {
		SV_SAY("SMR%d no longer ours (0x%08x/0x%08x), left alone\n", m->slot, smr, s2cr);
		return 0;
	}
	uint64_t gr1 = s + sv.smmu_psize;
	uint64_t cbp = sv_smmu_cbp(m->cb);
	sv_wr32(s + 0x800 + 4ULL * m->slot, m->smr & ~0x80000000u);
	sv_wr32(s + 0xc00 + 4ULL * m->slot, m->s2cr);
	sv_wr32(s + 0x70, 0);
	uint64_t t0 = sv_now_ms();
	while ((sv_rd32(s + 0x74) & 1u) && sv_now_ms() - t0 < 1000) {
		sv_sleep_ms(1);
	}
	sv_wr32(cbp, m->sctlr);
	sv_wr32(gr1 + 4ULL * m->cb, m->cbar);
	sv_wr32(gr1 + 0x800 + 4ULL * m->cb, m->cba2r);
	return (sv_rd32(s + 0x800 + 4ULL * m->slot) >> 31) ? -EIO : 0;
}

static int
sv_smmu_window_setup(void)
{
	uint64_t s = SV_SMMU_PA;
	uint64_t used[4] = { 0 };
	int cb = -1, slot[SV_NSID];

	for (uint32_t i = 0; i < sv.smmu_nsmr && i < 128; i++) {
		uint32_t smr = sv_rd32(s + 0x800 + 4ULL * i);
		uint32_t s2cr = sv_rd32(s + 0xc00 + 4ULL * i);
		if ((smr >> 31) && ((s2cr >> 16) & 3u) == 0) {
			used[(s2cr & 0xffu) / 64] |= 1ULL << ((s2cr & 0xffu) % 64);
		}
		for (unsigned k = 0; k < SV_NSID && (smr >> 31); k++) {
			if (sv_sid_match(smr, sv_venus_sids[k], 0)) {
				SV_SAY("SMR%u (0x%08x) already matches Venus SID 0x%x\n", i, smr, sv_venus_sids[k]);
				return -EBUSY;
			}
		}
	}
	for (uint32_t c = 0; c < sv.smmu_ncb && c < 256; c++) {
		uint64_t cbp = sv_smmu_cbp((int)c);
		uint32_t cbar = sv_rd32(s + sv.smmu_psize + 4ULL * c);
		if (!(used[c / 64] & (1ULL << (c % 64))) && !(sv_rd32(cbp) & 1u) &&
		    (cbar == 0 || cbar == SV_CB_CBAR || cbar == SV_R_CBAR)) {
			cb = (int)c;
			break;
		}
	}
	for (unsigned k = 0; k < SV_NSID; k++) {
		slot[k] = -1;
		for (uint32_t i = 0; i < sv.smmu_nsmr && i < 128 && slot[k] < 0; i++) {
			bool taken = false;
			for (unsigned j = 0; j < k; j++) {
				if (slot[j] == (int)i) taken = true;
			}
			if (!(sv_rd32(s + 0x800 + 4ULL * i) >> 31) && !taken) {
				slot[k] = (int)i;
			}
		}
		if (slot[k] < 0) {
			SV_SAY("no free SMR for SID 0x%x\n", sv_venus_sids[k]);
			return -ENOSPC;
		}
	}
	if (cb < 0) {
		SV_SAY("no free SMMU context bank\n");
		return -ENOSPC;
	}
	uint64_t gr1 = s + sv.smmu_psize;
	uint64_t cbp = sv_smmu_cbp(cb);
	for (unsigned k = 0; k < SV_NSID; k++) {
		sv.smrs[k] = (struct sv_smmu_saved){
			.slot  = slot[k],
			.cb    = cb,
			.sid   = sv_venus_sids[k],
			.smr   = sv_rd32(s + 0x800 + 4ULL * slot[k]),
			.s2cr  = sv_rd32(s + 0xc00 + 4ULL * slot[k]),
			.cbar  = sv_rd32(gr1 + 4ULL * cb),
			.cba2r = sv_rd32(gr1 + 0x800 + 4ULL * cb),
			.sctlr = sv_rd32(cbp),
		};
	}

	uint32_t l1_off = (uint32_t)(SV_SMMU_TBL_PA - SV_QBLK_PA);
	uint32_t l2_off = l1_off + 0x1000u;
	uint64_t l1_pa = SV_SMMU_TBL_PA, l2_pa = SV_SMMU_TBL_PA + 0x1000ULL;
	volatile uint64_t *l1 = (volatile uint64_t *)(sv.qblk + l1_off);
	volatile uint64_t *l2 = (volatile uint64_t *)(sv.qblk + l2_off);
	for (int i = 0; i < 512; i++) {
		l1[i] = 0;
		l2[i] = 0;
	}
	l1[(SV_FIXED_LO >> 30) & 0x1ffu] = l2_pa | 3ULL;
	for (uint64_t o = 0; o < SV_FIXED_HI - SV_FIXED_LO; o += 0x200000ULL) {
		l2[((SV_FIXED_LO + o) >> 21) & 0x1ffu] = (SV_FIXED_LO + o) | (SV_R_PAGE & ~2ULL);
	}
	__builtin_arm_dsb(0xf);

	uint64_t asid = (uint64_t)cb << 48;
	sv_wr32(cbp, 0);
	sv_wr32(cbp + 0x58, 0xffffffffu);
	sv_wr64(cbp + 0x20, l1_pa | asid);
	sv_wr64(cbp + 0x28, 0);
	sv_wr32(cbp + 0x30, SV_R_TCR);
	sv_wr32(cbp + 0x10, SV_R_TCR2);
	sv_wr32(cbp + 0x38, SV_R_MAIR0);
	sv_wr32(cbp + 0x3c, 0);
	sv_wr32(gr1 + 0x800 + 4ULL * cb, SV_CB_CBA2R);
	sv_wr32(gr1 + 4ULL * cb, SV_R_CBAR);
	sv_wr32(cbp + 0x610, (uint32_t)cb);
	sv_wr32(cbp + 0x618, 0);
	sv_wr32(cbp + 0x7f0, 0);
	uint64_t t0 = sv_now_ms();
	while ((sv_rd32(cbp + 0x7f4) & 1u) && sv_now_ms() - t0 < 1000) {
		sv_sleep_ms(1);
	}
	sv_wr32(cbp, SV_R_SCTLR);
	for (unsigned k = 0; k < SV_NSID; k++) {
		sv_wr32(s + 0xc00 + 4ULL * slot[k], (uint32_t)cb);
		sv_wr32(s + 0x800 + 4ULL * slot[k], 0x80000000u | sv_venus_sids[k]);
	}
	sv_wr32(s + 0x70, 0);
	t0 = sv_now_ms();
	while ((sv_rd32(s + 0x74) & 1u) && sv_now_ms() - t0 < 1000) {
		sv_sleep_ms(1);
	}
	sv.nsmr = (int)SV_NSID;
	sv.win_cb = cb;
	SV_SAY("SMMU window bank CB%d ready (%u SIDs, L1 0x%llx)\n", cb, SV_NSID, l1_pa);
	return 0;
}

static int
sv_hyp_assign_vm(uint64_t pa, uint64_t len, const uint32_t *src, int nsrc,
    const uint32_t *dst, const uint32_t *perm, int ndst)
{
	if (nsrc < 1 || nsrc > 4 || ndst < 1 || ndst > 4) {
		return -EINVAL;
	}
	vm_offset_t sva = 0;
	if (kmem_alloc_contig(kernel_map, &sva, PAGE_SIZE, PAGE_MASK, 0, 0,
	    KMA_DATA | KMA_ZERO, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return -ENOMEM;
	}
	ppnum_t pn = pmap_find_phys(kernel_pmap, (addr64_t)sva);
	if (!pn) {
		kmem_free(kernel_map, sva, PAGE_SIZE);
		return -ENOMEM;
	}
	uint64_t t = ptoa_64(pn);
	uint8_t *vp = (uint8_t *)sva;
	uint64_t mem[2] = { pa, len };
	struct { uint32_t vm, perm; uint64_t ctx; uint32_t ctx_size, pad; } d[4];
	bzero(d, sizeof(d));
	for (int i = 0; i < ndst; i++) {
		d[i].vm = dst[i];
		d[i].perm = perm[i];
	}
	uint64_t ext[7] = { 4ULL * (uint64_t)nsrc, t + 128ULL, sizeof(d[0]) * (uint64_t)ndst, 0, 0, 0, 0 };
	memcpy(vp, mem, sizeof(mem));
	memcpy(vp + 64, src, 4ULL * (uint64_t)nsrc);
	memcpy(vp + 128, d, sizeof(d[0]) * (uint64_t)ndst);
	memcpy(vp + 512, ext, sizeof(ext));
	flush_dcache64((addr64_t)t, PAGE_SIZE, TRUE);
	uint64_t x[8] = { SV_SCM_HYP_ASSIGN, 0x1117ULL, t, sizeof(mem), t + 64ULL, t + 512ULL, 0, 0 };
	sweet_smc(x);
	kmem_free(kernel_map, sva, PAGE_SIZE);
	return x[0] == 0 ? 0 : -EIO;
}

static int
sv_hyp_assign(uint64_t pa, uint64_t len, uint32_t from, uint32_t to, uint32_t perm)
{
	return sv_hyp_assign_vm(pa, len, &from, 1, &to, &perm, 1);
}

static void
sv_np_unassign(void)
{
	if (sv.np_bank_on) {
		(void)sv_smmu_release_one(&sv.np_saved);
		sv.np_saved.slot = -1;
		sv.np_bank_on = false;
	}
	if (sv.np_assigned && sv_hyp_assign(sv.np_pa, sv.np_len, SV_VMID_CP_NP, SV_VMID_HLOS, 7) == 0) {
		sv.np_assigned = false;
	}
	if (sv.np_tbl_va && sv.np_tbl_assigned) {
		static const uint32_t src[] = { SV_VMID_HLOS, SV_VMID_CP_NP };
		static const uint32_t dst[] = { SV_VMID_HLOS };
		static const uint32_t perm[] = { 7 };
		if (sv_hyp_assign_vm(sv.np_tbl_pa, 3 * 0x1000ULL, src, 2, dst, perm, 1) == 0) {
			sv.np_tbl_assigned = false;
		}
	}
	if (sv.np_tbl_va && !sv.np_tbl_assigned) {
		kmem_free(kernel_map, sv.np_tbl_va, PAGE_SIZE);
		sv.np_tbl_va = 0;
		sv.np_tbl_pa = 0;
	}
}

/* CVP secure non-pixel persist buffer (0x1304/0xe0 bank + hyp_assign VMID_CP_NP) */
static uint32_t
sv_np_persist(uint32_t size, uint32_t iova)
{
	uint64_t len = ((uint64_t)size + 0xffffULL) & ~0xffffULL;
	if (sv.np_assigned || sv.np_bank_on || len == 0 || len > SV_NP_SLOT_SZ ||
	    (iova & 0xfffu) || ((uint64_t)iova + len > (1ULL << 32)) ||
	    ((iova ^ (iova + len - 1ULL)) >> 21)) {
		return 0;
	}
	uint64_t pa = SV_NP_SLOT_PA;
	(void)sv_hyp_assign(pa, len, SV_VMID_CP_NP, SV_VMID_HLOS, 7);

	vm_offset_t tmp = ml_io_map_unmappable((vm_offset_t)pa, (vm_size_t)len, VM_WIMG_IO);
	if (!tmp) {
		return 0;
	}
	volatile uint32_t *z = (volatile uint32_t *)tmp;
	for (uint64_t i = 0; i < len / 4; i++) {
		z[i] = 0;
	}
	__builtin_arm_dsb(0xf);
	ml_io_unmap(tmp, (vm_size_t)len);

	if (sv_hyp_assign(pa, len, SV_VMID_HLOS, SV_VMID_CP_NP, 6) != 0) {
		return 0;
	}
	sv.np_pa = pa;
	sv.np_len = len;
	sv.np_assigned = true;

	vm_offset_t tva = 0;
	if (kmem_alloc_contig(kernel_map, &tva, PAGE_SIZE, PAGE_MASK, 0, 0,
	    KMA_DATA | KMA_ZERO, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		sv_np_unassign();
		return 0;
	}
	ppnum_t pn = pmap_find_phys(kernel_pmap, (addr64_t)tva);
	if (!pn) {
		kmem_free(kernel_map, tva, PAGE_SIZE);
		sv_np_unassign();
		return 0;
	}
	uint64_t tpa = ptoa_64(pn);
	uint64_t *l1 = (uint64_t *)(tva);
	uint64_t *l2 = (uint64_t *)(tva + 0x1000);
	uint64_t *l3 = (uint64_t *)(tva + 0x2000);
	l1[(iova >> 30) & 0x1ffu] = (tpa + 0x1000ULL) | 3ULL;
	l2[(iova >> 21) & 0x1ffu] = (tpa + 0x2000ULL) | 3ULL;
	for (uint64_t o = 0; o < len; o += 0x1000ULL) {
		l3[((iova + o) >> 12) & 0x1ffu] = (pa + o) | SV_R_PAGE;
	}
	flush_dcache64((addr64_t)tpa, 3 * 0x1000u, TRUE);
	sv.np_tbl_va = tva;
	sv.np_tbl_pa = tpa;

	static const uint32_t src[] = { SV_VMID_HLOS };
	static const uint32_t dst[] = { SV_VMID_HLOS, SV_VMID_CP_NP };
	static const uint32_t perm[] = { 6, 4 };
	if (sv_hyp_assign_vm(tpa, 3 * 0x1000ULL, src, 1, dst, perm, 2) != 0) {
		sv_np_unassign();
		return 0;
	}
	sv.np_tbl_assigned = true;

	uint64_t s = SV_SMMU_PA;
	uint64_t used[4] = { 0 };
	int slot = -1, cb = -1;
	for (uint32_t i = 0; i < sv.smmu_nsmr && i < 128; i++) {
		uint32_t smr = sv_rd32(s + 0x800 + 4ULL * i);
		uint32_t s2cr = sv_rd32(s + 0xc00 + 4ULL * i);
		if ((smr >> 31) && sv_sid_match(smr, 0x1304u, 0xe0u)) {
			sv_np_unassign();
			return 0;
		}
		if ((smr >> 31) && ((s2cr >> 16) & 3u) == 0) {
			used[(s2cr & 0xffu) / 64] |= 1ULL << ((s2cr & 0xffu) % 64);
		}
		if (!(smr >> 31) && slot < 0) {
			slot = (int)i;
		}
	}
	for (uint32_t c = 0; c < sv.smmu_ncb && c < 256; c++) {
		uint64_t cbp = sv_smmu_cbp((int)c);
		uint32_t cbar = sv_rd32(s + sv.smmu_psize + 4ULL * c);
		bool ours = (cbar == SV_R_CBAR && (sv_rd32(cbp + 0x24) >> 16) == c);
		if (!(used[c / 64] & (1ULL << (c % 64))) && !(sv_rd32(cbp) & 1u) && (cbar == 0 || ours)) {
			cb = (int)c;
			break;
		}
	}
	if (slot < 0 || cb < 0) {
		sv_np_unassign();
		return 0;
	}
	uint64_t gr1 = s + sv.smmu_psize, cbp = sv_smmu_cbp(cb);
	sv.np_saved = (struct sv_smmu_saved){
		.slot  = slot,
		.cb    = cb,
		.sid   = 0,
		.smr   = sv_rd32(s + 0x800 + 4ULL * slot),
		.s2cr  = sv_rd32(s + 0xc00 + 4ULL * slot),
		.cbar  = sv_rd32(gr1 + 4ULL * cb),
		.cba2r = sv_rd32(gr1 + 0x800 + 4ULL * cb),
		.sctlr = sv_rd32(cbp),
	};
	sv_wr32(cbp, 0);
	sv_wr32(cbp + 0x58, 0xffffffffu);
	sv_wr64(cbp + 0x20, tpa | ((uint64_t)cb << 48));
	sv_wr64(cbp + 0x28, 0);
	sv_wr32(cbp + 0x30, SV_R_TCR);
	sv_wr32(cbp + 0x10, SV_R_TCR2);
	sv_wr32(cbp + 0x38, SV_R_MAIR0);
	sv_wr32(cbp + 0x3c, 0);
	sv_wr32(gr1 + 0x800 + 4ULL * cb, SV_CB_CBA2R);
	sv_wr32(gr1 + 4ULL * cb, SV_R_CBAR);
	sv_wr32(cbp + 0x610, (uint32_t)cb);
	sv_wr32(cbp + 0x618, 0);
	sv_wr32(cbp + 0x7f0, 0);
	uint64_t t0 = sv_now_ms();
	while ((sv_rd32(cbp + 0x7f4) & 1u) && sv_now_ms() - t0 < 1000) {
		sv_sleep_ms(1);
	}
	sv_wr32(cbp, SV_R_SCTLR);
	sv_wr32(s + 0xc00 + 4ULL * slot, (uint32_t)cb);
	sv_wr32(s + 0x800 + 4ULL * slot, 0x80000000u | (0xe0u << 16) | 0x1304u);
	sv_wr32(s + 0x70, 0);
	t0 = sv_now_ms();
	while ((sv_rd32(s + 0x74) & 1u) && sv_now_ms() - t0 < 1000) {
		sv_sleep_ms(1);
	}
	sv.np_bank_on = true;
	SV_SAY("CVP secure non-pixel persist 0x%llx+0x%llx at IOVA 0x%x via CB%d SMR%d\n",
	    pa, len, iova, cb, slot);
	return iova;
}

/* ---- Power on / power off (Lucid PLL0, RCG, GDSCs, branches, GCC) ---- */
static int
sv_branch_on(uint32_t pa, const char *name)
{
	if (sv_upd(pa, SV_CBCR_EN, SV_CBCR_EN, name) != 0) {
		return -EIO;
	}
	if (sv_poll_reg(pa, SV_CLK_OFF, 0, 100) != 0) {
		SV_SAY("STOP: %s stayed off (0x%08x)\n", name, sv_vrd(pa));
		return -ETIMEDOUT;
	}
	return 0;
}

static void
sv_branch_off(uint32_t pa, const char *name, int voted)
{
	(void)sv_upd(pa, SV_CBCR_EN, 0, name);
	if (voted) {
		delay(10);
	} else {
		(void)sv_poll_reg(pa, SV_CLK_OFF, SV_CLK_OFF, 100);
	}
}

static int
sv_gdsc_on(uint32_t pa, const char *name)
{
	uint32_t v = sv_vrd(pa);
	if (v & SV_HW_CONTROL) {
		(void)sv_upd(pa, SV_HW_CONTROL, 0, name);
	}
	if (sv_upd(pa, SV_SW_COLLAPSE, 0, name) != 0) {
		return -EIO;
	}
	if (sv_poll_reg(pa, SV_PWR_ON, SV_PWR_ON, 100) != 0) {
		SV_SAY("STOP: GDSC %s did not power on (0x%08x)\n", name, sv_vrd(pa));
		return -ETIMEDOUT;
	}
	return 0;
}

static void
sv_gdsc_off(uint32_t pa, const char *name)
{
	if (sv_vrd(pa) & SV_HW_CONTROL) {
		(void)sv_upd(pa, SV_HW_CONTROL, 0, name);
	}
	(void)sv_upd(pa, SV_SW_COLLAPSE, SV_SW_COLLAPSE, name);
	(void)sv_poll_reg(pa, SV_PWR_ON, 0, 100);
}

static int
sv_pll_on(uint32_t l, uint32_t alpha)
{
	uint32_t m = sv_vrd(SV_PLL_MODE), op = sv_vrd(SV_PLL_OPMODE);
	if (m & SV_VOTE_FSM_ENA) {
		SV_SAY("STOP: pll0 in FSM vote mode (0x%08x)\n", m);
		return -EIO;
	}
	if ((op & SV_PLL_RUN) && (m & SV_OUTCTRL)) {
		if ((sv_vrd(SV_PLL_L) & 0xffffu) == l && (!alpha || (sv_vrd(SV_PLL_FRAC) & 0xffffu) == alpha)) {
			return 0;
		}
		SV_SAY("STOP: pll0 already running at L 0x%x (want 0x%x)\n", sv_vrd(SV_PLL_L), l);
		return -EIO;
	}
	if ((m & ~(SV_RESET_N | SV_UPDATE_BYPASS | SV_LOCK_DET | SV_PCAL_DONE)) || (op & SV_PLL_RUN)) {
		SV_SAY("STOP: pll0 MODE 0x%08x not reset/standby\n", m);
		return -EIO;
	}
	if (sv_wr(SV_PLL_L, l, "pll0 L") != 0) return -EIO;
	if (alpha || (sv_vrd(SV_PLL_FRAC) & 0xffffu)) {
		if (sv_wr(SV_PLL_FRAC, alpha, "pll0 ALPHA") != 0) return -EIO;
	}
	if (sv_wr(SV_PLL_CAL_L, 0x44u, "pll0 CAL_L") != 0 ||
	    sv_wr(SV_PLL_CONFIG, 0x20485699u, "pll0 CFG") != 0 ||
	    sv_wr(SV_PLL_CONFIG_U, 0x00002261u, "pll0 CFG_U") != 0 ||
	    sv_wr(SV_PLL_CONFIG_U1, 0x329a699cu, "pll0 CFG_U1") != 0 ||
	    sv_wr(SV_PLL_USER, 0x00000001u, "pll0 USER") != 0 ||
	    sv_wr(SV_PLL_USER_U, 0x00000805u, "pll0 USER_U") != 0 ||
	    sv_wr(SV_PLL_TEST_U1, 0x01800000u, "pll0 TEST_U1") != 0 ||
	    sv_upd(SV_PLL_MODE, SV_UPDATE_BYPASS, SV_UPDATE_BYPASS, "pll0 UPDATE_BYPASS") != 0 ||
	    sv_upd(SV_PLL_MODE, SV_OUTCTRL, 0, "pll0 OUTCTRL off") != 0 ||
	    sv_wr(SV_PLL_OPMODE, 0, "pll0 STANDBY") != 0 ||
	    sv_upd(SV_PLL_MODE, SV_RESET_N, SV_RESET_N, "pll0 RESET_N") != 0 ||
	    sv_wr(SV_PLL_OPMODE, SV_PLL_RUN, "pll0 RUN") != 0) {
		return -EIO;
	}
	if (sv_poll_reg(SV_PLL_MODE, SV_LOCK_DET, SV_LOCK_DET, 100) != 0) {
		SV_SAY("STOP: pll0 lock timeout (MODE 0x%08x)\n", sv_vrd(SV_PLL_MODE));
		(void)sv_wr(SV_PLL_OPMODE, 0, "pll0 STANDBY");
		return -ETIMEDOUT;
	}
	if (sv_upd(SV_PLL_USER, SV_PLL_OUT_MASK, SV_PLL_OUT_MASK, "pll0 outputs") != 0 ||
	    sv_upd(SV_PLL_MODE, SV_OUTCTRL, SV_OUTCTRL, "pll0 OUTCTRL") != 0) {
		return -EIO;
	}
	return 0;
}

static void
sv_pll_off(void)
{
	uint32_t m = sv_vrd(SV_PLL_MODE);
	if ((m & SV_VOTE_FSM_ENA) || (!(m & SV_OUTCTRL) && !(sv_vrd(SV_PLL_OPMODE) & SV_PLL_RUN))) {
		return;
	}
	(void)sv_upd(SV_PLL_MODE, SV_OUTCTRL, 0, "pll0 OUTCTRL off");
	(void)sv_upd(SV_PLL_USER, SV_PLL_OUT_MASK, 0, "pll0 outputs off");
	(void)sv_wr(SV_PLL_OPMODE, 0, "pll0 STANDBY");
}

static int
sv_rcg_set(uint32_t src, uint32_t divf, const char *why)
{
	uint32_t cfg = sv_vrd(SV_IRIS_CFG);
	cfg &= ~((0x7u << 8) | 0x1fu | (3u << 12) | (1u << 20));
	cfg |= (src << 8) | divf;
	if (sv_wr(SV_IRIS_CFG, cfg, why) != 0 ||
	    sv_upd(SV_IRIS_RCG, 1u, 1u, "iris rcg UPDATE") != 0 ||
	    sv_poll_reg(SV_IRIS_RCG, 1u, 0, 100) != 0) {
		SV_SAY("STOP: iris rcg update failed (%s)\n", why);
		return -EIO;
	}
	return 0;
}

static int
sv_gcc_on(uint32_t pa, const char *name)
{
	if (!(sv_rd32(pa) & SV_CBCR_EN)) {
		sv_wr32(pa, sv_rd32(pa) | SV_CBCR_EN);
	}
	uint64_t t0 = sv_now_ms();
	while (sv_rd32(pa) & SV_CLK_OFF) {
		if (sv_now_ms() - t0 >= 100) {
			SV_SAY("STOP: %s stayed off (0x%08x)\n", name, sv_rd32(pa));
			return -ETIMEDOUT;
		}
		sv_sleep_ms(1);
	}
	return 0;
}

static void
sv_ahb_hwctl_clear(void)
{
	uint32_t v = sv_rd32(SV_GCC_AHB);
	if (v & SV_GCC_HW_CTL) {
		sv_wr32(SV_GCC_AHB, v & ~SV_GCC_HW_CTL);
		sv.ahb_hwctl_cleared = true;
	}
}

static void
sv_ahb_hwctl_restore(void)
{
	if (!sv.ahb_hwctl_cleared) {
		return;
	}
	sv.ahb_hwctl_cleared = false;
	sv_wr32(SV_GCC_AHB, sv_rd32(SV_GCC_AHB) | SV_GCC_HW_CTL);
}

static int
sv_hw_power_off(bool allow_with_pas)
{
	if (sv.pas_loaded && !allow_with_pas) {
		SV_SAY("refused power_off with PAS image still loaded\n");
		return -EBUSY;
	}
	if (sv_ahb_on()) {
		for (unsigned i = (unsigned)SV_NBR; i-- > 0;) {
			sv_branch_off(sv_branches[i].pa, sv_branches[i].name, sv_branches[i].voted);
		}
		if (sv_vrd(SV_GDSC_MVS1) & SV_HW_CONTROL)
			(void)sv_upd(SV_GDSC_MVS1, SV_HW_CONTROL, 0, "mvs1 SW");
		if (sv_vrd(SV_GDSC_MVS0) & SV_HW_CONTROL)
			(void)sv_upd(SV_GDSC_MVS0, SV_HW_CONTROL, 0, "mvs0 SW");
		sv_gdsc_off(SV_GDSC_MVS1, "mvs1");
		sv_gdsc_off(SV_GDSC_MVS0, "mvs0");
		sv_gdsc_off(SV_GDSC_MVSC, "mvsc");
		if (!(sv_vrd(SV_PLL_MODE) & SV_VOTE_FSM_ENA) && ((sv_vrd(SV_IRIS_CFG) >> 8) & 7u) == 1u) {
			(void)sv_rcg_set(0, 1, "iris rcg park XO");
		}
		sv_pll_off();
	}
	if (sv_rd32(SV_GCC_AXI) & SV_CBCR_EN) {
		sv_wr32(SV_GCC_AXI, sv_rd32(SV_GCC_AXI) & ~SV_CBCR_EN);
	}
	sv_ahb_hwctl_restore();
	sv_tbu_vote_off();
	sv_rails_restore_cx();
	return sv_bus_vote_kbps(0);
}

static int
sv_hw_power_on(void)
{
	sv.gate_failed = false;
	if (sv_bus_vote_kbps(6533000ULL) != 0) {
		goto fail;
	}
	if (sv_rails_raise_cx(64) != 0) {
		goto fail;
	}
	if (sv_tbu_vote_on() != 0) {
		goto fail;
	}
	sv_ahb_hwctl_clear();
	if (sv_gcc_on(SV_GCC_AHB, "gcc_video_ahb") != 0 ||
	    sv_gcc_on(SV_GCC_AXI, "gcc_video_axi") != 0) {
		goto fail;
	}
	uint32_t ef = sv_rd32(SV_EFUSE_VIDEO);
	uint32_t l = (ef & (SV_EFUSE_NO_MPIPE | SV_EFUSE_NO_FMAX)) ? 0x14u : 0x19u;
	if (sv_pll_on(l, 0) != 0 || sv_rcg_set(1, 3, "iris rcg PLL0 /2") != 0) {
		goto fail;
	}
	if (sv_vrd(SV_VIDEO_CC_XO) & SV_CLK_OFF) {
		if (sv_branch_on(SV_VIDEO_CC_XO, "video_cc_xo") != 0) {
			goto fail;
		}
	}
	if (sv_gdsc_on(SV_GDSC_MVSC, "mvsc") != 0 ||
	    sv_gdsc_on(SV_GDSC_MVS0, "mvs0") != 0 ||
	    sv_gdsc_on(SV_GDSC_MVS1, "mvs1") != 0) {
		goto fail;
	}
	for (unsigned i = 0; i < SV_NBR; i++) {
		if (sv_branch_on(sv_branches[i].pa, sv_branches[i].name) != 0) {
			goto fail;
		}
	}
	if (!sv_core_ok()) {
		SV_SAY("STOP: clock/GDSC dropped before WRAPPER_HW_VERSION read\n");
		goto fail;
	}
	uint32_t hwv = sv_rd32(SV_WRAP_HW_VER);
	SV_DBG("power_on ok, WRAPPER_HW_VERSION=0x%08x\n", hwv);
	return 0;

fail:
	(void)sv_hw_power_off(sv.pas_loaded);
	return -EIO;
}

/* ---- PAS SCM + VFS firmware loader ---- */
static int64_t
sv_scm_pil(uint32_t cmd, uint64_t arginfo, uint64_t a, uint64_t b, uint64_t c, uint64_t *r1)
{
	uint64_t x[8] = { SV_SCM_PIL(cmd), arginfo, a, b, c, 0, 0, 0 };
	sweet_smc(x);
	if (r1) *r1 = x[1];
	return (int64_t)x[0];
}

static int64_t
sv_pas_cmd(uint32_t cmd, const char *what)
{
	uint64_t r1 = 0;
	int64_t rc = sv_scm_pil(cmd, 1, SV_PAS_VENUS, 0, 0, &r1);
	SV_DBG("pas %s(%u) -> %lld/0x%llx\n", what, SV_PAS_VENUS, (long long)rc, r1);
	return rc ? rc : (int64_t)r1;
}

static int
sv_video_set_state(int st)
{
	uint64_t x[8] = { SV_SCM_VID_STATE, 2, (uint64_t)st, 0, 0, 0, 0, 0 };
	sweet_smc(x);
	SV_DBG("TZ video set state %d -> %lld/0x%llx\n", st, (long long)x[0], x[1]);
	return (x[0] || x[1]) ? -EIO : 0;
}

static uint8_t *
sv_vfs_read_all(const char *path, size_t max_len, size_t *len_out)
{
	if (rootvnode == NULLVP) {
		return NULL;
	}
	vfs_context_t ctx = vfs_context_kernel();
	vnode_t vp = NULLVP;
	if (vnode_lookup(path, 0, &vp, ctx) != 0) {
		return NULL;
	}
	struct vnode_attr va;
	VATTR_INIT(&va);
	VATTR_WANTED(&va, va_data_size);
	if (vnode_getattr(vp, &va, ctx) != 0 || va.va_data_size == 0 || va.va_data_size > max_len) {
		vnode_put(vp);
		return NULL;
	}
	size_t sz = (size_t)va.va_data_size;
	uint8_t *buf = kalloc_data(sz, Z_WAITOK);
	if (!buf) {
		vnode_put(vp);
		return NULL;
	}
	int resid = 0;
	int err = vn_rdwr(UIO_READ, vp, (caddr_t)buf, (int)sz, 0, UIO_SYSSPACE, 0,
	    vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
	vnode_put(vp);
	if (err != 0 || resid != 0) {
		kfree_data(buf, sz);
		return NULL;
	}
	*len_out = sz;
	return buf;
}

static bool
sv_vfs_exists(const char *path)
{
	if (rootvnode == NULLVP) {
		return false;
	}
	vfs_context_t ctx = vfs_context_kernel();
	vnode_t vp = NULLVP;
	if (vnode_lookup(path, 0, &vp, ctx) != 0) {
		return false;
	}
	vnode_put(vp);
	return true;
}

static const char *
sv_find_fw_dir(void)
{
	static const char *const dirs[] = {
		"/vendor/firmware",
		"/private/var/local/fw/venus",
		"/var/local/fw/venus",
	};
	char path[128];
	for (unsigned i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
		snprintf(path, sizeof(path), "%s/venus.mdt", dirs[i]);
		if (sv_vfs_exists(path)) {
			return dirs[i];
		}
	}
	return NULL;
}

struct sv_elf32_ph {
	uint32_t type, off, vaddr, paddr, filesz, memsz, flags, align;
};

static uint16_t sv_u16(const uint8_t *p) { return (uint16_t)((unsigned)p[0] | ((unsigned)p[1] << 8)); }
static uint32_t sv_u32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int
sv_fw_boot(void)
{
	const char *fw_dir = sv_find_fw_dir();
	if (!fw_dir) {
		SV_SAY("venus.mdt not found in /vendor/firmware or /private/var/local/fw/venus\n");
		return -ENOENT;
	}
	char path[160];
	snprintf(path, sizeof(path), "%s/venus.mdt", fw_dir);
	size_t mdt_len = 0;
	uint8_t *mdt = sv_vfs_read_all(path, 256 * 1024, &mdt_len);
	if (!mdt || mdt_len < 52 || memcmp(mdt, "\x7f""ELF\x01\x01\x01", 7) != 0) {
		SV_SAY("bad %s\n", path);
		if (mdt) kfree_data(mdt, mdt_len);
		return -EINVAL;
	}
	uint32_t phoff = sv_u32(mdt + 28);
	uint16_t phent = sv_u16(mdt + 42), phnum = sv_u16(mdt + 44);
	if (phent != 32 || phnum == 0 || phnum > 32 || phoff + 32u * phnum > mdt_len) {
		kfree_data(mdt, mdt_len);
		return -EINVAL;
	}
	struct sv_elf32_ph ph[32];
	int hash_idx = -1;
	uint64_t lo = UINT64_MAX, hi = 0;
	bool reloc = false;
	for (uint16_t i = 0; i < phnum; i++) {
		const uint8_t *q = mdt + phoff + 32u * i;
		ph[i].type   = sv_u32(q + 0);
		ph[i].off    = sv_u32(q + 4);
		ph[i].vaddr  = sv_u32(q + 8);
		ph[i].paddr  = sv_u32(q + 12);
		ph[i].filesz = sv_u32(q + 16);
		ph[i].memsz  = sv_u32(q + 20);
		ph[i].flags  = sv_u32(q + 24);
		ph[i].align  = sv_u32(q + 28);
		if (((ph[i].flags >> 24) & 7u) == 2u) {
			hash_idx = (int)i;
		} else if (ph[i].type == 1u && ph[i].memsz) {
			if (ph[i].paddr < lo) lo = ph[i].paddr;
			if ((uint64_t)ph[i].paddr + ph[i].memsz > hi) hi = (uint64_t)ph[i].paddr + ph[i].memsz;
			if (ph[i].flags & SV_MDT_RELOC) reloc = true;
		}
	}
	if (hash_idx < 0 || lo >= hi || hi - lo > SV_FW_SZ) {
		SV_SAY("bad venus.mdt phdrs (hash=%d span=0x%llx)\n", hash_idx, hi > lo ? hi - lo : 0ULL);
		kfree_data(mdt, mdt_len);
		return -EINVAL;
	}

	/* Build metadata = ELF header + phdrs + hash segment */
	size_t hdr_sz = 52u + 32u * phnum;
	uint8_t *hseg = NULL;
	size_t hseg_len = 0;
	const uint8_t *hash_ptr = NULL;
	uint32_t hash_sz = ph[hash_idx].filesz;
	if (ph[hash_idx].off + hash_sz <= mdt_len && hash_sz > 0) {
		hash_ptr = mdt + ph[hash_idx].off;
	} else {
		snprintf(path, sizeof(path), "%s/venus.b%02d", fw_dir, hash_idx);
		hseg = sv_vfs_read_all(path, 256 * 1024, &hseg_len);
		if (!hseg || hseg_len < hash_sz) {
			SV_SAY("missing hash segment %s\n", path);
			if (hseg) kfree_data(hseg, hseg_len);
			kfree_data(mdt, mdt_len);
			return -ENOENT;
		}
		hash_ptr = hseg;
	}
	size_t meta_len = hdr_sz + hash_sz;
	size_t meta_alloc = (meta_len + PAGE_MASK) & ~(size_t)PAGE_MASK;
	vm_offset_t meta_va = 0;
	if (kmem_alloc_contig(kernel_map, &meta_va, meta_alloc, PAGE_MASK, 0, 0,
	    KMA_DATA | KMA_ZERO, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		if (hseg) kfree_data(hseg, hseg_len);
		kfree_data(mdt, mdt_len);
		return -ENOMEM;
	}
	memcpy((void *)meta_va, mdt, hdr_sz);
	memcpy((uint8_t *)meta_va + hdr_sz, hash_ptr, hash_sz);
	ppnum_t meta_pn = pmap_find_phys(kernel_pmap, (addr64_t)meta_va);
	uint64_t meta_pa = ptoa_64(meta_pn);
	flush_dcache64((addr64_t)meta_pa, (unsigned)meta_alloc, TRUE);
	if (hseg) kfree_data(hseg, hseg_len);
	kfree_data(mdt, mdt_len);

	/* SMMU window bank before auth_and_reset */
	if (sv_smmu_window_setup() != 0) {
		kmem_free(kernel_map, meta_va, meta_alloc);
		return -EIO;
	}
	/* clock_config_on_enable_vpu5 */
	if (sv_wr(SV_WRAP_CGCDIS, 0, "CPU_CGC_DIS") != 0 ||
	    sv_wr(SV_WRAP_CLKCFG, 0, "CPU_CLOCK_CONFIG") != 0) {
		kmem_free(kernel_map, meta_va, meta_alloc);
		return -EIO;
	}

	uint64_t r1 = 0;
	(void)sv_scm_pil(7, 1, SV_PAS_VENUS, 0, 0, &r1);
	int64_t rc = sv_scm_pil(1, 2 | (2ULL << 6), SV_PAS_VENUS, meta_pa, 0, &r1);
	kmem_free(kernel_map, meta_va, meta_alloc);
	if (rc || r1) {
		SV_SAY("PAS init_image failed (%lld/0x%llx)\n", (long long)rc, r1);
		return -EIO;
	}
	sv.pas_loaded = true;

	if (reloc) {
		rc = sv_scm_pil(2, 3, SV_PAS_VENUS, SV_FW_PA, SV_FW_SZ, &r1);
		if (rc || r1) {
			SV_SAY("PAS mem_setup failed (%lld/0x%llx)\n", (long long)rc, r1);
			return -EIO;
		}
	}

	uint64_t fw_base = reloc ? SV_FW_PA : lo;
	if (fw_base < SV_FW_PA || fw_base + (hi - lo) > SV_FW_PA + SV_FW_SZ) {
		SV_SAY("firmware base 0x%llx outside carve-out\n", fw_base);
		return -EINVAL;
	}
	uint64_t total = 0;
	for (uint16_t i = 0; i < phnum; i++) {
		if ((int)i == hash_idx || ph[i].type != 1u || !ph[i].memsz) {
			continue;
		}
		uint64_t off = (fw_base - SV_FW_PA) + (ph[i].paddr - lo);
		volatile uint32_t *dst = (volatile uint32_t *)(sv.fw + off);
		if (ph[i].filesz) {
			snprintf(path, sizeof(path), "%s/venus.b%02u", fw_dir, i);
			size_t sl = 0;
			uint8_t *seg = sv_vfs_read_all(path, SV_FW_SZ, &sl);
			if (!seg || sl < ph[i].filesz) {
				SV_SAY("missing/short segment %s\n", path);
				if (seg) kfree_data(seg, sl);
				return -ENOENT;
			}
			uint32_t words = ph[i].filesz / 4u;
			for (uint32_t k = 0; k < words; k++) {
				uint32_t w32;
				memcpy(&w32, seg + k * 4u, 4u);
				dst[k] = w32;
			}
			if (ph[i].filesz & 3u) {
				uint32_t tail = 0;
				memcpy(&tail, seg + words * 4u, ph[i].filesz & 3u);
				dst[words] = tail;
			}
			kfree_data(seg, sl);
			total += ph[i].filesz;
		}
		uint32_t z0 = (ph[i].filesz + 3u) / 4u;
		uint32_t z1 = (ph[i].memsz + 3u) / 4u;
		for (uint32_t k = z0; k < z1; k++) {
			dst[k] = 0;
		}
	}
	__builtin_arm_dsb(0xf);

	if (!sv_core_ok()) {
		SV_SAY("STOP: clock/GDSC dropped before auth_and_reset\n");
		return -EIO;
	}
	if (sv_pas_cmd(5, "auth_and_reset") != 0) {
		SV_SAY("PAS auth_and_reset failed\n");
		return -EIO;
	}
	uint64_t x[8] = { SV_SCM_MP_VVAR, 4, 0, SV_CP_SIZE, SV_CP_NP_START, SV_CP_NP_SIZE, 0, 0 };
	sweet_smc(x);
	if (x[0] != 0) {
		SV_SAY("mem_protect_video_var failed (%lld/0x%llx)\n", (long long)x[0], x[1]);
		return -EIO;
	}
	SV_SAY("firmware loaded from %s (%llu bytes) and authenticated\n", fw_dir, total);
	return 0;
}

/* ---- HFI queues, SFR, watchdog, init, sys_up, suspend/resume, hw_down ---- */
static uint32_t sv_qhdr_off(unsigned i)  { return SV_QHDR0 + SV_QHDR_SIZE * i; }
static uint32_t sv_qstart_off(unsigned i){ return SV_QTBL_SIZE + SV_QSIZE * i; }

static void
sv_print_sfr(void)
{
	if (!sv.mapped) return;
	uint32_t sz = sv_rd32(SV_QBLK_PA + SV_SFR_OFF);
	char s[256];
	bzero(s, sizeof(s));
	sv_qblk_rd(SV_SFR_OFF + 4, s, sizeof(s) - 4);
	for (unsigned i = 0; i < sizeof(s) - 1 && s[i]; i++) {
		if (s[i] < 0x20 || s[i] > 0x7e) s[i] = '.';
	}
	SV_SAY("SFR bufSize=%u: \"%s\"\n", sz, s);
}

static int
sv_wdog_check(const char *when)
{
	if (sv.fw_dead) return -EIO;
	uint64_t now = sv_now_ms();
	if (sv.wdog_last_ms && now - sv.wdog_last_ms < 50) {
		return 0;
	}
	sv.wdog_last_ms = now;
	if (!sv_core_ok()) return 0;
	uint32_t st = sv_crd(SV_WRAP_INTR_ST);
	if (st & SV_INTR_A2HWD) {
		SV_SAY("WATCHDOG (A2HWD) at %s: INTR_STATUS=0x%08x\n", when, st);
		sv.fw_dead = true;
		sv_print_sfr();
		return -EIO;
	}
	return 0;
}

static int
sv_q_write(const uint32_t *w)
{
	uint32_t n = w[0] / 4u;
	uint32_t rd = sv_rd32(SV_QBLK_PA + sv_qhdr_off(0) + SV_QH_READ);
	uint32_t wi = sv_rd32(SV_QBLK_PA + sv_qhdr_off(0) + SV_QH_WRITE);
	if (!n || rd >= SV_QWORDS || wi >= SV_QWORDS) {
		SV_SAY("cmdq bad (size=%u rd=%u wr=%u)\n", w[0], rd, wi);
		return -EIO;
	}
	uint32_t empty = (wi >= rd) ? (SV_QWORDS - (wi - rd)) : (rd - wi);
	if (empty <= n) {
		sv_wr32(SV_QBLK_PA + sv_qhdr_off(0) + SV_QH_TX_REQ, 1);
		SV_SAY("cmdq full (%u free, %u needed)\n", empty, n);
		return -EAGAIN;
	}
	sv_wr32(SV_QBLK_PA + sv_qhdr_off(0) + SV_QH_TX_REQ, 0);
	uint32_t first = (n < SV_QWORDS - wi) ? n : (SV_QWORDS - wi);
	sv_qblk_wr(sv_qstart_off(0) + 4u * wi, w, 4u * first);
	if (first < n) {
		sv_qblk_wr(sv_qstart_off(0), w + first, 4u * (n - first));
	}
	sv_wr32(SV_QBLK_PA + sv_qhdr_off(0) + SV_QH_WRITE, (wi + n) % SV_QWORDS);
	uint32_t rx = sv_rd32(SV_QBLK_PA + sv_qhdr_off(0) + SV_QH_RX_REQ);
	if (rx == 1u) {
		if (sv_tbu_ok("doorbell") != 0 || sv_wr(SV_IC_SOFTINT, SV_SOFTINT_H2A, "doorbell") != 0) {
			return -EIO;
		}
	}
	return 0;
}

static void
sv_txreq_doorbell(unsigned q)
{
	if ((sv.txdb_epoch && sv.txdb_rung[q] == sv.txdb_epoch) ||
	    sv_rd32(SV_QBLK_PA + sv_qhdr_off(q) + SV_QH_TX_REQ) != 1u) {
		return;
	}
	sv.txdb_rung[q] = sv.txdb_epoch;
	if (sv_tbu_ok("tx_req doorbell") == 0) {
		(void)sv_wr(SV_IC_SOFTINT, SV_SOFTINT_H2A, "tx_req doorbell");
	}
}

static int
sv_q_read(unsigned q)
{
	uint32_t rd = sv_rd32(SV_QBLK_PA + sv_qhdr_off(q) + SV_QH_READ);
	uint32_t wi = sv_rd32(SV_QBLK_PA + sv_qhdr_off(q) + SV_QH_WRITE);
	uint32_t want_rx = (q == 1u) ? 1u : 0u;
	if (rd == wi) {
		sv_wr32(SV_QBLK_PA + sv_qhdr_off(q) + SV_QH_RX_REQ, want_rx);
		return 0;
	}
	if (rd >= SV_QWORDS || wi >= SV_QWORDS) {
		SV_SAY("queue %u bad indexes (rd=%u wr=%u)\n", q, rd, wi);
		return -1;
	}
	uint32_t size = sv_rd32(SV_QBLK_PA + sv_qstart_off(q) + 4u * rd);
	uint32_t n = size / 4u, nr;
	int got = (int)n;
	if (!n) {
		SV_SAY("queue %u zero packet size at %u\n", q, rd);
		return -1;
	}
	if (size <= sizeof(sv.pkt)) {
		uint32_t first = (n < SV_QWORDS - rd) ? n : (SV_QWORDS - rd);
		sv_qblk_rd(sv_qstart_off(q) + 4u * rd, sv.pkt, 4u * first);
		if (first < n) {
			sv_qblk_rd(sv_qstart_off(q), sv.pkt + first, 4u * (n - first));
		}
		nr = (rd + n) % SV_QWORDS;
	} else {
		SV_SAY("queue %u oversized packet %u at %u\n", q, size, rd);
		nr = wi;
		got = -1;
	}
	sv_wr32(SV_QBLK_PA + sv_qhdr_off(q) + SV_QH_RX_REQ, nr != wi ? 0u : want_rx);
	sv_wr32(SV_QBLK_PA + sv_qhdr_off(q) + SV_QH_READ, nr);
	sv_txreq_doorbell(q);
	return got;
}

static void
sv_drain_dbgq(void)
{
	for (int lim = 0; lim < 64; lim++) {
		int n = sv_q_read(2);
		if (n <= 0) break;
		if (sv_verbose && n >= 6) {
			uint32_t mlen = sv.pkt[4];
			if (mlen > 0 && mlen < 240 && 20 + mlen <= sv.pkt[0]) {
				char msg[244];
				memcpy(msg, sv.pkt + 5, mlen);
				msg[mlen] = 0;
				while (mlen > 0 && (msg[mlen - 1] == '\n' || msg[mlen - 1] == '\r'))
					msg[--mlen] = 0;
				SV_SAY("FW: %s\n", msg);
			}
		}
	}
}

/* Callback for active session packets during wait_msg */
static int (*sv_on_pkt)(int nwords);

static int
sv_wait_msg(uint32_t want, uint32_t ms, bool soft)
{
	uint64_t t0 = sv_now_ms();
	sv.txdb_epoch++;
	if (!sv.txdb_epoch) sv.txdb_epoch = 1;
	for (;;) {
		if (sv_wdog_check("wait_msg") != 0) {
			return -EIO;
		}
		sv_drain_dbgq();
		int n;
		while ((n = sv_q_read(1)) > 0) {
			if (sv.pkt[1] == SV_HFI_M_EVENT && n >= 4 && sv.pkt[3] == SV_EV_SYS_ERR) {
				SV_SAY("firmware SYS_ERROR (data1=0x%x data2=0x%x)\n",
				    n > 4 ? sv.pkt[4] : 0, n > 5 ? sv.pkt[5] : 0);
				sv.fw_dead = true;
				sv_print_sfr();
				return -EIO;
			}
			if (want && sv.pkt[1] == want) {
				return 0;
			}
			if (sv_on_pkt) {
				if (sv_on_pkt(n) != 0) {
					return -EIO;
				}
			}
		}
		if (n < 0) {
			return -EIO;
		}
		if (!want && ms == 0) {
			return 0;
		}
		if (sv_now_ms() - t0 >= ms) {
			if (!want) return 0;
			if (!soft) {
				SV_SAY("timeout waiting for HFI 0x%x (%u ms)\n", want, ms);
			}
			return -ETIMEDOUT;
		}
		sv_sleep_ms(1);
	}
}

static int
sv_hw_hfi_init(void)
{
	/* Zero 3 MB queue block */
	volatile uint32_t *z = (volatile uint32_t *)sv.qblk;
	for (uint32_t i = 0; i < SV_QSHARED / 4u; i++) {
		z[i] = 0;
	}
	__builtin_arm_dsb(0xf);

	uint32_t t[SV_QTBL_SIZE / 4u];
	bzero(t, sizeof(t));
	t[0] = 0;
	t[1] = SV_QTBL_SIZE;
	t[2] = SV_QHDR0;
	t[3] = SV_QHDR_SIZE;
	t[4] = 3;
	t[5] = 3;
	memcpy(&t[8], "msm_v4l2_vidc", 14);
	for (unsigned i = 0; i < 3; i++) {
		uint32_t *h = &t[(SV_QHDR0 + SV_QHDR_SIZE * i) / 4u];
		h[0] = 1;
		h[1] = (uint32_t)(SV_QBLK_PA + sv_qstart_off(i));
		h[2] = 0x01010000u | i;
		h[3] = SV_QWORDS;
		h[6] = 1;
		h[7] = 1;
		h[8] = (i == 2u) ? 0u : 1u;
	}
	sv_qblk_wr(0, t, sizeof(t));
	sv_wr32(SV_QBLK_PA + SV_SFR_OFF, SV_SFR_SIZE);

	uint32_t q = (uint32_t)SV_QBLK_PA;
	if (sv_wr(SV_UC_ADDR, q, "UC_REGION_ADDR") != 0 ||
	    sv_wr(SV_UC_SIZE, SV_QSHARED, "UC_REGION_SIZE") != 0 ||
	    sv_wr(SV_QTBL_ADDR, q, "QTBL_ADDR") != 0 ||
	    sv_wr(SV_QTBL_INFO, 1u, "QTBL_INFO") != 0 ||
	    sv_wr(SV_SFR_ADDR, q + SV_SFR_OFF, "SFR_ADDR") != 0 ||
	    sv_wr(SV_CS_VMIMSG, q, "DSP_QTBL_ADDR") != 0 ||
	    sv_wr(SV_CS_VMIMSGAG0, q, "DSP_UC_REGION_ADDR") != 0 ||
	    sv_wr(SV_CS_VMIMSGAG1, SV_QSHARED, "DSP_UC_REGION_SIZE") != 0 ||
	    sv_tbu_ok("CTRL_INIT") != 0 ||
	    sv_wr(SV_CTRL_INIT, 1u, "CTRL_INIT") != 0) {
		return -EIO;
	}
	uint64_t t0 = sv_now_ms();
	uint32_t st = 0;
	for (;;) {
		st = sv_crd(SV_CTRL_STATUS);
		if (sv.gate_failed) return -EIO;
		if ((st & (SV_ST_INIT | SV_ST_ERROR)) || sv_now_ms() - t0 >= 1000) {
			break;
		}
		sv_sleep_ms(1);
	}
	if (!(st & SV_ST_INIT) || (st & SV_ST_ERROR)) {
		SV_SAY("CTRL_INIT failed: CTRL_STATUS=0x%08x\n", st);
		sv_print_sfr();
		return -EIO;
	}
	sv.hfi_init = true;

	/* SYS_INIT */
	uint32_t sys_init[3] = { 12, SV_HFI_SYS_INIT, 1 };
	if (sv_q_write(sys_init) != 0 || sv_wait_msg(SV_HFI_M_SYS_INIT, 1000, false) != 0 || sv.pkt[2] != 0) {
		SV_SAY("SYS_INIT failed (err=0x%x)\n", sv.pkt[2]);
		return -EIO;
	}
	sv.sys_init = true;

	/* SYS_DEBUG_CONFIG + SYS_IMAGE_VERSION */
	uint32_t dbg[7] = { 28, SV_HFI_SYS_SPROP, 1, 1, sv_debug_mask, 1, 0 };
	if (sv_q_write(dbg) != 0 || sv_wait_msg(0, 50, true) != 0) {
		return -EIO;
	}
	uint32_t ver[4] = { 16, SV_HFI_SYS_GPROP, 1, 6 };
	if (sv_q_write(ver) == 0 && sv_wait_msg(SV_HFI_M_SYS_PROP, 1000, true) == 0 &&
	    sv.pkt[0] >= 16 + 128 && sv.pkt[3] == 6u) {
		memcpy(sv.fw_ver, sv.pkt + 4, 128);
		sv.fw_ver[128] = 0;
		for (int k = 0; k < 128; k++) {
			if (sv.fw_ver[k] < 0x20 || sv.fw_ver[k] > 0x7e) sv.fw_ver[k] = ' ';
		}
		SV_SAY("firmware version: %.80s\n", sv.fw_ver);
	}
	if (sweet_vmmu_k_attach((uint32_t)sv.win_cb, SV_SMMU_TBL_PA) != 0) {
		SV_SAY("sweet_vmmu_k_attach(CB%d) failed\n", sv.win_cb);
		return -EIO;
	}
	return 0;
}

static int
sv_hw_resume(void)
{
	sv.resume_failed_off = false;
	if (sv_hw_power_on() != 0) {
		sv.resume_failed_off = true;
		return -EIO;
	}
	(void)sv_video_set_state(1);
	uint32_t q = (uint32_t)SV_QBLK_PA;
	if (sv_wr(SV_UC_ADDR, q, "UC_REGION_ADDR") != 0 ||
	    sv_wr(SV_UC_SIZE, SV_QSHARED, "UC_REGION_SIZE") != 0 ||
	    sv_wr(SV_QTBL_ADDR, q, "QTBL_ADDR") != 0 ||
	    sv_wr(SV_QTBL_INFO, 1u, "QTBL_INFO") != 0 ||
	    sv_wr(SV_SFR_ADDR, q + SV_SFR_OFF, "SFR_ADDR") != 0 ||
	    sv_wr(SV_CS_VMIMSG, q, "DSP_QTBL_ADDR") != 0 ||
	    sv_wr(SV_CS_VMIMSGAG0, q, "DSP_UC_REGION_ADDR") != 0 ||
	    sv_wr(SV_CS_VMIMSGAG1, SV_QSHARED, "DSP_UC_REGION_SIZE") != 0 ||
	    sv_wr(SV_CTRL_INIT, 1u, "CTRL_INIT resume") != 0) {
		return -EIO;
	}
	uint64_t t0 = sv_now_ms();
	uint32_t st = 0;
	for (;;) {
		st = sv_crd(SV_CTRL_STATUS);
		if (sv.gate_failed) return -EIO;
		if ((st & (SV_ST_INIT | SV_ST_ERROR)) || sv_now_ms() - t0 >= 1000) {
			break;
		}
		sv_sleep_ms(1);
	}
	if (!(st & SV_ST_INIT) || (st & SV_ST_ERROR)) {
		SV_SAY("resume CTRL_INIT failed: CTRL_STATUS=0x%08x\n", st);
		sv_print_sfr();
		return -EIO;
	}
	return 0;
}

/* Returns 0 = collapsed, 2 = skipped (still powered, retry later), <0 = fatal error */
static int
sv_hw_suspend(void)
{
	if (!sv.hw_up || !sv.hfi_init || !sv_core_ok()) {
		return -EIO;
	}
	uint32_t st = sv_crd(SV_CTRL_STATUS), cpu = sv_crd(SV_WRAP_CPU_ST);
	if (sv.gate_failed) return -EIO;

	if (!(st & SV_ST_PC_READY)) {
		uint64_t tp = sv_now_ms();
		while (!((cpu & SV_CPU_WFI) && (st & SV_ST_IDLE)) && sv_now_ms() - tp < 2000) {
			sv_sleep_ms(1);
			st = sv_crd(SV_CTRL_STATUS);
			cpu = sv_crd(SV_WRAP_CPU_ST);
			if (sv.gate_failed) return -EIO;
		}
		if (!((cpu & SV_CPU_WFI) && (st & SV_ST_IDLE))) {
			return 2; /* skip PC, still powered */
		}
		uint32_t cmd[2] = { 8, SV_HFI_PC_PREP };
		if (sv_q_write(cmd) != 0) {
			return -EIO;
		}
		uint64_t ts = sv_now_ms();
		bool ready = false;
		for (;;) {
			st = sv_crd(SV_CTRL_STATUS);
			cpu = sv_crd(SV_WRAP_CPU_ST);
			if (sv.gate_failed) return -EIO;
			if ((st & SV_ST_PC_READY) && (cpu & SV_CPU_WFI)) {
				ready = true;
				break;
			}
			if (sv_wait_msg(0, 0, true) != 0) {
				return -EIO;
			}
			if (sv_now_ms() - ts >= 2000) {
				break;
			}
			sv_sleep_ms(1);
		}
		(void)sv_wait_msg(0, 0, true);
		if (!ready) {
			return 2;
		}
	}
	(void)sv_video_set_state(0);
	(void)sv_hw_power_off(true); /* pas_loaded stays true */
	return 0;
}

static void
sv_hw_down(const char *why)
{
	if (sv.fault) {
		return;
	}
	SV_SAY("Venus down (%s)\n", why);
	sv_np_unassign();
	if (sv.pc_down) {
		if (sv_hw_resume() != 0) {
			if (sweet_flag_venus_rpmh_soft() && sv.resume_failed_off) {
				SV_SAY("resume before shutdown failed in power_on (rpmh soft): stays collapsed\n");
				return;
			}
			sv.fault = true;
			SV_SAY("FAULT: resume before shutdown failed: Venus stays collapsed, OPEN refused until reboot\n");
			return;
		}
		sv.pc_down = false;
	}
	if (sv.pas_loaded) {
		if (!sv_core_ok()) {
			if (sv_hw_power_on() != 0 || !sv_core_ok()) {
				sv.fault = true;
				SV_SAY("FAULT: cannot power on for PAS shutdown: LEFT POWERED, reboot needed\n");
				return;
			}
		}
		if (sv_pas_cmd(6, "shutdown") != 0) {
			sv.fault = true;
			SV_SAY("FAULT: PAS shutdown failed: LEFT POWERED (no power off), reboot needed\n");
			return;
		}
		sv.pas_loaded = false;
		sv.hfi_init = false;
		sv.sys_init = false;
	}
	sweet_vmmu_k_detach();
	while (sv.nsmr > 0) {
		(void)sv_smmu_release_one(&sv.smrs[--sv.nsmr]);
	}
	sv.win_cb = -1;
	(void)sv_hw_power_off(false);
	sv.hw_up = false;
	sv.fw_dead = false;
	sv.gate_failed = false;
}

static int
sv_hw_bring_up(void)
{
	uint64_t t0 = sv_now_ms();
	if (sv_map_mmio() != 0) {
		return -ENOMEM;
	}
	if (sv_hw_power_on() != 0) {
		SV_SAY("power_on failed\n");
		return -EIO;
	}
	if (sv_fw_boot() != 0 || sv_hw_hfi_init() != 0) {
		SV_SAY("boot/init failed: tearing down\n");
		sv_hw_down("bring-up failed");
		return -EIO;
	}
	sv.hw_up = true;
	sv.pc_down = false;
	sv.pc_skips = 0;
	sv.pc_up_ms = sv_now_ms();
	SV_SAY("Venus up in %llu ms (CB%d, VMMU attached)\n", sv_now_ms() - t0, sv.win_cb);
	return 0;
}

/* ---- Client RX queue push (worker -> client) ---- */
static void
sv_send_msg(int cid, struct sweet_venus_msg *m, uint8_t *owned_payload, uint32_t payload_len)
{
	m->magic = SV_MAGIC;
	m->version = SV_PROTO_VERSION;
	m->len = payload_len;
	lck_mtx_lock(&sv_lock);
	if (cid < 0 || cid >= SV_MAXCL || !sv_cl[cid].used || sv_cl[cid].closing) {
		lck_mtx_unlock(&sv_lock);
		if (owned_payload && payload_len) {
			kfree_data(owned_payload, payload_len);
		}
		return;
	}
	struct sv_client *c = &sv_cl[cid];
	if (c->rx_count >= SV_RXQ_MAX) {
		SV_SAY("client %d RX queue overflow (%u): dropping\n", cid, c->rx_count);
		c->closing = true;
		if (sv.owner == cid) {
			c->owner_drop_pending = true;
		}
		wakeup(&c->rxq);
		wakeup(&c->tx_pending);
		lck_mtx_unlock(&sv_lock);
		if (owned_payload && payload_len) {
			kfree_data(owned_payload, payload_len);
		}
		return;
	}
	uint32_t tail = (c->rx_head + c->rx_count) % SV_RXQ_MAX;
	c->rxq[tail].msg = *m;
	c->rxq[tail].data = owned_payload;
	c->rxq[tail].data_len = payload_len;
	c->rx_count++;
	wakeup(&c->rxq);
	lck_mtx_unlock(&sv_lock);
}

static void
sv_reply(int cid, uint16_t type, int32_t status, uint32_t seq)
{
	struct sweet_venus_msg m;
	bzero(&m, sizeof(m));
	m.type = type;
	m.status = status;
	m.seq = seq;
	m.frames = (cid == sv.owner) ? (uint32_t)sv.frames : 0u;
	sv_send_msg(cid, &m, NULL, 0);
}

static void
sv_cred_return(uint32_t id, int32_t status, uint32_t w, uint32_t h)
{
	struct sweet_venus_msg m;
	bzero(&m, sizeof(m));
	m.type = SV_MSG_UNCREDIT;
	m.status = status;
	m.surface = id;
	m.width = w;
	m.height = h;
	sv.n_returned++;
	sv_send_msg(sv.owner, &m, NULL, 0);
}

static uint32_t
sv_cred_drop(void)
{
	uint32_t n = sv.cred_n;
	sv.cred_h = 0;
	sv.cred_n = 0;
	return n;
}

/* ---- H.264 & HEVC Annex B SPS parsers (integer only) ---- */
struct sv_bits { const uint8_t *p; size_t n, i; };

static uint32_t
sv_gb(struct sv_bits *b, int k)
{
	uint32_t v = 0;
	while (k-- > 0) {
		v <<= 1;
		if (b->i < 8 * b->n) {
			v |= (b->p[b->i >> 3] >> (7 - (b->i & 7))) & 1u;
		}
		b->i++;
	}
	return v;
}

static uint32_t
sv_ue(struct sv_bits *b)
{
	int z = 0;
	while (!sv_gb(b, 1) && z < 32) z++;
	return z >= 32 ? 0u : ((1u << z) - 1u) + sv_gb(b, z);
}

static int32_t
sv_se(struct sv_bits *b)
{
	uint32_t k = sv_ue(b);
	return (k & 1u) ? (int32_t)((k + 1u) / 2u) : -(int32_t)(k / 2u);
}

static int
sv_h264_sps_parse(const uint8_t *nal, size_t len, struct sv_sps *sp)
{
	uint8_t r[256];
	size_t n = 0;
	for (size_t i = 1; i < len && n < sizeof(r); i++) {
		if (i >= 3 && nal[i] == 3 && nal[i - 1] == 0 && nal[i - 2] == 0) continue;
		r[n++] = nal[i];
	}
	struct sv_bits b = { r, n, 0 };
	uint32_t profile = sv_gb(&b, 8), cfi = 1;
	(void)sv_gb(&b, 16);
	(void)sv_ue(&b);
	if (profile == 100 || profile == 110 || profile == 122 || profile == 244 || profile == 44 ||
	    profile == 83 || profile == 86 || profile == 118 || profile == 128 || profile == 138 ||
	    profile == 139 || profile == 134 || profile == 135) {
		cfi = sv_ue(&b);
		if (cfi == 3) (void)sv_gb(&b, 1);
		(void)sv_ue(&b);
		(void)sv_ue(&b);
		(void)sv_gb(&b, 1);
		if (sv_gb(&b, 1)) {
			for (int i = 0; i < (cfi == 3 ? 12 : 8); i++) {
				if (sv_gb(&b, 1)) {
					for (int j = 0, last = 8, next = 8; j < (i < 6 ? 16 : 64); j++) {
						if (next) next = (last + sv_se(&b) + 256) % 256;
						last = next ? next : last;
					}
				}
			}
		}
	}
	(void)sv_ue(&b);
	uint32_t poc = sv_ue(&b);
	if (poc == 0) {
		(void)sv_ue(&b);
	} else if (poc == 1) {
		(void)sv_gb(&b, 1);
		(void)sv_se(&b);
		(void)sv_se(&b);
		for (uint32_t i = 0, k = sv_ue(&b); i < k && i < 256; i++) (void)sv_se(&b);
	}
	(void)sv_ue(&b);
	(void)sv_gb(&b, 1);
	uint32_t wmb = sv_ue(&b) + 1u, hmu = sv_ue(&b) + 1u, fmo = sv_gb(&b, 1);
	if (!fmo) (void)sv_gb(&b, 1);
	(void)sv_gb(&b, 1);
	sp->w = (int)wmb * 16;
	sp->h = (int)((2u - fmo) * hmu * 16u);
	sp->cx = sp->cy = 0;
	sp->cw = sp->w;
	sp->ch = sp->h;
	if (sv_gb(&b, 1)) {
		uint32_t ux = cfi ? 2u : 1u, uy = (cfi ? 2u : 1u) * (2u - fmo);
		uint32_t l = sv_ue(&b), rr = sv_ue(&b), t = sv_ue(&b), bt = sv_ue(&b);
		sp->cx = (int)(l * ux);
		sp->cy = (int)(t * uy);
		sp->cw = sp->w - (int)((l + rr) * ux);
		sp->ch = sp->h - (int)((t + bt) * uy);
	}
	return (sp->w > 0 && sp->h > 0 && sp->w <= 4096 && sp->h <= 2304 && sp->cw > 0 && sp->ch > 0) ? 0 : -1;
}

static int
sv_hevc_sps_parse(const uint8_t *nal, size_t len, struct sv_hevc_sps *sp)
{
	uint8_t r[256];
	size_t n = 0;
	bzero(sp, sizeof(*sp));
	if (len < 3 || ((nal[0] >> 1) & 0x3fu) != 33u) return -1;
	for (size_t i = 2; i < len && n < sizeof(r); i++) {
		if (i >= 4 && nal[i] == 3 && nal[i - 1] == 0 && nal[i - 2] == 0) continue;
		r[n++] = nal[i];
	}
	struct sv_bits b = { r, n, 0 };
	(void)sv_gb(&b, 4);
	unsigned subl = sv_gb(&b, 3);
	(void)sv_gb(&b, 1);
	(void)sv_gb(&b, 3);
	sp->profile = (int)sv_gb(&b, 5);
	sp->compat = (int)sv_gb(&b, 32);
	b.i += 48;
	(void)sv_gb(&b, 8);
	unsigned pp[8], lp[8];
	for (unsigned i = 0; i < subl && i < 8; i++) {
		pp[i] = sv_gb(&b, 1);
		lp[i] = sv_gb(&b, 1);
	}
	if (subl) b.i += 2u * (8u - subl);
	for (unsigned i = 0; i < subl && i < 8; i++) {
		b.i += (pp[i] ? 88u : 0u) + (lp[i] ? 8u : 0u);
	}
	(void)sv_ue(&b);
	sp->chroma = (int)sv_ue(&b);
	if (sp->chroma == 3) (void)sv_gb(&b, 1);
	sp->w = (int)sv_ue(&b);
	sp->h = (int)sv_ue(&b);
	sp->cx = sp->cy = 0;
	sp->cw = sp->w;
	sp->ch = sp->h;
	if (sv_gb(&b, 1)) {
		int ux = (sp->chroma == 1 || sp->chroma == 2) ? 2 : 1;
		int uy = (sp->chroma == 1) ? 2 : 1;
		uint32_t l = sv_ue(&b), rr = sv_ue(&b), t = sv_ue(&b), bt = sv_ue(&b);
		sp->cx = (int)l * ux;
		sp->cy = (int)t * uy;
		sp->cw = sp->w - (int)(l + rr) * ux;
		sp->ch = sp->h - (int)(t + bt) * uy;
	}
	sp->depth_y = (int)sv_ue(&b) + 8;
	sp->depth_c = (int)sv_ue(&b) + 8;
	if (b.i > 8 * b.n) return -1;
	return (sp->w > 0 && sp->h > 0 && sp->w <= 4096 && sp->h <= 2304 &&
	    sp->cw > 0 && sp->ch > 0 && sp->cx >= 0 && sp->cy >= 0) ? 0 : -1;
}

static bool
sv_hevc_main8(const struct sv_hevc_sps *sp)
{
	bool is_main = (sp->profile == 1 || sp->profile == 3 ||
	    (sp->compat & (1 << 30)) != 0 || (sp->compat & (1 << 28)) != 0);
	return is_main && sp->chroma == 1 && sp->depth_y == 8 && sp->depth_c == 8;
}

static bool
sv_hevc_main10(const struct sv_hevc_sps *sp)
{
	bool is_main10 = (sp->profile == 2 || (sp->compat & (1 << 29)) != 0);
	return is_main10 && sp->chroma == 1 && sp->depth_y == 10 && sp->depth_c == 10;
}

static bool
sv_hevc_supported(const struct sv_hevc_sps *sp, bool *bit10_out)
{
	if (sv_hevc_main8(sp)) {
		*bit10_out = false;
		return true;
	}
	/* Some encoders tag 8-bit 4:2:0 streams with profile_idc=2 (Main 10) */
	if ((sp->profile == 2 || (sp->compat & (1 << 29)) != 0) &&
	    sp->chroma == 1 && sp->depth_y == 8 && sp->depth_c == 8) {
		*bit10_out = false;
		return true;
	}
	if (sv_hevc10_on && sv_hevc_main10(sp)) {
		*bit10_out = true;
		return true;
	}
	return false;
}

static bool
sv_find_sps(const uint8_t *s, size_t len, bool hevc, struct sv_sps *sp, struct sv_hevc_sps *hs)
{
	for (size_t i = 0; i + 4 <= len; i++) {
		if (!(s[i] == 0 && s[i + 1] == 0 && s[i + 2] == 1)) continue;
		size_t h = i + 3;
		if (hevc) {
			if (h + 1 >= len) break;
			if (((s[h] >> 1) & 0x3fu) != 33u) continue;
			size_t e = h + 2;
			while (e + 3 <= len && !(s[e] == 0 && s[e + 1] == 0 && (s[e + 2] == 1 || s[e + 2] == 0))) e++;
			if (sv_hevc_sps_parse(s + h, (e + 3 <= len ? e : len) - h, hs) == 0) {
				*sp = (struct sv_sps){ hs->w, hs->h, hs->cx, hs->cy, hs->cw, hs->ch };
				return true;
			}
		} else {
			if ((s[h] & 0x1fu) != 7u) continue;
			size_t e = h + 1;
			while (e + 3 <= len && !(s[e] == 0 && s[e + 1] == 0 && (s[e + 2] == 1 || s[e + 2] == 0))) e++;
			if (sv_h264_sps_parse(s + h, (e + 3 <= len ? e : len) - h, sp) == 0) {
				return true;
			}
		}
	}
	return false;
}

/* Fixed-point integer version of enc_qp_for(): q = 36 - 6*log2(bpp/0.1) - (hevc ? 2 : 0), clamped 16..42 */
static void
sv_enc_qp_for(uint32_t bitrate, uint32_t w, uint32_t h, uint32_t fps_q16, bool hevc, uint32_t *qi, uint32_t *qp)
{
	/* log2(1 + i/16) * 256 for i = 0..16 */
	static const uint16_t log2_lut[17] = {
		0, 22, 43, 64, 82, 100, 117, 134, 150, 165, 180, 194, 207, 220, 232, 244, 256
	};
	int v = 36;
	if (bitrate && w && h) {
		uint64_t fps = fps_q16 ? fps_q16 : (30u << 16);
		/* ratio = (bpp / 0.1) * 65536 = bitrate * 10 * 65536^2 / (w * h * fps_q16) */
		uint64_t denom = (uint64_t)w * h * fps;
		/* compute r_q16 = (bitrate * 10 * 2^32) / denom safely without overflow */
		uint64_t num_hi = (uint64_t)bitrate * 10ULL;
		uint64_t r_q16 = (num_hi << 16) / ((denom >> 16) ? (denom >> 16) : 1ULL);
		if (r_q16 == 0) r_q16 = 1;
		int msb = 63 - __builtin_clzll(r_q16);
		int exp_int = msb - 16; /* integer part of log2(ratio) */
		uint32_t frac = (msb >= 8) ? (uint32_t)((r_q16 >> (msb - 8)) & 0xffu)
		                           : (uint32_t)((r_q16 << (8 - msb)) & 0xffu);
		uint32_t idx = frac >> 4;
		uint32_t rem = frac & 0xfu;
		int log2_q8 = (exp_int << 8) + (int)log2_lut[idx] +
		    (((int)log2_lut[idx + 1] - (int)log2_lut[idx]) * (int)rem + 8) / 16;
		/* q_q8 = (36 - (hevc?2:0))*256 - 6*log2_q8 */
		int q_q8 = ((hevc ? 34 : 36) << 8) - 6 * log2_q8;
		v = (q_q8 >= 0) ? ((q_q8 + 128) >> 8) : -((-q_q8 + 128) >> 8);
	} else if (hevc) {
		v = 34;
	}
	if (v < 16) v = 16;
	if (v > 42) v = 42;
	*qi = (uint32_t)(v - 1);
	*qp = (uint32_t)(v + 1);
}

/* ---- Common HFI session commands ---- */
static int
sv_sess_cmd(uint32_t type)
{
	uint32_t c[3] = { 12, type, SV_SESSION_ID };
	return sv_q_write(c);
}

static int
sv_set_propv(uint32_t prop, const uint32_t *body, unsigned n, uint32_t drain_ms, bool allow_refuse)
{
	if (n > 8) n = 8;
	uint32_t p[13] = { 20 + 4 * n, SV_HFI_S_SET_PROP, SV_SESSION_ID, 1, prop };
	if (n) memcpy(p + 5, body, 4 * n);
	if (sv_q_write(p) != 0 || sv_wait_msg(0, drain_ms, true) != 0) {
		return -EIO;
	}
	if (sv.err) {
		uint32_t e = (uint32_t)sv.err;
		if (allow_refuse && (e == 0x1007u || e == 0x1008u || e == 0x1002u)) {
			SV_DBG("property 0x%x refused (0x%x), continuing\n", prop, e);
			sv.err = 0;
			return 0;
		}
		return -EIO;
	}
	return 0;
}

static int
sv_set_prop(uint32_t prop, uint32_t a, uint32_t b, uint32_t c, unsigned n)
{
	uint32_t body[3] = { a, b, c };
	return sv_set_propv(prop, body, n, 20, false);
}

static int
sv_get_bufreq(void)
{
	uint32_t g[5] = { 20, SV_HFI_S_GET_PROP, SV_SESSION_ID, 1, SV_P_BUF_REQ };
	if (sv_q_write(g) != 0 || sv_wait_msg(SV_HFI_M_PROP, 1000, false) != 0) {
		return -EIO;
	}
	if (sv.pkt[0] < 20 + 32 || sv.pkt[4] != SV_P_BUF_REQ) {
		return -EIO;
	}
	sv.nreq = (int)((sv.pkt[0] - 20u) / 32u);
	if (sv.nreq > 16) sv.nreq = 16;
	for (int i = 0; i < sv.nreq; i++) {
		memcpy(sv.req[i], sv.pkt + 5 + 8 * i, 32);
	}
	return 0;
}

static uint32_t *
sv_req_of(uint32_t type)
{
	for (int i = 0; i < sv.nreq; i++) {
		if (sv.req[i][0] == type) return sv.req[i];
	}
	return NULL;
}

static int
sv_buf_cmd(uint32_t type, uint32_t iova, uint32_t size, int release)
{
	int out = (type == SV_B_OUTPUT || type == SV_B_OUTPUT2);
	uint32_t p[10] = { out ? 40u : 36u, release ? SV_HFI_S_REL_BUFS : SV_HFI_S_SET_BUFS,
	    SV_SESSION_ID, type, size, 0, release ? 1u : size, 1, iova, 0 };
	return sv_q_write(p);
}

static int
sv_ftb(uint32_t stream, struct sv_vbuf *b)
{
	if (sv.stopping || sv.hold) return 0;
	uint32_t p[11] = { 44, SV_HFI_S_FTB, SV_SESSION_ID, stream, 0, b->size, 0, b->iova, b->iova, 0, 0 };
	b->fw = 1;
	return sv_q_write(p);
}

static void
sv_ftb_all(void)
{
	for (int i = 0; i < sv.ndpb; i++) {
		if (!sv.dpb[i].fw) (void)sv_ftb(0, &sv.dpb[i]);
	}
	for (int i = 0; i < sv.nopb; i++) {
		if (!sv.opb[i].fw) (void)sv_ftb(1, &sv.opb[i]);
	}
}

static struct sv_vbuf *
sv_find_buf(struct sv_vbuf *v, int n, uint32_t iova)
{
	for (int i = 0; i < n; i++) {
		if (v[i].iova == iova) return &v[i];
	}
	return NULL;
}

static int
sv_alloc_vbuf(struct sv_vbuf *out, uint32_t size)
{
	void *kva = NULL;
	uint32_t plen = 0;
	uint32_t iova = sweet_vmmu_k_alloc(size, 0, &kva, &plen);
	if (!iova || !kva) {
		return -ENOMEM;
	}
	out->iova = iova;
	out->size = plen;
	out->kva = (uint8_t *)kva;
	out->fw = 0;
	return 0;
}

static int
sv_sess_abort(const char *why)
{
	if (sv.fw_dead) return -EIO;
	SV_SAY("%s: sending SESSION_ABORT\n", why);
	if (sv_sess_cmd(SV_HFI_S_ABORT) == 0 && sv_wait_msg(SV_HFI_M_ABORT, 1000, true) == 0) {
		SV_SAY("SESSION_ABORT_DONE: session dropped, firmware kept\n");
		return 0;
	}
	SV_SAY("no SESSION_ABORT_DONE: marking firmware dead\n");
	sv.fw_dead = true;
	return -EIO;
}

static int
sv_close_step(int sent_rc, uint32_t want, const char *what, bool *aborted)
{
	if (*aborted) return 0;
	if (sent_rc != 0 || sv.fw_dead) return 1;
	if (sv_wait_msg(want, 1000, true) == 0) return 0;
	if (!sv.fw_dead && sv_sess_abort(what) == 0) {
		*aborted = true;
		return 0;
	}
	return 1;
}

static int
sv_hfi_session_close(void)
{
	int bad = 0;
	bool ab = false;
	sv.stopping = 1;
	if (sv.fw_dead || sv.gate_failed) {
		sv_on_pkt = NULL;
		sv_np_unassign();
		return 1;
	}
	if (sv.started) {
		uint32_t fl[4] = { 16, SV_HFI_S_FLUSH, SV_SESSION_ID, SV_FLUSH_ALL };
		bad |= sv_close_step(sv_q_write(fl), SV_HFI_M_FLUSH, "FLUSH", &ab);
		if (!ab) bad |= sv_close_step(sv_sess_cmd(SV_HFI_S_STOP), SV_HFI_M_STOP, "STOP", &ab);
		if (!ab) bad |= sv_close_step(sv_sess_cmd(SV_HFI_S_REL_RES), SV_HFI_M_RELRES, "REL_RES", &ab);
	}
	for (int i = sv.nintl; !ab && i-- > 0;) {
		bad |= sv_close_step(sv_buf_cmd(sv.intl_type[i], sv.intl[i].iova, sv.intl[i].size, 1),
		    SV_HFI_M_RELBUF, "REL_BUFS", &ab);
	}
	sv.nintl = 0;
	if (!ab) {
		bad |= sv_close_step(sv_sess_cmd(SV_HFI_SESS_END), SV_HFI_M_SEND, "SESSION_END", &ab);
	}
	if (ab) bad = 0;
	sv_on_pkt = NULL;
	(void)sv_wait_msg(0, 50, true);
	sv_np_unassign();
	return bad;
}

/* ---- Decoder session ---- */
static void
sv_dec_layout(void)
{
	uint32_t bpx = sv.bit10 ? 2u : 1u;
	sv.ystride = sv_align_up((uint32_t)sv.w * bpx, 128u);
	sv.yscan = sv_align_up((uint32_t)sv.h, 32u);
}

static int
sv_dec_alloc_outputs(int count)
{
	uint32_t *ro = sv_req_of(SV_B_OUTPUT), *r2 = sv_req_of(SV_B_OUTPUT2);
	if (!ro || !ro[1] || !r2 || !r2[1]) {
		return -EIO;
	}
	int n = count;
	if (n < (int)r2[3]) n = (int)r2[3];
	if (n < (int)r2[4]) n = (int)r2[4];
	if (n < 1) n = 1;
	if (n > 32) n = 32;

	int nd = count;
	if (nd < (int)ro[3]) nd = (int)ro[3];
	if (nd < (int)ro[4]) nd = (int)ro[4];
	if (nd < 1) nd = 1;
	if (nd > 32) nd = 32;

	if (sv_set_prop(SV_P_BUF_SIZE_MIN, SV_B_OUTPUT, ro[1], 0, 2) != 0 ||
	    sv_set_prop(SV_P_BUF_COUNT, SV_B_OUTPUT, (uint32_t)nd, (uint32_t)nd, 3) != 0) {
		return -EIO;
	}
	sv.ndpb = 0;
	for (int i = 0; i < nd; i++) {
		if (sv_alloc_vbuf(&sv.dpb[i], ro[1]) != 0) return -ENOMEM;
		sv.dpb[i].size = ro[1];
		sv.ndpb++;
	}
	uint32_t need = sv_align_up(sv.ystride * sv.yscan * 3u / 2u, 4096u);
	uint32_t sz = (r2[1] > need) ? r2[1] : need;
	if (sv_set_prop(SV_P_BUF_SIZE_MIN, SV_B_OUTPUT2, sz, 0, 2) != 0 ||
	    sv_set_prop(SV_P_BUF_COUNT, SV_B_OUTPUT2, (uint32_t)n, (uint32_t)n, 3) != 0) {
		return -EIO;
	}
	sv.nopb = 0;
	for (int i = 0; i < n; i++) {
		if (sv_alloc_vbuf(&sv.opb[i], sz) != 0) return -ENOMEM;
		sv.opb[i].size = sz;
		sv.nopb++;
	}
	return 0;
}

static bool
sv_dec_place_surface(struct sv_vbuf *b, uint32_t *surf_id_out)
{
	size_t st = sv.ystride, ylen = st * sv.yscan;
	size_t bpx = sv.bit10 ? 2u : 1u;
	size_t w_pix = sv.bit10 ? (((size_t)sv.cw + 1u) & ~(size_t)1u) : (((size_t)sv.cw + 3u) & ~(size_t)3u);
	size_t w_bytes = w_pix * bpx;
	size_t crows = ((size_t)sv.ch + 1u) / 2u;
	if ((!sv.bit10 && (sv.cx & 3) != 0) || (sv.bit10 && (sv.cx & 1) != 0) ||
	    (size_t)sv.cx * bpx + w_bytes > st) {
		return false;
	}
	while (sv.cred_n > 0) {
		uint32_t id = sv.cred[sv.cred_h];
		sv.cred_h = (sv.cred_h + 1u) % SV_MAX_CREDITS;
		sv.cred_n--;

		struct sweet_venus_surf_info si;
		if (sweet_venus_surf_acquire(id, &si) != 0) {
			sv_cred_return(id, -EINVAL, (uint32_t)sv.cw, (uint32_t)sv.ch);
			continue;
		}
		bool fmt_ok = sv.bit10
		    ? (si.pixel_format == SV_FCC('x', '4', '2', '0') || si.pixel_format == SV_FCC('x', 'f', '2', '0'))
		    : (si.pixel_format == SV_FCC('4', '2', '0', 'v') || si.pixel_format == SV_FCC('4', '2', '0', 'f'));
		bool ok = (si.plane_count == 2 && fmt_ok &&
		    si.plane[0].width == (uint32_t)sv.cw && si.plane[0].height == (uint32_t)sv.ch &&
		    si.plane[1].height >= crows &&
		    si.plane[0].bytes_per_row >= w_bytes && si.plane[1].bytes_per_row >= w_bytes &&
		    (uint64_t)si.plane[0].offset + (uint64_t)si.plane[0].bytes_per_row * sv.ch <= si.alloc_size &&
		    (uint64_t)si.plane[1].offset + (uint64_t)si.plane[1].bytes_per_row * crows <= si.alloc_size);
		if (!ok) {
			sweet_venus_surf_release(si.handle);
			sv_cred_return(id, -EINVAL, (uint32_t)sv.cw, (uint32_t)sv.ch);
			continue;
		}
		size_t y_off = (size_t)sv.cy * st + (size_t)sv.cx * bpx;
		size_t c_off = ylen + (size_t)(sv.cy / 2) * st + (size_t)(sv.cx & ~1) * bpx;
		size_t span = c_off + crows * st;
		if (span > b->size || sweet_vmmu_k_sync(b->iova, span, 2) != 0) {
			sweet_venus_surf_release(si.handle);
			sv_cred_return(id, -EIO, 0, 0);
			return false;
		}
		sweet_venus_surf_lock(si.handle, false);
		uint8_t *dy = si.kva + si.plane[0].offset;
		uint8_t *dc = si.kva + si.plane[1].offset;
		uint32_t ybpr = si.plane[0].bytes_per_row;
		uint32_t cbpr = si.plane[1].bytes_per_row;
		if (sv.cx == 0 && ybpr == st && cbpr == st) {
			memcpy(dy, b->kva + y_off, (size_t)sv.ch * st);
			memcpy(dc, b->kva + c_off, crows * st);
		} else {
			for (size_t r = 0; r < (size_t)sv.ch; r++) {
				memcpy(dy + r * ybpr, b->kva + y_off + r * st, w_bytes);
			}
			for (size_t r = 0; r < crows; r++) {
				memcpy(dc + r * cbpr, b->kva + c_off + r * st, w_bytes);
			}
		}
		sweet_venus_surf_unlock(si.handle, false);
		sweet_venus_surf_release(si.handle);
		*surf_id_out = id;
		sv.n_placed++;
		return true;
	}
	return false;
}

static void
sv_dec_frame_out(struct sv_vbuf *b, const uint32_t *f)
{
	uint64_t t0 = sv_now_us();
	uint32_t need = sv.ystride * sv.yscan * 3u / 2u;
	uint32_t surf_id = 0;
	bool placed = sv_dec_place_surface(b, &surf_id);
	uint8_t *payload = NULL;
	uint32_t plen = 0;
	if (!placed) {
		if (need > b->size || sweet_vmmu_k_sync(b->iova, need, 2) != 0) {
			return;
		}
		payload = kalloc_data(need, Z_WAITOK);
		if (!payload) {
			return;
		}
		memcpy(payload, b->kva, need);
		plen = need;
		sv.n_copied++;
	}
	uint64_t t1 = sv_now_us();
	struct sweet_venus_msg m;
	bzero(&m, sizeof(m));
	m.type = SV_MSG_DECODED;
	m.pts = ((uint64_t)f[6] << 32) | f[7];
	m.flags = f[8];
	m.width = (uint32_t)sv.cw;
	m.height = (uint32_t)sv.ch;
	m.crop_x = (uint32_t)sv.cx;
	m.crop_y = (uint32_t)sv.cy;
	m.stride = sv.ystride;
	m.scanlines = sv.yscan;
	m.filled = f[13];
	m.pic_type = f[22];
	m.seq = (uint32_t)sv.frames;
	m.fbd_w = f[15];
	m.fbd_h = f[16];
	m.fbd_x = f[17];
	m.fbd_y = f[18];
	m.copy_us = (uint32_t)(t1 - t0);
	m.surface = placed ? surf_id : 0u;
	if (sv.frames == 0) sv.t_first_ms = sv_now_ms();
	sv.frames++;
	sv.frames_total++;
	sv_send_msg(sv.owner, &m, payload, plen);
}

static void
sv_dec_seq_changed(const uint32_t *p, int n)
{
	unsigned nprop = p[5];
	int k = 6;
	sv.rw = sv.w;
	sv.rh = sv.h;
	sv.rbit10 = sv.bit10;
	sv.rcount = 0;
	while (nprop-- && k < n) {
		uint32_t id = p[k++];
		static const struct { uint32_t id, words; } sz[] = {
			{ SV_P_FRAME_SIZE, 3 }, { SV_P_PROFILE, 2 }, { SV_P_BITDEPTH, 2 },
			{ SV_P_PICSTRUCT, 1 }, { SV_P_DPB_COUNTS, 3 }, { SV_P_COLOUR, 1 },
			{ SV_P_ENTROPY, 1 }, { SV_P_BUF_REQ, 8 }, { SV_P_CROP, 7 }
		};
		unsigned w = 0;
		for (unsigned i = 0; i < sizeof(sz) / sizeof(sz[0]); i++) {
			if (sz[i].id == id) w = sz[i].words;
		}
		if (!w || k + (int)w > n) break;
		if (id == SV_P_FRAME_SIZE) {
			sv.rw = (int)p[k + 1];
			sv.rh = (int)p[k + 2];
		} else if (id == SV_P_BITDEPTH) {
			sv.rbit10 = (p[k + 1] == SV_BITDEPTH_10);
		} else if (id == SV_P_BUF_REQ) {
			sv.rcount = (int)p[k + 3];
		} else if (id == SV_P_CROP && p[k + 5] && p[k + 6]) {
			sv.cx = (int)p[k + 3];
			sv.cy = (int)p[k + 4];
			sv.cw = (int)p[k + 5];
			sv.ch = (int)p[k + 6];
		}
		k += (int)w;
	}
}

static int
sv_dec_pkt(int n)
{
	uint32_t p[64];
	int cnt = (n < 64) ? n : 64;
	memcpy(p, sv.pkt, 4u * (unsigned)cnt);
	sv.acts++;
	if (p[1] == SV_HFI_M_EBD && cnt >= 10) {
		struct sv_vbuf *b = sv_find_buf(sv.in, sv.nin, p[7]);
		if (b) b->fw = 0;
		sv.ebds++;
	} else if (p[1] == SV_HFI_M_FBD && cnt >= 25) {
		bool is_frame = (p[3] == 1u);
		struct sv_vbuf *b = is_frame ? sv_find_buf(sv.opb, sv.nopb, p[23]) : sv_find_buf(sv.dpb, sv.ndpb, p[23]);
		if (b) b->fw = 0;
		if (is_frame && b && p[13] && !(p[8] & SV_F_DROP) && !sv.hold) {
			sv_dec_frame_out(b, p);
		}
		if (p[8] & SV_F_EOS) {
			sv.eos = 1;
		}
		if (b && !(p[8] & SV_F_READONLY) && !sv.eos) {
			(void)sv_ftb(is_frame ? 1u : 0u, b);
		}
	} else if (p[1] == SV_HFI_M_EVENT && cnt >= 6) {
		if (p[3] == SV_EV_SESS_ERR) {
			if (p[4] != SV_ERR_SCALE && p[4] != SV_ERR_UPSCALE) {
				SV_SAY("decode session error 0x%x (data2 0x%x)\n", p[4], p[5]);
				sv.err = (int)p[4];
			}
		} else if (p[3] == SV_EV_SEQ_CHG) {
			sv_dec_seq_changed(p, cnt);
			sv.reconfig = (p[4] == SV_EV_INSUFF) ? 2 : 1;
		} else if (p[3] == SV_EV_REL_REF && cnt >= 9) {
			struct sv_vbuf *b = sv_find_buf(sv.opb, sv.nopb, p[6]);
			if (b && !b->fw && !sv.eos) (void)sv_ftb(1u, b);
		}
	}
	return 0;
}

static int
sv_dec_reconfig(void)
{
	int kind = sv.reconfig;
	sv.reconfig = 0;
	if (kind == 1) {
		if (sv_sess_cmd(SV_HFI_S_CONTINUE) != 0) return -EIO;
		sv_ftb_all();
		return 0;
	}
	SV_SAY("decode reconfig to %dx%d (capture min %d)\n", sv.rw, sv.rh, sv.rcount);
	sv.hold = 1;
	uint32_t fl[4] = { 16, SV_HFI_S_FLUSH, SV_SESSION_ID, SV_FLUSH_OUT };
	if (sv_q_write(fl) != 0 || sv_wait_msg(SV_HFI_M_FLUSH, 1000, false) != 0) {
		return -EIO;
	}
	/* Free old DPBs and OPBs so VMMU slots do not accumulate */
	for (int i = 0; i < sv.ndpb; i++) {
		if (sv.dpb[i].iova) (void)sweet_vmmu_k_unmap(sv.dpb[i].iova);
	}
	for (int i = 0; i < sv.nopb; i++) {
		if (sv.opb[i].iova) (void)sweet_vmmu_k_unmap(sv.opb[i].iova);
	}
	sv.ndpb = sv.nopb = 0;

	bool bit10_chg = (sv.rbit10 != sv.bit10);
	if (sv.rw != sv.w || sv.rh != sv.h || bit10_chg) {
		sv.w = sv.rw;
		sv.h = sv.rh;
		sv.bit10 = sv.rbit10;
		if (sv.cw > sv.w || sv.ch > sv.h) {
			sv.cx = sv.cy = 0;
			sv.cw = sv.w;
			sv.ch = sv.h;
		}
		sv_dec_layout();
	}
	if ((bit10_chg &&
	     (sv_set_prop(SV_P_FMT_SEL, SV_B_OUTPUT, sv.bit10 ? SV_CF_TP10_UBWC : SV_CF_NV12_UBWC, 0, 2) != 0 ||
	      sv_set_prop(SV_P_FMT_SEL, SV_B_OUTPUT2, sv.bit10 ? SV_CF_P010 : SV_CF_NV12, 0, 2) != 0)) ||
	    sv_set_prop(SV_P_FRAME_SIZE, SV_B_OUTPUT2, (uint32_t)sv.w, (uint32_t)sv.h, 3) != 0 ||
	    sv_get_bufreq() != 0 || sv_dec_alloc_outputs(sv.rcount > 8 ? sv.rcount : 8) != 0) {
		return -EIO;
	}
	sv.hold = 0;
	sv_ftb_all();
	return sv_sess_cmd(SV_HFI_S_CONTINUE);
}

static int
sv_dec_start_hfi(const uint8_t *au, uint32_t len)
{
	struct sv_sps sps;
	struct sv_hevc_sps hs;
	bzero(&sps, sizeof(sps));
	bzero(&hs, sizeof(hs));
	bool got_sps = sv_find_sps(au, len, sv.sess_hevc, &sps, &hs);
	bool is_bit10 = false;
	if (sv.sess_hevc && got_sps && !sv_hevc_supported(&hs, &is_bit10)) {
		SV_SAY("HEVC profile=%d chroma=%d %d/%d-bit refused\n", hs.profile, hs.chroma, hs.depth_y, hs.depth_c);
		return -ENOTSUP;
	}
	if (!got_sps) {
		uint32_t w = sv.hint_w ? sv.hint_w : 1920u;
		uint32_t h = sv.hint_h ? sv.hint_h : 1080u;
		sps.w = (int)((w + 15u) & ~15u);
		sps.h = (int)((h + 15u) & ~15u);
		sps.cw = (int)w;
		sps.ch = (int)h;
	}
	sweet_vmmu_k_reset("new decode session");
	sv.w = sps.w; sv.h = sps.h;
	sv.cx = sps.cx; sv.cy = sps.cy;
	sv.cw = sps.cw; sv.ch = sps.ch;
	sv.bit10 = sv.rbit10 = is_bit10;
	sv.nin = sv.ndpb = sv.nopb = sv.nintl = sv.nreq = 0;
	sv.frames = sv.eos = sv.err = sv.hold = sv.stopping = sv.reconfig = sv.started = 0;
	sv.acts = sv.ebds = 0;
	sv_dec_layout();
	if (sv.bit10) {
		SV_SAY("HEVC Main10 10-bit decode %dx%d (vis %dx%d, DPB TP10_UBWC, OPB P010 stride %u scan %u)\n",
		    sv.w, sv.h, sv.cw, sv.ch, sv.ystride, sv.yscan);
	}

	uint32_t si[5] = { 20, SV_HFI_SESS_INIT, SV_SESSION_ID, SV_VD_DOMAIN_DEC,
	    sv.sess_hevc ? SV_HFI_CODEC_HEVC : SV_HFI_CODEC_H264 };
	if (sv_q_write(si) != 0 || sv_wait_msg(SV_HFI_M_SINIT, 1000, false) != 0 || sv.pkt[3] != 0) {
		return -EIO;
	}
	sv.hfi_open = true;
	sv_on_pkt = sv_dec_pkt;
	uint32_t W = (uint32_t)sv.w, H = (uint32_t)sv.h;
	(void)sv_bus_vote_kbps(sv_bus_kbps_for(W, H, 30));

	uint32_t dpb_fmt = sv.bit10 ? SV_CF_TP10_UBWC : SV_CF_NV12_UBWC;
	uint32_t opb_fmt = sv.bit10 ? SV_CF_P010 : SV_CF_NV12;
	if (sv_set_prop(SV_P_FRAME_SIZE, SV_B_INPUT, W, H, 3) != 0 ||
	    sv_set_prop(SV_P_FMT_SEL, SV_B_OUTPUT, dpb_fmt, 0, 2) != 0 ||
	    sv_set_prop(SV_P_MULTI_STREAM, SV_B_OUTPUT2, 1, 0, 2) != 0 ||
	    sv_set_prop(SV_P_MULTI_STREAM, SV_B_OUTPUT, 0, 0, 2) != 0 ||
	    sv_set_prop(SV_P_FRAME_SIZE, SV_B_OUTPUT2, W, H, 3) != 0 ||
	    sv_set_prop(SV_P_FMT_SEL, SV_B_OUTPUT2, opb_fmt, 0, 2) != 0 ||
	    sv_get_bufreq() != 0) {
		return sv.err ? sv.err : -EIO;
	}
	uint32_t *ri = sv_req_of(SV_B_INPUT);
	int nin = (ri && (int)ri[5] > 4) ? (int)ri[5] : 4;
	if (nin > 8) nin = 8;
	if (sv_set_prop(SV_P_BUF_COUNT, SV_B_INPUT, (uint32_t)nin, (uint32_t)nin, 3) != 0 ||
	    sv_set_prop(SV_P_WORK_MODE, (W * H <= 1280u * 720u) ? 1u : 2u, 0, 0, 1) != 0 ||
	    sv_set_prop(SV_P_WORK_ROUTE, 2u, 0, 0, 1) != 0 ||
	    sv_get_bufreq() != 0) {
		return sv.err ? sv.err : -EIO;
	}
	static const uint32_t itypes[5] = { 6, 7, 8, 4, 5 };
	for (unsigned t = 0; t < 5; t++) {
		uint32_t type = itypes[t], *r = sv_req_of(type);
		uint32_t cnt = (r && r[1]) ? (r[5] ? r[5] : r[3]) : 0;
		for (uint32_t i = 0; i < cnt && sv.nintl < 16; i++) {
			if (sv_alloc_vbuf(&sv.intl[sv.nintl], r[1]) != 0 ||
			    sv_buf_cmd(type, sv.intl[sv.nintl].iova, r[1], 0) != 0) {
				return sv.err ? sv.err : -ENOMEM;
			}
			sv.intl[sv.nintl].size = r[1];
			sv.intl_type[sv.nintl++] = type;
		}
	}
	if (sv_wait_msg(0, 20, true) != 0 || sv.err) {
		return sv.err ? sv.err : -EIO;
	}
	ri = sv_req_of(SV_B_INPUT);
	uint32_t isz = (ri && ri[1]) ? ri[1] : 0x100000u;
	uint32_t floor_b = sv_in_kb * 1024u;
	if (floor_b > isz) isz = floor_b;
	for (int i = 0; i < nin; i++) {
		if (sv_alloc_vbuf(&sv.in[i], isz) != 0) return -ENOMEM;
		sv.nin++;
	}
	sv.isz = sv.in[0].size;
	if (sv_dec_alloc_outputs(8) != 0) {
		return sv.err ? sv.err : -EIO;
	}
	if (sv_sess_cmd(SV_HFI_S_LOAD) != 0 || sv_wait_msg(SV_HFI_M_LOAD, 1000, false) != 0) {
		return sv.err ? sv.err : -EIO;
	}
	if (sv_sess_cmd(SV_HFI_S_START) != 0) {
		return -EIO;
	}
	sv.started = 1;
	if (sv_wait_msg(SV_HFI_M_START, 1000, false) != 0 || sv.err) {
		return sv.err ? sv.err : -EIO;
	}
	sv_ftb_all();
	return 0;
}

static struct sv_vbuf *
sv_free_in_buf(void)
{
	for (int i = 0; i < sv.nin; i++) {
		if (!sv.in[i].fw) return &sv.in[i];
	}
	return NULL;
}

static int
sv_dec_etb(const uint8_t *au, uint32_t len, uint64_t ts, bool eos, uint32_t seq)
{
	struct sv_vbuf *b = sv_free_in_buf();
	if (!b) return -EAGAIN;
	uint32_t fl = SV_F_EOF, fill = 0;
	if (!eos) {
		if (len > b->size) return -E2BIG;
		memcpy(b->kva, au, len);
		if (len & 3u) bzero(b->kva + len, 4u - (len & 3u));
		if (sweet_vmmu_k_sync(b->iova, sv_align_up(len, 4u), 1) != 0) return -EIO;
		fill = len;
	} else {
		fl = SV_F_EOS;
	}
	uint32_t e[15] = { 60, SV_HFI_S_ETB, SV_SESSION_ID, (uint32_t)(ts >> 32), (uint32_t)ts, fl,
	    0, 0, 0, b->size, fill, seq + 1u, b->iova, 0, 0 };
	b->fw = 1;
	return sv_q_write(e);
}

/* ---- Encoder session ---- */
static uint32_t sv_enc_uvscan(void) { return sv_align_up((uint32_t)((sv.h + 1) / 2), 16u); }
static uint32_t sv_enc_insize(void) { return sv.ystride * sv.yscan + sv.ystride * sv_enc_uvscan(); }

static void
sv_enc_reset_maps(void)
{
	for (int k = 0; k < SV_EMAP_MAX; k++) {
		if (sv.emap[k].iova) (void)sweet_vmmu_k_unmap(sv.emap[k].iova);
	}
	bzero(sv.emap, sizeof(sv.emap));
	bzero(sv.etag, sizeof(sv.etag));
	sv.enc_zc = sv.enc_copy = sv.enc_out = sv.enc_cfg = 0;
}

static void
sv_enc_indone(uint32_t seq, uint32_t surface, int32_t status, uint32_t zc)
{
	struct sweet_venus_msg m;
	bzero(&m, sizeof(m));
	m.type = SV_MSG_ENC_INDONE;
	m.seq = seq;
	m.surface = surface;
	m.status = status;
	m.flags = zc ? 1u : 0u;
	sv_send_msg(sv.owner, &m, NULL, 0);
}

static int
sv_enc_pkt(int n)
{
	uint32_t p[64];
	int cnt = (n < 64) ? n : 64;
	memcpy(p, sv.pkt, 4u * (unsigned)cnt);
	sv.acts++;
	if (p[1] == SV_HFI_M_EBD && cnt >= 10) {
		struct sv_vbuf *b = sv_find_buf(sv.in, sv.nin, p[7]);
		if (b) b->fw = 0;
		sv.ebds++;
		uint32_t tag = p[6];
		for (int k = 0; k < SV_ETAG_N; k++) {
			if (tag && sv.etag[k].tag == tag) {
				if (sv.etag[k].zc) {
					for (int j = 0; j < SV_EMAP_MAX; j++) {
						if (sv.emap[j].id == sv.etag[k].surface && sv.emap[j].busy > 0) {
							sv.emap[j].busy--;
						}
					}
					sv_enc_indone(sv.etag[k].seq, sv.etag[k].surface, 0, 1);
					sv.etag[k].zc = 0;
				}
				if (sv.etag[k].done_fbd) {
					sv.etag[k].tag = 0;
				}
				break;
			}
		}
	} else if (p[1] == SV_HFI_M_FBD && cnt >= 18) {
		uint32_t flags = p[6], off = p[10], len = p[12], tag = p[13], ptype = p[15], iova = p[16];
		struct sv_vbuf *b = sv_find_buf(sv.opb, sv.nopb, iova);
		if (b) b->fw = 0;
		if (len && b && (uint64_t)off + len <= b->size) {
			uint32_t need = sv_align_up(off + len, 4u);
			if (sweet_vmmu_k_sync(b->iova, need, 2) == 0) {
				uint8_t *out = kalloc_data(len, Z_WAITOK);
				if (out) {
					memcpy(out, b->kva + off, len);
					struct sweet_venus_msg m;
					bzero(&m, sizeof(m));
					m.type = SV_MSG_ENC_DATA;
					m.flags = flags;
					m.pic_type = ptype;
					m.pts = ((uint64_t)p[3] << 32) | p[4];
					if (flags & SV_F_CODECCFG) {
						sv.enc_cfg++;
					} else {
						for (int k = 0; k < SV_ETAG_N; k++) {
							if (tag && sv.etag[k].tag == tag) {
								m.seq = sv.etag[k].seq;
								m.pts = sv.etag[k].pts;
								sv.etag[k].done_fbd = 1;
								if (!sv.etag[k].zc) {
									sv.etag[k].tag = 0;
								}
								break;
							}
						}
						if (sv.enc_out == 0) sv.t_first_ms = sv_now_ms();
						sv.enc_out++;
						sv.frames++;
						sv.frames_total++;
					}
					m.frames = sv.enc_out;
					sv_send_msg(sv.owner, &m, out, len);
				}
			}
		}
		if (flags & SV_F_EOS) {
			sv.eos = 1;
		}
		if (b && !sv.eos && !sv.err) {
			(void)sv_ftb(0, b);
		}
	} else if (p[1] == SV_HFI_M_EVENT && cnt >= 6) {
		if (p[3] == SV_EV_SESS_ERR) {
			SV_SAY("encode session error 0x%x (data2 0x%x)\n", p[4], p[5]);
			sv.err = (int)p[4];
		}
	}
	return 0;
}

static int
sv_enc_open_hfi(const struct sweet_venus_msg *m, const struct sweet_venus_enc_open *eo)
{
	int W = (int)m->width, H = (int)m->height;
	if (W < 32 || H < 32 || W > 4096 || H > 2304 || (W & 1) || (H & 1)) {
		return -EINVAL;
	}
	sweet_vmmu_k_reset("new encode session");
	sv_enc_reset_maps();
	sv.w = W; sv.h = H;
	sv.cx = sv.cy = 0; sv.cw = W; sv.ch = H;
	sv.nin = sv.ndpb = sv.nopb = sv.nintl = sv.nreq = 0;
	sv.frames = sv.eos = sv.err = sv.hold = sv.stopping = sv.reconfig = sv.started = 0;
	sv.acts = sv.ebds = 0;
	sv.bit10 = sv.rbit10 = false;
	sv_dec_layout();

	uint32_t fps_q16 = eo->fps_q16 ? eo->fps_q16 : (30u << 16);
	uint32_t fps = (fps_q16 + 32768u) >> 16;
	if (!fps) fps = 30;
	sv.enc_fps_q16 = fps_q16;
	sv.enc_bitrate = eo->bitrate;
	sv.enc_zc_on = (eo->flags & 1u) == 0;
	sv.enc_rc = (sweet_flag_venus_hwrc() && eo->bitrate) ? ((eo->flags & 4u) ? 2 : 1) : 0;
	if (eo->qp_i) {
		sv.enc_qi = eo->qp_i;
		sv.enc_qp = eo->qp_p ? eo->qp_p : eo->qp_i + 2u;
	} else {
		sv_enc_qp_for(eo->bitrate, (uint32_t)W, (uint32_t)H, fps_q16, sv.sess_hevc, &sv.enc_qi, &sv.enc_qp);
	}
	int32_t gop = eo->gop ? eo->gop : (int32_t)(fps * 2u);

	uint32_t si[5] = { 20, SV_HFI_SESS_INIT, SV_SESSION_ID, SV_VE_DOMAIN_ENC,
	    sv.sess_hevc ? SV_HFI_CODEC_HEVC : SV_HFI_CODEC_H264 };
	if (sv_q_write(si) != 0 || sv_wait_msg(SV_HFI_M_SINIT, 1000, false) != 0 || sv.pkt[3] != 0) {
		return -EIO;
	}
	sv.hfi_open = true;
	sv_on_pkt = sv_enc_pkt;
	(void)sv_bus_vote_kbps(sv_bus_kbps_for((uint32_t)W, (uint32_t)H, fps));

	uint32_t prof = eo->profile ? (uint32_t)eo->profile : (sv.sess_hevc ? 0x1u : 0x4u);
	uint32_t lvl = (uint32_t)eo->level;
	if (sv.sess_hevc && lvl && !(lvl >> 28)) lvl |= (1u << 28);
	uint32_t layer = 0xffu;
	uint32_t qp[6] = { (sv.enc_qi & 0xffu) | ((sv.enc_qp & 0xffu) << 8) | ((sv.enc_qp & 0xffu) << 16),
	    layer, 7, 0, 0, 0 };
	uint32_t sig[7] = { 1, 5, eo->full_range ? 1u : 0u, 1,
	    (uint32_t)eo->primaries, (uint32_t)eo->transfer, (uint32_t)eo->matrix };

#define EP(prop, a, b, c, n) ({ uint32_t _v[3] = { (a), (b), (c) }; sv_set_propv((prop), _v, (n), 2, true); })
	if (EP(SV_P_FRAME_SIZE, SV_B_INPUT, (uint32_t)W, (uint32_t)H, 3) != 0 ||
	    EP(SV_P_FRAME_SIZE, SV_B_OUTPUT, (uint32_t)W, (uint32_t)H, 3) != 0 ||
	    EP(SV_VE_P_FPS, SV_B_OUTPUT, fps_q16, 0, 2) != 0 ||
	    EP(SV_VE_P_REALTIME, 1, 0, 0, 1) != 0 ||
	    EP(SV_P_FMT_SEL, SV_B_INPUT, SV_CF_NV12, 0, 2) != 0 ||
	    EP(SV_VE_P_SEQHDR, eo->seqhdr ? 1u : 0u, 0, 0, 1) != 0 ||
	    EP(SV_P_PROFILE, prof, lvl, 0, 2) != 0 ||
	    (!sv.sess_hevc && (prof == 0x4u || prof == 0x40u) && EP(SV_VE_P_8X8, 1, 0, 0, 1) != 0) ||
	    (!sv.sess_hevc && prof != 0x1u && prof != 0x20u && EP(SV_VE_P_ENTROPY, 2, 3, 0, 2) != 0) ||
	    EP(SV_VE_P_RC, sv.enc_rc == 1 ? SV_VE_RC_VBR_CFR : sv.enc_rc == 2 ? SV_VE_RC_CBR_CFR : SV_VE_RC_OFF, 0, 0, 1) != 0 ||
	    EP(SV_VE_P_CAC, 0, 0, 0, 1) != 0 ||
	    EP(SV_VE_P_RC_TS, 0, 0, 0, 1) != 0 ||
	    EP(SV_VE_P_NALFMT, 1, 0, 0, 1) != 0 ||
	    EP(SV_VE_P_IDR, 1, 0, 0, 1) != 0 ||
	    EP(SV_VE_P_INTRA, gop > 1 ? (uint32_t)gop - 1u : 0u, 0, 0, 2) != 0 ||
	    (!sv.enc_rc && sv_set_propv(SV_VE_P_FRAMEQP, qp, 6, 2, true) != 0) ||
	    (sv.enc_rc && (EP(SV_VE_P_BR_TYPE, 0, 0, 0, 1) != 0 ||
	                   EP(SV_VE_P_BITRATE, eo->bitrate ? eo->bitrate : 10000000u, layer, 0, 2) != 0)) ||
	    (eo->primaries && sv_set_propv(SV_VE_P_SIGNAL, sig, 7, 2, true) != 0) ||
	    EP(SV_VE_P_BLUR, SV_B_INPUT, (uint32_t)W, (uint32_t)H, 3) != 0 ||
	    sv_set_propv(SV_VE_P_OPRATE, &fps_q16, 1, 2, true) != 0) {
		return sv.err ? sv.err : -EIO;
	}
	if (sv_get_bufreq() != 0) return -EIO;

	uint32_t *ri = sv_req_of(SV_B_INPUT), *ro = sv_req_of(SV_B_OUTPUT);
	uint32_t aw = sv_align_up((uint32_t)W, 32u), ah = sv_align_up((uint32_t)H, 32u);
	uint32_t osz = aw * ah * 3u;
	if ((aw / 16u) * (ah / 16u) > 1620u) osz >>= 2;
	osz <<= 1;
	if (sv.sess_hevc) osz += osz >> 2;
	if (ro && ro[1] > osz) osz = ro[1];
	osz = sv_align_up(osz, 4096u);
	uint32_t isz = sv_enc_insize();
	if (ri && ri[1] > isz) isz = sv_align_up(ri[1], 4096u);

	uint32_t perf = 1;
	if (EP(SV_P_BUF_COUNT, SV_B_INPUT, 8, 8, 3) != 0 ||
	    EP(SV_P_BUF_COUNT, SV_B_OUTPUT, 8, 8, 3) != 0 ||
	    EP(SV_P_WORK_MODE, 2, 0, 0, 1) != 0 ||
	    EP(SV_P_WORK_ROUTE, 2, 0, 0, 1) != 0 ||
	    sv_set_propv(SV_VE_P_PERF, &perf, 1, 2, true) != 0 ||
	    sv_get_bufreq() != 0 ||
	    EP(SV_P_BUF_SIZE_MIN, SV_B_OUTPUT, osz, 0, 2) != 0) {
		return sv.err ? sv.err : -EIO;
	}
#undef EP

	static const uint32_t itypes[5] = { 6, 7, 8, 4, 5 };
	for (unsigned t = 0; t < 5; t++) {
		uint32_t type = itypes[t], *r = sv_req_of(type);
		uint32_t cnt = (r && r[1]) ? (r[5] ? r[5] : r[3]) : 0;
		for (uint32_t i = 0; i < cnt && sv.nintl < 16; i++) {
			uint32_t iova = 0;
			if (sv.enc_rc && type == 4u) {
				iova = sv_np_persist(r[1], 0x25800000u - sv_align_up(r[1], 0x10000u) * (i + 1u));
				if (!iova) return -ENOMEM;
				sv.intl[sv.nintl] = (struct sv_vbuf){ iova, r[1], NULL, 1 };
			} else {
				if (sv_alloc_vbuf(&sv.intl[sv.nintl], r[1]) != 0) return -ENOMEM;
				sv.intl[sv.nintl].size = r[1];
				iova = sv.intl[sv.nintl].iova;
			}
			if (sv_buf_cmd(type, iova, r[1], 0) != 0) return -EIO;
			sv.intl_type[sv.nintl++] = type;
		}
	}
	if (sv_wait_msg(0, 20, true) != 0 || sv.err) {
		return sv.err ? sv.err : -EIO;
	}
	for (int i = 0; i < 8; i++) {
		if (sv_alloc_vbuf(&sv.in[i], isz) != 0) return -ENOMEM;
		sv.enc_own[i].iova = sv.in[i].iova;
		sv.enc_own[i].len = sv.in[i].size;
		sv.enc_own[i].kva = sv.in[i].kva;
		sv.nin++;
	}
	for (int i = 0; i < 8; i++) {
		if (sv_alloc_vbuf(&sv.opb[i], osz) != 0) return -ENOMEM;
		sv.opb[i].size = osz;
		sv.nopb++;
	}
	sv.isz = sv.enc_own[0].len;
	sv.osz = osz;

	if (sv_sess_cmd(SV_HFI_S_LOAD) != 0 || sv_wait_msg(SV_HFI_M_LOAD, 1000, false) != 0) {
		return sv.err ? sv.err : -EIO;
	}
	if (sv_sess_cmd(SV_HFI_S_START) != 0) return -EIO;
	sv.started = 1;
	if (sv_wait_msg(SV_HFI_M_START, 1000, false) != 0 || sv.err) {
		return sv.err ? sv.err : -EIO;
	}
	for (int i = 0; i < sv.nopb; i++) {
		if (sv_ftb(0, &sv.opb[i]) != 0) return -EIO;
	}
	SV_SAY("encode %dx%d %s started (rc=%d qp=%u/%u stride=%u yscan=%u)\n",
	    W, H, sv.sess_hevc ? "HEVC" : "H.264", sv.enc_rc, sv.enc_qi, sv.enc_qp, sv.ystride, sv.yscan);
	return 0;
}

static int
sv_enc_etb_slot(int k, uint32_t iova, uint32_t off, uint32_t alloc, uint64_t ts_us, uint32_t tag, bool idr)
{
	if (k < 0 || k >= sv.nin || sv.in[k].fw) return -EAGAIN;
	uint32_t fill = sv_enc_insize();
	if (!iova) {
		iova = sv.enc_own[k].iova;
		alloc = sv.enc_own[k].len;
		if (sweet_vmmu_k_sync(iova, fill, 1) != 0) return -EIO;
	}
	if (fill + off > alloc) fill = (alloc > off) ? (alloc - off) : 0;
	if (idr) {
		uint32_t p[6] = { 24, SV_HFI_S_SET_PROP, SV_SESSION_ID, 1, SV_VE_P_SYNCREQ, 1 };
		if (sv_q_write(p) != 0) return -EIO;
	}
	uint32_t e[16] = { 64, SV_HFI_S_ETB, SV_SESSION_ID, 0, (uint32_t)(ts_us >> 32), (uint32_t)ts_us,
	    0, 0, 0, alloc, fill, off, tag, iova, 0, 0 };
	sv.in[k].iova = iova;
	sv.in[k].size = alloc;
	sv.in[k].fw = 1;
	return sv_q_write(e);
}

static int
sv_enc_handle_frame(const struct sweet_venus_msg *m)
{
	int k = -1;
	for (int i = 0; i < sv.nin; i++) {
		if (!sv.in[i].fw) { k = i; break; }
	}
	if (k < 0) return -EAGAIN;

	struct sweet_venus_surf_info si;
	if (!m->surface || sweet_venus_surf_acquire(m->surface, &si) != 0) {
		sv_enc_indone(m->seq, m->surface, -ENOENT, 0);
		return 0;
	}
	uint32_t st = sv.ystride, ys = sv.yscan, uvo = st * ys, sz = sv_enc_insize();
	bool is_nv12 = (si.plane_count == 2 &&
	    (si.pixel_format == SV_FCC('4', '2', '0', 'v') || si.pixel_format == SV_FCC('4', '2', '0', 'f')));
	if (!is_nv12) {
		sweet_venus_surf_release(si.handle);
		sv_enc_indone(m->seq, m->surface, -EINVAL, 0);
		return 0;
	}

	/* Allocate tag entry */
	uint32_t tag = sv.etag_next++;
	if (!tag) tag = sv.etag_next++;
	int tslot = (int)(tag % SV_ETAG_N);
	sv.etag[tslot].tag = tag;
	sv.etag[tslot].seq = m->seq;
	sv.etag[tslot].surface = m->surface;
	sv.etag[tslot].pts = m->pts;
	sv.etag[tslot].zc = 0;
	sv.etag[tslot].done_fbd = 0;

	/* Zero-copy eligible iff page-aligned plane 0, stride/uvoff match Venus layout */
	bool zc_ok = sv.enc_zc_on &&
	    si.plane[0].width == (uint32_t)sv.w && si.plane[0].height == (uint32_t)sv.h &&
	    (si.plane[0].offset & 0xfffu) == 0 &&
	    si.plane[0].bytes_per_row == st && si.plane[1].bytes_per_row == st &&
	    si.plane[1].offset == si.plane[0].offset + uvo &&
	    si.alloc_size >= si.plane[0].offset + uvo + st * (((uint32_t)sv.h + 1u) / 2u);

	int em = -1;
	if (zc_ok) {
		for (int j = 0; j < SV_EMAP_MAX; j++) {
			if (sv.emap[j].id == m->surface && sv.emap[j].iova) {
				sv.emap[j].use = ++sv.emap_clock;
				em = j;
				break;
			}
		}
		if (em < 0) {
			int victim = -1;
			for (int j = 0; j < SV_EMAP_MAX; j++) {
				if (!sv.emap[j].iova) { victim = j; break; }
				if (!sv.emap[j].busy && (victim < 0 || sv.emap[j].use < sv.emap[victim].use)) victim = j;
			}
			if (victim >= 0) {
				if (sv.emap[victim].iova) (void)sweet_vmmu_k_unmap(sv.emap[victim].iova);
				uint32_t plen = 0;
				uint32_t iova = sweet_vmmu_k_map_surface(m->surface, &plen, NULL);
				if (iova) {
					sv.emap[victim].id = m->surface;
					sv.emap[victim].iova = iova;
					sv.emap[victim].len = plen;
					sv.emap[victim].busy = 0;
					sv.emap[victim].use = ++sv.emap_clock;
					em = victim;
				}
			}
		}
	}

	uint64_t ts_us = ((uint64_t)sv.sent * 1000000ULL * 65536ULL) / (sv.enc_fps_q16 ? sv.enc_fps_q16 : (30u << 16));
	bool idr = (m->flags & 1u) != 0;

	if (em >= 0) {
		uint32_t yo = si.plane[0].offset;
		uint32_t iova = sv.emap[em].iova + yo;
		uint32_t len = (sv.emap[em].len > yo) ? (sv.emap[em].len - yo) : 0;
		sweet_venus_surf_lock(si.handle, true);
		int ssync = sweet_vmmu_k_sync(iova, sz < len ? sz : len, 1);
		sweet_venus_surf_unlock(si.handle, true);
		sweet_venus_surf_release(si.handle);
		if (ssync != 0) {
			sv_enc_indone(m->seq, m->surface, -EIO, 0);
			return 0;
		}
		sv.emap[em].busy++;
		sv.etag[tslot].zc = 1;
		if (sv_enc_etb_slot(k, iova, 0, len, ts_us, tag, idr) != 0) {
			sv.emap[em].busy--;
			sv.etag[tslot].zc = 0;
			return -EIO;
		}
		sv.enc_zc++;
	} else {
		uint8_t *dst = sv.enc_own[k].kva;
		sweet_venus_surf_lock(si.handle, true);
		uint32_t w = si.plane[0].width < (uint32_t)sv.w ? si.plane[0].width : (uint32_t)sv.w;
		uint32_t h = si.plane[0].height < (uint32_t)sv.h ? si.plane[0].height : (uint32_t)sv.h;
		uint32_t cw = si.plane[1].width * 2u < w ? si.plane[1].width * 2u : w;
		uint32_t ch = si.plane[1].height < (h + 1u) / 2u ? si.plane[1].height : (h + 1u) / 2u;
		const uint8_t *sy = si.kva + si.plane[0].offset;
		const uint8_t *sc = si.kva + si.plane[1].offset;
		uint32_t yb = si.plane[0].bytes_per_row, cb = si.plane[1].bytes_per_row;
		if (yb == st && w == (uint32_t)sv.w && w + 128u > st) {
			memcpy(dst, sy, (size_t)yb * h);
		} else {
			for (uint32_t r = 0; r < h; r++) memcpy(dst + (size_t)r * st, sy + (size_t)r * yb, w);
		}
		uint8_t *dc = dst + (size_t)st * ys;
		if (cb == st && cw == (uint32_t)sv.w && cw + 128u > st) {
			memcpy(dc, sc, (size_t)cb * ch);
		} else {
			for (uint32_t r = 0; r < ch; r++) memcpy(dc + (size_t)r * st, sc + (size_t)r * cb, cw);
		}
		sweet_venus_surf_unlock(si.handle, true);
		sweet_venus_surf_release(si.handle);
		sv_enc_indone(m->seq, m->surface, 0, 0);
		if (sv_enc_etb_slot(k, 0, 0, 0, ts_us, tag, idr) != 0) {
			return -EIO;
		}
		sv.enc_copy++;
	}
	sv.sent++;
	return 0;
}

/* ---- Session lifecycle & command dispatch (worker thread) ---- */
static void
sv_sess_end(const char *why)
{
	int old_owner = sv.owner;
	if (old_owner < 0) return;
	SV_SAY("session %u %s (%s %s, in=%u out=%d zc=%u cp=%u placed=%u)\n",
	    sv.nsess, why, sv.sess_enc ? "enc" : "dec", sv.sess_hevc ? "HEVC" : "H.264",
	    sv.sent, sv.frames, sv.enc_zc, sv.enc_copy, sv.n_placed);
	(void)sv_cred_drop();
	bool down_needed = false;
	if (sv.hfi_open) {
		if (sv_hfi_session_close() != 0) {
			down_needed = true;
		}
		sv.hfi_open = false;
	}
	sv_enc_reset_maps();
	sweet_vmmu_k_reset("session end");
	sv.nin = sv.ndpb = sv.nopb = sv.nintl = 0;
	sv.n_placed = 0;
	lck_mtx_lock(&sv_lock);
	sv.owner = -1;
	sv.sess = SV_S_NONE;
	sv.sess_enc = false;
	sv.sess_hevc = false;
	sv.idle_since_ms = sv_now_ms();
	if (old_owner >= 0 && old_owner < SV_MAXCL && sv_cl[old_owner].owner_drop_pending) {
		sv_cl[old_owner].owner_drop_pending = false;
		wakeup(&sv_cl[old_owner].owner_drop_pending);
	}
	lck_mtx_unlock(&sv_lock);
	if (down_needed || sv.fw_dead || sv.gate_failed) {
		sv_hw_down(sv.fw_dead ? "firmware dead" : sv.gate_failed ? "clock/GDSC stop" : "session close failed");
	}
}

static void
sv_sess_fail(int32_t err, uint32_t seq)
{
	sv.last_err = err;
	(void)sv_cred_drop();
	sv_reply(sv.owner, SV_MSG_ERROR, err, seq);
	if (sv.hfi_open) {
		if (sv_hfi_session_close() != 0) {
			sv.fw_dead = true;
		}
		sv.hfi_open = false;
	}
	sv_enc_reset_maps();
	sweet_vmmu_k_reset("session failed");
	sv.nin = sv.ndpb = sv.nopb = sv.nintl = 0;
	sv.sess = SV_S_FAILED;
	if (sv.fw_dead || sv.gate_failed) {
		sv_hw_down("session failure");
	}
}

static int32_t
sv_open_common(int cid, const struct sweet_venus_msg *m)
{
	if (!sweet_flag_venus_on() || sv_vfs_exists("/private/var/local/venus-off")) {
		return -ENODEV;
	}
	if (sv.fault) {
		return -EIO;
	}
	if (sv.owner >= 0) {
		return -EBUSY;
	}
	if (m->codec != 0 && m->codec != SV_CODEC_H264 && m->codec != SV_CODEC_HEVC) {
		return -EINVAL;
	}
	if (m->codec == SV_CODEC_HEVC && !sweet_flag_venus_hevc()) {
		return -EINVAL;
	}
	(void)cid;
	if (!sv.hw_up) {
		if (sv_hw_bring_up() != 0) {
			return -EIO;
		}
	} else if (sv.pc_down) {
		uint64_t t0 = sv_now_ms();
		int r = sv_hw_resume();
		for (uint32_t k = 0, w = 50; r != 0 && k < 3 && sweet_flag_venus_rpmh_soft() && sv.resume_failed_off;
		    k++, w *= 3) {
			SV_SAY("resume failed in power_on (rpmh soft): retry %u/3 in %u ms\n", k + 1, w);
			sv_sleep_ms(w);
			r = sv_hw_resume();
		}
		if (r != 0) {
			if (!(sweet_flag_venus_rpmh_soft() && sv.resume_failed_off)) {
				sv_hw_down("resume failed");
			}
			return -EIO;
		}
		sv.pc_down = false;
		SV_DBG("resumed from power collapse in %llu ms\n", sv_now_ms() - t0);
	}
	return 0;
}

static void
sv_handle_cmd(int cid, const struct sweet_venus_msg *m, const uint8_t *payload)
{
	if (m->type == SV_MSG_OPEN) {
		int32_t rc = sv_open_common(cid, m);
		if (rc == 0) {
			sv.owner = cid;
			sv.sess = SV_S_OPEN;
			sv.sess_enc = false;
			sv.sess_hevc = (m->codec == SV_CODEC_HEVC);
			sv.nsess++;
			sv.sent = 0;
			sv.frames = 0;
			sv.hint_w = m->width;
			sv.hint_h = m->height;
			sv.t_open_ms = sv_now_ms();
			sv.t_first_ms = 0;
			sv.n_placed = sv.n_copied = sv.n_returned = 0;
			(void)sv_cred_drop();
		}
		sv_reply(cid, SV_MSG_OPEN, rc, 0);
		return;
	}
	if (m->type == SV_MSG_ENC_OPEN) {
		struct sweet_venus_enc_open eo;
		bzero(&eo, sizeof(eo));
		if (m->len && payload) {
			size_t n = m->len < sizeof(eo) ? m->len : sizeof(eo);
			memcpy(&eo, payload, n);
		}
		int32_t rc = sv_open_common(cid, m);
		if (rc == 0) {
			sv.owner = cid;
			sv.sess = SV_S_OPEN;
			sv.sess_enc = true;
			sv.sess_hevc = (m->codec == SV_CODEC_HEVC);
			sv.nsess++;
			sv.sent = 0;
			sv.frames = 0;
			sv.t_open_ms = sv_now_ms();
			sv.t_first_ms = 0;
			(void)sv_cred_drop();
			int er = sv_enc_open_hfi(m, &eo);
			if (er != 0) {
				sv_sess_end("enc open failed");
				rc = er;
			} else {
				sv.sess = SV_S_RUN;
				sv.t_prog_ms = sv_now_ms();
			}
		}
		struct sweet_venus_msg r;
		bzero(&r, sizeof(r));
		r.type = SV_MSG_ENC_OPEN;
		r.status = rc;
		if (rc == 0) {
			r.stride = sv.ystride;
			r.scanlines = sv.yscan;
			r.crop_x = sv.ystride * sv.yscan;
			r.filled = sv_enc_insize();
			r.width = (uint32_t)sv.w;
			r.height = (uint32_t)sv.h;
			r.fbd_w = sv.enc_qi;
			r.fbd_h = sv.enc_qp;
			r.flags = sv.enc_rc ? (SV_ENC_RC_FW | SV_ENC_RC_RATE | (sv.enc_rc == 2 ? SV_ENC_RC_CBR : 0u)) : 0u;
		}
		sv_send_msg(cid, &r, NULL, 0);
		return;
	}
	if (m->type == SV_MSG_CREDIT) {
		if (cid != sv.owner || (sv.sess != SV_S_OPEN && sv.sess != SV_S_RUN && sv.sess != SV_S_EOS) || !m->surface) {
			return;
		}
		if (sv.cred_n >= SV_MAX_CREDITS) {
			sv_cred_return(m->surface, -ENOSPC, 0, 0);
			return;
		}
		sv.cred[(sv.cred_h + sv.cred_n++) % SV_MAX_CREDITS] = m->surface;
		return;
	}
	if (m->type == SV_MSG_UNCREDIT) {
		struct sweet_venus_msg r;
		bzero(&r, sizeof(r));
		r.type = SV_MSG_UNCREDIT;
		r.frames = (cid == sv.owner) ? sv_cred_drop() : 0u;
		sv_send_msg(cid, &r, NULL, 0);
		return;
	}
	if (cid != sv.owner) {
		sv_reply(cid, SV_MSG_ERROR, -EINVAL, m->seq);
		return;
	}
	if (m->type == SV_MSG_CLOSE) {
		(void)sv_cred_drop();
		sv_reply(cid, SV_MSG_CLOSE, 0, 0);
		sv_sess_end("closed");
		return;
	}
	if (sv.sess == SV_S_FAILED) {
		sv_reply(cid, SV_MSG_ERROR, -EIO, m->seq);
		return;
	}
	if (sv.sess_enc) {
		if (m->type == SV_MSG_ENC_FRAME) {
			if (sv.sess != SV_S_RUN) {
				sv_enc_indone(m->seq, m->surface, -EINVAL, 0);
				return;
			}
			if (sv_enc_handle_frame(m) != 0) {
				sv_sess_fail(-EIO, m->seq);
			}
			return;
		}
		if (m->type == SV_MSG_ENC_QP) {
			if (sv.sess == SV_S_RUN && !sv.enc_rc && m->crop_x) {
				uint32_t qi = m->crop_x, qp = m->crop_y ? m->crop_y : qi + 2u;
				uint32_t qv[6] = { (qi & 0xffu) | ((qp & 0xffu) << 8) | ((qp & 0xffu) << 16), 0xffu, 7, 0, 0, 0 };
				uint32_t p[11] = { 44, SV_HFI_S_SET_PROP, SV_SESSION_ID, 1, SV_VE_P_FRAMEQP };
				memcpy(p + 5, qv, sizeof(qv));
				(void)sv_q_write(p);
			}
			return;
		}
		if (m->type == SV_MSG_ENC_RATE) {
			if (sv.sess == SV_S_RUN && sv.enc_rc && m->filled) {
				uint32_t p[7] = { 28, SV_HFI_S_SET_PROP, SV_SESSION_ID, 1, SV_VE_P_BITRATE, m->filled, 0xffu };
				(void)sv_q_write(p);
				sv.enc_bitrate = m->filled;
			}
			return;
		}
		if (m->type == SV_MSG_EOS) {
			if (sv.sess != SV_S_RUN) {
				sv_sess_fail(-EINVAL, m->seq);
				return;
			}
			int k = -1;
			for (int i = 0; i < sv.nin; i++) if (!sv.in[i].fw) { k = i; break; }
			if (k < 0) {
				sv_sess_fail(-EIO, m->seq);
				return;
			}
			uint32_t e[16] = { 64, SV_HFI_S_ETB, SV_SESSION_ID, 0, 0, 0, SV_F_EOS, 0, 0,
			    sv.enc_own[k].len, 0, 0, 0, sv.enc_own[k].iova, 0, 0 };
			sv.in[k].iova = sv.enc_own[k].iova;
			sv.in[k].fw = 1;
			if (sv_q_write(e) != 0) {
				sv_sess_fail(-EIO, m->seq);
				return;
			}
			sv.sess = SV_S_EOS;
			sv.t_eos_ms = sv.t_prog_ms = sv_now_ms();
			sv.eos_acts = sv.acts;
			return;
		}
		sv_reply(cid, SV_MSG_ERROR, -EINVAL, m->seq);
		return;
	}

	/* Decoder commands */
	if (m->type == SV_MSG_FRAME) {
		if (sv.sess == SV_S_EOS || sv.sess == SV_S_DONE) {
			sv_reply(cid, SV_MSG_ERROR, -EINVAL, m->seq);
			return;
		}
		if (sv.sess == SV_S_OPEN) {
			int r = sv_dec_start_hfi(payload, m->len);
			if (r != 0) {
				sv_sess_fail(r, m->seq);
				return;
			}
			sv.sess = SV_S_RUN;
			sv.t_prog_ms = sv_now_ms();
		}
		int r = sv_dec_etb(payload, m->len, m->pts, false, m->seq);
		if (r == -E2BIG) {
			sv_reply(cid, SV_MSG_ERROR, -E2BIG, m->seq);
		} else if (r != 0) {
			sv_sess_fail(-EIO, m->seq);
		} else {
			sv.sent++;
		}
		return;
	}
	if (m->type == SV_MSG_EOS) {
		if (sv.sess == SV_S_OPEN) {
			(void)sv_cred_drop();
			sv_reply(cid, SV_MSG_EOS_DONE, 0, 0);
			sv.sess = SV_S_DONE;
			return;
		}
		if (sv.sess != SV_S_RUN || sv_dec_etb(NULL, 0, 0, true, sv.sent) != 0) {
			sv_sess_fail(sv.sess == SV_S_RUN ? -EIO : -EINVAL, m->seq);
			return;
		}
		sv.sess = SV_S_EOS;
		sv.t_eos_ms = sv.t_prog_ms = sv_now_ms();
		sv.eos_acts = sv.acts;
		return;
	}
	sv_reply(cid, SV_MSG_ERROR, -EINVAL, m->seq);
}

static void
sv_sess_poll(void)
{
	if (sv.sess != SV_S_RUN && sv.sess != SV_S_EOS) {
		return;
	}
	if (sv.reconfig && sv_dec_reconfig() != 0) {
		sv_sess_fail(-EIO, 0);
		return;
	}
	if (sv_wait_msg(0, 0, true) != 0 || sv.fw_dead || sv.gate_failed) {
		sv_sess_fail(-EIO, 0);
		return;
	}
	if (sv.err) {
		sv_sess_fail(sv.err, 0);
		return;
	}
	if (sv.sess == SV_S_EOS) {
		uint64_t now = sv_now_ms();
		if (sv.acts != sv.eos_acts) {
			sv.eos_acts = sv.acts;
			sv.t_prog_ms = now;
		}
		uint64_t lim = sv.t_first_ms ? 3000ULL : 20000ULL;
		if (sv.eos) {
			(void)sv_cred_drop();
			sv_reply(sv.owner, SV_MSG_EOS_DONE, 0, 0);
			sv.sess = SV_S_DONE;
		} else if (now - sv.t_prog_ms > lim) {
			SV_SAY("EOS timeout after %llu ms\n", now - sv.t_eos_ms);
			(void)sv_cred_drop();
			sv_reply(sv.owner, SV_MSG_EOS_DONE, -ETIMEDOUT, 0);
			sv.sess = SV_S_DONE;
		}
	}
}

static bool
sv_can_dequeue_tx(int cid, const struct sweet_venus_msg *m)
{
	if (cid == sv.owner && sv.sess == SV_S_RUN &&
	    (m->type == SV_MSG_FRAME || m->type == SV_MSG_ENC_FRAME || m->type == SV_MSG_EOS)) {
		return sv_free_in_buf() != NULL && !sv.hold;
	}
	return true;
}

static void
sv_worker_thread(__unused void *param, __unused wait_result_t wr)
{
	SV_SAY("worker thread started\n");
	for (;;) {
		/* 1. Check for owner drop or runnable TX command under sv_lock */
		int drop_cid = -1;
		int cmd_cid = -1;
		struct sweet_venus_msg cmd_msg;
		uint8_t *cmd_data = NULL;
		uint32_t cmd_data_len = 0;

		lck_mtx_lock(&sv_lock);
		for (int i = 0; i < SV_MAXCL; i++) {
			if (!sv_cl[i].owner_drop_pending) continue;
			if (sv.owner == i) {
				drop_cid = i;
				break;
			}
			/* Session already closed before clientClose(); release waiter immediately */
			sv_cl[i].owner_drop_pending = false;
			wakeup(&sv_cl[i].owner_drop_pending);
		}
		if (drop_cid < 0) {
			/* Prioritize non-data control commands (CLOSE/UNCREDIT/CREDIT), then any runnable TX */
			for (int pass = 0; pass < 2 && cmd_cid < 0; pass++) {
				for (int i = 0; i < SV_MAXCL; i++) {
					if (!sv_cl[i].used || !sv_cl[i].tx_pending) continue;
					bool is_ctl = (sv_cl[i].tx_msg.type == SV_MSG_CLOSE ||
					    sv_cl[i].tx_msg.type == SV_MSG_UNCREDIT ||
					    sv_cl[i].tx_msg.type == SV_MSG_CREDIT);
					if ((pass == 0) != is_ctl) continue;
					if (!sv_can_dequeue_tx(i, &sv_cl[i].tx_msg)) continue;
					cmd_cid = i;
					cmd_msg = sv_cl[i].tx_msg;
					cmd_data = sv_cl[i].tx_data;
					cmd_data_len = sv_cl[i].tx_data_len;
					sv_cl[i].tx_data = NULL;
					sv_cl[i].tx_data_len = 0;
					sv_cl[i].tx_pending = false;
					wakeup(&sv_cl[i].tx_pending);
					break;
				}
			}
		}
		lck_mtx_unlock(&sv_lock);

		if (drop_cid >= 0) {
			sv_sess_end("client closed");
			lck_mtx_lock(&sv_lock);
			sv_cl[drop_cid].owner_drop_pending = false;
			wakeup(&sv_cl[drop_cid].owner_drop_pending);
			lck_mtx_unlock(&sv_lock);
			continue;
		}
		if (cmd_cid >= 0) {
			sv_handle_cmd(cmd_cid, &cmd_msg, cmd_data);
			if (cmd_data && cmd_data_len) {
				kfree_data(cmd_data, cmd_data_len);
			}
		}

		/* 2. Poll HFI message/debug queues while session active */
		sv_sess_poll();

		/* 3. Idle watchdog, power collapse, optional full shutdown, or disable teardown */
		if (sv.hw_up && sv.owner < 0 && !sv.fault) {
			if (!sv_kernel_on) {
				sv_hw_down("kern.sweet_venus_kernel=0");
			} else if (!sv.pc_down) {
				if (sv_wdog_check("idle") != 0) {
					sv_hw_down("firmware watchdog");
				} else if (sv_pc_ms && sv_now_ms() - sv.idle_since_ms >= sv_pc_ms) {
					int sr = sv_hw_suspend();
					if (sr == 2 && ++sv.pc_skips >= sv_pc_skip_max) {
						SV_SAY("power collapse skipped %u times: Venus down\n", sv.pc_skips);
						sv.pc_skips = 0;
						sv_hw_down("power collapse skips");
					} else if (sr == 2) {
						sv.idle_since_ms = sv_now_ms();
						SV_SAY("power collapse skipped (%u/%u), retry in %u ms\n",
						    sv.pc_skips, sv_pc_skip_max, sv_pc_ms);
					} else if (sr != 0) {
						sv.idle_since_ms = sv_now_ms();
						SV_SAY("power collapse error (%d), retry in %u ms\n", sr, sv_pc_ms);
					} else {
						sv.pc_down = true;
						sv.pc_skips = 0;
						sv.pc_count++;
						SV_SAY("power collapse #%u after %u ms idle\n", sv.pc_count, sv_pc_ms);
					}
				}
			}
			if (sv.hw_up && sv_idle_s && sv.owner < 0 &&
			    sv_now_ms() - sv.idle_since_ms >= (uint64_t)sv_idle_s * 1000ULL) {
				sv_hw_down("idle");
			}
		}

		/* 4. Sleep until work arrives or next poll deadline */
		lck_mtx_lock(&sv_lock);
		bool has_work = false;
		for (int i = 0; i < SV_MAXCL; i++) {
			if (sv_cl[i].owner_drop_pending) {
				has_work = true;
				break;
			}
		}
		if (!has_work) {
			for (int i = 0; i < SV_MAXCL; i++) {
				if (sv_cl[i].used && sv_cl[i].tx_pending && sv_can_dequeue_tx(i, &sv_cl[i].tx_msg)) {
					has_work = true;
					break;
				}
			}
		}
		if (!has_work) {
			bool active = (sv.sess == SV_S_RUN || sv.sess == SV_S_EOS);
			if (active) {
				uint64_t dl = 0;
				clock_interval_to_deadline(sv_tick_ms ? sv_tick_ms : 4u, NSEC_PER_MSEC, &dl);
				(void)lck_mtx_sleep_deadline(&sv_lock, LCK_SLEEP_DEFAULT, &sv_worker_wq, THREAD_UNINT, dl);
			} else if (sv.hw_up && !sv.pc_down && !sv.fault) {
				uint64_t dl = 0;
				clock_interval_to_deadline(200, NSEC_PER_MSEC, &dl);
				(void)lck_mtx_sleep_deadline(&sv_lock, LCK_SLEEP_DEFAULT, &sv_worker_wq, THREAD_UNINT, dl);
			} else if (sv.hw_up && sv_idle_s > 0 && !sv.fault) {
				uint64_t dl = 0;
				clock_interval_to_deadline(1000, NSEC_PER_MSEC, &dl);
				(void)lck_mtx_sleep_deadline(&sv_lock, LCK_SLEEP_DEFAULT, &sv_worker_wq, THREAD_UNINT, dl);
			} else {
				/* Zero wakeups when off or collapsed */
				(void)lck_mtx_sleep(&sv_lock, LCK_SLEEP_DEFAULT, &sv_worker_wq, THREAD_UNINT);
			}
		}
		lck_mtx_unlock(&sv_lock);
	}
}

static int
sv_ensure_worker_locked(void)
{
	if (sv_worker_started) return 0;
	thread_t th = NULL;
	if (kernel_thread_start(sv_worker_thread, NULL, &th) != KERN_SUCCESS) {
		return ENOMEM;
	}
	thread_deallocate(th);
	sv_worker_started = true;
	return 0;
}

/* ---- IOUserClient entry points (called from iokit/Kernel/arm/SweetVenus.cpp) ---- */
int
sweet_venus_uc_open(int *cid_out)
{
	if (!sv_kernel_on || !cid_out) {
		return ENODEV;
	}
	lck_mtx_lock(&sv_lock);
	if (!sv_kernel_on) {
		lck_mtx_unlock(&sv_lock);
		return ENODEV;
	}
	int err = sv_ensure_worker_locked();
	if (err) {
		lck_mtx_unlock(&sv_lock);
		return err;
	}
	int cid = -1;
	for (int i = 0; i < SV_MAXCL; i++) {
		if (!sv_cl[i].used) {
			cid = i;
			bzero(&sv_cl[i], sizeof(sv_cl[i]));
			sv_cl[i].used = true;
			sv_cl[i].last_msg_ms = sv_now_ms();
			break;
		}
	}
	lck_mtx_unlock(&sv_lock);
	if (cid < 0) return EBUSY;
	*cid_out = cid;
	return 0;
}

void
sweet_venus_uc_shutdown(int cid)
{
	if (cid < 0 || cid >= SV_MAXCL) return;
	lck_mtx_lock(&sv_lock);
	if (sv_cl[cid].used) {
		sv_cl[cid].closing = true;
		wakeup(&sv_cl[cid].rxq);
		wakeup(&sv_cl[cid].tx_pending);
		wakeup(&sv_worker_wq);
	}
	lck_mtx_unlock(&sv_lock);
}

void
sweet_venus_uc_close(int cid)
{
	if (cid < 0 || cid >= SV_MAXCL) return;
	lck_mtx_lock(&sv_lock);
	struct sv_client *c = &sv_cl[cid];
	if (!c->used) {
		lck_mtx_unlock(&sv_lock);
		return;
	}
	c->closing = true;
	if (c->tx_pending) {
		if (c->tx_data && c->tx_data_len) {
			kfree_data(c->tx_data, c->tx_data_len);
		}
		c->tx_data = NULL;
		c->tx_data_len = 0;
		c->tx_pending = false;
	}
	wakeup(&c->rxq);
	wakeup(&c->tx_pending);
	if (sv.owner == cid) {
		c->owner_drop_pending = true;
		wakeup(&sv_worker_wq);
	}
	while (c->active_calls > 0 || c->owner_drop_pending) {
		uint64_t dl = 0;
		clock_interval_to_deadline(50, NSEC_PER_MSEC, &dl);
		(void)lck_mtx_sleep_deadline(&sv_lock, LCK_SLEEP_DEFAULT, &c->owner_drop_pending, THREAD_UNINT, dl);
	}
	while (c->rx_count > 0) {
		struct sv_rx_item *it = &c->rxq[c->rx_head];
		if (it->data && it->data_len) {
			kfree_data(it->data, it->data_len);
		}
		c->rx_head = (c->rx_head + 1u) % SV_RXQ_MAX;
		c->rx_count--;
	}
	c->used = false;
	lck_mtx_unlock(&sv_lock);
}

int
sweet_venus_uc_send(int cid, const struct sweet_venus_msg *msg,
    uint64_t payload_uaddr, uint32_t payload_len, uint32_t timeout_ms)
{
	if (cid < 0 || cid >= SV_MAXCL || !msg || msg->magic != SV_MAGIC || payload_len > SV_MAX_AU) {
		return EINVAL;
	}
	uint8_t *kbuf = NULL;
	if (payload_len > 0) {
		kbuf = kalloc_data(payload_len, Z_WAITOK);
		if (!kbuf) return ENOMEM;
		if (copyin((user_addr_t)payload_uaddr, kbuf, payload_len) != 0) {
			kfree_data(kbuf, payload_len);
			return EFAULT;
		}
	}
	uint64_t t0 = sv_now_ms();
	uint32_t lim = timeout_ms ? timeout_ms : 2000u;

	lck_mtx_lock(&sv_lock);
	struct sv_client *c = &sv_cl[cid];
	if (!c->used || c->closing) {
		lck_mtx_unlock(&sv_lock);
		if (kbuf) kfree_data(kbuf, payload_len);
		return EPIPE;
	}
	c->active_calls++;

	/* Wait until any previous TX is picked up */
	int err = 0;
	while (c->tx_pending && !c->closing) {
		uint64_t el = sv_now_ms() - t0;
		if (el >= lim) { err = ETIMEDOUT; break; }
		uint64_t dl = 0;
		clock_interval_to_deadline((uint32_t)(lim - el), NSEC_PER_MSEC, &dl);
		wait_result_t wr = lck_mtx_sleep_deadline(&sv_lock, LCK_SLEEP_DEFAULT, &c->tx_pending, THREAD_ABORTSAFE, dl);
		if (wr == THREAD_INTERRUPTED) { err = EINTR; break; }
	}
	if (!err && c->closing) err = EPIPE;
	if (err) {
		c->active_calls--;
		if (c->active_calls == 0) wakeup(&c->owner_drop_pending);
		lck_mtx_unlock(&sv_lock);
		if (kbuf) kfree_data(kbuf, payload_len);
		return err;
	}

	c->tx_msg = *msg;
	c->tx_msg.len = payload_len;
	c->tx_data = kbuf;
	c->tx_data_len = payload_len;
	c->tx_pending = true;
	c->last_msg_ms = sv_now_ms();
	wakeup(&sv_worker_wq);

	/* Wait until worker dequeues this command (provides backpressure when input slots are full) */
	while (c->tx_pending && !c->closing) {
		uint64_t el = sv_now_ms() - t0;
		if (el >= lim) {
			/* Cancel still-queued command on timeout */
			if (c->tx_data && c->tx_data_len) {
				kfree_data(c->tx_data, c->tx_data_len);
			}
			c->tx_data = NULL;
			c->tx_data_len = 0;
			c->tx_pending = false;
			err = ETIMEDOUT;
			break;
		}
		uint64_t dl = 0;
		clock_interval_to_deadline((uint32_t)(lim - el), NSEC_PER_MSEC, &dl);
		wait_result_t wr = lck_mtx_sleep_deadline(&sv_lock, LCK_SLEEP_DEFAULT, &c->tx_pending, THREAD_ABORTSAFE, dl);
		if (wr == THREAD_INTERRUPTED) {
			if (c->tx_pending) {
				if (c->tx_data && c->tx_data_len) kfree_data(c->tx_data, c->tx_data_len);
				c->tx_data = NULL;
				c->tx_data_len = 0;
				c->tx_pending = false;
			}
			err = EINTR;
			break;
		}
	}
	if (!err && c->closing) err = EPIPE;
	c->active_calls--;
	if (c->active_calls == 0) wakeup(&c->owner_drop_pending);
	lck_mtx_unlock(&sv_lock);
	return err;
}

int
sweet_venus_uc_recv(int cid, struct sweet_venus_msg *msg_out,
    uint64_t payload_uaddr, uint32_t payload_cap, uint32_t timeout_ms, uint32_t *needed_len_out)
{
	if (cid < 0 || cid >= SV_MAXCL || !msg_out) {
		return EINVAL;
	}
	if (needed_len_out) *needed_len_out = 0;
	uint64_t t0 = sv_now_ms();

	lck_mtx_lock(&sv_lock);
	struct sv_client *c = &sv_cl[cid];
	if (!c->used || (c->closing && c->rx_count == 0)) {
		lck_mtx_unlock(&sv_lock);
		return EPIPE;
	}
	c->active_calls++;

	int err = 0;
	while (c->rx_count == 0 && !c->closing) {
		uint64_t el = sv_now_ms() - t0;
		if (timeout_ms == 0 || el >= timeout_ms) {
			err = ETIMEDOUT;
			break;
		}
		uint64_t dl = 0;
		clock_interval_to_deadline((uint32_t)(timeout_ms - el), NSEC_PER_MSEC, &dl);
		wait_result_t wr = lck_mtx_sleep_deadline(&sv_lock, LCK_SLEEP_DEFAULT, &c->rxq, THREAD_ABORTSAFE, dl);
		if (wr == THREAD_INTERRUPTED) {
			err = EINTR;
			break;
		}
	}
	if (err) {
		c->active_calls--;
		if (c->active_calls == 0) wakeup(&c->owner_drop_pending);
		lck_mtx_unlock(&sv_lock);
		return err;
	}
	if (c->rx_count == 0) {
		c->active_calls--;
		if (c->active_calls == 0) wakeup(&c->owner_drop_pending);
		lck_mtx_unlock(&sv_lock);
		return EPIPE;
	}

	struct sv_rx_item *head = &c->rxq[c->rx_head];
	if (head->data_len > payload_cap) {
		if (needed_len_out) *needed_len_out = head->data_len;
		c->active_calls--;
		if (c->active_calls == 0) wakeup(&c->owner_drop_pending);
		lck_mtx_unlock(&sv_lock);
		return ENOSPC;
	}
	struct sv_rx_item item = *head;
	head->data = NULL;
	head->data_len = 0;
	c->rx_head = (c->rx_head + 1u) % SV_RXQ_MAX;
	c->rx_count--;
	lck_mtx_unlock(&sv_lock);

	*msg_out = item.msg;
	if (item.data && item.data_len) {
		if (!payload_uaddr || copyout(item.data, (user_addr_t)payload_uaddr, item.data_len) != 0) {
			err = EFAULT;
		}
		kfree_data(item.data, item.data_len);
	}

	lck_mtx_lock(&sv_lock);
	c->active_calls--;
	if (c->active_calls == 0) wakeup(&c->owner_drop_pending);
	lck_mtx_unlock(&sv_lock);
	return err;
}

void
sweet_venus_uc_info(struct sweet_venus_info *info)
{
	bzero(info, sizeof(*info));
	lck_mtx_lock(&sv_lock);
	uint32_t cl_n = 0;
	for (int i = 0; i < SV_MAXCL; i++) {
		if (sv_cl[i].used && !sv_cl[i].closing) cl_n++;
	}
	info->abi_version    = SWEET_VENUS_ABI_VERSION;
	info->kernel_active  = (uint32_t)sv_kernel_on;
	info->hw_up          = sv.hw_up ? 1u : 0u;
	info->pc_down        = sv.pc_down ? 1u : 0u;
	info->fault          = sv.fault ? 1u : 0u;
	info->sess_state     = (uint32_t)sv.sess;
	info->sess_enc       = sv.sess_enc ? 1u : 0u;
	info->sess_hevc      = sv.sess_hevc ? 1u : 0u;
	info->clients        = cl_n;
	info->sessions_total = sv.nsess;
	info->pc_count       = sv.pc_count;
	info->frames_total   = sv.frames_total;
	info->last_err       = sv.last_err;
	info->width          = (uint32_t)sv.w;
	info->height         = (uint32_t)sv.h;
	lck_mtx_unlock(&sv_lock);
}

/* ---- Sysctls: kern.sweet_venus_kernel & kern.sweet_venus_state ---- */
static int
sysctl_sweet_venus_kernel SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int val = 0, changed = 0;
	int err = sysctl_io_number(req, sv_kernel_on, sizeof(val), &val, &changed);
	if (err || !changed) return err;
	if (val < 0 || val > 1) return EINVAL;
	lck_mtx_lock(&sv_lock);
	sv_kernel_on = val;
	wakeup(&sv_worker_wq);
	lck_mtx_unlock(&sv_lock);
	SV_SAY("kern.sweet_venus_kernel=%d\n", val);
	return 0;
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_venus_kernel, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_venus_kernel, "I",
    "KMV-01: in-kernel Venus video codec driver (0=userland venusd, 1=kernel SweetVenus)");

static int
sysctl_sweet_venus_state SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	struct sweet_venus_info info;
	sweet_venus_uc_info(&info);
	uint32_t vmaps = 0, fsr = 0, sid = 0;
	uint64_t vbytes = 0, far = 0;
	sweet_vmmu_k_status(&vmaps, &vbytes, &fsr, &far, &sid);
	char buf[384];
	snprintf(buf, sizeof(buf),
	    "kernel=%u up=%u pc=%u fault=%u sess=%u(%s/%s) %ux%u cl=%u nsess=%u pc_n=%u frames=%u err=%d vmmu=%u/%lluKB fsr=0x%x",
	    info.kernel_active, info.hw_up, info.pc_down, info.fault,
	    info.sess_state, info.sess_enc ? "enc" : "dec", info.sess_hevc ? "hevc" : "h264",
	    info.width, info.height, info.clients, info.sessions_total, info.pc_count,
	    info.frames_total, info.last_err, vmaps, vbytes >> 10, fsr);
	return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_venus_state, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_venus_state, "A", "KMV-01: kernel Venus driver state");

void
sweet_venus_init(void)
{
	if (sv_initialized) return;
	bzero(&sv, sizeof(sv));
	sv.owner = -1;
	sv.win_cb = -1;
	sv.np_saved.slot = -1;
	sv.etag_next = 1;
	uint32_t boot_on = 0;
	if (PE_parse_boot_argn("sweetvenusk", &boot_on, sizeof(boot_on))) {
		sv_kernel_on = (boot_on != 0) ? 1 : 0;
	}
	sv_initialized = true;
	SV_SAY("initialized (kern.sweet_venus_kernel=%d)\n", sv_kernel_on);
}
#endif /* ARM64_BOARD_CONFIG_SWEET */
