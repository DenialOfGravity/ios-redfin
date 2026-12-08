/*
 * MED-04b: In-kernel Qualcomm Titan 175 ICP (Cortex-A5) back-end driver (M1).
 *
 * Public protocol facts only (GPL techpack/camera/drivers/cam_icp: hfi.c,
 * hfi_reg.h, hfi_sys_defs.h, hfi_session_defs.h, cam_icp_hw_mgr.c;
 * lito-camera.dtsi, camcc-lito.c). Firmware-internal IPE/BPS structs live in
 * private/camera/ (M2/M3).
 *
 * Zero reserved carve-outs: all ICP memory (fw 5 MB, HFI 1 MB, shbuf 2 MB,
 * secheap 1 MB, QDSS 1 MB) is allocated on demand from XNU wired kernel pages
 * via sweet_vmmu_alloc_kbuf() and mapped into an Apps-SMMU translating context
 * bank (4 KB LPAE, AP=00 privileged-only for fw IOVA 0, attr 0 NC for all).
 * Shared Titan top / PLL0 / slow_ahb / camnoc_axi / cpas_ahb / GCC AXI and the
 * SMMU bank-claim lock are refcounted in sweet_cam.c so Camera IFE and ICP can
 * run concurrently without colliding.
 *
 * Controls:
 *   kern.sweet_icp        (RW int): 0 = off/teardown, 1 = run M1 probe & teardown,
 *                                   2 = bring up M1 & keep alive (handle open)
 *   kern.sweet_icp_state  (RO str): latest M1 status/diagnostics
 *   kern.sweet_icp_irq    (RW int): 1 = GIC SPI 463 (INTID 495) wakeup, 0 = poll
 *   kern.sweet_icp_dbg    (RW int): firmware debug queue mask (default 0x1e)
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
#include <vm/memory_types.h>
#include <arm/caches_internal.h>
#include "sweet_stall.h"

/* External XNU / SWEET helpers */
extern ppnum_t pmap_find_phys(pmap_t pmap, addr64_t va);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern bool sweet_spi_attach(uint32_t intid, bool edge, void (*fn)(void *arg), void *arg);
extern int sweet_cam_common_get(vm_offset_t *camcc_out, vm_offset_t *gcc_out, vm_offset_t *smmu_out);
extern void sweet_cam_common_put(void);
extern void sweet_cam_smmu_lock(void);
extern void sweet_cam_smmu_unlock(void);
extern void *sweet_vmmu_alloc_kbuf(uint64_t len, void **kva_out, int *err);
extern void *sweet_vmmu_pin_surface(uint32_t id, uint64_t *len, uint32_t info[4], int *err);
extern uint64_t sweet_vmmu_pa(void *pin, uint64_t off);
extern void sweet_vmmu_unpin(void *pin);
extern kern_return_t kernel_thread_start(thread_continue_t, void *, thread_t *);
extern kern_return_t thread_terminate(thread_t);
extern void thread_deallocate(thread_t);
extern vnode_t rootvnode;

void sweet_icp_init(void);

#define ICP_SAY(fmt, ...) printf("SWEET ICP: " fmt, ##__VA_ARGS__)

/* ---- Hardware addresses & registers (lito-camera.dtsi, camcc-lito.c, hfi_reg.h) ---- */
#define ICP_TBU_SF0_PAGE        0x0017d000ULL
#define ICP_TBU_SF0_OFF         0x054u
#define ICP_A5_SIERRA_PA        0x0ac10000ULL
#define ICP_CPAS_TOP_PA         0x0ac40000ULL
#define ICP_GIC_INTID           495u            /* GIC SPI 463 (edge) -> 32 + 463 */

#define CC_PLL1                 0x1000u         /* Lucid, 600 MHz: even /2 = 300 MHz (IPE) */
#define PLL_MODE                0x00u
#define PLL_L                   0x04u
#define PLL_CAL_L               0x08u
#define PLL_USER                0x0cu
#define PLL_USER_U              0x10u
#define PLL_USER_U1             0x14u
#define PLL_CONFIG              0x18u
#define PLL_CONFIG_U            0x1cu
#define PLL_CONFIG_U1           0x20u
#define PLL_TEST_U1             0x2cu
#define PLL_OPMODE              0x38u
#define PLL_ALPHA               0x40u

#define GDSC_BPS                0x7004u
#define GDSC_IPE0               0x8004u
#define GDSC_IPE1               0x9004u

/* A5 SIERRA CSRs (hfi_reg.h) */
#define HFI_A5_HW_VERSION       0x000u
#define HFI_A5_NSEC_RESET       0x004u
#define HFI_A5_CONTROL          0x008u
#define HFI_A5_A2HOSTINTEN      0x010u
#define HFI_A5_A2HOSTINTCLR     0x018u
#define HFI_A5_A2HOSTINTSTATUS  0x01cu
#define HFI_A5_HOST2ICPINT      0x030u
#define HFI_A5_CSR_ACCESS       0x03cu          /* qos-val 0xa0a */
#define HFI_FW_VERSION          0x044u
#define HFI_HOST_INIT_REQ       0x048u
#define HFI_ICP_INIT_RESP       0x04cu
#define HFI_SHARED_MEM_PTR      0x050u
#define HFI_SHARED_MEM_SIZE     0x054u
#define HFI_QTBL_PTR            0x058u
#define HFI_UNCACHED_HEAP_PTR   0x05cu
#define HFI_UNCACHED_HEAP_SIZE  0x060u
#define HFI_SFR_PTR             0x068u
#define HFI_QDSS_IOVA           0x06cu
#define HFI_QDSS_SIZE           0x070u
#define HFI_IO_REGION_IOVA      0x074u
#define HFI_IO_REGION_SIZE      0x078u
#define HFI_IO2_REGION_IOVA     0x07cu
#define HFI_IO2_REGION_SIZE     0x080u
#define HFI_A5_STATUS           0x200u

#define A5_CTL_WAKE_UP_EN       (1u << 4)
#define A5_CTL_EN               (1u << 9)
#define A5_CTL_CLKGATE_WFI      (1u << 12)
#define A5_STATUS_WFI           (1u << 7)

/* HFI packets (hfi_sys_defs.h, hfi_session_defs.h) */
#define HFI_CMD_SYS_INIT                0x00010001u
#define HFI_CMD_SYS_PC_PREP             0x00010002u
#define HFI_CMD_SYS_SET_PROPERTY        0x00010003u
#define HFI_CMD_SYS_PING                0x00010005u
#define HFI_CMD_IPEBPS_CREATE_HANDLE    0x01010008u
#define HFI_CMD_IPEBPS_ASYNC_DIRECT     0x0101000au
#define HFI_CMD_IPEBPS_ASYNC_INDIRECT   0x0101000eu
#define HFI_MSG_SYS_INIT_DONE           0x00020001u
#define HFI_MSG_SYS_PC_PREP_DONE        0x00020002u
#define HFI_MSG_SYS_DEBUG               0x00020003u
#define HFI_MSG_SYS_PING_ACK            0x00020006u
#define HFI_MSG_EVENT_NOTIFY            0x00020008u
#define HFI_MSG_IPEBPS_CREATE_HANDLE_ACK 0x01020008u
#define HFI_MSG_IPEBPS_ASYNC_DIRECT_ACK 0x0102000au
#define HFI_MSG_IPEBPS_ASYNC_INDIRECT_ACK 0x0102000eu
#define HFI_PROP_SYS_DEBUG_CFG          0x1u
#define HFI_PROP_SYS_UBWC_CFG           0x2u
#define HFI_DEBUG_MODE_QUEUE            0x1u
#define HFI_HANDLE_IPE_NON_RT           3u
#define HFI_OP_IPE_CONFIG_IO            5u
#define HFI_OP_IPE_FRAME_PROCESS        6u
#define HFI_OP_IPE_DESTROY              8u
#define HFI_OP_IPE_MEM_MAP              0xeu

/* Linux IOVA layout for the ICP SMMU bank (lito-camera.dtsi iova-mem-map) */
#define ICP_IOVA_FW             0x00000000u
#define ICP_FW_LEN              0x00500000u     /* 5 MB */
#define ICP_IOVA_SHARED         0x07400000u
#define ICP_SHARED_LEN          0x09600000u     /* advertised to fw; first 1 MB backed for HFI */
#define ICP_HFI_LEN             0x00100000u     /* 1 MB */
#define ICP_IOVA_SHBUF          0x07800000u
#define ICP_SHBUF_LEN           0x00200000u     /* 2 MB */
#define ICP_IOVA_SECHEAP        0x10a00000u
#define ICP_SECHEAP_LEN         0x00100000u     /* 1 MB */
#define ICP_IOVA_QDSS           0x10b00000u
#define ICP_QDSS_LEN            0x00100000u     /* 1 MB */
#define ICP_IOVA_IO             0x10c00000u
#define ICP_IO_REGION_LEN       0xcf300000u     /* advertised to fw */

/* Offsets inside the 1 MB HFI region */
#define HFI_QTBL_OFF            0x00000u
#define HFI_CMDQ_OFF            0x10000u
#define HFI_MSGQ_OFF            0x20000u
#define HFI_DBGQ_OFF            0x40000u
#define HFI_SFR_OFF             0x80000u
#define HFI_CMDQ_BYTES          4096u
#define HFI_MSGQ_BYTES          4096u
#define HFI_DBGQ_BYTES          102400u
#define HFI_SFR_BYTES           4096u

/* HFI queue header stride: 956 bytes (0x3bc), 14 x 64 B padded fields + 60 B */
#define HFI_QH_STRIDE           0x3bcu
#define HFI_QH_OFF(q, f)        (HFI_QTBL_OFF + 24u + (uint32_t)(q) * HFI_QH_STRIDE + (uint32_t)(f))
enum {
	F_STATUS  = 0x03c, F_START   = 0x07c, F_TYPE    = 0x0bc, F_QSIZE   = 0x0fc,
	F_PKTSIZE = 0x13c, F_DROP    = 0x17c, F_RXWM    = 0x1bc, F_TXWM    = 0x1fc,
	F_RXREQ   = 0x23c, F_TXREQ   = 0x27c, F_RXIRQ   = 0x2bc, F_TXIRQ   = 0x2fc,
	F_READ    = 0x33c, F_WRITE   = 0x37c,
};
static const uint32_t icp_q_off[3] = { HFI_CMDQ_OFF, HFI_MSGQ_OFF, HFI_DBGQ_OFF };
static const uint32_t icp_q_words[3] = { HFI_CMDQ_BYTES / 4u, HFI_MSGQ_BYTES / 4u, HFI_DBGQ_BYTES / 4u };

/* Apps-SMMU bank registers (same proven values as sweet_vmmu.c / icp_hw.c) */
#define ICP_SMMU_SCTLR          0x00001127u
#define ICP_SMMU_TCR            (25u | (1u << 8) | (1u << 10) | (3u << 12) | (1u << 23))
#define ICP_SMMU_TCR2           (1u | (1u << 4) | (7u << 15))
#define ICP_SMMU_MAIR0          0xf404ff44u
#define ICP_SMMU_CBAR           ((1u << 16) | (3u << 8) | (0xfu << 12))
/* L3 page descriptor: attr 0 (NC), SH=2 (outer), AF=1, nG=1; bit 6 = AP[1] (0=EL1 priv exec, 1=EL0+EL1) */
#define ICP_SMMU_PTE_DATA       (3ULL | (1ULL << 6) | (2ULL << 8) | (1ULL << 10) | (1ULL << 11))
#define ICP_SMMU_PTE_PRIV       (3ULL | (2ULL << 8) | (1ULL << 10) | (1ULL << 11))

static const struct { uint16_t sid, mask; } icp_sids[] = {
	{ 0x1042, 0 }, { 0x11a0, 0 }, { 0x1220, 0 }, { 0x1300, 0x20 },
	{ 0x1180, 0 }, { 0x1200, 0 }, { 0x11e0, 0 }, { 0x1260, 0 },
};
#define ICP_NSID                (sizeof(icp_sids) / sizeof(icp_sids[0]))

/* Undo stack for ICP-exclusive clock/GDSC/PLL1 writes */
enum { ICP_C_BRANCH, ICP_C_RCG, ICP_C_GDSC, ICP_C_PLL };
struct icp_chg {
	int kind;
	uint32_t off;
	uint32_t old;
	const char *name;
};

struct icp_kbuf {
	void *pin;
	uint8_t *kva;
	uint32_t len;
};

struct icp_io_buf {
	void *pin;
	uint8_t *kva;
	uint32_t iova;
	uint32_t len;
};

#define ICP_TBL_MAX_CHUNKS      8u
#define ICP_IOVA_IO_HI          0x3fc00000u

static LCK_GRP_DECLARE(sweet_icp_grp, "sweet_icp");
static LCK_MTX_DECLARE(sweet_icp_lock, &sweet_icp_grp);
static int icp_wait_chan;

static int icp_mode = 1;                /* kern.sweet_icp: 0=off, 1=probe+idle (default), 2=alive */
static int icp_use_irq = 1;             /* kern.sweet_icp_irq: 1=SPI 463 wakeup, 0=poll */
static int icp_dbg_mask = 0x1e;         /* kern.sweet_icp_dbg: MEDIUM|HIGH|ERROR|FATAL */
static int icp_pipe_mode = 1;           /* MED-04d: 0=IFE-only, 1=IFE->IPE IQ (default on, runtime-configurable), 2=IFE->IPE 1:1 bypass */
static int icp_iq_mask = 0x7;           /* MED-04d: bit0=CST12 1:1, bit1=ASF30, bit2=ANR10, bit3=CE12 (default CST12+ASF30+ANR10) */
static int icp_sharp_strength = 35;     /* MED-04d: ASF30 sharpening strength 0..100 */
static int icp_nr_strength = 35;        /* MED-04d: noise-coring / ANR strength 0..100 */

static struct {
	/* MMIO */
	vm_offset_t camcc, gcc, smmu;   /* borrowed from sweet_cam_common */
	vm_offset_t tbu_sf0, sierra, cpas;
	bool common_held;

	/* Exclusive power undo stack */
	struct icp_chg chg[48];
	int nchg;

	/* Wired kernel buffers */
	struct icp_kbuf fw, hfi, shbuf, secheap, qdss;

	/* SMMU multi-chunk 4 KB table pool (up to 8 x 64 KB = 128 tables = 252 MB IOVA) */
	struct { vm_offset_t va; uint64_t pa; } tbl_chunks[ICP_TBL_MAX_CHUNKS];
	unsigned tbl_nchunks, tbl_chunk_used;
	struct { vm_offset_t va; uint64_t pa; } l1_tbl, l2_tbl, l3_tbl[512];
	uint32_t io_next;
	uint32_t sh_next;
	bool smmu_on;
	int cb;
	uint32_t cb_last;               /* +1: reuse previous CB if free */
	int slot[ICP_NSID];
	uint32_t gr1_off, cbp_off;
	uint32_t old_smr[ICP_NSID], old_s2cr[ICP_NSID], old_cbar, old_cba2r, old_sctlr;

	/* A5 / HFI / IRQ state */
	bool irq_attached;
	volatile int irq_armed;
	volatile uint32_t irq_count;
	bool booted;
	bool alive;
	uint32_t fw_handle;
	uint32_t dbg_lines;

	/* Stashed HFI messages */
	struct { uint32_t len; uint32_t w[64]; } stash[16];
	int nstash;

	/* Last result summary for kern.sweet_icp_state */
	uint32_t fw_ver, hw_ver;
	uint32_t last_handle, last_irqs, last_faults, last_fsr;
	uint32_t runs;
	bool ping_ok;
	char status[192];
	char m2_status[256];
	char pipe_status[256];
} icp = { .cb = -1, .status = "state=idle", .m2_status = "state=idle", .pipe_status = "" };

/* ---- MMIO & time helpers ---- */
static inline uint32_t
icp_rd(vm_offset_t base, uint32_t off)
{
	sweet_mmio_enter("icp_rd", (uint64_t)off);
	uint32_t v = *(volatile uint32_t *)(base + off);
	__asm__ volatile("dmb oshld" ::: "memory");
	sweet_mmio_exit();
	return v;
}

static inline void
icp_wr(vm_offset_t base, uint32_t off, uint32_t val)
{
	sweet_mmio_enter("icp_wr", (uint64_t)off);
	__asm__ volatile("dsb oshst" ::: "memory");
	*(volatile uint32_t *)(base + off) = val;
	__asm__ volatile("dsb oshst" ::: "memory");
	sweet_mmio_exit();
}

static inline void
icp_wr64(vm_offset_t base, uint32_t off, uint64_t val)
{
	icp_wr(base, off, (uint32_t)(val & 0xffffffffu));
	icp_wr(base, off + 4u, (uint32_t)(val >> 32));
}

static uint64_t
icp_now_ms(void)
{
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000000ULL;
}

static void
icp_sleep_ms(unsigned ms)
{
	uint64_t dl = 0;
	clock_interval_to_deadline(ms, 1000000, &dl);
	(void)assert_wait_deadline(&icp_wait_chan, THREAD_UNINT, dl);
	(void)thread_block(THREAD_CONTINUE_NULL);
}

static bool
icp_wait_bits(vm_offset_t base, uint32_t off, uint32_t mask, uint32_t want, unsigned ms)
{
	uint64_t t0 = icp_now_ms();
	for (;;) {
		if ((icp_rd(base, off) & mask) == want) {
			return true;
		}
		if (icp_now_ms() - t0 >= ms) {
			return false;
		}
		delay(50);
	}
}

/* ---- Cache-coherent HFI buffer accessors (SMMU maps attr 0 = NC) ---- */
static void
icp_buf_flush_all(struct icp_kbuf *b)
{
	if (!b->pin || !b->len) {
		return;
	}
	for (uint32_t o = 0; o < b->len; o += 0x1000u) {
		uint64_t pa = sweet_vmmu_pa(b->pin, o);
		if (pa) {
			flush_dcache64(pa, 0x1000u, TRUE);
		}
	}
	__builtin_arm_dsb(0xb);
}

static inline void
hfi_wr32(uint32_t off, uint32_t val)
{
	volatile uint32_t *p = (volatile uint32_t *)(icp.hfi.kva + off);
	*p = val;
	flush_dcache((vm_offset_t)p, 4u, FALSE);
	__builtin_arm_dsb(0xb);
}

static inline uint32_t
hfi_rd32(uint32_t off)
{
	volatile uint32_t *p = (volatile uint32_t *)(icp.hfi.kva + off);
	flush_dcache((vm_offset_t)p, 4u, FALSE);
	__builtin_arm_dsb(0xb);
	return *p;
}

static void
hfi_write(uint32_t off, const void *src, uint32_t len)
{
	memcpy(icp.hfi.kva + off, src, len);
	flush_dcache((vm_offset_t)(icp.hfi.kva + off), len, FALSE);
	__builtin_arm_dsb(0xb);
}

static void
hfi_read(uint32_t off, void *dst, uint32_t len)
{
	flush_dcache((vm_offset_t)(icp.hfi.kva + off), len, FALSE);
	__builtin_arm_dsb(0xb);
	memcpy(dst, icp.hfi.kva + off, len);
}

/* ---- GIC SPI 463 (INTID 495) ISR ---- */
static void
icp_irq_handler(void *arg __unused)
{
	if (!icp.irq_armed || !icp.sierra) {
		return;
	}
	uint32_t st = *(volatile uint32_t *)(icp.sierra + HFI_A5_A2HOSTINTSTATUS);
	__asm__ volatile("dmb oshld" ::: "memory");
	if (st) {
		*(volatile uint32_t *)(icp.sierra + HFI_A5_A2HOSTINTCLR) = st;
		__asm__ volatile("dsb oshst" ::: "memory");
		icp.irq_count++;
		thread_wakeup(&icp_wait_chan);
	}
}

/* ---- ICP-exclusive clocks, PLL1, BPS/IPE GDSCs ---- */
static void
icp_rec(int kind, uint32_t off, uint32_t old, const char *name)
{
	if (icp.nchg < (int)(sizeof(icp.chg) / sizeof(icp.chg[0]))) {
		icp.chg[icp.nchg++] = (struct icp_chg){ kind, off, old, name };
	}
}

static int
icp_branch_on(uint32_t off, const char *name, bool delay_only)
{
	uint32_t v = icp_rd(icp.camcc, off);
	if (v & 1u) {
		return 0;
	}
	icp_wr(icp.camcc, off, v | 1u);
	icp_rec(ICP_C_BRANCH, off, v, name);
	if (delay_only) {
		delay(1000);
		return 0;
	}
	if (!icp_wait_bits(icp.camcc, off, 1u << 31, 0, 200)) {
		ICP_SAY("branch %s (%#x) stuck (%#x)\n", name, off, icp_rd(icp.camcc, off));
		return EIO;
	}
	return 0;
}

static int
icp_rcg_set(uint32_t off, uint32_t src, uint32_t div, const char *name)
{
	uint32_t old = icp_rd(icp.camcc, off + 4u);
	uint32_t nv = (old & ~0x371fu) | (src << 8) | div;
	icp_rec(ICP_C_RCG, off, old, name);
	icp_wr(icp.camcc, off + 4u, nv);
	icp_wr(icp.camcc, off, icp_rd(icp.camcc, off) | 1u);
	if (!icp_wait_bits(icp.camcc, off, 1u, 0, 200)) {
		ICP_SAY("RCG %s (%#x) did not update (cmd %#x cfg %#x)\n", name, off,
		    icp_rd(icp.camcc, off), icp_rd(icp.camcc, off + 4u));
		return EIO;
	}
	return 0;
}

static int
icp_gdsc_on(uint32_t off, const char *name)
{
	uint32_t v = icp_rd(icp.camcc, off);
	if (v >> 31) {
		return 0;
	}
	icp_wr(icp.camcc, off, v & ~1u);
	icp_rec(ICP_C_GDSC, off, v, name);
	if (!icp_wait_bits(icp.camcc, off, 1u << 31, 1u << 31, 500)) {
		ICP_SAY("GDSC %s (%#x) did not come on (%#x)\n", name, off, icp_rd(icp.camcc, off));
		return EIO;
	}
	return 0;
}

static int
icp_pll1_up(void)
{
	uint32_t p = CC_PLL1;
	uint32_t mode = icp_rd(icp.camcc, p + PLL_MODE);
	if (mode & (1u | (1u << 20))) {
		return 0;
	}
	static const struct { uint32_t off, val; } fixed[] = {
		{ PLL_CAL_L, 0x44 }, { PLL_CONFIG, 0x20485699 }, { PLL_CONFIG_U, 0x00002261 },
		{ PLL_CONFIG_U1, 0x329a699c }, { PLL_USER_U, 0x00000805 }, { PLL_TEST_U1, 0x01800000 },
	};
	icp_wr(icp.camcc, p + PLL_L, 0x1fu);
	icp_wr(icp.camcc, p + PLL_ALPHA, 0x4000u);
	for (unsigned i = 0; i < sizeof(fixed) / sizeof(fixed[0]); i++) {
		icp_wr(icp.camcc, p + fixed[i].off, fixed[i].val);
	}
	icp_wr(icp.camcc, p + PLL_USER, 0x00000101u);   /* 600 MHz, even /2 = 300 MHz */
	icp_rec(ICP_C_PLL, p, mode, "PLL1");
	icp_wr(icp.camcc, p + PLL_MODE, icp_rd(icp.camcc, p + PLL_MODE) | (1u << 23));
	icp_wr(icp.camcc, p + PLL_MODE, icp_rd(icp.camcc, p + PLL_MODE) & ~1u);
	icp_wr(icp.camcc, p + PLL_OPMODE, 0u);
	icp_wr(icp.camcc, p + PLL_MODE, icp_rd(icp.camcc, p + PLL_MODE) | (1u << 2));
	icp_wr(icp.camcc, p + PLL_OPMODE, 1u);
	if (!icp_wait_bits(icp.camcc, p + PLL_MODE, 1u << 31, 1u << 31, 500)) {
		ICP_SAY("PLL1 did not lock (mode %#x)\n", icp_rd(icp.camcc, p + PLL_MODE));
		return EIO;
	}
	icp_wr(icp.camcc, p + PLL_USER, icp_rd(icp.camcc, p + PLL_USER) | 7u);
	icp_wr(icp.camcc, p + PLL_MODE, icp_rd(icp.camcc, p + PLL_MODE) | 1u);
	return 0;
}

static void
icp_power_down(void)
{
	for (int i = icp.nchg - 1; i >= 0; i--) {
		struct icp_chg *c = &icp.chg[i];
		switch (c->kind) {
		case ICP_C_BRANCH:
			icp_wr(icp.camcc, c->off, icp_rd(icp.camcc, c->off) & ~1u);
			break;
		case ICP_C_RCG:
			icp_wr(icp.camcc, c->off + 4u, c->old);
			icp_wr(icp.camcc, c->off, icp_rd(icp.camcc, c->off) | 1u);
			(void)icp_wait_bits(icp.camcc, c->off, 1u, 0, 100);
			break;
		case ICP_C_GDSC:
			icp_wr(icp.camcc, c->off, icp_rd(icp.camcc, c->off) | 1u);
			(void)icp_wait_bits(icp.camcc, c->off, 1u << 31, 0, 500);
			break;
		case ICP_C_PLL:
			icp_wr(icp.camcc, c->off + PLL_MODE, icp_rd(icp.camcc, c->off + PLL_MODE) & ~1u);
			icp_wr(icp.camcc, c->off + PLL_USER, icp_rd(icp.camcc, c->off + PLL_USER) & ~7u);
			icp_wr(icp.camcc, c->off + PLL_OPMODE, 0u);
			icp_wr(icp.camcc, c->off + PLL_MODE, icp_rd(icp.camcc, c->off + PLL_MODE) & ~(1u << 2));
			icp_wr(icp.camcc, c->off + PLL_MODE, c->old);
			break;
		}
	}
	icp.nchg = 0;
	if (icp.common_held) {
		icp.common_held = false;
		sweet_cam_common_put();
	}
}

static int
icp_power_up(void)
{
	if (!icp.tbu_sf0) {
		icp.tbu_sf0 = ml_io_map_unmappable(ICP_TBU_SF0_PAGE, 0x1000, VM_WIMG_IO);
	}
	if (!icp.sierra) {
		icp.sierra = ml_io_map_unmappable(ICP_A5_SIERRA_PA, 0x1000, VM_WIMG_IO);
	}
	if (!icp.cpas) {
		icp.cpas = ml_io_map_unmappable(ICP_CPAS_TOP_PA, 0x1000, VM_WIMG_IO);
	}
	if (!icp.tbu_sf0 || !icp.sierra || !icp.cpas) {
		ICP_SAY("MMIO mapping failed\n");
		return ENOMEM;
	}

	/* Ensure mnoc_sf_0_tbu is powered on (shared with Venus: vote on if off, never collapse) */
	uint32_t tbu = icp_rd(icp.tbu_sf0, ICP_TBU_SF0_OFF);
	if (!(tbu >> 31)) {
		icp_wr(icp.tbu_sf0, ICP_TBU_SF0_OFF, tbu & ~1u);
		if (!icp_wait_bits(icp.tbu_sf0, ICP_TBU_SF0_OFF, 1u << 31, 1u << 31, 200)) {
			ICP_SAY("mnoc_sf_0_tbu did not power on (%#x)\n", icp_rd(icp.tbu_sf0, ICP_TBU_SF0_OFF));
			return EIO;
		}
	}

	/* Acquire shared Titan top + GCC AXI/XO + PLL0 + slow_ahb + camnoc_axi + cpas_ahb */
	int err = sweet_cam_common_get(&icp.camcc, &icp.gcc, &icp.smmu);
	if (err != 0) {
		ICP_SAY("sweet_cam_common_get failed (%d)\n", err);
		return err;
	}
	icp.common_held = true;

	/* ICP-exclusive clocks */
	if ((err = icp_branch_on(0xc150u, "camnoc_dcd_xo", false)) != 0 ||
	    (err = icp_rcg_set(0x703cu, 2u, 11u, "fast_ahb 100")) != 0 ||
	    (err = icp_rcg_set(0xc074u, 3u, 1u, "icp 400")) != 0 ||
	    (err = icp_branch_on(0xc184u, "core_ahb", true)) != 0 ||
	    (err = icp_branch_on(0xc094u, "icp_ahb", false)) != 0 ||
	    (err = icp_branch_on(0xc08cu, "icp", false)) != 0) {
		goto fail;
	}

	/* BPS + IPE0/IPE1 domains (firmware reads core versions at SYS_INIT) */
	if ((err = icp_gdsc_on(GDSC_BPS, "bps")) != 0 ||
	    (err = icp_rcg_set(0x7010u, 3u, 3u, "bps 200")) != 0 ||
	    (err = icp_branch_on(0x7070u, "bps_ahb", false)) != 0 ||
	    (err = icp_branch_on(0x7054u, "bps_areg", false)) != 0 ||
	    (err = icp_branch_on(0x7038u, "bps_axi", false)) != 0 ||
	    (err = icp_branch_on(0x7028u, "bps", false)) != 0) {
		goto fail;
	}
	if ((err = icp_pll1_up()) != 0 ||
	    (err = icp_gdsc_on(GDSC_IPE0, "ipe_0")) != 0 ||
	    (err = icp_gdsc_on(GDSC_IPE1, "ipe_1")) != 0 ||
	    (err = icp_rcg_set(0x8010u, 4u, 1u, "ipe_0 300")) != 0 ||
	    (err = icp_branch_on(0x8040u, "ipe_0_ahb", false)) != 0 ||
	    (err = icp_branch_on(0x803cu, "ipe_0_areg", false)) != 0 ||
	    (err = icp_branch_on(0x8038u, "ipe_0_axi", false)) != 0 ||
	    (err = icp_branch_on(0x8028u, "ipe_0", false)) != 0 ||
	    (err = icp_branch_on(0x9028u, "ipe_1_ahb", false)) != 0 ||
	    (err = icp_branch_on(0x9024u, "ipe_1_areg", false)) != 0 ||
	    (err = icp_branch_on(0x9020u, "ipe_1_axi", false)) != 0 ||
	    (err = icp_branch_on(0x9010u, "ipe_1", false)) != 0) {
		goto fail;
	}

	icp_wr(icp.sierra, HFI_A5_CSR_ACCESS, 0xa0au);
	icp.hw_ver = icp_rd(icp.sierra, HFI_A5_HW_VERSION);
	return 0;

fail:
	icp_power_down();
	return err;
}

/* ---- Wired kernel buffers & Apps-SMMU translating bank ---- */
static int
icp_kbuf_alloc(struct icp_kbuf *b, uint32_t len)
{
	int err = 0;
	void *kva = NULL;
	void *pin = sweet_vmmu_alloc_kbuf(len, &kva, &err);
	if (!pin || !kva) {
		return err ? err : ENOMEM;
	}
	b->pin = pin;
	b->kva = (uint8_t *)kva;
	b->len = len;
	icp_buf_flush_all(b);
	return 0;
}

static void
icp_kbuf_free(struct icp_kbuf *b)
{
	if (b->pin) {
		sweet_vmmu_unpin(b->pin);
		b->pin = NULL;
		b->kva = NULL;
		b->len = 0;
	}
}

static void
icp_bufs_free(void)
{
	icp_kbuf_free(&icp.qdss);
	icp_kbuf_free(&icp.secheap);
	icp_kbuf_free(&icp.shbuf);
	icp_kbuf_free(&icp.hfi);
	icp_kbuf_free(&icp.fw);
}

static int
icp_bufs_alloc(void)
{
	int err;
	if ((err = icp_kbuf_alloc(&icp.fw, ICP_FW_LEN)) != 0 ||
	    (err = icp_kbuf_alloc(&icp.hfi, ICP_HFI_LEN)) != 0 ||
	    (err = icp_kbuf_alloc(&icp.shbuf, ICP_SHBUF_LEN)) != 0 ||
	    (err = icp_kbuf_alloc(&icp.secheap, ICP_SECHEAP_LEN)) != 0 ||
	    (err = icp_kbuf_alloc(&icp.qdss, ICP_QDSS_LEN)) != 0) {
		icp_bufs_free();
		return err;
	}
	return 0;
}

static int
icp_smmu_alloc_tbl(vm_offset_t *va_out, uint64_t *pa_out)
{
	if (icp.tbl_nchunks == 0 || icp.tbl_chunk_used >= 16u) {
		if (icp.tbl_nchunks >= ICP_TBL_MAX_CHUNKS) {
			return ENOMEM;
		}
		vm_offset_t tva = 0;
		if (kmem_alloc_contig(kernel_map, &tva, 0x10000u, PAGE_MASK, 0, 0,
		    KMA_DATA | KMA_ZERO, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
			return ENOMEM;
		}
		ppnum_t pn = pmap_find_phys(kernel_pmap, (addr64_t)tva);
		if (!pn) {
			kmem_free(kernel_map, tva, 0x10000u);
			return ENOMEM;
		}
		icp.tbl_chunks[icp.tbl_nchunks].va = tva;
		icp.tbl_chunks[icp.tbl_nchunks].pa = ptoa_64(pn) + (tva & PAGE_MASK);
		clean_dcache(tva, 0x10000u, FALSE);
		icp.tbl_nchunks++;
		icp.tbl_chunk_used = 0;
	}
	unsigned ci = icp.tbl_nchunks - 1u;
	*va_out = icp.tbl_chunks[ci].va + 0x1000ULL * icp.tbl_chunk_used;
	*pa_out = icp.tbl_chunks[ci].pa + 0x1000ULL * icp.tbl_chunk_used;
	icp.tbl_chunk_used++;
	return 0;
}

static void
icp_smmu_free_tbls(void)
{
	for (unsigned i = 0; i < icp.tbl_nchunks; i++) {
		if (icp.tbl_chunks[i].va) {
			kmem_free(kernel_map, icp.tbl_chunks[i].va, 0x10000u);
			icp.tbl_chunks[i].va = 0;
			icp.tbl_chunks[i].pa = 0;
		}
	}
	icp.tbl_nchunks = 0;
	icp.tbl_chunk_used = 0;
	icp.l1_tbl.va = 0;
	icp.l1_tbl.pa = 0;
	icp.l2_tbl.va = 0;
	icp.l2_tbl.pa = 0;
	memset(icp.l3_tbl, 0, sizeof(icp.l3_tbl));
	icp.io_next = ICP_IOVA_IO;
	icp.sh_next = 0;
}

static void
icp_smmu_tlb_flush(void)
{
	if (!icp.smmu_on) {
		return;
	}
	__builtin_arm_dsb(0xb);
	icp_wr(icp.smmu, icp.cbp_off + 0x610u, (uint32_t)icp.cb);       /* TLBIASID */
	icp_wr(icp.smmu, icp.cbp_off + 0x7f0u, 0u);                     /* TLBSYNC */
	(void)icp_wait_bits(icp.smmu, icp.cbp_off + 0x7f4u, 1u, 0u, 500);
}

static int
icp_smmu_map_pin(uint32_t iova, void *pin, uint32_t len, bool priv)
{
	if ((iova | len) & 0xfffu || (uint64_t)iova + len > 0x40000000ULL) {
		return EINVAL;
	}
	uint64_t *l2 = (uint64_t *)icp.l2_tbl.va;
	uint64_t attr = priv ? ICP_SMMU_PTE_PRIV : ICP_SMMU_PTE_DATA;
	uint32_t o = 0;
	while (o < len) {
		uint32_t a = iova + o;
		uint32_t i2 = a >> 21;
		uint32_t run = 0x200000u - (a & 0x1fffffu);
		if (run > len - o) {
			run = len - o;
		}
		if (!icp.l3_tbl[i2].va) {
			int err = icp_smmu_alloc_tbl(&icp.l3_tbl[i2].va, &icp.l3_tbl[i2].pa);
			if (err != 0) {
				return err;
			}
			l2[i2] = icp.l3_tbl[i2].pa | 3ULL;
			clean_dcache((vm_offset_t)&l2[i2], 8u, FALSE);
		}
		uint64_t *l3 = (uint64_t *)icp.l3_tbl[i2].va;
		uint32_t first = (a >> 12) & 0x1ffu;
		uint32_t npg = run >> 12;
		for (uint32_t k = 0; k < npg; k++) {
			uint64_t pa = sweet_vmmu_pa(pin, (uint64_t)o + ((uint64_t)k << 12));
			if (!pa || (pa & 0xfffULL)) {
				return EFAULT;
			}
			l3[first + k] = pa | attr;
		}
		clean_dcache((vm_offset_t)&l3[first], npg * 8u, FALSE);
		o += run;
	}
	__builtin_arm_dsb(0xb);
	if (icp.smmu_on) {
		icp_smmu_tlb_flush();
	}
	return 0;
}

static void __unused
icp_smmu_unmap_range(uint32_t iova, uint32_t len)
{
	if (!icp.l2_tbl.va || ((iova | len) & 0xfffu) || (uint64_t)iova + len > 0x40000000ULL) {
		return;
	}
	uint32_t o = 0;
	while (o < len) {
		uint32_t a = iova + o;
		uint32_t i2 = a >> 21;
		uint32_t run = 0x200000u - (a & 0x1fffffu);
		if (run > len - o) {
			run = len - o;
		}
		if (icp.l3_tbl[i2].va) {
			uint64_t *l3 = (uint64_t *)icp.l3_tbl[i2].va;
			uint32_t first = (a >> 12) & 0x1ffu;
			uint32_t npg = run >> 12;
			for (uint32_t k = 0; k < npg; k++) {
				l3[first + k] = 0ULL;
			}
			clean_dcache((vm_offset_t)&l3[first], npg * 8u, FALSE);
		}
		o += run;
	}
	__builtin_arm_dsb(0xb);
	if (icp.smmu_on) {
		icp_smmu_tlb_flush();
	}
}

static int __unused
icp_smmu_map_phys(uint32_t iova, uint64_t pa, uint32_t len, bool priv)
{
	if (!icp.l2_tbl.va || !pa || !len || ((iova | (uint32_t)pa | len) & 0xfffu) ||
	    (uint64_t)iova + len > 0x40000000ULL) {
		return EINVAL;
	}
	uint64_t *l2 = (uint64_t *)icp.l2_tbl.va;
	uint64_t attr = priv ? ICP_SMMU_PTE_PRIV : ICP_SMMU_PTE_DATA;
	uint32_t o = 0;
	while (o < len) {
		uint32_t a = iova + o;
		uint32_t i2 = a >> 21;
		uint32_t run = 0x200000u - (a & 0x1fffffu);
		if (run > len - o) {
			run = len - o;
		}
		if (!icp.l3_tbl[i2].va) {
			int err = icp_smmu_alloc_tbl(&icp.l3_tbl[i2].va, &icp.l3_tbl[i2].pa);
			if (err != 0) {
				return err;
			}
			l2[i2] = icp.l3_tbl[i2].pa | 3ULL;
			clean_dcache((vm_offset_t)&l2[i2], 8u, FALSE);
		}
		uint64_t *l3 = (uint64_t *)icp.l3_tbl[i2].va;
		uint32_t first = (a >> 12) & 0x1ffu;
		uint32_t npg = run >> 12;
		for (uint32_t k = 0; k < npg; k++) {
			l3[first + k] = (pa + (uint64_t)o + ((uint64_t)k << 12)) | attr;
		}
		clean_dcache((vm_offset_t)&l3[first], npg * 8u, FALSE);
		o += run;
	}
	__builtin_arm_dsb(0xb);
	if (icp.smmu_on) {
		icp_smmu_tlb_flush();
	}
	return 0;
}

static int
icp_smmu_map_kbuf(uint32_t iova, struct icp_kbuf *b, bool priv)
{
	return icp_smmu_map_pin(iova, b->pin, b->len, priv);
}

static bool
icp_sid_match(uint32_t smr, uint16_t sid, uint16_t mask)
{
	uint32_t id = smr & 0x7fffu, m = (smr >> 16) & 0x7fffu;
	return ((id ^ sid) & ~(m | mask) & 0x7fffu) == 0;
}

static uint32_t
icp_smmu_check_faults(const char *tag)
{
	if (!icp.smmu_on) {
		return 0;
	}
	uint32_t fsr = icp_rd(icp.smmu, icp.cbp_off + 0x58u);
	icp.last_fsr = fsr;
	if (fsr & 0xc00001feu) {
		icp.last_faults++;
		ICP_SAY("SMMU CB%d FAULT (%s): FSR %#x FAR %#x%08x FSYNR0 %#x FSYNR1 %#x\n",
		    icp.cb, tag, fsr,
		    icp_rd(icp.smmu, icp.cbp_off + 0x64u),
		    icp_rd(icp.smmu, icp.cbp_off + 0x60u),
		    icp_rd(icp.smmu, icp.cbp_off + 0x68u),
		    icp_rd(icp.smmu, icp.cbp_off + 0x6cu));
		icp_wr(icp.smmu, icp.cbp_off + 0x58u, fsr);
	}
	return fsr;
}

static void
icp_smmu_down(void)
{
	sweet_cam_smmu_lock();
	if (icp.smmu_on) {
		(void)icp_smmu_check_faults("teardown");
		for (unsigned k = 0; k < ICP_NSID; k++) {
			icp_wr(icp.smmu, 0x800u + 4u * (uint32_t)icp.slot[k], icp.old_smr[k]);
			icp_wr(icp.smmu, 0xc00u + 4u * (uint32_t)icp.slot[k], icp.old_s2cr[k]);
		}
		icp_wr(icp.smmu, 0x70u, 0u);
		(void)icp_wait_bits(icp.smmu, 0x74u, 1u, 0u, 500);
		icp_wr(icp.smmu, icp.cbp_off, icp.old_sctlr);
		icp_wr(icp.smmu, icp.gr1_off + 4u * (uint32_t)icp.cb, icp.old_cbar);
		icp_wr(icp.smmu, icp.gr1_off + 0x800u + 4u * (uint32_t)icp.cb, icp.old_cba2r);
		icp.smmu_on = false;
	}
	sweet_cam_smmu_unlock();
	icp_smmu_free_tbls();
}

static int
icp_smmu_up(void)
{
	icp_smmu_free_tbls();
	int err;
	if ((err = icp_smmu_alloc_tbl(&icp.l1_tbl.va, &icp.l1_tbl.pa)) != 0 ||
	    (err = icp_smmu_alloc_tbl(&icp.l2_tbl.va, &icp.l2_tbl.pa)) != 0) {
		ICP_SAY("SMMU L1/L2 table alloc failed\n");
		icp_smmu_free_tbls();
		return err;
	}
	*(uint64_t *)icp.l1_tbl.va = icp.l2_tbl.pa | 3ULL;
	clean_dcache(icp.l1_tbl.va, 8u, FALSE);

	if ((err = icp_smmu_map_kbuf(ICP_IOVA_FW, &icp.fw, true)) != 0 ||
	    (err = icp_smmu_map_kbuf(ICP_IOVA_SHARED, &icp.hfi, false)) != 0 ||
	    (err = icp_smmu_map_kbuf(ICP_IOVA_SHBUF, &icp.shbuf, false)) != 0 ||
	    (err = icp_smmu_map_kbuf(ICP_IOVA_SECHEAP, &icp.secheap, false)) != 0 ||
	    (err = icp_smmu_map_kbuf(ICP_IOVA_QDSS, &icp.qdss, false)) != 0) {
		icp_smmu_free_tbls();
		return err;
	}

	sweet_cam_smmu_lock();
	uint32_t id0 = icp_rd(icp.smmu, 0x20u), id1 = icp_rd(icp.smmu, 0x24u);
	uint32_t nsmr = id0 & 0xffu, ncb = id1 & 0xffu;
	uint32_t psize = (id1 >> 31) ? 0x10000u : 0x1000u;
	uint32_t npage = 1u << (((id1 >> 28) & 7u) + 1u);
	uint64_t used[4] = { 0 };

	for (uint32_t i = 0; i < nsmr && i < 128u; i++) {
		uint32_t smr = icp_rd(icp.smmu, 0x800u + 4u * i);
		uint32_t s2cr = icp_rd(icp.smmu, 0xc00u + 4u * i);
		if (!(smr >> 31)) {
			continue;
		}
		if (((s2cr >> 16) & 3u) == 0u) {
			used[(s2cr & 0xffu) / 64u] |= 1ULL << ((s2cr & 0xffu) % 64u);
		}
		for (unsigned k = 0; k < ICP_NSID; k++) {
			if (icp_sid_match(smr, icp_sids[k].sid, icp_sids[k].mask)) {
				ICP_SAY("SMMU SMR%u (%#x) already claims SID %#x\n", i, smr, icp_sids[k].sid);
				sweet_cam_smmu_unlock();
				icp_smmu_free_tbls();
				return EBUSY;
			}
		}
	}

	int cb = -1;
	if (icp.cb_last) {
		uint32_t c = icp.cb_last - 1u;
		uint32_t cbp = (npage + c) * psize;
		uint32_t cbar = icp_rd(icp.smmu, psize + 4u * c);
		if (c < ncb && !(used[c / 64u] & (1ULL << (c % 64u))) && !(icp_rd(icp.smmu, cbp) & 1u) &&
		    (cbar == 0u || cbar == 0x0001f000u || cbar == ICP_SMMU_CBAR)) {
			cb = (int)c;
		}
	}
	for (uint32_t c = 0; cb < 0 && c < ncb && c < 256u; c++) {
		uint32_t cbp = (npage + c) * psize;
		uint32_t cbar = icp_rd(icp.smmu, psize + 4u * c);
		if (!(used[c / 64u] & (1ULL << (c % 64u))) && !(icp_rd(icp.smmu, cbp) & 1u) &&
		    (cbar == 0u || cbar == 0x0001f000u || cbar == ICP_SMMU_CBAR)) {
			cb = (int)c;
		}
	}
	if (cb < 0 || (uint64_t)(npage + (uint32_t)cb + 1u) * psize > 0x100000ULL) {
		ICP_SAY("SMMU: no free context bank\n");
		sweet_cam_smmu_unlock();
		icp_smmu_free_tbls();
		return ENOSPC;
	}

	for (unsigned k = 0; k < ICP_NSID; k++) {
		icp.slot[k] = -1;
		for (uint32_t i = 0; i < nsmr && i < 128u && icp.slot[k] < 0; i++) {
			bool taken = false;
			for (unsigned j = 0; j < k; j++) {
				if (icp.slot[j] == (int)i) {
					taken = true;
				}
			}
			if (!(icp_rd(icp.smmu, 0x800u + 4u * i) >> 31) && !taken) {
				icp.slot[k] = (int)i;
			}
		}
		if (icp.slot[k] < 0) {
			ICP_SAY("SMMU: no free SMR slot\n");
			sweet_cam_smmu_unlock();
			icp_smmu_free_tbls();
			return ENOSPC;
		}
	}

	icp.cb = cb;
	icp.cb_last = (uint32_t)cb + 1u;
	icp.gr1_off = psize;
	icp.cbp_off = (npage + (uint32_t)cb) * psize;
	icp.old_cbar = icp_rd(icp.smmu, icp.gr1_off + 4u * (uint32_t)cb);
	icp.old_cba2r = icp_rd(icp.smmu, icp.gr1_off + 0x800u + 4u * (uint32_t)cb);
	icp.old_sctlr = icp_rd(icp.smmu, icp.cbp_off);
	for (unsigned k = 0; k < ICP_NSID; k++) {
		icp.old_smr[k] = icp_rd(icp.smmu, 0x800u + 4u * (uint32_t)icp.slot[k]);
		icp.old_s2cr[k] = icp_rd(icp.smmu, 0xc00u + 4u * (uint32_t)icp.slot[k]);
	}

	uint32_t cbp = icp.cbp_off, gr1 = icp.gr1_off;
	uint64_t ttbr_val = icp.l1_tbl.pa | ((uint64_t)(uint32_t)cb << 48);
	icp_wr(icp.smmu, cbp, 0u);
	icp_wr(icp.smmu, cbp + 0x58u, 0xffffffffu);
	icp_wr64(icp.smmu, cbp + 0x20u, ttbr_val);
	icp_wr64(icp.smmu, cbp + 0x28u, 0ULL);
	icp_wr(icp.smmu, cbp + 0x30u, ICP_SMMU_TCR);
	icp_wr(icp.smmu, cbp + 0x10u, ICP_SMMU_TCR2);
	icp_wr(icp.smmu, cbp + 0x38u, ICP_SMMU_MAIR0);
	icp_wr(icp.smmu, cbp + 0x3cu, 0u);
	icp_wr(icp.smmu, gr1 + 0x800u + 4u * (uint32_t)cb, 1u);         /* CBA2R: AArch64 */
	icp_wr(icp.smmu, gr1 + 4u * (uint32_t)cb, ICP_SMMU_CBAR);
	icp_wr(icp.smmu, cbp + 0x610u, (uint32_t)cb);                   /* TLBIASID */
	icp_wr(icp.smmu, cbp + 0x618u, 0u);                             /* TLBIALL */
	icp_wr(icp.smmu, cbp + 0x7f0u, 0u);                             /* TLBSYNC */
	(void)icp_wait_bits(icp.smmu, cbp + 0x7f4u, 1u, 0u, 500);
	icp_wr(icp.smmu, cbp, ICP_SMMU_SCTLR);

	uint64_t ttbr_rb = ((uint64_t)icp_rd(icp.smmu, cbp + 0x24u) << 32) | icp_rd(icp.smmu, cbp + 0x20u);
	if (ttbr_rb != ttbr_val || icp_rd(icp.smmu, cbp + 0x30u) != ICP_SMMU_TCR ||
	    icp_rd(icp.smmu, gr1 + 4u * (uint32_t)cb) != ICP_SMMU_CBAR) {
		ICP_SAY("SMMU CB%d verify failed (TTBR0 %#llx TCR %#x CBAR %#x)\n", cb,
		    (unsigned long long)ttbr_rb, icp_rd(icp.smmu, cbp + 0x30u),
		    icp_rd(icp.smmu, gr1 + 4u * (uint32_t)cb));
		icp_wr(icp.smmu, cbp, icp.old_sctlr);
		icp_wr(icp.smmu, gr1 + 4u * (uint32_t)cb, icp.old_cbar);
		icp_wr(icp.smmu, gr1 + 0x800u + 4u * (uint32_t)cb, icp.old_cba2r);
		sweet_cam_smmu_unlock();
		icp_smmu_free_tbls();
		return EIO;
	}

	for (unsigned k = 0; k < ICP_NSID; k++) {
		icp_wr(icp.smmu, 0xc00u + 4u * (uint32_t)icp.slot[k], (uint32_t)cb);
		icp_wr(icp.smmu, 0x800u + 4u * (uint32_t)icp.slot[k],
		    0x80000000u | ((uint32_t)icp_sids[k].mask << 16) | icp_sids[k].sid);
	}
	icp_wr(icp.smmu, 0x70u, 0u);
	(void)icp_wait_bits(icp.smmu, 0x74u, 1u, 0u, 500);
	icp.smmu_on = true;
	sweet_cam_smmu_unlock();
	return 0;
}

/* ---- VFS ELF32 firmware loader (/private/var/local/fw/CAMERA_ICP.elf) ---- */
static uint8_t *
icp_vfs_read_all(const char *path, size_t max_len, size_t *len_out)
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

static int
icp_load_fw(void)
{
	static const char *const paths[] = {
		"/private/var/local/fw/CAMERA_ICP.elf",
		"/var/local/fw/CAMERA_ICP.elf",
	};
	uint8_t *elf = NULL;
	size_t sz = 0;
	const char *used_path = NULL;
	for (unsigned i = 0; i < 2; i++) {
		elf = icp_vfs_read_all(paths[i], 8u << 20, &sz);
		if (elf) {
			used_path = paths[i];
			break;
		}
	}
	if (!elf) {
		ICP_SAY("CAMERA_ICP.elf not found in /private/var/local/fw/\n");
		return ENOENT;
	}
	if (sz < 52u || memcmp(elf, "\177ELF\001\001", 6) != 0 || *(const uint16_t *)(elf + 18) != 40u) {
		ICP_SAY("%s: not an ARM ELF32\n", used_path);
		kfree_data(elf, sz);
		return EFTYPE;
	}
	uint32_t phoff = *(const uint32_t *)(elf + 28);
	uint16_t phes = *(const uint16_t *)(elf + 42);
	uint16_t phnum = *(const uint16_t *)(elf + 44);
	if (phes < 32u || (uint64_t)phoff + (uint64_t)phnum * phes > sz) {
		kfree_data(elf, sz);
		return EFTYPE;
	}

	bzero(icp.fw.kva, icp.fw.len);
	uint32_t total = 0;
	for (unsigned i = 0; i < phnum; i++) {
		const uint32_t *ph = (const uint32_t *)(elf + phoff + (size_t)i * phes);
		uint32_t off = ph[1], va = ph[2], fsz = ph[4], msz = ph[5], flags = ph[6];
		if (!flags || !fsz) {
			continue;
		}
		if ((uint64_t)va + msz > icp.fw.len || (uint64_t)off + fsz > sz || (va & 3u)) {
			ICP_SAY("fw phdr %u out of 5 MB range (va %#x msz %#x)\n", i, va, msz);
			kfree_data(elf, sz);
			return EINVAL;
		}
		memcpy(icp.fw.kva + va, elf + off, fsz);
		total += fsz;
	}
	kfree_data(elf, sz);
	icp_buf_flush_all(&icp.fw);
	ICP_SAY("loaded %s (%u B in %u phdrs)\n", used_path, total, phnum);
	return 0;
}

/* ---- HFI queues, A5 boot, commands & waits ---- */
static void
icp_qtbl_init(void)
{
	bzero(icp.hfi.kva, icp.hfi.len);
	icp_buf_flush_all(&icp.hfi);

	uint32_t hdr[6] = { 0xffffffffu, 24u + 4u * HFI_QH_STRIDE, 24u, HFI_QH_STRIDE, 3u, 3u };
	hfi_write(HFI_QTBL_OFF, hdr, sizeof(hdr));
	for (int q = 0; q < 3; q++) {
		hfi_wr32(HFI_QH_OFF(q, F_STATUS), 1u);
		hfi_wr32(HFI_QH_OFF(q, F_START), ICP_IOVA_SHARED + icp_q_off[q]);
		hfi_wr32(HFI_QH_OFF(q, F_QSIZE), icp_q_words[q]);
		hfi_wr32(HFI_QH_OFF(q, F_TYPE), (uint32_t)q);
		hfi_wr32(HFI_QH_OFF(q, F_RXWM), 1u);
		hfi_wr32(HFI_QH_OFF(q, F_TXWM), q == 2 ? 1024u : 1u);
		hfi_wr32(HFI_QH_OFF(q, F_RXREQ), q == 2 ? 0u : 1u);
	}
	hfi_wr32(HFI_SFR_OFF, HFI_SFR_BYTES);
}

static void
icp_print_sfr(void)
{
	char b[161];
	hfi_read(HFI_SFR_OFF + 4u, b, 160u);
	b[160] = '\0';
	if (b[0]) {
		ICP_SAY("SFR: %s\n", b);
	}
}

static uint32_t
icp_q_read(int q, uint32_t *buf, uint32_t max_words)
{
	uint32_t qs = icp_q_words[q];
	uint32_t r = hfi_rd32(HFI_QH_OFF(q, F_READ));
	uint32_t w = hfi_rd32(HFI_QH_OFF(q, F_WRITE));
	if (r == w || r >= qs || w >= qs) {
		return 0;
	}
	uint32_t n = (w > r) ? (w - r) : (qs - r + w);
	if (n > max_words) {
		hfi_wr32(HFI_QH_OFF(q, F_READ), w);
		return 0;
	}
	uint32_t base = icp_q_off[q];
	if (w > r) {
		hfi_read(base + 4u * r, buf, n * 4u);
	} else {
		uint32_t tail = qs - r;
		hfi_read(base + 4u * r, buf, tail * 4u);
		if (w) {
			hfi_read(base, buf + tail, w * 4u);
		}
	}
	hfi_wr32(HFI_QH_OFF(q, F_READ), w);
	return n;
}

static void
icp_drain_dbg(void)
{
	static uint32_t dbuf[HFI_DBGQ_BYTES / 4u];
	uint32_t n = icp_q_read(2, dbuf, HFI_DBGQ_BYTES / 4u);
	for (uint32_t i = 0; i + 6u <= n;) {
		uint32_t sz = dbuf[i] / 4u;
		if (sz < 6u || i + sz > n) {
			break;
		}
		if (dbuf[i + 1u] == HFI_MSG_SYS_DEBUG) {
			icp.dbg_lines++;
			char t[160];
			uint32_t len = (sz - 6u) * 4u;
			if (len >= sizeof(t)) {
				len = sizeof(t) - 1u;
			}
			memcpy(t, &dbuf[i + 6u], len);
			t[len] = '\0';
			for (char *p = t + strlen(t); p > t && (p[-1] == '\n' || p[-1] == '\r'); p--) {
				p[-1] = '\0';
			}
			bool is_err = (strnstr(t, "CICP_FW_E", sizeof(t)) != NULL || strnstr(t, "CICP_FW_F", sizeof(t)) != NULL ||
			    strnstr(t, "CDM", sizeof(t)) != NULL || strnstr(t, "Timeout", sizeof(t)) != NULL || strnstr(t, "Hang", sizeof(t)) != NULL);
			uint32_t lim = (icp_dbg_mask > 0x1e) ? 64u : 8u;
			if (icp.dbg_lines <= lim || (is_err && icp.dbg_lines <= 64u)) {
				ICP_SAY("fw: %s\n", t);
			}
		}
		i += sz;
	}
	if (!icp_use_irq || !icp.irq_attached) {
		uint32_t st = icp_rd(icp.sierra, HFI_A5_A2HOSTINTSTATUS);
		if (st) {
			icp_wr(icp.sierra, HFI_A5_A2HOSTINTCLR, st);
		}
	}
}

static int
icp_cmd(const void *pkt)
{
	uint32_t words = *(const uint32_t *)pkt / 4u;
	uint32_t qs = icp_q_words[0];
	uint32_t r = hfi_rd32(HFI_QH_OFF(0, F_READ));
	uint32_t w = hfi_rd32(HFI_QH_OFF(0, F_WRITE));
	uint32_t space = (w >= r) ? (qs - (w - r)) : (r - w);
	if (!words || space <= words || w >= qs) {
		ICP_SAY("cmd queue full (r %u w %u, %u words)\n", r, w, words);
		return ENOSPC;
	}
	uint32_t base = HFI_CMDQ_OFF;
	uint32_t first = words, nw = w + words;
	if (nw >= qs) {
		nw -= qs;
		first = words - nw;
	}
	hfi_write(base + 4u * w, pkt, first * 4u);
	if (first < words) {
		hfi_write(base, (const uint32_t *)pkt + first, (words - first) * 4u);
	}
	hfi_wr32(HFI_QH_OFF(0, F_WRITE), nw);
	icp_wr(icp.sierra, HFI_A5_HOST2ICPINT, 1u);
	return 0;
}

static int
icp_set_prop(uint32_t prop, const uint32_t *vals, unsigned n)
{
	uint32_t p[16];
	memset(p, 0, sizeof(p));
	p[0] = 16u + 4u * n;
	p[1] = HFI_CMD_SYS_SET_PROPERTY;
	p[2] = 1u;
	p[3] = prop;
	for (unsigned i = 0; i < n && i < 12u; i++) {
		p[4u + i] = vals[i];
	}
	return icp_cmd(p);
}

static int
icp_wait_msg(uint32_t type, uint32_t *out, uint32_t out_words, unsigned timeout_ms)
{
	static uint32_t mbuf[HFI_MSGQ_BYTES / 4u];
	uint64_t t0 = icp_now_ms();
	for (;;) {
		for (int i = 0; i < icp.nstash; i++) {
			if (!type || icp.stash[i].w[1] == type) {
				uint32_t cp = icp.stash[i].len < out_words ? icp.stash[i].len : out_words;
				memcpy(out, icp.stash[i].w, cp * 4u);
				if (i + 1 < icp.nstash) {
					memmove(&icp.stash[i], &icp.stash[i + 1],
					    (size_t)(icp.nstash - i - 1) * sizeof(icp.stash[0]));
				}
				icp.nstash--;
				return 0;
			}
		}
		icp_drain_dbg();
		uint32_t n = icp_q_read(1, mbuf, HFI_MSGQ_BYTES / 4u);
		for (uint32_t i = 0; i + 2u <= n;) {
			uint32_t sz = mbuf[i] / 4u;
			if (sz < 2u || i + sz > n) {
				break;
			}
			if (mbuf[i + 1u] == HFI_MSG_EVENT_NOTIFY) {
				icp_print_sfr();
			}
			if (icp.nstash < 16 && sz <= 64u) {
				icp.stash[icp.nstash].len = sz;
				memcpy(icp.stash[icp.nstash].w, &mbuf[i], sz * 4u);
				icp.nstash++;
			}
			i += sz;
		}
		if (n) {
			continue;
		}
		uint64_t elapsed = icp_now_ms() - t0;
		if (elapsed >= timeout_ms) {
			ICP_SAY("timeout waiting for msg %#x after %u ms (cmd r/w %u/%u msg r/w %u/%u A5 st %#x)\n",
			    type, timeout_ms,
			    hfi_rd32(HFI_QH_OFF(0, F_READ)), hfi_rd32(HFI_QH_OFF(0, F_WRITE)),
			    hfi_rd32(HFI_QH_OFF(1, F_READ)), hfi_rd32(HFI_QH_OFF(1, F_WRITE)),
			    icp_rd(icp.sierra, HFI_A5_STATUS));
			icp_print_sfr();
			(void)icp_smmu_check_faults("timeout");
			return ETIMEDOUT;
		}
		/* IRQ wakeup (with 5 ms max wait slice so missed IRQ still polls cleanly) */
		unsigned rem = (unsigned)(timeout_ms - elapsed);
		unsigned slice = (icp_use_irq && icp.irq_attached) ? (rem < 5u ? rem : 5u) : 1u;
		icp_sleep_ms(slice);
	}
}

static int
icp_boot_a5(void)
{
	icp.nstash = 0;
	icp.dbg_lines = 0;
	icp.irq_count = 0;
	icp_qtbl_init();

	if (!icp.irq_attached) {
		icp.irq_attached = sweet_spi_attach(ICP_GIC_INTID, true, icp_irq_handler, NULL);
		ICP_SAY("GIC SPI 463 (INTID %u) attach: %s\n", ICP_GIC_INTID,
		    icp.irq_attached ? "ok" : "failed (poll fallback)");
	}

	icp_wr(icp.sierra, HFI_A5_CONTROL, A5_CTL_EN);
	icp_wr(icp.sierra, HFI_A5_NSEC_RESET, 0x10u);
	icp.booted = true;

	icp_wr(icp.sierra, HFI_A5_CONTROL, A5_CTL_EN | A5_CTL_WAKE_UP_EN | A5_CTL_CLKGATE_WFI);
	icp_wr(icp.sierra, HFI_QTBL_PTR, ICP_IOVA_SHARED + HFI_QTBL_OFF);
	icp_wr(icp.sierra, HFI_SFR_PTR, ICP_IOVA_SHARED + HFI_SFR_OFF);
	icp_wr(icp.sierra, HFI_SHARED_MEM_PTR, ICP_IOVA_SHARED);
	icp_wr(icp.sierra, HFI_SHARED_MEM_SIZE, ICP_SHARED_LEN);
	icp_wr(icp.sierra, HFI_UNCACHED_HEAP_PTR, ICP_IOVA_SECHEAP);
	icp_wr(icp.sierra, HFI_UNCACHED_HEAP_SIZE, ICP_SECHEAP_LEN);
	icp_wr(icp.sierra, HFI_QDSS_IOVA, ICP_IOVA_QDSS);
	icp_wr(icp.sierra, HFI_QDSS_SIZE, ICP_QDSS_LEN);
	icp_wr(icp.sierra, HFI_IO_REGION_IOVA, ICP_IOVA_IO);
	icp_wr(icp.sierra, HFI_IO_REGION_SIZE, ICP_IO_REGION_LEN);
	icp_wr(icp.sierra, HFI_IO2_REGION_IOVA, 0u);
	icp_wr(icp.sierra, HFI_IO2_REGION_SIZE, 0u);
	icp_wr(icp.sierra, HFI_HOST_INIT_REQ, 1u);

	uint64_t t0 = icp_now_ms();
	uint32_t resp = 0;
	while (icp_now_ms() - t0 < 2000ULL) {
		resp = icp_rd(icp.sierra, HFI_ICP_INIT_RESP);
		if (resp == 1u || resp == 2u) {
			break;
		}
		icp_sleep_ms(1);
	}
	icp.fw_ver = icp_rd(icp.sierra, HFI_FW_VERSION);
	if (resp != 1u) {
		ICP_SAY("A5 init failed (resp %u, status %#x, fw %#x)\n",
		    resp, icp_rd(icp.sierra, HFI_A5_STATUS), icp.fw_ver);
		icp_print_sfr();
		(void)icp_smmu_check_faults("boot");
		return EIO;
	}

	if (icp_use_irq && icp.irq_attached) {
		icp.irq_armed = 1;
		__asm__ volatile("dsb ish" ::: "memory");
	}
	icp_wr(icp.sierra, HFI_A5_A2HOSTINTEN, 1u | 2u);
	return 0;
}

static void
icp_halt_a5(void)
{
	if (!icp.booted) {
		return;
	}
	uint32_t m[16];
	if (icp.fw_handle) {
		uint32_t dst[11] = {
			44u, HFI_CMD_IPEBPS_ASYNC_DIRECT, HFI_OP_IPE_DESTROY,
			0x5555u, 0u, 0u, 0u, 1u, icp.fw_handle, 0x5555u, 0u
		};
		if (icp_cmd(dst) == 0) {
			(void)icp_wait_msg(HFI_MSG_IPEBPS_ASYNC_DIRECT_ACK, m, 16u, 1000u);
		}
		icp.fw_handle = 0;
	}
	if (icp_rd(icp.sierra, HFI_ICP_INIT_RESP) == 1u) {
		uint32_t pc[2] = { 8u, HFI_CMD_SYS_PC_PREP };
		if (icp_cmd(pc) == 0) {
			(void)icp_wait_msg(HFI_MSG_SYS_PC_PREP_DONE, m, 16u, 500u);
		}
	}
	icp_drain_dbg();
	(void)icp_wait_bits(icp.sierra, HFI_A5_STATUS, A5_STATUS_WFI, A5_STATUS_WFI, 200);

	/* Disarm IRQ before stopping A5/clocks */
	icp_wr(icp.sierra, HFI_A5_A2HOSTINTEN, 0u);
	icp.irq_armed = 0;
	__asm__ volatile("dsb ish" ::: "memory");
	uint32_t st = icp_rd(icp.sierra, HFI_A5_A2HOSTINTSTATUS);
	if (st) {
		icp_wr(icp.sierra, HFI_A5_A2HOSTINTCLR, st);
	}

	icp_wr(icp.sierra, HFI_A5_CONTROL,
	    icp_rd(icp.sierra, HFI_A5_CONTROL) & ~(A5_CTL_EN | A5_CTL_WAKE_UP_EN));
	icp_wr(icp.sierra, HFI_A5_NSEC_RESET, icp_rd(icp.sierra, HFI_A5_NSEC_RESET));
	icp_wr(icp.sierra, HFI_HOST_INIT_REQ, 0u);
	icp.booted = false;
}

static void
icp_teardown_locked(void)
{
	icp_halt_a5();
	icp_smmu_down();
	icp_power_down();
	icp_bufs_free();
	icp.alive = false;
	snprintf(icp.status, sizeof(icp.status),
	    "state=idle fw=%#x hw=%#x ping=%s handle=%#x irqs=%u cb=%d faults=%u runs=%u",
	    icp.fw_ver, icp.hw_ver, icp.ping_ok ? "ok" : "no", icp.last_handle,
	    icp.last_irqs, icp.cb, icp.last_faults, icp.runs);
}

/* Bring ICP up through SYS_INIT + PING + CREATE_HANDLE(IPE_NON_RT).
 * If keep_alive == false, cleanly destroys handle, halts A5, and frees all RAM/power. */
static int
icp_bringup_locked(bool keep_alive)
{
	uint64_t t0 = icp_now_ms();
	uint32_t m[64];
	int err;

	if (icp.alive) {
		if (!keep_alive) {
			icp_teardown_locked();
			snprintf(icp.status, sizeof(icp.status),
			    "state=probe_ok fw=%#x hw=%#x ping=%s handle=%#x irqs=%u cb=%d faults=%u runs=%u",
			    icp.fw_ver, icp.hw_ver, icp.ping_ok ? "ok" : "fail", icp.last_handle,
			    icp.last_irqs, icp.cb, icp.last_faults, icp.runs);
		}
		return 0;
	}

	icp.runs++;
	icp.ping_ok = false;
	icp.last_handle = 0;
	icp.last_faults = 0;
	icp.last_irqs = 0;

	if ((err = icp_bufs_alloc()) != 0) {
		ICP_SAY("kbuf alloc failed (%d)\n", err);
		goto fail;
	}
	if ((err = icp_load_fw()) != 0) {
		goto fail;
	}
	if ((err = icp_power_up()) != 0) {
		goto fail;
	}
	if ((err = icp_smmu_up()) != 0) {
		goto fail;
	}
	if ((err = icp_boot_a5()) != 0) {
		goto fail;
	}

	/* 1. HFI_CMD_SYS_INIT */
	uint32_t init_pkt[2] = { 8u, HFI_CMD_SYS_INIT };
	if ((err = icp_cmd(init_pkt)) != 0 ||
	    (err = icp_wait_msg(HFI_MSG_SYS_INIT_DONE, m, 64u, 5000u)) != 0) {
		goto fail;
	}
	if (m[2] != 0u) {
		ICP_SAY("SYS_INIT_DONE error %u\n", m[2]);
		err = EIO;
		goto fail;
	}

	/* 2. HFI_PROP_SYS_DEBUG_CFG + HFI_CMD_SYS_PING */
	uint32_t dbg_vals[2] = { (uint32_t)icp_dbg_mask, HFI_DEBUG_MODE_QUEUE };
	if ((err = icp_set_prop(HFI_PROP_SYS_DEBUG_CFG, dbg_vals, 2u)) != 0) {
		goto fail;
	}
	uint32_t ping_pkt[4] = { 16u, HFI_CMD_SYS_PING, 0x01c0ffeeu, 0x00005eedu };
	if ((err = icp_cmd(ping_pkt)) != 0 ||
	    (err = icp_wait_msg(HFI_MSG_SYS_PING_ACK, m, 64u, 2000u)) != 0) {
		goto fail;
	}
	if (m[2] != 0x01c0ffeeu || m[3] != 0x00005eedu) {
		ICP_SAY("PING_ACK mismatch: got %#x %#x\n", m[2], m[3]);
		err = EIO;
		goto fail;
	}
	icp.ping_ok = true;

	/* 3. HFI_PROP_SYS_UBWC_CFG + HFI_CMD_IPEBPS_CREATE_HANDLE(IPE_NON_RT) */
	uint32_t ubwc_vals[2] = { 0x1073u, 0x101cfu };
	if ((err = icp_set_prop(HFI_PROP_SYS_UBWC_CFG, ubwc_vals, 2u)) != 0) {
		goto fail;
	}
	uint32_t ch_pkt[7] = { 28u, HFI_CMD_IPEBPS_CREATE_HANDLE, HFI_HANDLE_IPE_NON_RT, 0x1111u, 0u, 0x2222u, 0u };
	if ((err = icp_cmd(ch_pkt)) != 0 ||
	    (err = icp_wait_msg(HFI_MSG_IPEBPS_CREATE_HANDLE_ACK, m, 64u, 2000u)) != 0) {
		goto fail;
	}
	if (m[2] != 0u || m[3] == 0u) {
		ICP_SAY("CREATE_HANDLE(IPE_NON_RT) failed: err %u handle %#x\n", m[2], m[3]);
		err = EIO;
		goto fail;
	}
	icp.fw_handle = m[3];
	icp.last_handle = m[3];
	icp_drain_dbg();
	(void)icp_smmu_check_faults("m1");
	icp.last_irqs = icp.irq_count;

	uint64_t dt = icp_now_ms() - t0;
	ICP_SAY("M1 OK in %llu ms: fw=%#x hw=%#x PING_ACK ok, IPE_NON_RT handle=%#x, CB%d, irqs=%u, faults=%u (%s)\n",
	    (unsigned long long)dt, icp.fw_ver, icp.hw_ver, icp.last_handle, icp.cb,
	    icp.last_irqs, icp.last_faults, keep_alive ? "alive" : "probed+idle");

	if (keep_alive) {
		icp.alive = true;
	} else {
		icp_teardown_locked();
	}
	snprintf(icp.status, sizeof(icp.status),
	    "state=%s fw=%#x hw=%#x ping=ok handle=%#x irqs=%u cb=%d faults=%u runs=%u ms=%llu",
	    keep_alive ? "alive" : "probe_ok", icp.fw_ver, icp.hw_ver, icp.last_handle,
	    icp.last_irqs, icp.cb, icp.last_faults, icp.runs, (unsigned long long)dt);
	return 0;

fail:
	icp.last_irqs = icp.irq_count;
	icp_teardown_locked();
	snprintf(icp.status, sizeof(icp.status),
	    "state=failed err=%d fw=%#x hw=%#x ping=%s handle=%#x irqs=%u cb=%d faults=%u runs=%u",
	    err, icp.fw_ver, icp.hw_ver, icp.ping_ok ? "ok" : "no", icp.last_handle,
	    icp.last_irqs, icp.cb, icp.last_faults, icp.runs);
	return err;
}

/* ---- Public IO-region, SHBUF, and HFI IPE/BPS async helpers (MED-04c) ---- */
static void __unused
icp_io_sync(struct icp_io_buf *b, uint32_t off, uint32_t len)
{
	if (!b || !b->pin || off >= b->len) {
		return;
	}
	uint32_t avail = b->len - off;
	if (!len || len > avail) {
		len = avail;
	}
	uint32_t end = off + len;
	for (uint32_t o = off & ~0xfffu; o < end; o += 0x1000u) {
		uint64_t pa = sweet_vmmu_pa(b->pin, o);
		if (!pa) {
			continue;
		}
		uint32_t a = o < off ? off : o;
		uint32_t e = (o + 0x1000u) < end ? (o + 0x1000u) : end;
		flush_dcache64(pa + (a - o), e - a, TRUE);
	}
	__builtin_arm_dsb(0xb);
}

static int __unused
icp_io_alloc(uint32_t len, struct icp_io_buf *out)
{
	memset(out, 0, sizeof(*out));
	if (!len) {
		return EINVAL;
	}
	uint32_t alen = (len + 0x3fffu) & ~0x3fffu;
	uint32_t stride = ((alen + 0xffffu) & ~0xffffu) + 0x10000u;     /* 64 KB guard gap */
	if (icp.io_next < ICP_IOVA_IO || icp.io_next > ICP_IOVA_IO_HI - stride) {
		return ENOSPC;
	}
	int err = 0;
	void *kva = NULL;
	void *pin = sweet_vmmu_alloc_kbuf(alen, &kva, &err);
	if (!pin || !kva) {
		return err ? err : ENOMEM;
	}
	uint32_t iova = icp.io_next;
	err = icp_smmu_map_pin(iova, pin, alen, false);
	if (err != 0) {
		sweet_vmmu_unpin(pin);
		return err;
	}
	icp.io_next += stride;
	out->pin = pin;
	out->kva = (uint8_t *)kva;
	out->iova = iova;
	out->len = alen;
	icp_io_sync(out, 0, alen);
	return 0;
}

static int __unused
icp_io_map_surface(uint32_t surf_id, struct icp_io_buf *out)
{
	memset(out, 0, sizeof(*out));
	uint64_t slen = 0;
	uint32_t info[4] = { 0 };
	int err = 0;
	void *pin = sweet_vmmu_pin_surface(surf_id, &slen, info, &err);
	if (!pin || !slen || slen > (128ULL << 20)) {
		if (pin) {
			sweet_vmmu_unpin(pin);
		}
		return err ? err : EINVAL;
	}
	uint32_t alen = ((uint32_t)slen + 0xfffu) & ~0xfffu;
	uint32_t stride = ((alen + 0xffffu) & ~0xffffu) + 0x10000u;
	if (icp.io_next < ICP_IOVA_IO || icp.io_next > ICP_IOVA_IO_HI - stride) {
		sweet_vmmu_unpin(pin);
		return ENOSPC;
	}
	uint32_t iova = icp.io_next;
	err = icp_smmu_map_pin(iova, pin, alen, false);
	if (err != 0) {
		sweet_vmmu_unpin(pin);
		return err;
	}
	icp.io_next += stride;
	out->pin = pin;
	out->kva = NULL;
	out->iova = iova;
	out->len = alen;
	return 0;
}

static void __unused
icp_io_free(struct icp_io_buf *b)
{
	if (!b || !b->pin) {
		return;
	}
	icp_smmu_unmap_range(b->iova, b->len);
	sweet_vmmu_unpin(b->pin);
	memset(b, 0, sizeof(*b));
}

static void __unused
icp_sh_reset(void)
{
	if (icp.shbuf.kva) {
		bzero(icp.shbuf.kva, icp.shbuf.len);
		icp_buf_flush_all(&icp.shbuf);
	}
	icp.sh_next = 0;
}

static uint32_t __unused
icp_sh_alloc(uint32_t len, uint8_t **kva_out)
{
	uint32_t alen = (len + 0xfffu) & ~0xfffu;
	if (!alen || !icp.shbuf.kva || icp.sh_next + alen > icp.shbuf.len) {
		return 0;
	}
	uint32_t off = icp.sh_next;
	icp.sh_next += alen;
	uint8_t *kva = icp.shbuf.kva + off;
	bzero(kva, alen);
	flush_dcache((vm_offset_t)kva, alen, FALSE);
	__builtin_arm_dsb(0xb);
	if (kva_out) {
		*kva_out = kva;
	}
	return ICP_IOVA_SHBUF + off;
}

static void __unused
icp_sh_flush(uint32_t iova, uint32_t len)
{
	if (!icp.shbuf.kva || iova < ICP_IOVA_SHBUF || iova >= ICP_IOVA_SHBUF + icp.shbuf.len) {
		return;
	}
	uint32_t off = iova - ICP_IOVA_SHBUF;
	if (len > icp.shbuf.len - off) {
		len = icp.shbuf.len - off;
	}
	flush_dcache((vm_offset_t)(icp.shbuf.kva + off), len, FALSE);
	__builtin_arm_dsb(0xb);
}

static int __unused
icp_hfi_mem_map(uint32_t handle, uint32_t iova, uint32_t len)
{
	uint32_t mm[14] = {
		56u, HFI_CMD_IPEBPS_ASYNC_DIRECT, HFI_OP_IPE_MEM_MAP,
		0x6666u, 0u, 0u, 0u, 1u, handle, 0u, 0u, 1u, iova, len
	};
	uint32_t m[64];
	int err = icp_cmd(mm);
	if (err != 0) {
		return err;
	}
	err = icp_wait_msg(HFI_MSG_IPEBPS_ASYNC_DIRECT_ACK, m, 64u, 2000u);
	if (err != 0) {
		return err;
	}
	if (m[2] != HFI_OP_IPE_MEM_MAP || m[7] != 0u) {
		ICP_SAY("MEM_MAP %#x+%#x failed (op %u err %u)\n", iova, len, m[2], m[7]);
		return EIO;
	}
	return 0;
}

static int __unused
icp_hfi_async_indirect(uint32_t opcode, uint32_t req_hi, uint32_t req_lo, uint32_t handle,
    uint32_t cmd_iova, uint32_t *ack_out, uint32_t ack_words, unsigned timeout_ms)
{
	uint32_t cmd[10] = {
		40u, HFI_CMD_IPEBPS_ASYNC_INDIRECT, opcode,
		req_hi, 0u, req_lo, 0u, 1u, handle, cmd_iova
	};
	int err = icp_cmd(cmd);
	if (err != 0) {
		return err;
	}
	err = icp_wait_msg(HFI_MSG_IPEBPS_ASYNC_INDIRECT_ACK, ack_out, ack_words, timeout_ms);
	if (err != 0) {
		return err;
	}
	if (ack_out[2] != opcode) {
		ICP_SAY("ASYNC_INDIRECT ack opcode %u != expected %u\n", ack_out[2], opcode);
		return EIO;
	}
	return 0;
}

/* Optional private IPE M2/M3 overlay (private/camera/kernel/series/, never in public repo) */
#if defined(__has_include)
#if __has_include("sweet_icp_ipe.h")
#define SWEET_ICP_HAVE_IPE 1
#include "sweet_icp_ipe.h"
#endif
#endif

/* ---- Sysctls ---- */
static int
sysctl_sweet_icp SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int val = icp_mode;
	int changed = 0;
	int err = sysctl_io_number(req, val, sizeof(val), &val, &changed);
	if (err != 0 || !changed) {
		return err;
	}
	if (val < 0 || val > 2) {
		return EINVAL;
	}
	lck_mtx_lock(&sweet_icp_lock);
#if defined(SWEET_ICP_HAVE_IPE_M3)
	icp_pipe_stop_locked();
#endif
	icp_mode = val;
	if (val == 0) {
		if (icp.alive) {
			icp_teardown_locked();
			ICP_SAY("torn down (idle)\n");
			snprintf(icp.status, sizeof(icp.status),
			    "state=idle fw=%#x hw=%#x ping=%s handle=%#x irqs=%u cb=%d faults=%u runs=%u",
			    icp.fw_ver, icp.hw_ver, icp.ping_ok ? "ok" : "no", icp.last_handle,
			    icp.last_irqs, icp.cb, icp.last_faults, icp.runs);
		}
		err = 0;
	} else if (val == 1) {
		if (icp.alive) {
			icp_teardown_locked();
		}
		err = icp_bringup_locked(false);
	} else {
		err = icp_bringup_locked(true);
	}
	lck_mtx_unlock(&sweet_icp_lock);
	return err;
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_icp, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_icp, "I",
    "MED-04b: Titan 175 ICP A5 (0=off, 1=M1 probe+teardown, 2=M1 alive)");

static int
sysctl_sweet_icp_state SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[192];
	lck_mtx_lock(&sweet_icp_lock);
	strlcpy(buf, icp.status, sizeof(buf));
	lck_mtx_unlock(&sweet_icp_lock);
	return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_icp_state, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_icp_state, "A",
    "MED-04b: Titan 175 ICP M1 status");

SYSCTL_INT(_kern, OID_AUTO, sweet_icp_irq, CTLFLAG_RW | CTLFLAG_LOCKED,
    &icp_use_irq, 0, "MED-04b: use GIC SPI 463 IRQ (1) or 1 ms poll (0)");

SYSCTL_INT(_kern, OID_AUTO, sweet_icp_dbg, CTLFLAG_RW | CTLFLAG_LOCKED,
    &icp_dbg_mask, 0, "MED-04b: ICP firmware debug queue mask");

static int
sysctl_sweet_icp_m2 SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int val = 0, changed = 0;
	int err = sysctl_io_number(req, val, sizeof(val), &val, &changed);
	if (err != 0 || !changed) {
		return err;
	}
	if (val < 1 || val > 3) {
		return EINVAL;
	}
#if defined(SWEET_ICP_HAVE_IPE)
	lck_mtx_lock(&sweet_icp_lock);
#if defined(SWEET_ICP_HAVE_IPE_M3)
	icp_pipe_stop_locked();
#endif
	err = icp_m2_selftest_locked(val);
	lck_mtx_unlock(&sweet_icp_lock);
	return err;
#else
	ICP_SAY("M2/M3 self-test requires private/camera IPE overlay (not built)\n");
	return ENOTSUP;
#endif
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_icp_m2, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_icp_m2, "I",
    "MED-04c/d: Titan 175 IPE self-test (1=M2 copy+scale, 2=M2 dual, 3=M3 1:1+IQ+live-res)");

static int
sysctl_sweet_icp_m2_state SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[256];
	lck_mtx_lock(&sweet_icp_lock);
	strlcpy(buf, icp.m2_status, sizeof(buf));
	lck_mtx_unlock(&sweet_icp_lock);
	return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_icp_m2_state, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_icp_m2_state, "A",
    "MED-04c/d: Titan 175 IPE self-test result");

/* ---- Live IFE -> IPE pipeline hooks & sysctls (MED-04d) ---- */
int sweet_icp_pipe_enabled(void);
int sweet_icp_pipe_process(uint64_t in_pa, uint32_t w, uint32_t h, uint32_t stride,
    uint32_t uv_off, uint32_t gain_q8, uint8_t **out_kva, uint32_t *out_bytes);
void sweet_icp_pipe_release(void);
void sweet_icp_pipe_stop(void);

int
sweet_icp_pipe_enabled(void)
{
#if defined(SWEET_ICP_HAVE_IPE_M3)
	return icp_pipe_mode > 0;
#else
	return 0;
#endif
}

int
sweet_icp_pipe_process(uint64_t in_pa, uint32_t w, uint32_t h, uint32_t stride,
    uint32_t uv_off, uint32_t gain_q8, uint8_t **out_kva, uint32_t *out_bytes)
{
#if defined(SWEET_ICP_HAVE_IPE_M3)
	if (icp_pipe_mode <= 0) {
		return ENOTSUP;
	}
	lck_mtx_lock(&sweet_icp_lock);
	int err = icp_pipe_process_locked(in_pa, w, h, stride, uv_off, gain_q8, out_kva, out_bytes);
	if (err != 0) {
		lck_mtx_unlock(&sweet_icp_lock);
	}
	/* On success, caller MUST call sweet_icp_pipe_release() after copying *out_kva */
	return err;
#else
	(void)in_pa; (void)w; (void)h; (void)stride; (void)uv_off; (void)gain_q8;
	(void)out_kva; (void)out_bytes;
	return ENOTSUP;
#endif
}

void
sweet_icp_pipe_release(void)
{
#if defined(SWEET_ICP_HAVE_IPE_M3)
	lck_mtx_unlock(&sweet_icp_lock);
#endif
}

void
sweet_icp_pipe_stop(void)
{
#if defined(SWEET_ICP_HAVE_IPE_M3)
	lck_mtx_lock(&sweet_icp_lock);
	icp_pipe_stop_locked();
	lck_mtx_unlock(&sweet_icp_lock);
#endif
}

static int
sysctl_sweet_icp_pipe SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int val = icp_pipe_mode, changed = 0;
	int err = sysctl_io_number(req, val, sizeof(val), &val, &changed);
	if (err != 0 || !changed) {
		return err;
	}
	if (val < 0 || val > 2) {
		return EINVAL;
	}
	lck_mtx_lock(&sweet_icp_lock);
	icp_pipe_mode = val;
#if defined(SWEET_ICP_HAVE_IPE_M3)
	if (val == 0) {
		icp_pipe_stop_locked();
	} else {
		icp_pipe_update_status_locked();
	}
#endif
	lck_mtx_unlock(&sweet_icp_lock);
	return 0;
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_icp_pipe, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_icp_pipe, "I",
    "MED-04d: live IFE->IPE pipeline (0=IFE-only, 1=IFE+IPE IQ, 2=IFE+IPE 1:1 bypass)");

static int
sysctl_sweet_icp_pipe_state SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[256];
	lck_mtx_lock(&sweet_icp_lock);
	if (icp.pipe_status[0]) {
		strlcpy(buf, icp.pipe_status, sizeof(buf));
	} else {
		snprintf(buf, sizeof(buf), "pipe=%d active=0 frames=0 errs=0 iq=%#x sharp=%d nr=%d",
		    icp_pipe_mode, icp_iq_mask, icp_sharp_strength, icp_nr_strength);
	}
	lck_mtx_unlock(&sweet_icp_lock);
	return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_icp_pipe_state, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_icp_pipe_state, "A",
    "MED-04d: live IFE->IPE pipeline stats");

SYSCTL_INT(_kern, OID_AUTO, sweet_icp_iq, CTLFLAG_RW | CTLFLAG_LOCKED,
    &icp_iq_mask, 0, "MED-04d: IPE IQ bitmask (bit0=CST12, bit1=ASF30, bit2=ANR10, bit3=CE12)");
SYSCTL_INT(_kern, OID_AUTO, sweet_icp_sharp, CTLFLAG_RW | CTLFLAG_LOCKED,
    &icp_sharp_strength, 0, "MED-04d: IPE ASF30 sharpening strength (0..100)");
SYSCTL_INT(_kern, OID_AUTO, sweet_icp_nr, CTLFLAG_RW | CTLFLAG_LOCKED,
    &icp_nr_strength, 0, "MED-04d: IPE noise-coring / ANR strength (0..100)");

/* ---- Boot self-test thread (runs when kern.sweet_icp default >= 1) ---- */
static void
icp_boot_thread(void *arg __unused, wait_result_t wr __unused)
{
	/* Wait until rootfs is mounted and sweet_cam has initialized (15 s) */
	icp_sleep_ms(15000);
	for (int i = 0; i < 30 && rootvnode == NULLVP; i++) {
		icp_sleep_ms(500);
	}
	lck_mtx_lock(&sweet_icp_lock);
	if (icp_mode == 1) {
		(void)icp_bringup_locked(false);
	} else if (icp_mode == 2) {
		(void)icp_bringup_locked(true);
	}
	lck_mtx_unlock(&sweet_icp_lock);
	(void)thread_terminate(current_thread());
	thread_block(THREAD_CONTINUE_NULL);
}

void
sweet_icp_init(void)
{
	uint32_t ba = (uint32_t)icp_mode;
	if (PE_parse_boot_argn("sweeticp", &ba, sizeof(ba))) {
		icp_mode = (int)ba;
	}
	if (icp_mode > 0) {
		thread_t t;
		if (kernel_thread_start(icp_boot_thread, NULL, &t) == KERN_SUCCESS) {
			thread_deallocate(t);
		}
	}
}
#endif /* ARM64_BOARD_CONFIG_SWEET */
