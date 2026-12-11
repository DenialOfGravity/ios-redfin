/*
 * SWEET: USB bring-up, step 1 - read-only state probe.
 *
 * The phone's USB is a Synopsys DWC3 (USB 2.0 only, maximum-speed
 * high-speed) at 0x0a600000 behind Qualcomm's dwc-usb3-msm wrapper, with a
 * QUSB2 PHY at 0x088e2000 (flame: Synopsys femto HS PHY, same address); its power domain is the USB30_PRIM GDSC and its
 * clocks come from GCC (offsets from Linux gcc-sdmmagpie.c). ABL uses this
 * controller for fastboot; this probe only reports what state it is left
 * in after `fastboot boot`. It never writes a register, and it touches the
 * DWC3 / PHY register blocks only when the GCC status registers say their
 * power domain and clocks are on (an access to a gated block would hang).
 */
#if defined(ARM64_BOARD_CONFIG_SWEET)
#include <sys/param.h>
#include <sys/systm.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <machine/machine_routines.h>
#include <arm/caches_internal.h>
#include <vm/pmap.h>
#include <vm/vm_kern.h>
#include <pexpert/pexpert.h>
#include <kern/locks.h>
#include <kern/kalloc.h>
#include <sys/kpi_mbuf.h>
#include <sys/kpi_socket.h>
#include <sys/sockio.h>
#include <net/if.h>
#include <net/if_types.h>
#include <net/ethernet.h>
#include <net/if_ether.h>
#include <net/ether_if_module.h>
#include <net/kpi_interface.h>
#include <net/kpi_protocol.h>
#include <netinet/in.h>
#include <net/if_media.h>
#include <net/dlil.h>
#include <sys/kern_event.h>
#include <sys/sysctl.h>
#include "sweet_stall.h"    /* 1311 */

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern vm_offset_t ml_io_map_wcomb(vm_offset_t, vm_size_t);
extern int sweet_rpmh_vreg_enable(const char *res, unsigned mv);
extern int sweet_spmi_init(void);
extern int sweet_spmi_read(unsigned sid, unsigned addr, uint8_t *out);
void sweet_usb_probe(void);
static void sweet_usb_gadget_start(vm_offset_t dwc, bool cold_boot);
extern ppnum_t pmap_find_phys(pmap_t pmap, addr64_t va);
extern bool sweet_spi_attach(uint32_t intid, bool edge, void (*fn)(void *arg), void *arg);
extern volatile int sweet_display_off;
extern uint32_t sweet_pm_idle_flags;
#define DWC3_IRQ_INTID  (32u + 240u)

#define GCC_PA                          0x00100000
#define GCC_SIZE                        0x00090000
#define GCC_USB30_PRIM_BCR              0x0f000
#define GCC_USB30_PRIM_GDSCR            0x0f004 /* bit 0: SW_COLLAPSE, bit 31: PWR_ON (lito) */
#define GCC_USB30_PRIM_MASTER_CMD_RCGR  0x0f020 /* CFG +4 = 0x105: GPLL0_OUT_MAIN 600MHz / 3 = 200MHz */
#define GCC_USB30_PRIM_MOCK_UTMI_CMD_RCGR 0x0f038 /* CFG +4 = 0x001: BI_TCXO 19.2MHz / 1 */
#define GCC_USB3_PRIM_PHY_PIPE_CBCR     0x0f05c /* BRANCH_HALT_SKIP (clock comes from QMP SS PHY) */
#define GCC_USB3_PRIM_PHY_AUX_CMD_RCGR  0x0f064 /* CFG +4 = 0x001: BI_TCXO 19.2MHz / 1 */
#define GCC_QUSB2PHY_PRIM_BCR           0x12000 /* lito HS femto PHY block reset (gcc-lito.c) */
#define GCC_USB3_PHY_PRIM_BCR           0x50000 /* lito QMP SS PHY block reset */
#define GCC_USB3_DP_PHY_PRIM_BCR        0x50008 /* lito QMP USB3-DP combo PHY global reset */
#define QMP_PA                          0x088e8000
#define QMP_SIZE                        0x00003000
/* DWC3 stream ID in the apps SMMU: redfin DT iommus = <&apps_smmu 0xe0 0x0> (flame/sunfish 0x140) */
#define USB_SID                 0xe0u
#define CBCR_CLK_OFF            (1u << 31)

static const struct {
	const char *name;
	uint32_t    off;
} usb_cbcr[] = {
	/* redfin (SM7250, gcc-lito.c halt_reg); index 0 master and 3 cfg-noc-axi gate DWC3 reads.
	 * (flame/SM8150: sleep 0xf014, utmi 0xf018, cfg-noc 0xf078, aggre 0xf07c, aux 0xf050, clkref 0x8c008) */
	{ "master", 0x0f010 },
	{ "sleep", 0x0f018 },
	{ "utmi", 0x0f01c },
	{ "cfg-noc-axi", 0x0f07c },
	{ "aggre-axi", 0x0f080 },
	{ "phy-aux", 0x0f054 },
	{ "phy-com-aux", 0x0f058 },
	{ "clkref", 0x8c010 },
};

#define DWC3_PA                 0x0a600000
#define DWC3_SIZE               0x0000d000
#define QUSB2_PA                0x088e2000
#define QUSB2_SIZE              0x00000400

static uint32_t
usb_rd(vm_offset_t base, uint32_t off)
{
	uint32_t v = *(volatile uint32_t *)(base + off);
	__asm__ volatile ("dmb oshld" ::: "memory");
	return v;
}

static void
usb_wr(vm_offset_t base, uint32_t off, uint32_t v)
{
	*(volatile uint32_t *)(base + off) = v;
	__asm__ volatile ("dsb sy" ::: "memory");
}

static bool
ud_rcg_set(vm_offset_t gcc, const char *name, uint32_t cmd_off, uint32_t cfg_val)
{
	usb_wr(gcc, cmd_off + 4, cfg_val);
	usb_wr(gcc, cmd_off, usb_rd(gcc, cmd_off) | 1u); /* UPDATE */
	for (int i = 0; i < 500; i++) {
		if (!(usb_rd(gcc, cmd_off) & 1u)) {
			return true;
		}
		delay(10);
	}
	printf("SWEET USB: RCG %s (0x%x) update timed out (cmd 0x%08x cfg 0x%08x)\n",
	    name, cmd_off, usb_rd(gcc, cmd_off), usb_rd(gcc, cmd_off + 4));
	return false;
}

static bool
ud_cbcr_on(vm_offset_t gcc, const char *name, uint32_t off)
{
	uint32_t v = usb_rd(gcc, off);
	if (!(v & CBCR_CLK_OFF)) {
		return true;
	}
	usb_wr(gcc, off, v | 1u);
	for (int i = 0; i < 500; i++) {
		if (!(usb_rd(gcc, off) & CBCR_CLK_OFF)) {
			return true;
		}
		delay(10);
	}
	printf("SWEET USB: clk %s (0x%x) stuck off (0x%08x)\n", name, off, usb_rd(gcc, off));
	return false;
}

/*
 * SYS-08: Cold/normal-boot USB power-on (when ABL did not run fastboot and left
 * USB30_PRIM GDSC, GCC clocks, and HS PHY powered off). Enables PM8150 L5A/L12A/L2A
 * (lito-usb.dtsi hsphy@88e3000), uncollapses USB30_PRIM GDSC, programs the three
 * GCC USB RCGs, enables branch clocks, and pulses GCC_QUSB2PHY_PRIM_BCR.
 */
static bool
ud_power_on(vm_offset_t gcc)
{
	printf("SWEET USB: cold-boot power-on starting\n");
	int e5 = sweet_rpmh_vreg_enable("ldoa5", 880);
	int e12 = sweet_rpmh_vreg_enable("ldoa12", 1800);
	int e2 = sweet_rpmh_vreg_enable("ldoa2", 3072);
	printf("SWEET USB: PHY rails ldoa5=%d ldoa12=%d ldoa2=%d\n", e5, e12, e2);

	uint32_t gdscr = usb_rd(gcc, GCC_USB30_PRIM_GDSCR);
	if (!(gdscr & (1u << 31))) {
		usb_wr(gcc, GCC_USB30_PRIM_GDSCR, gdscr & ~1u);
		int i;
		for (i = 0; i < 1000 && !(usb_rd(gcc, GCC_USB30_PRIM_GDSCR) & (1u << 31)); i++) {
			delay(10);
		}
		gdscr = usb_rd(gcc, GCC_USB30_PRIM_GDSCR);
		printf("SWEET USB: GDSC usb30_prim 0x%08x (%s after %d0 us)\n",
		    gdscr, (gdscr & (1u << 31)) ? "on" : "STUCK", i);
		if (!(gdscr & (1u << 31))) {
			return false;
		}
	}

	(void)ud_rcg_set(gcc, "master", GCC_USB30_PRIM_MASTER_CMD_RCGR, 0x00000105u);
	(void)ud_rcg_set(gcc, "mock-utmi", GCC_USB30_PRIM_MOCK_UTMI_CMD_RCGR, 0x00000001u);
	(void)ud_rcg_set(gcc, "phy-aux", GCC_USB3_PRIM_PHY_AUX_CMD_RCGR, 0x00000001u);

	/* Enable NoC/AXI clocks first, then core and PHY clocks. */
	(void)ud_cbcr_on(gcc, "cfg-noc-axi", 0x0f07c);
	(void)ud_cbcr_on(gcc, "aggre-axi", 0x0f080);
	for (unsigned i = 0; i < sizeof(usb_cbcr) / sizeof(usb_cbcr[0]); i++) {
		(void)ud_cbcr_on(gcc, usb_cbcr[i].name, usb_cbcr[i].off);
	}

	/* Pulse HS femto PHY block reset (GCC_QUSB2PHY_PRIM_BCR, 0x12000). */
	usb_wr(gcc, GCC_QUSB2PHY_PRIM_BCR, 1u);
	delay(150);
	usb_wr(gcc, GCC_QUSB2PHY_PRIM_BCR, 0u);
	delay(100);

	bool ok = (usb_rd(gcc, GCC_USB30_PRIM_GDSCR) & (1u << 31)) &&
	    !(usb_rd(gcc, 0x0f010) & CBCR_CLK_OFF) &&
	    !(usb_rd(gcc, 0x0f07c) & CBCR_CLK_OFF);
	printf("SWEET USB: cold-boot power-on %s (GDSC 0x%08x master 0x%08x cfg-noc 0x%08x)\n",
	    ok ? "ok" : "FAILED", usb_rd(gcc, GCC_USB30_PRIM_GDSCR),
	    usb_rd(gcc, 0x0f010), usb_rd(gcc, 0x0f07c));
	return ok;
}

static vm_offset_t ud_gcc_base;
static bool ud_cold_boot;

void
sweet_usb_probe(void)
{
	int enabled = 1;
	uint32_t gdscr, cbcr[sizeof(usb_cbcr) / sizeof(usb_cbcr[0])];
	bool clocks_on = true;
	bool cold_boot = false;

	/* sweetusb=0 off, 1 (default) report state only, 2 also start the USB device */
	PE_parse_boot_argn("sweetusb", &enabled, sizeof(enabled));
	if (!enabled) {
		return;
	}
	vm_offset_t gcc = ml_io_map(GCC_PA, GCC_SIZE);
	if (gcc == 0) {
		printf("SWEET USB: GCC map failed\n");
		return;
	}
	ud_gcc_base = gcc;
	gdscr = usb_rd(gcc, GCC_USB30_PRIM_GDSCR);
	printf("SWEET USB: GDSC usb30_prim 0x%08x (%s)\n", gdscr, (gdscr & (1u << 31)) ? "on" : "off");
	for (unsigned i = 0; i < sizeof(usb_cbcr) / sizeof(usb_cbcr[0]); i++) {
		cbcr[i] = usb_rd(gcc, usb_cbcr[i].off);
		printf("SWEET USB: clk %-12s CBCR 0x%08x (%s)\n", usb_cbcr[i].name, cbcr[i],
		    (cbcr[i] & CBCR_CLK_OFF) ? "off" : "on");
	}
	/* DWC3 registers need the GDSC, the master clock and the config-NoC path. */
	clocks_on = (gdscr & (1u << 31)) && !(cbcr[0] & CBCR_CLK_OFF) && !(cbcr[3] & CBCR_CLK_OFF);
	if (enabled >= 3 && clocks_on) {
		printf("SWEET USB: sweetusb=%d: collapsing GDSC, gating clocks & resetting QMP PHY to test cold-boot path\n", enabled);
		usb_wr(gcc, GCC_USB3_PRIM_PHY_PIPE_CBCR, usb_rd(gcc, GCC_USB3_PRIM_PHY_PIPE_CBCR) & ~1u);
		usb_wr(gcc, GCC_USB3_DP_PHY_PRIM_BCR, 1u);
		usb_wr(gcc, GCC_USB3_PHY_PRIM_BCR, 1u);
		delay(150);
		usb_wr(gcc, GCC_USB3_PHY_PRIM_BCR, 0u);
		usb_wr(gcc, GCC_USB3_DP_PHY_PRIM_BCR, 0u);
		for (unsigned i = 0; i < sizeof(usb_cbcr) / sizeof(usb_cbcr[0]); i++) {
			usb_wr(gcc, usb_cbcr[i].off, usb_rd(gcc, usb_cbcr[i].off) & ~1u);
		}
		usb_wr(gcc, GCC_USB30_PRIM_GDSCR, usb_rd(gcc, GCC_USB30_PRIM_GDSCR) | 1u);
		for (int i = 0; i < 1000 && (usb_rd(gcc, GCC_USB30_PRIM_GDSCR) & (1u << 31)); i++) {
			delay(10);
		}
		printf("SWEET USB: sweetusb=%d: GDSC now 0x%08x\n", enabled, usb_rd(gcc, GCC_USB30_PRIM_GDSCR));
		clocks_on = false;
	}
	if (!clocks_on) {
		if (enabled < 2 || !ud_power_on(gcc)) {
			printf("SWEET USB: controller unpowered or unclocked; DWC3 not read\n");
			return;
		}
		cold_boot = true;
		ud_cold_boot = true;
	}
	vm_offset_t dwc = ml_io_map(DWC3_PA, DWC3_SIZE);
	if (dwc == 0) {
		printf("SWEET USB: DWC3 map failed\n");
		return;
	}
	printf("SWEET USB: DWC3 GSNPSID 0x%08x GCTL 0x%08x GSTS 0x%08x GUSB2PHYCFG 0x%08x\n",
	    usb_rd(dwc, 0xc120), usb_rd(dwc, 0xc110), usb_rd(dwc, 0xc118), usb_rd(dwc, 0xc200));
	printf("SWEET USB: DWC3 DCFG 0x%08x DCTL 0x%08x DEVTEN 0x%08x DSTS 0x%08x DALEPENA 0x%08x\n",
	    usb_rd(dwc, 0xc700), usb_rd(dwc, 0xc704), usb_rd(dwc, 0xc708), usb_rd(dwc, 0xc70c),
	    usb_rd(dwc, 0xc720));
	printf("SWEET USB: DWC3 GEVNTADR 0x%08x%08x GEVNTSIZ 0x%08x GEVNTCOUNT 0x%08x GHWPARAMS0 0x%08x\n",
	    usb_rd(dwc, 0xc404), usb_rd(dwc, 0xc400), usb_rd(dwc, 0xc408), usb_rd(dwc, 0xc40c),
	    usb_rd(dwc, 0xc140));
	if (enabled >= 2) {
		sweet_usb_gadget_start(dwc, cold_boot);
	}
	/*
	 * flame's HS PHY at 0x088e2000 is a Synopsys femto PHY, not the Redmi's
	 * QUSB2: its registers differ, so they are not read. ABL's PHY setup
	 * is used as is (the driver never writes the PHY).
	 */
	if (1) {
		return;
	}
	vm_offset_t phy = ml_io_map(QUSB2_PA, QUSB2_SIZE);
	if (phy == 0) {
		return;
	}
	/* DT qcom,qusb-phy-reg-offset order (Linux phy-msm-qusb-v2.c): PORT_TUNE1 0x240,
	 * PLL_COMMON_STATUS_ONE 0x1a0, PWR_CTRL1 0x210, INTR_CTRL 0x230,
	 * PLL_CORE_INPUT_OVERRIDE 0x0a8, TEST1 0x254. */
	printf("SWEET USB: QUSB2 PLL_STATUS 0x%08x PWR_CTRL1 0x%08x PORT_TUNE1 0x%08x TEST1 0x%08x\n",
	    usb_rd(phy, 0x1a0), usb_rd(phy, 0x210), usb_rd(phy, 0x240), usb_rd(phy, 0x254));
}

/*
 * Step 2: USB device mode with only the default control endpoint, enough
 * for the host to enumerate the phone (boot-arg sweetusb=2). ABL leaves
 * the DWC3 powered, clocked, in device mode and halted, with the PHY set
 * up, so only the device controller is restarted: soft reset, an event
 * buffer in our memory, endpoint 0, run. Events are polled from a kernel
 * thread (no interrupt), like the UFS driver. DMA is not cache coherent
 * (DT qcom,gsi-disable-io-coherency): buffers are cleaned/invalidated.
 * Register layout and the control-transfer state machine follow the
 * Synopsys DWC3 databook as used by Linux drivers/usb/dwc3 (gadget.c,
 * ep0.c).
 */
#define GCTL            0xc110
#define GUSB2PHYCFG     0xc200
#define GUSB3PIPECTL    0xc2c0
#define GEVNTADRLO      0xc400
#define GEVNTADRHI      0xc404
#define GEVNTSIZ        0xc408
#define GEVNTCOUNT      0xc40c
#define DCFG            0xc700
#define DCTL            0xc704
#define DEVTEN          0xc708
#define DSTS            0xc70c
#define DALEPENA        0xc720
#define DEPCMDPAR2(n)   (0xc800 + 0x10 * (n))
#define DEPCMDPAR1(n)   (0xc804 + 0x10 * (n))
#define DEPCMDPAR0(n)   (0xc808 + 0x10 * (n))
#define DEPCMD(n)       (0xc80c + 0x10 * (n))

/* DEVTEN: disconnect (0), USB reset (1), connect done (2), wakeup (4), U3/L2 suspend (6), erratic (9) */
#define UD_DEVTEN_MASK  ((1u << 0) | (1u << 1) | (1u << 2) | (1u << 4) | (1u << 6) | (1u << 9))

/*
 * Qualcomm wrapper registers ("QSCRATCH", core base + 0xf8800). The
 * controller only connects (pull-up on D+) while it sees a valid VBUS
 * session; Linux dwc3-qcom forces that in software when the charger
 * reports a cable (dwc3_qcom_vbus_override_enable).
 */
#define QSCRATCH_PA             0x0a6f8800
#define QSCRATCH_GENERAL_CFG    0x08
#define   PIPE_UTMI_CLK_SEL     (1u << 0)
#define   PIPE3_PHYSTATUS_SW    (1u << 3)
#define   PIPE_UTMI_CLK_DIS     (1u << 8)
#define QSCRATCH_HS_PHY_CTRL    0x10
#define   UTMI_OTG_VBUS_VALID   (1u << 20)
#define   SW_SESSVLD_SEL        (1u << 28)
#define QSCRATCH_SS_PHY_CTRL    0x30
#define   LANE0_PWR_PRESENT     (1u << 24)

#define DCTL_RUN_STOP   (1u << 31)
#define DCTL_CSFTRST    (1u << 30)
#define DSTS_DEVCTRLHLT (1u << 22)

#define DEPCMD_SETEPCONFIG      1
#define DEPCMD_SETTRANSFRESOURCE 2
#define DEPCMD_SETSTALL         4
#define DEPCMD_STARTTRANSFER    6
#define DEPCMD_UPDATETRANSFER   7
#define DEPCMD_ENDTRANSFER      8
#define DEPCMD_DEPSTARTCFG      9
#define DEPCMD_CMDACT           (1u << 10)
#define DEPCMD_FORCERM          (1u << 11)

#define TRB_HWO         (1u << 0)
#define TRB_LST         (1u << 1)
#define TRB_ISP_IMI     (1u << 10)
#define TRB_IOC         (1u << 11)
#define TRBCTL_SETUP    (2u << 4)
#define TRBCTL_STATUS2  (3u << 4)
#define TRBCTL_STATUS3  (4u << 4)
#define TRBCTL_DATA     (5u << 4)
#define TRBCTL_LINK     (8u << 4)

/* DMA area layout */
#define UD_EVT          0x0000          /* event buffer, 4 KiB */
#define UD_EVT_SIZE     0x1000
#define UD_TRB_OUT      0x1000          /* ep0 OUT TRB */
#define UD_TRB_IN       0x1010          /* ep0 IN TRB */
#define UD_TRB_RX       0x1020          /* ep1 OUT (bulk, host -> phone) */
#define UD_TRB_TX       0x1030          /* ep1 IN (bulk, phone -> host) */
#define UD_TRB_INT      0x1050          /* ep2 IN (interrupt, notifications) */
#define UD_SETUP        0x1040          /* 8-byte setup packet */
#define UD_DATA         0x1100          /* ep0 data stage, 512 bytes */
#define UD_NOTIFY       0x1300          /* 16-byte notification */
#define UD_RX           0x2000          /* one received frame */
#define UD_TX           0x2800          /* one frame to send */
#define UD_FRAME_MAX    0x800
#define UD_SIZE         0x4000

/* Physical endpoints: 2n = OUT, 2n+1 = IN */
#define EP_RX           2               /* 0x01 bulk OUT */
#define EP_TX           3               /* 0x81 bulk IN */
#define EP_INT          5               /* 0x82 interrupt IN */
#define TRBCTL_NORMAL   (1u << 4)

#define UD_TXQ          32              /* queue cap, one frame per transfer (known-good) */
#define UD_TXQ_MAX      64              /* ring size; cap with kern.sweet_usb_txbatch >= 2 */

static struct {
	vm_offset_t dwc;
	vm_offset_t qs;
	vm_offset_t hsphy;
	vm_offset_t qmp;
	vm_offset_t dma;
	uint64_t    dma_pa;
	uint32_t    evt_pos;
	int         sleep_chan;
	enum { EP0_SETUP, EP0_DATA, EP0_WAIT_STATUS2, EP0_WAIT_STATUS3, EP0_STATUS } state;
	bool        data_in;        /* data stage direction */
	uint32_t    events;
	bool        configured;
	uint8_t     data_alt;       /* data interface alternate setting */
	uint32_t    speed;          /* DSTS.CONNECTSPD: 0=HS, 1=FS, 4=SS, 5=SSP */
	bool        is_ss;          /* true when negotiated at SuperSpeed (4 or 5) */
	/* network */
	ifnet_t     ifp;
	lck_mtx_t  *lock;           /* TX ring and TX endpoint */
	mbuf_t      txq[UD_TXQ_MAX];
	unsigned    txq_head, txq_count;
	bool        tx_busy;
	uint64_t    rx_frames, tx_frames;
	bool        data_up;        /* 1045: data interface alt 1 was activated since the last ud_configure */
} ud;

static inline void
dwc_wr(uint32_t off, uint32_t v)
{
	sweet_mmio_enter("dwc_wr", (uint64_t)DWC3_PA + off);
	*(volatile uint32_t *)(ud.dwc + off) = v;
	__asm__ volatile ("dsb sy" ::: "memory");
	sweet_mmio_exit();
}

static inline uint32_t
dwc_rd(uint32_t off)
{
	sweet_mmio_enter("dwc_rd", (uint64_t)DWC3_PA + off);
	uint32_t v = usb_rd(ud.dwc, off);
	sweet_mmio_exit();
	return v;
}

static bool ud_dma_uncached;
static vm_offset_t ud_smmu_cb;  /* our apps SMMU context bank (flame), for fault logging */

static void
ud_sync(uint32_t off, uint32_t len)
{
	if (ud_dma_uncached) {
		__asm__ volatile ("dsb sy" ::: "memory");
		return;
	}
	flush_dcache64((addr64_t)(ud.dma_pa + off), len, TRUE);
}

/* 1045: invalidate before reading a TRB the controller writes (ud.dma or the 1034 batch buffer). */
static void
ud_sync_any(uint64_t pa, uint32_t len)
{
	if (ud_dma_uncached && pa >= ud.dma_pa && pa < ud.dma_pa + UD_SIZE) {
		__asm__ volatile ("dsb sy" ::: "memory");
		return;
	}
	flush_dcache64((addr64_t)pa, len, TRUE);
}

static void
ud_sleep_ms(unsigned ms)
{
	uint64_t deadline;
	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
	(void)assert_wait_deadline(&ud.sleep_chan, THREAD_UNINT, deadline);
	thread_block(THREAD_CONTINUE_NULL);
}

/*
 * redfin 1034: USB Ethernet fast path, off by default. Phone -> PC ran at ~1.2 MB/s: every frame was its own
 * StartTransfer of one TRB, the next frame waited for that transfer's XferComplete, and the event buffer is
 * only polled every 1 ms (with timer leeway) by ud_thread, so at most one frame per poll went each way (RX:
 * one OUT TRB, re-armed per poll; the PC's TCP ACKs came back at the same rate). Two runtime switches:
 *  - kern.sweet_usb_txbatch N (boot sweetusbtxb=N): 0/1 = as before; 2..16 = up to N queued frames per
 *    StartTransfer, one TRB each (no CHN, so each ends with its own short packet = one ECM frame, one host
 *    URB), LST|IOC on the last; buffers in their own contiguous kernel memory (SMMU translation off only),
 *    TX queue cap 64 instead of 32.
 *  - kern.sweet_usb_poll_us US (boot sweetusbpollus=US): 0 = 0969's 1 ms / 10 ms polls; 50..1000 = poll
 *    every US microseconds (no timer coalescing) while TX is in flight or within 5 ms of an event; the 10 s status
 *    line and 0969's quiet count keep counting milliseconds.
 * Counters: kern.sweet_usb_tx_frames, _tx_xfers (frames/xfers > 1 = batching), _tx_drops (queue full), _rx_frames.
 */
#define UD_TXB_MAX      16
#define UD_TXB_BUF(i)   (0x800u + 0x800u * (i))     /* TRBs at 0, 2 KiB per frame after them */
#define UD_TXB_SIZE     UD_TXB_BUF(UD_TXB_MAX)
static vm_offset_t ud_txb_va;
static uint64_t ud_txb_pa;
static int ud_txbatch;          /* 0/1 = one frame per transfer */
static int ud_poll_us;          /* 0 = 0969 polling */
static uint64_t ud_tx_xfers, ud_tx_drops;

static int
sysctl_sweet_usb_txbatch SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = sysctl_io_number(req, ud_txbatch, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value < 0 || value > UD_TXB_MAX) {
		return EINVAL;
	}
	if (value >= 2 && ud_txb_va == 0) {
		return ENODEV;
	}
	ud_txbatch = value;     /* taken at the next idle TX kick */
	printf("SWEET USB: txbatch %d\n", value);
	return 0;
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_usb_txbatch, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_usb_txbatch, "I", "SWEET USB: frames per bulk IN transfer (0/1 one, 2..16)");

static int
sysctl_sweet_usb_poll_us SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = sysctl_io_number(req, ud_poll_us, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value != 0 && (value < 50 || value > 1000)) {
		return EINVAL;
	}
	ud_poll_us = value;
	printf("SWEET USB: poll_us %d\n", value);
	return 0;
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_usb_poll_us, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_usb_poll_us, "I", "SWEET USB: event poll interval while busy, us (0 = 1 ms/10 ms)");
SYSCTL_QUAD(_kern, OID_AUTO, sweet_usb_tx_frames, CTLFLAG_RD | CTLFLAG_LOCKED, &ud.tx_frames, "");
SYSCTL_QUAD(_kern, OID_AUTO, sweet_usb_rx_frames, CTLFLAG_RD | CTLFLAG_LOCKED, &ud.rx_frames, "");
SYSCTL_QUAD(_kern, OID_AUTO, sweet_usb_tx_xfers, CTLFLAG_RD | CTLFLAG_LOCKED, &ud_tx_xfers, "");
SYSCTL_QUAD(_kern, OID_AUTO, sweet_usb_tx_drops, CTLFLAG_RD | CTLFLAG_LOCKED, &ud_tx_drops, "");

/*
 * redfin 1045: USB Ethernet survives unplug/replug. Before, nothing was torn down on a bus reset:
 * ud.configured stayed true, so the next SET_CONFIGURATION skipped ud_configure (no DEPSTARTCFG /
 * SETEPCONFIG / XferResource, no new RX TRB), the bulk endpoints kept the transfers they had when the
 * cable went (TX in flight: tx_busy 1 forever, its XferComplete never comes; RX TRB armed with the old
 * sequence number, while SET_CONFIGURATION / SET_INTERFACE reset the host's data toggles to DATA0) and
 * the interrupt endpoint's NETWORK_CONNECTION TRB was still active ("ep5 cmd 0x6 status 1").
 * kern.sweet_usb_recover 1 (default; boot sweetusbrecover=0 = 0): on USB reset/disconnect End Transfer
 * (ForceRM) on bulk OUT/IN and interrupt IN, drop tx_busy and the queued frames, link off; endpoints are
 * set up again on SET_CONFIGURATION, and on SET_INTERFACE(1, alt 1) once the data interface had been up;
 * watchdog: configured, alt 1, TX busy and neither RX nor TX completing for 5 s while the host is there
 * (link state U0/L0 or new events) -> "SWEET USB: stuck, re-arming" + the same re-setup, at most once per
 * 10 s. Counters kern.sweet_usb_resets / _rearms / _stuck, also in the 10 s ue0 line.
 */
static int ud_recover = 1;
static uint64_t ud_resets, ud_rearms, ud_stuck, ud_stale, ud_tx_done;
static volatile bool ud_irq_on;
static uint64_t ud_irqs;
SYSCTL_UINT(_kern, OID_AUTO, sweet_pm_idle, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_pm_idle_flags, 0,
    "1299/1300 PM idle flags (1 vsync pause, 2 orient quiesce, 4 usb irq, 8 ipcc irq/backoff, 16 ipa/keys)");
SYSCTL_QUAD(_kern, OID_AUTO, sweet_usb_irqs, CTLFLAG_RD | CTLFLAG_LOCKED, &ud_irqs, "");
static uint32_t ud_cfg_count;
static vm_offset_t ud_tx_trb;   /* first TRB of the TX transfer in flight (single or batch) */
static uint64_t ud_tx_trb_pa;
static bool ud_xact[6];         /* transfer started on this physical endpoint and not yet completed/ended */
static uint8_t ud_rsc[6];       /* its transfer resource index (DEPCMD[22:16] after StartTransfer) */

static int
sysctl_sweet_usb_recover SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = sysctl_io_number(req, ud_recover, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value != 0 && value != 1) {
		return EINVAL;
	}
	ud_recover = value;
	printf("SWEET USB: recover %d\n", value);
	return 0;
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_usb_recover, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_usb_recover, "I", "SWEET USB: reset endpoints on bus reset/reconfig + stuck watchdog (1045)");
SYSCTL_QUAD(_kern, OID_AUTO, sweet_usb_resets, CTLFLAG_RD | CTLFLAG_LOCKED, &ud_resets, "");
SYSCTL_QUAD(_kern, OID_AUTO, sweet_usb_rearms, CTLFLAG_RD | CTLFLAG_LOCKED, &ud_rearms, "");
SYSCTL_QUAD(_kern, OID_AUTO, sweet_usb_stuck, CTLFLAG_RD | CTLFLAG_LOCKED, &ud_stuck, "");

/*
 * SYS-08: Remote soft-reattach (kern.sweet_usb_reattach) & link/controller diagnostics
 * (kern.sweet_usb_state). Writing 1 triggers soft-disconnect (DCTL.RunStop 0 -> 250 ms ->
 * DCTL.CSFTRST -> EP0 re-arm -> RunStop 1) inside ud_thread; 2 also re-runs ud_hsphy_init();
 * 3 also pulses GCC_QUSB2PHY_PRIM_BCR before ud_hsphy_init().
 */
static volatile int ud_reattach_req;
static int ud_reattach_wait_chan;
static int ud_superspeed = 1;           /* SYS-09: 1 = negotiate USB 3.x SuperSpeed (HW fallback to HS), 0 = force HS */
static bool ud_qmp_active;              /* SYS-10: true when QMP SS PHY is active (fastboot or cold-boot QMP init) */
static int ud_rxring = 1;               /* SYS-10: 1 = 16-slot RX TRB ring, 0 = legacy 1-TRB RX */
#define UD_RXB_SLOTS    16u
#define UD_RXB_BUF(i)   (0x1000u + 0x800u * (i))
#define UD_RXB_SIZE     (0x1000u + 0x800u * UD_RXB_SLOTS)
static vm_offset_t ud_rxb_va;
static uint64_t ud_rxb_pa;
static unsigned ud_rx_head;
static bool ud_rx_ring_active;
static uint64_t ud_reattach_count, ud_suspends, ud_resumes;
static uint32_t ud_last_disc_dsts;
static const char *ud_last_disc_reason = "none";

static int
sysctl_sweet_usb_rxring SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = sysctl_io_number(req, ud_rxring, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value != 0 && value != 1) {
		return EINVAL;
	}
	ud_rxring = value;
	printf("SWEET USB: rxring %d (apply with kern.sweet_usb_reattach=1)\n", value);
	return 0;
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_usb_rxring, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_usb_rxring, "I", "SYS-10: 1 = 16-slot RX TRB ring, 0 = legacy 1-TRB RX");

static int
sysctl_sweet_usb_ss SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = sysctl_io_number(req, ud_superspeed, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value != 0 && value != 1) {
		return EINVAL;
	}
	ud_superspeed = value;
	printf("SWEET USB: superspeed %d (apply with kern.sweet_usb_reattach=1)\n", value);
	return 0;
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_usb_ss, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_usb_ss, "I", "SYS-09: 1 = USB 3.x SuperSpeed (with HS fallback), 0 = force HS");

static void ud_hsphy_init(void);
static void ud_qscratch_vbus_override(void);

static const char *
ud_speed_str(uint32_t spd)
{
	switch (spd) {
	case 0: return "HS";
	case 1: return "FS";
	case 4: return "SS";
	case 5: return "SSP";
	default: return "?";
	}
}

static const char *
ud_lnk_str(uint32_t lnk)
{
	switch (lnk) {
	case 0:  return "U0/L0";
	case 1:  return "U1/L1";
	case 2:  return "U2/L2";
	case 3:  return "U3/SUSP";
	case 4:  return "SS_DIS";
	case 5:  return "RX_DET";
	case 6:  return "SS_INACT";
	case 7:  return "POLL";
	case 8:  return "RECOV";
	case 10: return "COMP";
	case 11: return "LOOP";
	case 14: return "RESUME";
	case 15: return "RESET";
	default: return "?";
	}
}

static int
sysctl_sweet_usb_reattach SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int cur = (int)ud_reattach_count;
	int error = sysctl_io_number(req, cur, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value < 0 || value > 3) {
		return EINVAL;
	}
	if (value == 0) {
		return 0;
	}
	if (!ud.dwc) {
		return ENXIO;
	}
	__atomic_store_n(&ud_reattach_req, value, __ATOMIC_RELEASE);
	thread_wakeup(&ud.sleep_chan);
	for (int i = 0; i < 250; i++) {
		if (__atomic_load_n(&ud_reattach_req, __ATOMIC_ACQUIRE) == 0) {
			break;
		}
		uint64_t deadline;
		clock_interval_to_deadline(10, NSEC_PER_MSEC, &deadline);
		if (assert_wait_deadline(&ud_reattach_wait_chan, THREAD_ABORTSAFE, deadline) == THREAD_WAITING) {
			thread_block(THREAD_CONTINUE_NULL);
		}
	}
	return 0;
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_usb_reattach, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_usb_reattach, "I",
    "SYS-08: write 1=soft-reattach, 2=+hsphy re-init, 3=+BCR reset; read returns count");

static int
sysctl_sweet_usb_state SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[256];
	if (!ud.dwc) {
		snprintf(buf, sizeof(buf), "off (controller not started, cold=%d)", ud_cold_boot ? 1 : 0);
	} else {
		uint32_t dsts = dwc_rd(DSTS);
		uint32_t dctl = dwc_rd(DCTL);
		uint32_t spd = dsts & 7u;
		uint32_t lnk = (dsts >> 18) & 0xfu;
		uint32_t hlt = (dsts & DSTS_DEVCTRLHLT) ? 1u : 0u;
		uint32_t run = (dctl & DCTL_RUN_STOP) ? 1u : 0u;
		snprintf(buf, sizeof(buf),
		    "cold=%d cfg=%d alt=%u up=%d tx_busy=%d dsts=0x%08x(spd=%s,lnk=%s,hlt=%u) "
		    "dctl=0x%08x(run=%u) rx=%llu tx=%llu rst=%llu rearm=%llu stuck=%llu "
		    "susp=%llu res=%llu reatt=%llu last=%s@0x%08x",
		    ud_cold_boot ? 1 : 0, ud.configured ? 1 : 0, (unsigned)ud.data_alt,
		    ud.data_up ? 1 : 0, ud.tx_busy ? 1 : 0, dsts, ud_speed_str(spd), ud_lnk_str(lnk), hlt,
		    dctl, run, ud.rx_frames, ud.tx_frames, ud_resets, ud_rearms, ud_stuck,
		    ud_suspends, ud_resumes, ud_reattach_count, ud_last_disc_reason, ud_last_disc_dsts);
	}
	return sysctl_io_string(req, buf, sizeof(buf), 0, NULL);
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_usb_state, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_usb_state, "A", "SYS-08: DWC3 link/controller state and disconnect diagnostics");

static void
ud_sleep_us_crit(unsigned us)
{
	uint64_t deadline;
	clock_interval_to_deadline(us, NSEC_PER_USEC, &deadline);
	if (assert_wait_deadline_with_leeway(&ud.sleep_chan, THREAD_UNINT, TIMEOUT_URGENCY_SYS_CRITICAL,
	    deadline, 0) == THREAD_WAITING) {
		thread_block(THREAD_CONTINUE_NULL);
	}
}

static uint64_t
ud_now_ms(void)
{
	uint64_t ns;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / NSEC_PER_MSEC;
}

static void
ud_irq(__unused void *arg)
{
	if (ud.dwc) {
		dwc_wr(GEVNTSIZ, (1u << 31) | UD_EVT_SIZE);
		__asm__ volatile ("dsb sy" ::: "memory");
	}
	os_atomic_inc(&ud_irqs, relaxed);
	thread_wakeup(&ud.sleep_chan);
}

static void
ud_sleep_irq_ms(unsigned ms)
{
	uint64_t deadline;
	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
	wait_result_t wr = assert_wait_deadline(&ud.sleep_chan, THREAD_UNINT, deadline);
	if (wr == THREAD_WAITING) {
		dwc_wr(GEVNTSIZ, UD_EVT_SIZE);
		__asm__ volatile ("dsb sy" ::: "memory");
		if ((dwc_rd(GEVNTCOUNT) & 0xffff) != 0) {
			dwc_wr(GEVNTSIZ, (1u << 31) | UD_EVT_SIZE);
			clear_wait(current_thread(), THREAD_AWAKENED);
			return;
		}
		thread_block(THREAD_CONTINUE_NULL);
	}
	dwc_wr(GEVNTSIZ, (1u << 31) | UD_EVT_SIZE);
}

static int
ud_epcmd(unsigned ep, uint32_t cmd, uint32_t p0, uint32_t p1, uint32_t p2)
{
	dwc_wr(DEPCMDPAR0(ep), p0);
	dwc_wr(DEPCMDPAR1(ep), p1);
	dwc_wr(DEPCMDPAR2(ep), p2);
	dwc_wr(DEPCMD(ep), cmd | DEPCMD_CMDACT);
	for (int i = 0; i < 1000; i++) {
		uint32_t v = dwc_rd(DEPCMD(ep));
		if (!(v & DEPCMD_CMDACT)) {
			uint32_t status = (v >> 12) & 0xf;
			if (status) {
				printf("SWEET USB: ep%u cmd 0x%x status %u\n", ep, cmd & 0xf, status);
				return -1;
			}
			if ((cmd & 0xf) == DEPCMD_STARTTRANSFER && ep < 6) {      /* 1045 */
				ud_rsc[ep] = (uint8_t)((v >> 16) & 0x7f);
				ud_xact[ep] = true;
			}
			return 0;
		}
		delay(1);
	}
	printf("SWEET USB: ep%u cmd 0x%x timeout\n", ep, cmd & 0xf);
	return -1;
}

/* One TRB (at DMA offset trb) on physical endpoint ep. */
static void
ud_start_trb(unsigned ep, uint32_t trb, uint32_t buf, uint32_t len, uint32_t ctl)
{
	volatile uint32_t *t = (volatile uint32_t *)(ud.dma + trb);
	uint64_t bpa = ud.dma_pa + buf;

	t[0] = (uint32_t)bpa;
	t[1] = (uint32_t)(bpa >> 32);
	t[2] = len;
	t[3] = ctl | TRB_HWO | TRB_LST | TRB_ISP_IMI | TRB_IOC;
	ud_sync(trb, 16);
	if (len) {
		ud_sync(buf, len);
	}
	uint64_t tpa = ud.dma_pa + trb;
	ud_epcmd(ep, DEPCMD_STARTTRANSFER, (uint32_t)(tpa >> 32), (uint32_t)tpa, 0);
}

static void
ud_start(unsigned ep, uint32_t buf, uint32_t len, uint32_t ctl)
{
	ud_start_trb(ep, ep ? UD_TRB_IN : UD_TRB_OUT, buf, len, ctl);
}

static void
ud_start_setup(void)
{
	ud.state = EP0_SETUP;
	ud_start(0, UD_SETUP, 8, TRBCTL_SETUP);
}

static void
ud_stall(void)
{
	ud_epcmd(0, DEPCMD_SETSTALL, 0, 0, 0);
	ud_start_setup();
}

/*
 * USB descriptors: a CDC-ECM (Ethernet) function, which Linux (cdc_ether)
 * and macOS drive without extra drivers. VID 0x1209 / PID 0x0001 =
 * pid.codes test ID, not a product.
 */
static const uint8_t ud_dev_desc[18] = {
	18, 1, 0x10, 0x02, 0x02, 0x00, 0x00, 64,        /* USB 2.10 (BOS capable), EP0 MPS 64 */
	0x09, 0x12, 0x01, 0x00, 0x00, 0x01, 1, 2, 3, 1,
};
static const uint8_t ud_dev_desc_ss[18] = {
	18, 1, 0x00, 0x03, 0x02, 0x00, 0x00, 9,         /* USB 3.00, EP0 MPS 2^9 = 512 */
	0x09, 0x12, 0x01, 0x00, 0x00, 0x01, 1, 2, 3, 1,
};
static const uint8_t ud_bos_desc[22] = {
	5, 0x0f, 22, 0, 2,                              /* BOS: total 22 bytes, 2 capabilities */
	7, 0x10, 0x02, 0x02, 0x00, 0x00, 0x00,          /* USB 2.0 Extension: LPM */
	10, 0x10, 0x03, 0x00, 0x0e, 0x00, 0x01, 0x0a, 0x20, 0x00, /* SuperSpeed Cap: FS/HS/SS, U1=10us, U2=32us */
};
static const uint8_t ud_cfg_desc[80] = {
	9, 2, 80, 0, 2, 1, 0, 0x80, 250,                /* config: 2 interfaces, 500 mA */
	9, 4, 0, 0, 1, 0x02, 0x06, 0x00, 0,             /* comm interface 0: CDC ECM, 1 endpoint */
	5, 0x24, 0x00, 0x10, 0x01,                      /* header, CDC 1.10 */
	5, 0x24, 0x06, 0, 1,                            /* union: control 0, data 1 */
	13, 0x24, 0x0f, 4, 0, 0, 0, 0, 0xea, 0x05, 0, 0, 0, /* ethernet: MAC string 4, max segment 1514 */
	7, 5, 0x82, 0x03, 16, 0, 9,                     /* ep 0x82 interrupt IN, 16 bytes, 2^(9-1) uframes */
	9, 4, 1, 0, 0, 0x0a, 0x00, 0x00, 0,             /* data interface 1 alt 0: no endpoints */
	9, 4, 1, 1, 2, 0x0a, 0x00, 0x00, 0,             /* data interface 1 alt 1: two bulk endpoints */
	7, 5, 0x81, 0x02, 0x00, 0x02, 0,                /* ep 0x81 bulk IN, 512 */
	7, 5, 0x01, 0x02, 0x00, 0x02, 0,                /* ep 0x01 bulk OUT, 512 */
};
static const uint8_t ud_cfg_desc_ss[98] = {
	9, 2, 98, 0, 2, 1, 0, 0x80, 112,                /* config: 2 interfaces, 896 mA (112 * 8 mA) */
	9, 4, 0, 0, 1, 0x02, 0x06, 0x00, 0,             /* comm interface 0: CDC ECM, 1 endpoint */
	5, 0x24, 0x00, 0x10, 0x01,                      /* header, CDC 1.10 */
	5, 0x24, 0x06, 0, 1,                            /* union: control 0, data 1 */
	13, 0x24, 0x0f, 4, 0, 0, 0, 0, 0xea, 0x05, 0, 0, 0, /* ethernet: MAC string 4, max segment 1514 */
	7, 5, 0x82, 0x03, 16, 0, 9,                     /* ep 0x82 interrupt IN, 16 bytes */
	6, 0x30, 0, 0, 16, 0,                           /* SS ep companion: maxBurst 0, bytesPerInterval 16 */
	9, 4, 1, 0, 0, 0x0a, 0x00, 0x00, 0,             /* data interface 1 alt 0: no endpoints */
	9, 4, 1, 1, 2, 0x0a, 0x00, 0x00, 0,             /* data interface 1 alt 1: two bulk endpoints */
	7, 5, 0x81, 0x02, 0x00, 0x04, 0,                /* ep 0x81 bulk IN, 1024 */
	6, 0x30, 3, 0, 0, 0,                            /* SS ep companion: maxBurst 3 (4 packets = 4 KiB) */
	7, 5, 0x01, 0x02, 0x00, 0x04, 0,                /* ep 0x01 bulk OUT, 1024 */
	6, 0x30, 3, 0, 0, 0,                            /* SS ep companion: maxBurst 3 (4 packets = 4 KiB) */
};
/* The host side's MAC (ECM iMACAddress); the phone's own is ..:02 */
static const char *const ud_strings[] = {
	NULL, "ios-sweet", "Sweet iOS (USB Ethernet)", "0001", "02005E77EE01",
};
static const uint8_t ud_phone_mac[ETHER_ADDR_LEN] = { 0x02, 0x00, 0x5e, 0x77, 0xee, 0x02 };

static uint32_t
ud_string(unsigned idx, uint8_t *out)
{
	if (idx == 0) {
		out[0] = 4; out[1] = 3; out[2] = 0x09; out[3] = 0x04;   /* en-US */
		return 4;
	}
	if (idx >= sizeof(ud_strings) / sizeof(ud_strings[0])) {
		return 0;
	}
	const char *str = ud_strings[idx];
	uint32_t n = 2;
	for (; *str && n < 126; str++) {
		out[n++] = (uint8_t)*str;
		out[n++] = 0;
	}
	out[0] = (uint8_t)n;
	out[1] = 3;
	return n;
}

static void ud_rx_arm(void);
static void ud_tx_kick_locked(void);
static void ud_link_event(bool up);

/* NETWORK_CONNECTION notification: the host brings its link up on it. */
static void
ud_notify_connected(void)
{
	uint8_t *n = (uint8_t *)(ud.dma + UD_NOTIFY);
	n[0] = 0xa1; n[1] = 0x00;       /* NETWORK_CONNECTION */
	n[2] = 1; n[3] = 0;             /* connected */
	n[4] = 0; n[5] = 0;             /* interface 0 */
	n[6] = 0; n[7] = 0;
	ud_start_trb(EP_INT, UD_TRB_INT, UD_NOTIFY, 8, TRBCTL_NORMAL);
}

/* SET_CONFIGURATION(1): bulk IN/OUT and the interrupt endpoint. */
static void
ud_configure(void)
{
	if (ud.configured) {
		return;
	}
	uint32_t bulk_mps = ud.is_ss ? 1024u : 512u;
	uint32_t bulk_burst = ud.is_ss ? (3u << 22) : 0u;
	if (ud_epcmd(0, DEPCMD_DEPSTARTCFG | (2u << 16), 0, 0, 0) ||
	    ud_epcmd(EP_RX, DEPCMD_SETEPCONFIG, (2u << 1) | (bulk_mps << 3) | bulk_burst,
	    (1u << 8) | (1u << 9) | ((uint32_t)EP_RX << 25), 0) ||
	    ud_epcmd(EP_RX, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0) ||
	    ud_epcmd(EP_TX, DEPCMD_SETEPCONFIG, (2u << 1) | (bulk_mps << 3) | (1u << 17) | bulk_burst, (1u << 8) | ((uint32_t)EP_TX << 25), 0) ||
	    ud_epcmd(EP_TX, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0) ||
	    ud_epcmd(EP_INT, DEPCMD_SETEPCONFIG, (3u << 1) | (16u << 3) | (2u << 17),
	    (1u << 8) | (8u << 16) | ((uint32_t)EP_INT << 25), 0) ||
	    ud_epcmd(EP_INT, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0)) {
		printf("SWEET USB: data endpoints setup failed\n");
		return;
	}
	dwc_wr(DALEPENA, dwc_rd(DALEPENA) | (1u << EP_RX) | (1u << EP_TX) | (1u << EP_INT));
	lck_mtx_lock(ud.lock);
	ud.configured = true;
	lck_mtx_unlock(ud.lock);
	ud.data_up = false;
	ud_rx_arm();
	if (ud_cfg_count++ > 0) {
		ud_rearms++;
		printf("SWEET USB: ECM endpoints configured again (rearms %llu)\n", ud_rearms);
	} else {
		printf("SWEET USB: ECM endpoints configured\n");
	}
}

/*
 * 1045: End Transfer (ForceRM, no IOC: poll CMDACT, then 100 us as Linux dwc3 does) on the data endpoints
 * that have one, TX idle, queued frames freed. ud.lock held (ud_if_output starts TX under it).
 */
static unsigned
ud_eps_stop_locked(unsigned *ended)
{
	static const unsigned eps[3] = { EP_RX, EP_TX, EP_INT };
	unsigned n = 0, dropped = 0;
	for (int i = 0; i < 3; i++) {
		unsigned ep = eps[i];
		if (ud_xact[ep]) {
			(void)ud_epcmd(ep, DEPCMD_ENDTRANSFER | DEPCMD_FORCERM | ((uint32_t)ud_rsc[ep] << 16), 0, 0, 0);
			ud_xact[ep] = false;
			n |= 1u << i;
		}
	}
	if (n) {
		delay(100);
	}
	ud.tx_busy = false;
	while (ud.txq_count > 0) {
		mbuf_freem(ud.txq[ud.txq_head]);
		ud.txq[ud.txq_head] = NULL;
		ud.txq_head = (ud.txq_head + 1) % UD_TXQ_MAX;
		ud.txq_count--;
		dropped++;
	}
	ud.txq_head = 0;
	*ended = n;
	return dropped;
}

/* 1045: the data endpoints down (bus reset/disconnect, SET_CONFIGURATION, re-setup). */
static void
ud_data_down(const char *why, bool link_off)
{
	unsigned ended = 0;
	lck_mtx_lock(ud.lock);
	bool was = ud.configured;
	ud.configured = false;
	ud.data_up = false;
	unsigned dropped = ud_eps_stop_locked(&ended);
	lck_mtx_unlock(ud.lock);
	dwc_wr(DALEPENA, dwc_rd(DALEPENA) & ~((1u << EP_RX) | (1u << EP_TX) | (1u << EP_INT)));
	if (was && link_off) {
		ud_link_event(false);
	}
	printf("SWEET USB: data endpoints down (%s): was configured %d, ended rx %u tx %u int %u, dropped %u tx frames; resets %llu rearms %llu stuck %llu\n",
	    why, was, ended & 1, (ended >> 1) & 1, (ended >> 2) & 1, dropped, ud_resets, ud_rearms, ud_stuck);
}

/* 1045: data interface up again (alt 1 after it had been up, or the watchdog): fresh endpoints, RX armed. */
static void
ud_data_rearm(const char *why)
{
	ud_data_down(why, false);
	ud_configure();
	if (ud.configured && ud.data_alt == 1) {
		ud_notify_connected();
		ud.data_up = true;
	}
}

static void
ud_setup(void)
{
	const uint8_t *st = (const uint8_t *)(ud.dma + UD_SETUP);
	uint8_t *data = (uint8_t *)(ud.dma + UD_DATA);
	uint8_t type = st[0], req = st[1];
	uint16_t value = (uint16_t)(st[2] | st[3] << 8);
	uint16_t index = (uint16_t)(st[4] | st[5] << 8);
	uint16_t length = (uint16_t)(st[6] | st[7] << 8);
	uint32_t n = 0;
	bool ok = true;

	printf("SWEET USB: setup %02x %02x %04x %04x len %u\n", type, req, value, index, length);
	ud.data_in = (type & 0x80) != 0;
	if ((type & 0x60) == 0x20) {    /* class request (e.g. SET_ETHERNET_PACKET_FILTER) */
		ok = (length == 0);
	} else if ((type & 0x60) != 0) {
		ok = false;
	} else if (req == 6) {          /* GET_DESCRIPTOR */
		switch (value >> 8) {
		case 1:
			if (ud.is_ss) {
				memcpy(data, ud_dev_desc_ss, sizeof(ud_dev_desc_ss));
				n = sizeof(ud_dev_desc_ss);
			} else {
				memcpy(data, ud_dev_desc, sizeof(ud_dev_desc));
				n = sizeof(ud_dev_desc);
			}
			break;
		case 2:
			if (ud.is_ss) {
				memcpy(data, ud_cfg_desc_ss, sizeof(ud_cfg_desc_ss));
				n = sizeof(ud_cfg_desc_ss);
			} else {
				memcpy(data, ud_cfg_desc, sizeof(ud_cfg_desc));
				n = sizeof(ud_cfg_desc);
			}
			break;
		case 3: n = ud_string(value & 0xff, data); ok = n != 0; break;
		case 15: memcpy(data, ud_bos_desc, sizeof(ud_bos_desc)); n = sizeof(ud_bos_desc); break;
		default: ok = false; break;
		}
	} else if (req == 5) {          /* SET_ADDRESS: takes effect now (DWC3 handles the timing) */
		uint32_t dcfg = dwc_rd(DCFG) & ~(0x7fu << 3);
		dwc_wr(DCFG, dcfg | ((uint32_t)(value & 0x7f) << 3));
		printf("SWEET USB: address %u\n", value & 0x7f);
	} else if (req == 9) {          /* SET_CONFIGURATION */
		if (ud_recover && ud.configured) {
			ud_data_down("set configuration", true);        /* 1045: endpoints from scratch */
		}
		if (ud_recover) {
			ud.data_alt = 0;
		}
		if (value == 1) {
			ud_configure();
		}
		printf("SWEET USB: configured (%u)\n", value);
	} else if (req == 8) {          /* GET_CONFIGURATION */
		data[0] = ud.configured ? 1 : 0; n = 1;
	} else if (req == 0) {          /* GET_STATUS */
		data[0] = 0; data[1] = 0; n = 2;
	} else if (req == 11) {         /* SET_INTERFACE */
		if (index == 1) {
			ud.data_alt = (uint8_t)value;
			if (value == 1 && ud.configured && ud_recover && (ud.data_up || ud_xact[EP_INT])) {
				/* 1045: the host reset its toggles (alt 1 again): endpoints from scratch */
				ud_data_rearm("set interface alt 1 again");
				ud_link_event(true);
			} else if (value == 1 && ud.configured) {
				ud_notify_connected();
				ud.data_up = true;
				ud_link_event(true);
			}
		}
	} else if (req == 10) {         /* GET_INTERFACE */
		data[0] = index == 1 ? ud.data_alt : 0; n = 1;
	} else if (req == 1 || req == 3) { /* CLEAR/SET_FEATURE (halt, remote wakeup, U1/U2) */
	} else if (req == 48 || req == 49) { /* USB 3.0 SET_SEL (0x30) / SET_ISOCH_DELAY (0x31) */
	} else {
		ok = false;
	}
	if (!ok) {
		ud_stall();
		return;
	}
	if (length == 0) {
		ud.state = EP0_WAIT_STATUS2;    /* status stage on XferNotReady */
		return;
	}
	ud.state = EP0_DATA;
	if (ud.data_in) {
		if (n > length) {
			n = length;
		}
		ud_start(1, UD_DATA, n, TRBCTL_DATA);
	} else {
		/* DWC3 requires EP0 OUT TRB length to be a multiple of EP0 MPS (512 at SS, 64 at HS). */
		ud_start(0, UD_DATA, ud.is_ss ? 512u : 64u, TRBCTL_DATA);
	}
}

/* ---- network interface (ue0) ---- */

static void
ud_rx_arm(void)
{
	if (ud_rxring && ud_rxb_va != 0) {
		for (unsigned i = 0; i < UD_RXB_SLOTS; i++) {
			volatile uint32_t *t = (volatile uint32_t *)(ud_rxb_va + 16u * i);
			uint64_t bpa = ud_rxb_pa + UD_RXB_BUF(i);
			t[0] = (uint32_t)bpa;
			t[1] = (uint32_t)(bpa >> 32);
			t[2] = UD_FRAME_MAX;
			t[3] = TRBCTL_NORMAL | TRB_HWO | TRB_ISP_IMI | TRB_IOC;
		}
		/* Link TRB wraps ring back to slot 0 in hardware. */
		volatile uint32_t *lt = (volatile uint32_t *)(ud_rxb_va + 16u * UD_RXB_SLOTS);
		lt[0] = (uint32_t)ud_rxb_pa;
		lt[1] = (uint32_t)(ud_rxb_pa >> 32);
		lt[2] = 0;
		lt[3] = TRBCTL_LINK | TRB_HWO;
		flush_dcache64((addr64_t)ud_rxb_pa, 16u * (UD_RXB_SLOTS + 1u), TRUE);
		ud_rx_head = 0;
		ud_rx_ring_active = true;
		ud_epcmd(EP_RX, DEPCMD_STARTTRANSFER, (uint32_t)(ud_rxb_pa >> 32), (uint32_t)ud_rxb_pa, 0);
		return;
	}
	ud_rx_ring_active = false;
	ud_start_trb(EP_RX, UD_TRB_RX, UD_RX, UD_FRAME_MAX, TRBCTL_NORMAL);
}

/* The first frames each way, for link debugging (boot-arg sweetusbframes=N, default 40). */
static int ud_frame_log = -1;

static void
ud_log_frame(const char *dir, const uint8_t *f, uint32_t len)
{
	if (ud_frame_log < 0) {
		ud_frame_log = 40;
		PE_parse_boot_argn("sweetusbframes", &ud_frame_log, sizeof(ud_frame_log));
	}
	if (len < 14) {
		return;
	}
	if (len >= 42 && f[12] == 0x08 && f[13] == 0x06) {
		/* ARP: always, in full (opcode, sender MAC/IP, target MAC/IP) */
		printf("SWEET ARP %s op %u sha %02x:%02x:%02x:%02x:%02x:%02x spa %u.%u.%u.%u tha %02x:%02x:%02x:%02x:%02x:%02x tpa %u.%u.%u.%u (eth dst %02x:..:%02x)\n",
		    dir, f[21], f[22], f[23], f[24], f[25], f[26], f[27], f[28], f[29], f[30], f[31],
		    f[32], f[33], f[34], f[35], f[36], f[37], f[38], f[39], f[40], f[41], f[0], f[5]);
		return;
	}
	if (ud_frame_log <= 0) {
		return;
	}
	ud_frame_log--;
	printf("SWEET FRAME %s len %u dst %02x:%02x:%02x:%02x:%02x:%02x src %02x:%02x:%02x:%02x:%02x:%02x type %02x%02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
	    dir, len, f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8], f[9], f[10], f[11], f[12], f[13],
	    len > 14 ? f[14] : 0, len > 15 ? f[15] : 0, len > 20 ? f[20] : 0, len > 21 ? f[21] : 0,
	    len > 38 ? f[38] : 0, len > 39 ? f[39] : 0, len > 40 ? f[40] : 0, len > 41 ? f[41] : 0);
}

static void
ud_rx_deliver(const uint8_t *buf, uint32_t len)
{
	ud_log_frame("rx", buf, len);
	if (ud.ifp != NULL && len >= ETHER_HDR_LEN && len <= ETHER_MAX_LEN) {
		/*
		 * One mbuf with a 2 KiB cluster holds any frame. (mbuf_allocpacket
		 * may return a first mbuf of length 0: stripping the header from
		 * it panicked "Failed mbuf validity check: len -14".)
		 */
		mbuf_t m = NULL;
		if (mbuf_gethdr(MBUF_DONTWAIT, MBUF_TYPE_DATA, &m) == 0 &&
		    mbuf_mclget(MBUF_DONTWAIT, MBUF_TYPE_DATA, &m) == 0 &&
		    (mbuf_flags(m) & MBUF_EXT) && mbuf_maxlen(m) >= len) {
			struct ifnet_stat_increment_param stats = {};
			memcpy(mbuf_data(m), buf, len);
			mbuf_setlen(m, len);
			mbuf_pkthdr_setlen(m, len);
			void *frame_header = mbuf_data(m);
			mbuf_pkthdr_setrcvif(m, ud.ifp);
			mbuf_pkthdr_setheader(m, frame_header);
			mbuf_pkthdr_adjustlen(m, -ETHER_HDR_LEN);
			(void)mbuf_setdata(m, (char *)mbuf_data(m) + ETHER_HDR_LEN, mbuf_len(m) - ETHER_HDR_LEN);
			stats.packets_in = 1;
			stats.bytes_in = len;
			ud.rx_frames++;
			ifnet_input(ud.ifp, m, &stats);
		} else if (m != NULL) {
			mbuf_freem(m);
		}
	}
}

static void
ud_rx_done(void)
{
	volatile uint32_t *t = (volatile uint32_t *)(ud.dma + UD_TRB_RX);
	ud_sync(UD_TRB_RX, 16);
	uint32_t len = UD_FRAME_MAX - (t[2] & 0xffffff);
	ud_sync(UD_RX, UD_FRAME_MAX);
	ud_rx_deliver((const uint8_t *)(ud.dma + UD_RX), len);
	ud_rx_arm();
}

static void
ud_rx_ring_drain(void)
{
	unsigned drained = 0;
	while (drained < UD_RXB_SLOTS) {
		unsigned idx = ud_rx_head;
		uint64_t tpa = ud_rxb_pa + 16u * idx;
		volatile uint32_t *t = (volatile uint32_t *)(ud_rxb_va + 16u * idx);
		ud_sync_any(tpa, 16);
		if (t[3] & TRB_HWO) {
			break;
		}
		uint32_t len = UD_FRAME_MAX - (t[2] & 0xffffff);
		uint64_t bpa = ud_rxb_pa + UD_RXB_BUF(idx);
		ud_sync_any(bpa, UD_FRAME_MAX);
		ud_rx_deliver((const uint8_t *)(ud_rxb_va + UD_RXB_BUF(idx)), len);
		/* Re-arm this slot for the next packet. */
		t[2] = UD_FRAME_MAX;
		t[3] = TRBCTL_NORMAL | TRB_HWO | TRB_ISP_IMI | TRB_IOC;
		flush_dcache64((addr64_t)tpa, 16, TRUE);
		ud_rx_head = (idx + 1u) % UD_RXB_SLOTS;
		drained++;
	}
	if (drained > 0 && ud_xact[EP_RX] && ud.configured) {
		(void)ud_epcmd(EP_RX, DEPCMD_UPDATETRANSFER | ((uint32_t)ud_rsc[EP_RX] << 16), 0, 0, 0);
	}
}

/* Copy one queued frame to fr (2 KiB), with the fix-ups below; frees m. 0 = dropped. */
static uint32_t
ud_tx_fill(mbuf_t m, uint8_t *fr)
{
	size_t len = mbuf_pkthdr_len(m);
	if (len > ETHER_MAX_LEN - ETHER_CRC_LEN) {
		mbuf_freem(m);
		return 0;
	}
	mbuf_copydata(m, 0, len, (void *)fr);
	mbuf_freem(m);
	ud_log_frame("tx", fr, (uint32_t)len);
	/*
	 * ARP replies go to the Ethernet broadcast address: macOS's ECM
	 * driver shows the host as 02:00:5e:77:ee:01 (our iMACAddress) on
	 * the wire, but en17's own lladdr is 02:00:00:00:00:00, and its
	 * ARP drops replies unicast to ..:01, so 192.168.7.2 never
	 * resolved (frames carrying IP are accepted either way).
	 */
	if (len >= 42 && fr[12] == 0x08 && fr[13] == 0x06 && fr[20] == 0 && fr[21] == 2) {
		memset(fr, 0xff, ETHER_ADDR_LEN);
	}
	/* Pad to the Ethernet minimum (60 bytes without FCS), as a MAC
	 * would: macOS drops shorter frames, e.g. our 42-byte ARP replies,
	 * so the Mac never resolved 192.168.7.2. */
	while (len < 60) {
		fr[len++] = 0;
	}
	/* A frame of a multiple of 512 bytes would need a zero-length
	 * packet to end it; one pad byte does the same (IP ignores it). */
	if ((len % 512) == 0) {
		fr[len++] = 0;
	}
	return (uint32_t)len;
}

/* 1034: up to ud_txbatch queued frames in one bulk IN transfer, one TRB per frame. ud.lock held, TX idle. */
static void
ud_tx_kick_batch_locked(unsigned max)
{
	volatile uint32_t *t = NULL;
	unsigned k = 0;

	while (k < max && ud.txq_count > 0) {
		mbuf_t m = ud.txq[ud.txq_head];
		ud.txq_head = (ud.txq_head + 1) % UD_TXQ_MAX;
		ud.txq_count--;
		uint32_t len = ud_tx_fill(m, (uint8_t *)(ud_txb_va + UD_TXB_BUF(k)));
		if (len == 0) {
			continue;
		}
		flush_dcache64((addr64_t)(ud_txb_pa + UD_TXB_BUF(k)), len, TRUE);
		uint64_t bpa = ud_txb_pa + UD_TXB_BUF(k);
		t = (volatile uint32_t *)(ud_txb_va + 16u * k);
		t[0] = (uint32_t)bpa;
		t[1] = (uint32_t)(bpa >> 32);
		t[2] = len;
		t[3] = TRBCTL_NORMAL | TRB_HWO;         /* no CHN: its own short packet ends each frame */
		k++;
	}
	if (k == 0) {
		return;
	}
	t[3] |= TRB_LST | TRB_ISP_IMI | TRB_IOC;        /* one XferComplete for the batch */
	flush_dcache64((addr64_t)ud_txb_pa, 16u * k, TRUE);
	ud.tx_busy = true;
	ud.tx_frames += k;
	ud_tx_xfers++;
	ud_tx_trb = ud_txb_va;
	ud_tx_trb_pa = ud_txb_pa;
	if (ud_epcmd(EP_TX, DEPCMD_STARTTRANSFER, (uint32_t)(ud_txb_pa >> 32), (uint32_t)ud_txb_pa, 0) != 0) {
		ud.tx_busy = false;     /* no transfer started: no completion will come (ud_epcmd logged it) */
		ud_tx_drops += k;
	}
}

/* Start the next queued frame if the IN endpoint is idle. ud.lock held. */
static void
ud_tx_kick_locked(void)
{
	unsigned batch = (unsigned)ud_txbatch;
	if (batch >= 2 && ud_txb_va != 0) {
		if (!ud.tx_busy && ud.txq_count > 0 && ud.configured) {
			ud_tx_kick_batch_locked(batch > UD_TXB_MAX ? UD_TXB_MAX : batch);
		}
		return;
	}
	while (!ud.tx_busy && ud.txq_count > 0 && ud.configured) {
		mbuf_t m = ud.txq[ud.txq_head];
		ud.txq_head = (ud.txq_head + 1) % UD_TXQ_MAX;
		ud.txq_count--;
		uint32_t len = ud_tx_fill(m, (uint8_t *)(ud.dma + UD_TX));
		if (len == 0) {
			continue;
		}
		ud.tx_busy = true;
		ud.tx_frames++;
		ud_tx_xfers++;
		ud_tx_trb = ud.dma + UD_TRB_TX;
		ud_tx_trb_pa = ud.dma_pa + UD_TRB_TX;
		ud_start_trb(EP_TX, UD_TRB_TX, UD_TX, len, TRBCTL_NORMAL);
	}
}

static errno_t ud_if_output(ifnet_t ifp, mbuf_t m);

/*
 * 1313 (stall-det): NETLOG. Every klog line as UDP 192.168.7.2:6666 -> 192.168.7.1:6666 (host MAC
 * 02:00:5e:77:ee:01, the ECM iMACAddress), built here, without the IP stack, userland or the files server.
 *   normal path: ud_netlog_thread (50 ms) reads the klog ring (sweet_log_copy) from the shared position nl_pos and
 *     queues frames as mbufs on ue0's own TX ring (ud_if_output); drops when the ring is half full or no link.
 *   polled path: sweet_netlog_polled(), for the stall detector's dumps and the WDT bark handler (interrupt
 *     context, interrupts off): waits up to 5 ms for the IN endpoint's TRBs to be done, writes one frame into a
 *     spare DMA page (ud.dma + 0x3000), starts it with its own StartTransfer and polls the TRB for up to 5 ms,
 *     like KDP's polled ethernet. No lock, no printf; a busy or absent link drops (counted). The completion event
 *     reaches ud_thread later and is handled as any TX completion.
 * kern.sweet_netlog: 1 (default) every line, 2 only "SWEET STALL" lines (dumps, bark), 0 off.
 * kern.sweet_netlog_stats: counters. Host: tools-claude/netlog-rx.py.
 */
extern uint32_t sweet_log_copy(uint64_t *pos, char *out, uint32_t max);    /* sweet_ufs.c */
extern uint64_t sweet_log_position(void);
#define UD_NL_TRB       0x3000u
#define UD_NL_BUF       0x3100u
#define NL_PORT         6666
#define NL_PAYLOAD      1400u
int sweet_netlog = 1;
static uint64_t nl_pos;
static uint16_t nl_ipid;
static uint64_t nl_frames, nl_polled, nl_drops, nl_pdrops, nl_bytes;
static const uint8_t nl_host_mac[ETHER_ADDR_LEN] = { 0x02, 0x00, 0x5e, 0x77, 0xee, 0x01 };

/* Ethernet + IPv4 + UDP around pl[0..n) into fr; returns the frame length (padded as ud_tx_fill does) */
static uint32_t
nl_frame(uint8_t *fr, const char *pl, uint32_t n)
{
	memcpy(fr, nl_host_mac, 6);
	memcpy(fr + 6, ud_phone_mac, 6);
	fr[12] = 0x08;
	fr[13] = 0x00;
	uint8_t *ip = fr + 14;
	uint32_t iplen = 20 + 8 + n;
	uint16_t id = nl_ipid++;
	ip[0] = 0x45; ip[1] = 0; ip[2] = (uint8_t)(iplen >> 8); ip[3] = (uint8_t)iplen;
	ip[4] = (uint8_t)(id >> 8); ip[5] = (uint8_t)id; ip[6] = 0x40; ip[7] = 0;     /* DF */
	ip[8] = 64; ip[9] = 17; ip[10] = 0; ip[11] = 0;
	ip[12] = 192; ip[13] = 168; ip[14] = 7; ip[15] = 2;
	ip[16] = 192; ip[17] = 168; ip[18] = 7; ip[19] = 1;
	uint32_t sum = 0;
	for (int i = 0; i < 20; i += 2) {
		sum += (uint32_t)(ip[i] << 8 | ip[i + 1]);
	}
	while (sum >> 16) {
		sum = (sum & 0xffff) + (sum >> 16);
	}
	sum = ~sum & 0xffff;
	ip[10] = (uint8_t)(sum >> 8);
	ip[11] = (uint8_t)sum;
	uint8_t *u = ip + 20;
	u[0] = NL_PORT >> 8; u[1] = NL_PORT & 0xff; u[2] = NL_PORT >> 8; u[3] = NL_PORT & 0xff;
	u[4] = (uint8_t)((8 + n) >> 8); u[5] = (uint8_t)(8 + n); u[6] = 0; u[7] = 0;     /* no UDP checksum (IPv4) */
	memcpy(u + 8, pl, n);
	uint32_t len = 14 + iplen;
	while (len < 60) {
		fr[len++] = 0;
	}
	if ((len % 512) == 0) {
		fr[len++] = 0;
	}
	return len;
}

/*
 * Take whole lines from buf[0..n) into out (at most NL_PAYLOAD bytes; mode 2: only SWEET STALL lines).
 * Returns the bytes of buf consumed (complete lines only, or a cut of one line longer than NL_PAYLOAD).
 */
static uint32_t
nl_pack(const char *buf, uint32_t n, char *out, uint32_t *outn, int mode)
{
	uint32_t used = 0, o = 0;
	while (used < n) {
		uint32_t e = used;
		while (e < n && buf[e] != '\n') {
			e++;
		}
		if (e >= n) {
			if (n - used >= NL_PAYLOAD && o == 0) {
				e = used + NL_PAYLOAD - 1;      /* a giant line: send a cut */
			} else {
				break;                  /* partial line: wait for its end */
			}
		}
		uint32_t ll = e - used + 1;
		bool want = mode != 2;
		if (!want) {
			for (uint32_t i = used; i + 11 <= e; i++) {
				if (buf[i] == 'S' && memcmp(buf + i, "SWEET STALL", 11) == 0) {
					want = true;
					break;
				}
			}
		}
		if (want) {
			if (o + ll > NL_PAYLOAD) {
				break;
			}
			memcpy(out + o, buf + used, ll);
			o += ll;
		}
		used += ll;
	}
	*outn = o;
	return used;
}

static bool
nl_link_up(void)
{
	return ud.dma != 0 && ud.ifp != NULL && ud.configured && ud.data_alt == 1;
}

static void
ud_netlog_thread(void *arg __unused, wait_result_t wr __unused)
{
	static char buf[8192], pl[NL_PAYLOAD], fr[UD_FRAME_MAX];
	uint64_t total = sweet_log_position();
	nl_pos = total > (256u << 10) ? total - (256u << 10) : 0;    /* the boot so far (at most 256 KB) */
	for (;;) {
		ud_sleep_ms((sweet_netlog != 0 && nl_link_up()) ? 50 : 500);
		int mode = sweet_netlog;
		if (mode == 0) {
			nl_pos = sweet_log_position();
			continue;
		}
		if (!nl_link_up()) {
			continue;
		}
		for (int k = 0; k < 16 && ud.txq_count < UD_TXQ / 2; k++) {
			uint64_t pos = os_atomic_load(&nl_pos, relaxed), p = pos;
			uint32_t n = sweet_log_copy(&p, buf, sizeof(buf));
			uint64_t base = p - n;          /* sweet_log_copy skips ahead when we fell a ring behind */
			if (n == 0) {
				break;
			}
			uint32_t on = 0, used = nl_pack(buf, n, pl, &on, mode);
			if (used == 0) {
				break;
			}
			if (on > 0) {
				uint32_t len = nl_frame((uint8_t *)fr, pl, on);
				mbuf_t m = NULL;
				if (mbuf_allocpacket(MBUF_DONTWAIT, len, NULL, &m) != 0 || m == NULL) {
					nl_drops++;
					break;
				}
				if (mbuf_copyback(m, 0, len, fr, MBUF_DONTWAIT) != 0) {
					mbuf_freem(m);
					nl_drops++;
					break;
				}
				mbuf_pkthdr_setlen(m, len);
				uint64_t d0 = ud_tx_drops;
				(void)ud_if_output(ud.ifp, m);
				if (ud_tx_drops != d0) {
					nl_drops++;
				} else {
					nl_frames++;
					nl_bytes += on;
				}
			}
			(void)os_atomic_cmpxchg(&nl_pos, pos, base + used, relaxed);
		}
	}
}

/* any TRB of the IN endpoint still owned by the controller */
static bool
nl_tx_hw_busy(void)
{
	if (!ud_xact[EP_TX]) {
		return false;
	}
	if (ud_txb_va != 0) {
		flush_dcache64((addr64_t)ud_txb_pa, 16u * UD_TXB_MAX, TRUE);
		for (unsigned k = 0; k < UD_TXB_MAX; k++) {
			if (*(volatile uint32_t *)(ud_txb_va + 16u * k + 12) & TRB_HWO) {
				return true;
			}
		}
	}
	ud_sync(UD_TRB_TX, 16);
	ud_sync(UD_NL_TRB, 16);
	return ((*(volatile uint32_t *)(ud.dma + UD_TRB_TX + 12)) & TRB_HWO) ||
	       ((*(volatile uint32_t *)(ud.dma + UD_NL_TRB + 12)) & TRB_HWO);
}

static bool
nl_send_polled(const char *pl, uint32_t n)
{
	uint64_t t0 = mach_absolute_time(), lim;
	nanoseconds_to_absolutetime(5 * NSEC_PER_MSEC, &lim);
	while (nl_tx_hw_busy()) {
		if (mach_absolute_time() - t0 > lim) {
			return false;
		}
		delay(20);
	}
	uint8_t *fr = (uint8_t *)(ud.dma + UD_NL_BUF);
	uint32_t len = nl_frame(fr, pl, n);
	volatile uint32_t *t = (volatile uint32_t *)(ud.dma + UD_NL_TRB);
	uint64_t bpa = ud.dma_pa + UD_NL_BUF, tpa = ud.dma_pa + UD_NL_TRB;
	t[0] = (uint32_t)bpa;
	t[1] = (uint32_t)(bpa >> 32);
	t[2] = len;
	t[3] = TRBCTL_NORMAL | TRB_HWO | TRB_LST | TRB_ISP_IMI | TRB_IOC;
	ud_sync(UD_NL_BUF, len);
	ud_sync(UD_NL_TRB, 16);
	/* StartTransfer, as ud_epcmd but without printf (interrupt context) */
	dwc_wr(DEPCMDPAR0(EP_TX), (uint32_t)(tpa >> 32));
	dwc_wr(DEPCMDPAR1(EP_TX), (uint32_t)tpa);
	dwc_wr(DEPCMDPAR2(EP_TX), 0);
	dwc_wr(DEPCMD(EP_TX), DEPCMD_STARTTRANSFER | DEPCMD_CMDACT);
	uint32_t v = DEPCMD_CMDACT;
	for (int i = 0; i < 1000 && (v & DEPCMD_CMDACT); i++) {
		v = dwc_rd(DEPCMD(EP_TX));
		if (v & DEPCMD_CMDACT) {
			delay(1);
		}
	}
	if ((v & DEPCMD_CMDACT) || ((v >> 12) & 0xf)) {
		return false;
	}
	ud_rsc[EP_TX] = (uint8_t)((v >> 16) & 0x7f);
	ud_xact[EP_TX] = true;
	ud_tx_trb = ud.dma + UD_NL_TRB;
	ud_tx_trb_pa = tpa;
	ud.tx_busy = true;              /* its XferComplete (ud_thread) clears it and kicks the queue */
	t0 = mach_absolute_time();
	for (;;) {
		ud_sync(UD_NL_TRB, 16);
		if (!(t[3] & TRB_HWO)) {
			return true;
		}
		if (mach_absolute_time() - t0 > lim) {
			return false;           /* host not reading: ud_thread's 1045 watchdog recovers the endpoint */
		}
		delay(20);
	}
}

/* polled flush of the klog from nl_pos (at most the last 64 KB) to its end; any context, never blocks */
void sweet_netlog_polled(void);
void
sweet_netlog_polled(void)
{
	static char buf[4096], pl[NL_PAYLOAD];
	int mode = sweet_netlog;
	if (mode == 0 || !nl_link_up()) {
		nl_pdrops++;
		return;
	}
	uint64_t end = sweet_log_position(), pos = os_atomic_load(&nl_pos, relaxed);
	if (end - pos > (64u << 10)) {
		pos = end - (64u << 10);
	}
	for (int guard = 0; guard < 256 && pos < end; guard++) {
		uint64_t p = pos;
		uint32_t n = sweet_log_copy(&p, buf, sizeof(buf));
		uint64_t base = p - n;
		if (n == 0) {
			break;
		}
		uint32_t on = 0, used = nl_pack(buf, n, pl, &on, mode);
		if (used == 0) {
			break;
		}
		if (on > 0) {
			if (nl_send_polled(pl, on)) {
				nl_polled++;
				nl_bytes += on;
			} else {
				nl_pdrops++;
				break;
			}
		}
		pos = base + used;
		uint64_t cur = os_atomic_load(&nl_pos, relaxed);
		if (pos > cur) {
			(void)os_atomic_cmpxchg(&nl_pos, cur, pos, relaxed);
		}
	}
}

/* 1327: called from panic() before PEHaltRestart resets the SoC */
void sweet_netlog_panic_flush(void);
void
sweet_netlog_panic_flush(void)
{
	static volatile uint32_t nl_panic_flushed;

	sweet_netlog = 1;
	sweet_netlog_polled();
	delay(nl_panic_flushed++ == 0 ? 25000 : 5000);
}

static int
sysctl_sweet_netlog SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = sysctl_io_number(req, sweet_netlog, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value < 0 || value > 2) {
		return EINVAL;
	}
	sweet_netlog = value;
	return 0;
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_netlog, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, sysctl_sweet_netlog, "I",
    "redfin 1313: klog as UDP to 192.168.7.1:6666 from the kernel: 1 every line (default), 2 only SWEET STALL lines, 0 off");

static int
sysctl_sweet_netlog_stats SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char t[200];
	int n = snprintf(t, sizeof(t), "mode %d | frames %llu polled %llu | drops %llu polled drops %llu | bytes %llu | pos %llu of %llu",
	    sweet_netlog, nl_frames, nl_polled, nl_drops, nl_pdrops, nl_bytes, nl_pos, sweet_log_position());
	return SYSCTL_OUT(req, t, (size_t)MIN(n, (int)sizeof(t) - 1) + 1);
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_netlog_stats, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0,
    sysctl_sweet_netlog_stats, "A", "redfin 1313: netlog counters");

static errno_t
ud_if_output(ifnet_t ifp, mbuf_t m)
{
	lck_mtx_lock(ud.lock);
	unsigned cap = (ud_txbatch >= 2 && ud_txb_va != 0) ? UD_TXQ_MAX : UD_TXQ;
	if (ud.txq_count >= cap || !ud.configured) {
		if (ud.configured) {
			ud_tx_drops++;
		}
		lck_mtx_unlock(ud.lock);
		mbuf_freem(m);
		ifnet_stat_increment_out(ifp, 0, 0, 1);
		return 0;
	}
	ifnet_stat_increment_out(ifp, 1, mbuf_pkthdr_len(m), 0);
	ud.txq[(ud.txq_head + ud.txq_count) % UD_TXQ_MAX] = m;
	ud.txq_count++;
	ud_tx_kick_locked();
	lck_mtx_unlock(ud.lock);
	return 0;
}

/*
 * Link state for configd (KernelEventMonitor reads SIOCGIFMEDIA and the
 * KEV_DL_LINK_ON/OFF events; IPMonitor does not route through a service
 * whose interface has no active link).
 */
static void
ud_link_event(bool up)
{
	if (ud.ifp != NULL) {
		dlil_post_msg(ud.ifp, KEV_DL_SUBCLASS, up ? KEV_DL_LINK_ON : KEV_DL_LINK_OFF, NULL, 0, FALSE);
	}
}

static errno_t
ud_if_ioctl(ifnet_t ifp, unsigned long cmd, void *data)
{
	switch (cmd) {
	case SIOCGIFMEDIA32:
	case SIOCGIFMEDIA64: {
		struct ifmediareq *ifmr = (struct ifmediareq *)data;
		user_addr_t list = (cmd == SIOCGIFMEDIA64) ?
		    ((struct ifmediareq64 *)ifmr)->ifmu_ulist :
		    CAST_USER_ADDR_T(((struct ifmediareq32 *)ifmr)->ifmu_ulist);
		int media = IFM_ETHER | IFM_AUTO;
		ifmr->ifm_current = media;
		ifmr->ifm_active = ud.configured ? (IFM_ETHER | IFM_1000_T | IFM_FDX) : media;
		ifmr->ifm_mask = 0;
		ifmr->ifm_status = IFM_AVALID | (ud.configured ? IFM_ACTIVE : 0);
		if (list != USER_ADDR_NULL && ifmr->ifm_count > 0) {
			ifmr->ifm_count = 1;
			return copyout(&media, list, sizeof(media));
		}
		ifmr->ifm_count = 1;
		return 0;
	}
	case SIOCSIFADDR:
	case SIOCAIFADDR:
		ifnet_set_flags(ifp, IFF_UP, IFF_UP);
		return 0;
	case SIOCSIFFLAGS:
	case SIOCADDMULTI:
	case SIOCDELMULTI:
		return 0;
	default:
		return EOPNOTSUPP;
	}
}

static void
ud_if_detach(ifnet_t ifp __unused)
{
}

/* ue0, 192.168.7.2/24 (the host side is 192.168.7.1). */
static void
ud_if_create(void)
{
	struct ifnet_init_eparams init;
	static lck_grp_t *grp;

	grp = lck_grp_alloc_init("sweet_usb", LCK_GRP_ATTR_NULL);
	ud.lock = lck_mtx_alloc_init(grp, LCK_ATTR_NULL);

	bzero(&init, sizeof(init));
	init.ver = IFNET_INIT_CURRENT_VERSION;
	init.len = sizeof(init);
	init.flags = IFNET_INIT_LEGACY;
	init.uniqueid = "sweet-usb-ecm";
	init.uniqueid_len = sizeof("sweet-usb-ecm") - 1;
	init.name = "ue";
	init.unit = 0;
	init.family = IFNET_FAMILY_ETHERNET;
	init.type = IFT_ETHER;
	init.output = ud_if_output;
	init.demux = ether_demux;
	init.add_proto = ether_add_proto;
	init.del_proto = ether_del_proto;
	init.check_multi = ether_check_multi;
	init.framer_extended = ether_frameout_extended;
	init.ioctl = ud_if_ioctl;
	init.detach = ud_if_detach;
	init.broadcast_addr = etherbroadcastaddr;
	init.broadcast_len = ETHER_ADDR_LEN;
	if (ifnet_allocate_extended(&init, &ud.ifp) != 0) {
		printf("SWEET USB: ifnet_allocate failed\n");
		ud.ifp = NULL;
		return;
	}
	ifnet_set_addrlen(ud.ifp, ETHER_ADDR_LEN);
	ifnet_set_hdrlen(ud.ifp, sizeof(struct ether_header));
	ifnet_set_mtu(ud.ifp, ETHERMTU);
	ifnet_set_baudrate(ud.ifp, 480000000);
	ifnet_set_flags(ud.ifp, IFF_BROADCAST | IFF_SIMPLEX | IFF_MULTICAST, 0xffff);
	if (ifnet_attach(ud.ifp, NULL) != 0) {
		printf("SWEET USB: ifnet_attach failed\n");
		ud.ifp = NULL;
		return;
	}
	ifnet_set_lladdr(ud.ifp, ud_phone_mac, ETHER_ADDR_LEN);

	errno_t err = proto_plumb(PF_INET, ud.ifp);
	socket_t so = NULL;
	if (err == 0) {
		err = sock_socket(PF_INET, SOCK_DGRAM, 0, NULL, NULL, &so);
	}
	if (err == 0) {
		struct ifaliasreq ifra;
		bzero(&ifra, sizeof(ifra));
		snprintf(ifra.ifra_name, sizeof(ifra.ifra_name), "ue0");
		struct sockaddr_in *a = (struct sockaddr_in *)&ifra.ifra_addr;
		a->sin_len = sizeof(*a);
		a->sin_family = AF_INET;
		a->sin_addr.s_addr = htonl(0xc0a80702);         /* 192.168.7.2 */
		a = (struct sockaddr_in *)&ifra.ifra_mask;
		a->sin_len = sizeof(*a);
		a->sin_family = AF_INET;
		a->sin_addr.s_addr = htonl(0xffffff00);
		a = (struct sockaddr_in *)&ifra.ifra_broadaddr;
		a->sin_len = sizeof(*a);
		a->sin_family = AF_INET;
		a->sin_addr.s_addr = htonl(0xc0a807ff);
		err = sock_ioctl(so, SIOCAIFADDR, &ifra);
		sock_close(so);
	}
	ifnet_set_flags(ud.ifp, IFF_UP | IFF_RUNNING, IFF_UP | IFF_RUNNING);
	printf("SWEET USB: ue0 192.168.7.2/24 %s (err %d)\n", err ? "NOT configured" : "up", err);
}

static void
ud_event(uint32_t ev)
{
	if (ev & 1) {                   /* device event */
		uint32_t type = (ev >> 8) & 0xf;
		if (type == 1) {        /* USB reset */
			uint32_t dsts = dwc_rd(DSTS);
			ud_last_disc_dsts = dsts;
			ud_last_disc_reason = "bus_reset";
			dwc_wr(DCFG, dwc_rd(DCFG) & ~(0x7fu << 3));
			printf("SWEET USB: bus reset (DSTS 0x%08x)\n", dsts);
			if (ud_recover) {
				ud_resets++;
				ud.data_alt = 0;
				ud_data_down("bus reset", true);        /* re-enumeration follows; LINK_ON again at alt 1 */
			}
		} else if (type == 2) { /* connect done */
			uint32_t speed = dwc_rd(DSTS) & 7;
			ud.speed = speed;
			ud.is_ss = (speed == 4 || speed == 5);
			uint32_t ep0_mps = ud.is_ss ? 512u : 64u;
			/* ep0 max packet: 512 at SuperSpeed, 64 at high/full speed (modify action) */
			ud_epcmd(0, DEPCMD_SETEPCONFIG, (0u << 1) | (ep0_mps << 3) | (2u << 30),
			    (1u << 8) | (1u << 10) | (0u << 25), 0);
			ud_epcmd(1, DEPCMD_SETEPCONFIG, (0u << 1) | (ep0_mps << 3) | (2u << 30),
			    (1u << 8) | (1u << 10) | (1u << 25), 0);
			printf("SWEET USB: connected, speed %u (%s, ep0 mps %u)\n", speed, ud_speed_str(speed), ep0_mps);
		} else if (type == 0) {
			uint32_t dsts = dwc_rd(DSTS);
			ud_last_disc_dsts = dsts;
			ud_last_disc_reason = "disconnect";
			printf("SWEET USB: disconnect (DSTS 0x%08x)\n", dsts);
			if (ud_recover) {
				ud_resets++;
				ud.data_alt = 0;
				ud_data_down("disconnect", true);
			}
		} else if (type == 4) { /* wakeup / resume */
			uint32_t dsts = dwc_rd(DSTS);
			ud_resumes++;
			printf("SWEET USB: resume (DSTS 0x%08x, resumes %llu)\n", dsts, ud_resumes);
		} else if (type == 6) { /* U3/L2/L1 suspend */
			uint32_t dsts = dwc_rd(DSTS);
			ud_suspends++;
			ud_last_disc_dsts = dsts;
			ud_last_disc_reason = "suspend";
			printf("SWEET USB: suspend (DSTS 0x%08x, suspends %llu)\n", dsts, ud_suspends);
		} else if (type == 9) { /* erratic error */
			uint32_t dsts = dwc_rd(DSTS);
			ud_last_disc_dsts = dsts;
			ud_last_disc_reason = "erratic";
			printf("SWEET USB: erratic error (DSTS 0x%08x)\n", dsts);
		}
		return;
	}
	unsigned ep = (ev >> 1) & 0x1f;
	unsigned type = (ev >> 6) & 0xf;
	unsigned status = (ev >> 12) & 0xf;

	if (ep == EP_RX && (type == 1 || type == 2)) {
		if (ud_rx_ring_active) {
			if (!ud_xact[EP_RX] || !ud.configured) {
				ud_stale++;
				return;
			}
			ud_rx_ring_drain();
			if (type == 1) {
				ud_xact[EP_RX] = false;
				if (ud.configured) {
					ud_rx_arm();
				}
			}
			return;
		}
		if (type != 1) {
			return;
		}
		if (ud_recover) {
			/* 1045: a completion of a transfer that was ended (or whose TRB the controller still owns) */
			volatile uint32_t *t = (volatile uint32_t *)(ud.dma + UD_TRB_RX);
			ud_sync(UD_TRB_RX, 16);
			if (!ud_xact[EP_RX] || !ud.configured || (t[3] & TRB_HWO)) {
				ud_stale++;
				return;
			}
		}
		ud_xact[EP_RX] = false;
		ud_rx_done();
		return;
	}
	if (ep == EP_TX && type == 1) {
		lck_mtx_lock(ud.lock);
		if (ud_recover && ud_tx_trb != 0) {
			/* 1045: stale completion (transfer ended by ud_data_down, or a newer one still owned by the controller) */
			ud_sync_any(ud_tx_trb_pa, 16);
			if (!ud_xact[EP_TX] || (*(volatile uint32_t *)(ud_tx_trb + 12) & TRB_HWO)) {
				ud_stale++;
				lck_mtx_unlock(ud.lock);
				return;
			}
		}
		ud_xact[EP_TX] = false;
		ud.tx_busy = false;
		ud_tx_done++;
		ud_tx_kick_locked();
		lck_mtx_unlock(ud.lock);
		return;
	}
	if (ep == EP_INT && type == 1) {
		ud_xact[EP_INT] = false;
		return;
	}
	if (ep > 1) {
		return;
	}
	/*
	 * Control transfer state machine (Linux dwc3 ep0.c): SETUP completes ->
	 * request handled; the data stage (if any) is started right away; the
	 * status stage is started when the controller reports XferNotReady
	 * with status "control status"; its completion re-arms SETUP.
	 */
	if (type == 1) {                /* XferComplete */
		switch (ud.state) {
		case EP0_SETUP:
			ud_sync(UD_SETUP, 8);
			ud_setup();
			break;
		case EP0_DATA:
			ud.state = EP0_WAIT_STATUS3;
			break;
		case EP0_STATUS:
			ud_start_setup();
			break;
		default:
			break;
		}
		return;
	}
	if (type == 3 && status == 2) { /* XferNotReady, control status phase */
		if (ud.state == EP0_WAIT_STATUS2 || ud.state == EP0_WAIT_STATUS3) {
			uint32_t ctl = ud.state == EP0_WAIT_STATUS3 ? TRBCTL_STATUS3 : TRBCTL_STATUS2;
			ud.state = EP0_STATUS;
			ud_start(ep, UD_DATA, 0, ctl);
		}
	}
}

/*
 * SYS-08: Run inside ud_thread so DWC3 register/endpoint state has a single owner.
 * Drops DCTL.RunStop for 250 ms so the host hub detects disconnect, soft-resets the
 * device controller (DCTL.CSFTRST), re-arms event buffer & EP0, optionally re-inits
 * the HS PHY (mode >= 2, plus BCR pulse on mode >= 3), and re-asserts DCTL.RunStop.
 */
static void
ud_soft_reattach(int mode)
{
	uint32_t dsts_before = dwc_rd(DSTS), dctl_before = dwc_rd(DCTL);
	int i;

	printf("SWEET USB: soft reattach (mode %d) starting: DSTS 0x%08x DCTL 0x%08x\n",
	    mode, dsts_before, dctl_before);
	ud_last_disc_dsts = dsts_before;
	ud_last_disc_reason = "reattach";

	ud.data_alt = 0;
	ud_data_down("reattach", true);

	dwc_wr(DCTL, dwc_rd(DCTL) & ~DCTL_RUN_STOP);
	for (i = 0; i < 500 && !(dwc_rd(DSTS) & DSTS_DEVCTRLHLT); i++) {
		ud_sleep_ms(1);
	}
	if (!(dwc_rd(DSTS) & DSTS_DEVCTRLHLT)) {
		printf("SWEET USB: soft reattach halt timed out (DSTS 0x%08x)\n", dwc_rd(DSTS));
	}

	/* Hold D+ pull-up off long enough for Windows/Linux root hubs to drop the port. */
	ud_sleep_ms(250);

	dwc_wr(DCTL, DCTL_CSFTRST);
	for (i = 0; i < 500 && (dwc_rd(DCTL) & DCTL_CSFTRST); i++) {
		delay(1000);
	}
	if (dwc_rd(DCTL) & DCTL_CSFTRST) {
		printf("SWEET USB: soft reattach CSFTRST STUCK (DCTL 0x%08x)\n", dwc_rd(DCTL));
	}

	dwc_wr(GEVNTADRLO, (uint32_t)(ud.dma_pa + UD_EVT));
	dwc_wr(GEVNTADRHI, (uint32_t)((ud.dma_pa + UD_EVT) >> 32));
	dwc_wr(GEVNTSIZ, (1u << 31) | UD_EVT_SIZE);
	dwc_wr(GEVNTCOUNT, dwc_rd(GEVNTCOUNT) & 0xffff);
	ud.evt_pos = 0;

	uint32_t dcfg = dwc_rd(DCFG) & ~(7u | (0x7fu << 3));
	uint32_t devspd = (ud_qmp_active && ud_superspeed) ? 4u : 0u;
	dwc_wr(DCFG, dcfg | devspd);
	dwc_wr(DEVTEN, UD_DEVTEN_MASK);

	if (ud_epcmd(0, DEPCMD_DEPSTARTCFG, 0, 0, 0) ||
	    ud_epcmd(0, DEPCMD_SETEPCONFIG, (0u << 1) | (512u << 3), (1u << 8) | (1u << 10) | (0u << 25), 0) ||
	    ud_epcmd(0, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0) ||
	    ud_epcmd(1, DEPCMD_SETEPCONFIG, (0u << 1) | (512u << 3), (1u << 8) | (1u << 10) | (1u << 25), 0) ||
	    ud_epcmd(1, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0)) {
		printf("SWEET USB: soft reattach EP0 setup failed\n");
	}
	dwc_wr(DALEPENA, 0x3);
	ud_start_setup();

	if (mode >= 3 && ud_gcc_base != 0) {
		usb_wr(ud_gcc_base, GCC_QUSB2PHY_PRIM_BCR, 1u);
		delay(150);
		usb_wr(ud_gcc_base, GCC_QUSB2PHY_PRIM_BCR, 0u);
		delay(100);
	}
	if (mode >= 2) {
		ud_hsphy_init();
	}
	ud_qscratch_vbus_override();

	dwc_wr(DCTL, dwc_rd(DCTL) | DCTL_RUN_STOP);
	for (i = 0; i < 500 && (dwc_rd(DSTS) & DSTS_DEVCTRLHLT); i++) {
		delay(1000);
	}
	ud_reattach_count++;
	printf("SWEET USB: soft reattach (mode %d) done after %d ms: DSTS 0x%08x -> 0x%08x, DCTL 0x%08x -> 0x%08x (reattaches %llu)\n",
	    mode, i, dsts_before, dwc_rd(DSTS), dctl_before, dwc_rd(DCTL), ud_reattach_count);
}

static void
ud_thread(void *arg __unused, wait_result_t wr __unused)
{
	uint32_t ticks = 0;
	uint64_t next_stat = 10000, next_60s = 5000;
	uint64_t t0_ms = ud_now_ms(), last_ms = t0_ms;
	/* redfin (0969): poll every 1 ms while events flow, every 10 ms after 200 quiet polls; sweetudpoll=1: always 1 ms */
	uint32_t quiet = 0, fast = 0, sub_us = 0;
	/* 1045 watchdog: ms with TX busy and no RX/TX progress, the counters/events then, last re-arm */
	uint32_t wd_ms = 0, wd_ev = 0, wd_last = 0;
	uint64_t wd_rx = 0, wd_txc = 0;
	PE_parse_boot_argn("sweetudpoll", &fast, sizeof(fast));
	for (;;) {
		int reatt = __atomic_load_n(&ud_reattach_req, __ATOMIC_ACQUIRE);
		if (reatt != 0) {
			SWEET_WHERE(SWEET_STALL_USB, "usb:reattach");
			ud_soft_reattach(reatt);
			__atomic_store_n(&ud_reattach_req, 0, __ATOMIC_RELEASE);
			thread_wakeup(&ud_reattach_wait_chan);
			quiet = 0;
			last_ms = ud_now_ms();
		}
		sweet_stall_beat(SWEET_STALL_USB, "usb:evcount");        /* 1311 */
		dwc_wr(GEVNTSIZ, (1u << 31) | UD_EVT_SIZE);
		uint32_t count = dwc_rd(GEVNTCOUNT) & 0xffff;
		uint64_t now_ms = ud_now_ms();
		uint32_t dt = (uint32_t)(now_ms >= last_ms ? now_ms - last_ms : 0);
		last_ms = now_ms;
		bool irq_mode = ud_irq_on && (sweet_pm_idle_flags & 4) && fast != 1;
		/* 1034: kern.sweet_usb_poll_us polls faster while TX is in flight or within 5 ms of an event
		 * (not 0969's 200 ms: the live log's 100 ms datagrams would keep it on); disabled while IRQ-driven */
		uint32_t pus = irq_mode ? 0 : (uint32_t)ud_poll_us;
		bool fastpoll = pus != 0 && (quiet < 5 || ud.tx_busy || count);
		bool tick = true;
		if (fastpoll) {
			sub_us += pus;
			tick = sub_us >= 1000;
			if (tick) {
				sub_us -= 1000;
			}
		} else {
			sub_us = 0;
		}
		quiet = count ? 0 : (quiet < 200 && tick) ? quiet + (dt ? dt : 1) : quiet;
		if (count) {
			SWEET_WHERE(SWEET_STALL_USB, "usb:events");      /* 1311 */
			ud_sync(UD_EVT, UD_EVT_SIZE);
			for (uint32_t done = 0; done < count; done += 4) {
				uint32_t ev = *(volatile uint32_t *)(ud.dma + UD_EVT + ud.evt_pos);
				ud.evt_pos = (ud.evt_pos + 4) % UD_EVT_SIZE;
				if (ud.events++ < 200) {
					printf("SWEET USB: event 0x%08x\n", ev);
				}
				ud_event(ev);
			}
			dwc_wr(GEVNTCOUNT, count);
		}
		if (tick) {
			SWEET_WHERE(SWEET_STALL_USB, "usb:watchdog");    /* 1311 */
			if (!ud_recover || !ud.configured || ud.data_alt != 1 || !ud.tx_busy ||
			    ud.rx_frames != wd_rx || ud_tx_done != wd_txc) {
				wd_ms = 0;
				wd_rx = ud.rx_frames;
				wd_txc = ud_tx_done;
				wd_ev = ud.events;
			} else {
				wd_ms += dt ? dt : 1;
				if (wd_ms >= 5000 && (wd_last == 0 || ticks - wd_last >= 10000)) {
					uint32_t lnk = (dwc_rd(DSTS) >> 18) & 0xf;
					uint32_t dev = ud.events - wd_ev;
					if (lnk == 0 || dev != 0) {     /* host there: link in U0/L0, or it sent something */
						ud_stuck++;
						wd_last = ticks ? ticks : 1;
						printf("SWEET USB: stuck, re-arming (rx %llu tx %llu frames, no progress %u ms, tx busy, link state %u, events +%u; stuck %llu)\n",
						    ud.rx_frames, ud.tx_frames, wd_ms, lnk, dev, ud_stuck);
						ud_data_rearm("watchdog");
						lck_mtx_lock(ud.lock);
						ud_tx_kick_locked();
						lck_mtx_unlock(ud.lock);
					}
					wd_ms = 0;
					wd_rx = ud.rx_frames;
					wd_txc = ud_tx_done;
					wd_ev = ud.events;
				}
			}
		}
		ticks = (uint32_t)(now_ms - t0_ms);
		if (ticks >= next_stat) {
			SWEET_WHERE(SWEET_STALL_USB, "usb:stats");       /* 1311 */
			next_stat = (uint64_t)ticks + 10000;
			volatile uint32_t *rt = (volatile uint32_t *)(ud.dma + UD_TRB_RX);
			volatile uint32_t *tt = (volatile uint32_t *)(ud.dma + UD_TRB_TX);
			ud_sync(UD_TRB_RX, 16);
			ud_sync(UD_TRB_TX, 16);
			printf("SWEET USB: ue0 rx %llu tx %llu frames, events %llu; rx trb %08x %08x tx trb %08x %08x busy %d DSTS %08x; resets %llu rearms %llu stuck %llu (recover %d, xfer rx/tx/int %d%d%d, txq %u, stale %llu)\n",
			    ud.rx_frames, ud.tx_frames, (unsigned long long)ud.events, rt[2], rt[3], tt[2], tt[3],
			    ud.tx_busy, dwc_rd(DSTS), ud_resets, ud_rearms, ud_stuck, ud_recover,
			    ud_xact[EP_RX], ud_xact[EP_TX], ud_xact[EP_INT], ud.txq_count, ud_stale);
		}
		if (ticks <= 60000 && ticks >= next_60s) {
			SWEET_WHERE(SWEET_STALL_USB, "usb:boot_regs");   /* 1311 */
			next_60s = (uint64_t)ticks + 5000;
			printf("SWEET USB: t=%us DCFG %08x DCTL %08x DSTS %08x GUSB2PHYCFG %08x GUSB3PIPECTL %08x GCTL %08x GSTS %08x EVCNT %x\n",
			    ticks / 1000, dwc_rd(DCFG), dwc_rd(DCTL), dwc_rd(DSTS), dwc_rd(0xc200),
			    dwc_rd(0xc2c0), dwc_rd(GCTL), dwc_rd(0xc118), dwc_rd(GEVNTCOUNT));
			if (ud_smmu_cb) {
				uint32_t fsr = usb_rd(ud_smmu_cb, 0x58);
				uint32_t be_hi = dwc_rd(0xc134), be_lo = dwc_rd(0xc130);
				/* 0x400 is CBn_FSR.FORMAT (AArch64 CB from CBA2R=1), not a fault bit (0xc00001fe). */
				if ((be_hi | be_lo) != 0 || (fsr & 0xc00001feu) != 0) {
					printf("SWEET USB: busERR addr %08x%08x; SMMU cb fsr %x far %08x%08x fsynr0 %x fsynr1 %x\n",
					    be_hi, be_lo, fsr,
					    usb_rd(ud_smmu_cb, 0x64), usb_rd(ud_smmu_cb, 0x60),
					    usb_rd(ud_smmu_cb, 0x68), usb_rd(ud_smmu_cb, 0x6c));
				}
			}
		}
		SWEET_WHERE(SWEET_STALL_USB, "usb:sleep");               /* 1311 */
		if (irq_mode) {
			uint32_t lnk = (dwc_rd(DSTS) >> 18) & 0xf;
			unsigned wait_ms = (!ud.configured || lnk >= 3) ? 500 : (ud.tx_busy ? 10 : (sweet_display_off ? 500 : 200));
			ud_sleep_irq_ms(wait_ms);
		} else if (fastpoll) {
			ud_sleep_us_crit(pus);
		} else {
			ud_sleep_ms((fast == 1 || quiet < 200 || ud.tx_busy) ? 1 : 10);
		}
	}
}

/*
 * Command server on 192.168.7.2:5141 (UDP): each datagram is poke script
 * text (bsd/dev/sweet_poke.c: r/w/m/p/s lines), run at once in this
 * thread, results in the console (and so in the live log); "rtc" prints the
 * PM8150 RTC ("SWEET RTC: N", for tools/flame-rtc.py); "tap X Y" and
 * "swipe X1 Y1 X2 Y2 MS" touch the screen (panel pixels); "panic" panics
 * (to test the panic path); "reboot" resets
 * the phone with PSCI (the shim already set the PMIC reason to
 * bootloader, so it lands in fastboot). tools/flame-cmd.py sends them.
 */
extern void sweet_poke_run(const char *text, unsigned len);
struct sync_args;
extern int sync(proc_t p, struct sync_args *uap, int32_t *retval);
extern kern_return_t thread_terminate(thread_t thread);

/* SYS-12: bound SWEET CMD sync() so a wedged VFS/HFS lock can never deafen UDP 5141 */
static int sweet_reboot_sync_ms = 5000;
SYSCTL_INT(_kern, OID_AUTO, sweet_reboot_sync_ms, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_reboot_sync_ms, 0,
    "SYS-12: timeout (ms) for SWEET CMD sync/reboot before forcing PSCI reset (default 5000, 0 = skip sync)");
static uint32_t ud_sync_busy;
static uint32_t ud_sync_done;

static void
ud_sync_worker(void *arg __unused, wait_result_t wr __unused)
{
	int32_t rv = 0;
	(void)sync(kernproc, NULL, &rv);
	__atomic_store_n(&ud_sync_done, 1u, __ATOMIC_RELEASE);
	__atomic_store_n(&ud_sync_busy, 0u, __ATOMIC_RELEASE);
	thread_terminate(current_thread());
}

static bool
ud_sync_bounded(int timeout_ms)
{
	if (timeout_ms <= 0) {
		return false;
	}
	if (timeout_ms > 30000) {
		timeout_ms = 30000;
	}
	uint32_t expected = 0u;
	if (!__atomic_compare_exchange_n(&ud_sync_busy, &expected, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		printf("SWEET CMD: previous sync still wedged, skipping sync\n");
		return false;
	}
	__atomic_store_n(&ud_sync_done, 0u, __ATOMIC_RELEASE);
	thread_t th = THREAD_NULL;
	if (kernel_thread_start(ud_sync_worker, NULL, &th) != KERN_SUCCESS) {
		__atomic_store_n(&ud_sync_busy, 0u, __ATOMIC_RELEASE);
		return false;
	}
	thread_deallocate(th);
	for (int waited = 0; waited < timeout_ms; waited += 50) {
		if (__atomic_load_n(&ud_sync_done, __ATOMIC_ACQUIRE)) {
			printf("SWEET CMD: synced (%d ms)\n", waited);
			return true;
		}
		ud_sleep_ms(50);
	}
	if (__atomic_load_n(&ud_sync_done, __ATOMIC_ACQUIRE)) {
		printf("SWEET CMD: synced (%d ms)\n", timeout_ms);
		return true;
	}
	printf("SWEET CMD: sync timed out after %d ms (VFS wedged?)\n", timeout_ms);
	return false;
}

/*
 * Synthetic touches through the touchscreen's own path (SweetHID), in panel
 * pixels (0..1079, 0..2279): "tap X Y", "swipe X1 Y1 X2 Y2 MS" (finger 9,
 * so a real finger is not disturbed). For driving the UI from the Mac.
 */
extern void sweet_hid_touch(int finger, int down, int x, int y);
extern int sweet_motion_rot(int o, uint32_t secs);         /* sweet_motion.c (GPU-28) */
extern void sweet_motion_fakes_stop(void);

static int
ud_num(const char **p)
{
	int v = 0;
	while (**p == ' ') {
		(*p)++;
	}
	while (**p >= '0' && **p <= '9') {
		v = v * 10 + (*(*p)++ - '0');
	}
	return v;
}

static void
ud_touch_cmd(const char *cmd)
{
	const char *p = cmd + (cmd[0] == 't' ? 4 : 6);
	int x1 = ud_num(&p), y1 = ud_num(&p);
	if (cmd[0] == 't') {
		sweet_hid_touch(9, 1, x1, y1);
		ud_sleep_ms(80);
		sweet_hid_touch(9, 0, x1, y1);
		printf("SWEET CMD: tap %d %d\n", x1, y1);
		return;
	}
	int x2 = ud_num(&p), y2 = ud_num(&p), ms = ud_num(&p);
	int steps = ms > 0 ? ms / 10 : 20;
	if (steps < 2) {
		steps = 2;
	}
	for (int i = 0; i <= steps; i++) {
		sweet_hid_touch(9, 1, x1 + (x2 - x1) * i / steps, y1 + (y2 - y1) * i / steps);
		ud_sleep_ms(10);
	}
	sweet_hid_touch(9, 0, x2, y2);
	printf("SWEET CMD: swipe %d,%d -> %d,%d in %d steps\n", x1, y1, x2, y2, steps);
}

/*
 * GPU-28: touch replay. Plays a recorded touch stream (the TOUCH samples of a sweettrace / pa session, or the klog
 * "SWEET HID: touch" lines) through sweet_hid_touch with its own timing, from a kernel thread that sleeps to each
 * sample's absolute deadline, so a benchmark repeats exactly what the owner did and no UDP or host jitter reaches it:
 *   replay begin N                           room for N samples (the old ones freed), N <= UD_RP_MAX
 *   replay add IDX T F D X Y [T F D X Y ..]  samples IDX, IDX+1, ..: T us after the start, F finger 0..9, D 1 down 0 up,
 *                                            X Y panel pixels. Idempotent: a resend of the same IDX overwrites it.
 *                                            F 10: an orientation, D = UIDeviceOrientation 1..6 (X Y 0): the accel
 *                                            and orientation sensors are faked to it (sweet_motion_rot, as `m rot`)
 *                                            until 10 s after the last sample, the live sensor dropped meanwhile, so
 *                                            the phone lying on its side does not turn the UI
 *   replay go [DELAY_MS]                     play once every sample is in, starting DELAY_MS (default 500) from now
 *   replay stop                              stop now; fingers still down are lifted where they were
 *   replay status
 * Log: "SWEET REPLAY: start N samples T0 ABS SPAN us" (ABS = mach absolute time of T 0, the trace/klog clock) and
 * "SWEET REPLAY: done|stopped K/N late p50/p99/max US" (how late each sample went out against its deadline).
 */
extern kern_return_t kernel_thread_start_priority(thread_continue_t continuation, void *parameter,
    integer_t priority, thread_t *new_thread);

#define UD_RP_MAX       262144u         /* ~24 min of one finger at 180 Hz */
#define UD_RP_LATE_BINS 512u            /* 50 us bins up to 25.6 ms; the last one: later */
#define UD_RP_ORIENT    10              /* "finger" 10: an orientation entry */
struct ud_rs {
	uint32_t t;                     /* us after T 0 */
	uint16_t x, y;
	uint8_t  f, d;
};
static struct ud_rs *ud_rp;
static uint8_t *ud_rp_got;
static uint32_t ud_rp_n, ud_rp_have, ud_rp_pos;
static uint32_t ud_rp_busy, ud_rp_stop;
static uint64_t ud_rp_t0;
static int ud_rp_chan;
static uint32_t ud_rp_late[UD_RP_LATE_BINS];

static bool
ud_rp_more(const char **p)
{
	while (**p == ' ') {
		(*p)++;
	}
	return **p >= '0' && **p <= '9';
}

static void
ud_rp_free(void)
{
	if (ud_rp != NULL) {
		kfree_data(ud_rp, (vm_size_t)ud_rp_n * sizeof(*ud_rp));
		kfree_data(ud_rp_got, ud_rp_n);
	}
	ud_rp = NULL;
	ud_rp_got = NULL;
	ud_rp_n = ud_rp_have = ud_rp_pos = 0;
}

static uint32_t
ud_rp_late_q(uint32_t k, uint32_t q)    /* the q-th percentile of the late histogram, us */
{
	uint32_t need = (uint32_t)(((uint64_t)k * q + 99) / 100), sum = 0;
	for (uint32_t b = 0; b < UD_RP_LATE_BINS; b++) {
		sum += ud_rp_late[b];
		if (sum >= need && need > 0) {
			return (b + 1) * 50;
		}
	}
	return 0;
}

static void
ud_rp_thread(void *arg __unused, wait_result_t wr __unused)
{
	bool down[10] = { false };
	uint16_t lx[10] = { 0 }, ly[10] = { 0 };
	uint64_t late_max = 0;
	uint32_t i, rots = 0;

	bzero(ud_rp_late, sizeof(ud_rp_late));
	for (i = 0; i < ud_rp_n && !__atomic_load_n(&ud_rp_stop, __ATOMIC_ACQUIRE); i++) {
		const struct ud_rs *s = &ud_rp[i];
		uint64_t off, dl, now, late_ns;
		nanoseconds_to_absolutetime((uint64_t)s->t * NSEC_PER_USEC, &off);
		dl = ud_rp_t0 + off;
		while ((now = mach_absolute_time()) < dl && !__atomic_load_n(&ud_rp_stop, __ATOMIC_ACQUIRE)) {
			if (assert_wait_deadline_with_leeway(&ud_rp_chan, THREAD_UNINT, TIMEOUT_URGENCY_SYS_CRITICAL,
			    dl, 0) == THREAD_WAITING) {
				thread_block(THREAD_CONTINUE_NULL);
			}
		}
		if (__atomic_load_n(&ud_rp_stop, __ATOMIC_ACQUIRE)) {
			break;
		}
		absolutetime_to_nanoseconds(now > dl ? now - dl : 0, &late_ns);
		late_max = late_ns > late_max ? late_ns : late_max;
		uint64_t bin = late_ns / (50 * NSEC_PER_USEC);
		ud_rp_late[bin < UD_RP_LATE_BINS ? bin : UD_RP_LATE_BINS - 1]++;
		if (s->f == UD_RP_ORIENT) {
			uint32_t left = ud_rp[ud_rp_n - 1].t > s->t ? (ud_rp[ud_rp_n - 1].t - s->t) / 1000000u : 0;
			(void)sweet_motion_rot(s->d, left + 10);
			rots++;
		} else {
			sweet_hid_touch(s->f, s->d, s->x, s->y);
			down[s->f] = s->d != 0;
			lx[s->f] = s->x;
			ly[s->f] = s->y;
		}
		__atomic_store_n(&ud_rp_pos, i + 1, __ATOMIC_RELEASE);
	}
	for (int f = 0; f < 10; f++) {
		if (down[f]) {
			sweet_hid_touch(f, 0, lx[f], ly[f]);
		}
	}
	if (rots && i < ud_rp_n) {
		sweet_motion_fakes_stop();      /* stopped early: the live sensor again (done: the hold runs out 10 s on) */
	}
	printf("SWEET REPLAY: %s %u/%u late p50/p99/max %u/%u/%llu us, %u orientation(s)\n", i < ud_rp_n ? "stopped" : "done",
	    i, ud_rp_n, ud_rp_late_q(i, 50), ud_rp_late_q(i, 99), late_max / NSEC_PER_USEC, rots);
	__atomic_store_n(&ud_rp_busy, 0u, __ATOMIC_RELEASE);
	thread_terminate(current_thread());
}

static void
ud_replay_cmd(const char *a)
{
	const char *p = a;
	if (strncmp(a, "status", 6) == 0) {
		printf("SWEET CMD: replay status n %u have %u busy %u pos %u\n", ud_rp_n, ud_rp_have,
		    __atomic_load_n(&ud_rp_busy, __ATOMIC_ACQUIRE), __atomic_load_n(&ud_rp_pos, __ATOMIC_ACQUIRE));
		return;
	}
	if (strncmp(a, "stop", 4) == 0) {
		__atomic_store_n(&ud_rp_stop, 1u, __ATOMIC_RELEASE);
		thread_wakeup(&ud_rp_chan);
		printf("SWEET CMD: replay stop requested (busy %u)\n", __atomic_load_n(&ud_rp_busy, __ATOMIC_ACQUIRE));
		return;
	}
	if (__atomic_load_n(&ud_rp_busy, __ATOMIC_ACQUIRE)) {
		printf("SWEET CMD: replay busy (pos %u/%u): replay stop first\n", ud_rp_pos, ud_rp_n);
		return;
	}
	if (strncmp(a, "begin ", 6) == 0) {
		p = a + 6;
		uint32_t n = (uint32_t)ud_num(&p);
		ud_rp_free();
		if (n == 0 || n > UD_RP_MAX) {
			printf("SWEET CMD: replay begin: N 1..%u\n", UD_RP_MAX);
			return;
		}
		ud_rp = kalloc_data((vm_size_t)n * sizeof(*ud_rp), Z_WAITOK | Z_ZERO);
		ud_rp_got = kalloc_data(n, Z_WAITOK | Z_ZERO);
		if (ud_rp == NULL || ud_rp_got == NULL) {
			if (ud_rp != NULL) {
				kfree_data(ud_rp, (vm_size_t)n * sizeof(*ud_rp));
			}
			if (ud_rp_got != NULL) {
				kfree_data(ud_rp_got, n);
			}
			ud_rp = NULL;
			ud_rp_got = NULL;
			printf("SWEET CMD: replay begin %u: no memory\n", n);
			return;
		}
		ud_rp_n = n;
		printf("SWEET CMD: replay begin %u ok\n", n);
		return;
	}
	if (strncmp(a, "add ", 4) == 0) {
		p = a + 4;
		uint32_t idx = (uint32_t)ud_num(&p), i = idx, bad = 0;
		while (ud_rp_more(&p)) {
			uint32_t t = (uint32_t)ud_num(&p);
			int f = ud_num(&p), d = ud_num(&p), x = ud_num(&p), y = ud_num(&p);
			if (ud_rp == NULL || i >= ud_rp_n || f > UD_RP_ORIENT || x > 0xffff || y > 0xffff ||
			    (f < UD_RP_ORIENT ? d > 1 : (d < 1 || d > 6))) {
				bad++;
				i++;
				continue;
			}
			ud_rp[i] = (struct ud_rs){ .t = t, .x = (uint16_t)x, .y = (uint16_t)y, .f = (uint8_t)f, .d = (uint8_t)d };
			if (!ud_rp_got[i]) {
				ud_rp_got[i] = 1;
				ud_rp_have++;
			}
			i++;
		}
		printf("SWEET CMD: replay add %u..%u %s have %u/%u\n", idx, i, bad ? "BAD" : "ok", ud_rp_have, ud_rp_n);
		return;
	}
	if (strncmp(a, "go", 2) == 0) {
		p = a + 2;
		uint32_t delay = ud_rp_more(&p) ? (uint32_t)ud_num(&p) : 500;
		if (ud_rp == NULL || ud_rp_have != ud_rp_n) {
			printf("SWEET CMD: replay go: have %u/%u samples\n", ud_rp_have, ud_rp_n);
			return;
		}
		for (uint32_t i = 1; i < ud_rp_n; i++) {
			if (ud_rp[i].t < ud_rp[i - 1].t) {
				printf("SWEET CMD: replay go: sample %u goes back in time\n", i);
				return;
			}
		}
		thread_t th = THREAD_NULL;
		uint64_t off;
		nanoseconds_to_absolutetime((uint64_t)(delay > 10000 ? 10000 : delay) * NSEC_PER_MSEC, &off);
		ud_rp_t0 = mach_absolute_time() + off;
		ud_rp_pos = 0;
		__atomic_store_n(&ud_rp_stop, 0u, __ATOMIC_RELEASE);
		__atomic_store_n(&ud_rp_busy, 1u, __ATOMIC_RELEASE);
		/* 92: the touchscreen thread's priority (sweet_sects.c), so samples go out as a real finger's would */
		if (kernel_thread_start_priority(ud_rp_thread, NULL, 92, &th) != KERN_SUCCESS) {
			__atomic_store_n(&ud_rp_busy, 0u, __ATOMIC_RELEASE);
			printf("SWEET CMD: replay go: no thread\n");
			return;
		}
		thread_deallocate(th);
		printf("SWEET REPLAY: start %u samples T0 %llu SPAN %u us\n", ud_rp_n, ud_rp_t0, ud_rp[ud_rp_n - 1].t);
		return;
	}
	printf("SWEET CMD: replay begin N | add IDX T F D X Y .. | go [DELAY_MS] | stop | status\n");
}

static void
ud_cmd_thread(void *arg __unused, wait_result_t wr __unused)
{
	static char cmd[1400];
	socket_t so = NULL;
	struct sockaddr_in me;

	for (int tries = 0; so == NULL; tries++) {
		if (sock_socket(PF_INET, SOCK_DGRAM, IPPROTO_UDP, NULL, NULL, &so) != 0) {
			so = NULL;
			ud_sleep_ms(1000);
			continue;
		}
		bzero(&me, sizeof(me));
		me.sin_len = sizeof(me);
		me.sin_family = AF_INET;
		me.sin_port = htons(5141);
		me.sin_addr.s_addr = htonl(INADDR_ANY);
		if (sock_bind(so, (struct sockaddr *)&me) != 0) {
			sock_close(so);
			so = NULL;
			ud_sleep_ms(1000);
		}
	}
	printf("SWEET CMD: listening on udp 5141 (poke lines, \"reboot\", \"hardreboot\")\n");
	for (;;) {
		struct iovec iov = { .iov_base = cmd, .iov_len = sizeof(cmd) - 1 };
		struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1 };
		size_t got = 0;
		if (sock_receive(so, &msg, 0, &got) != 0 || got == 0) {
			ud_sleep_ms(10);
			continue;
		}
		cmd[got] = 0;
		printf("SWEET CMD: %u bytes: %.60s\n", (unsigned)got, cmd);
		if (strncmp(cmd, "hardreboot", 10) == 0) {
			/* SYS-12: immediate PSCI reset without VFS sync (for wedged-VFS recovery). */
			printf("SWEET CMD: hardreboot (skipping sync, PSCI SYSTEM_RESET)\n");
			sweet_netlog_polled();
			ud_sleep_ms(200);
			register uint64_t x0 __asm__("x0") = 0x84000009ULL;
			__asm__ volatile ("smc #0" : "+r"(x0) : : "x1", "x2", "x3", "memory");
			continue;
		}
		if (strncmp(cmd, "sync", 4) == 0) {
			(void)ud_sync_bounded(sweet_reboot_sync_ms);
			continue;
		}
		if (strncmp(cmd, "key ", 4) == 0) {
			/* sunfish: "key N [MS]": press button N (0 power, 1 vol+, 2 vol-, 3 home) for MS ms */
			extern void sweet_hid_key(int key, int down);
			int k = -1, ms = 150;
			const char *q = cmd + 4;
			if (*q >= '0' && *q <= '3') {
				k = *q - '0';
				q++;
				while (*q == ' ') {
					q++;
				}
				if (*q >= '0' && *q <= '9') {
					ms = 0;
					while (*q >= '0' && *q <= '9') {
						ms = ms * 10 + (*q++ - '0');
					}
				}
			}
			if (k < 0 || ms > 5000) {
				printf("SWEET CMD: key: usage key N [MS] (0 power, 1 vol+, 2 vol-, 3 home)\n");
				continue;
			}
			sweet_hid_key(k, 1);
			delay((uint32_t)ms * 1000);
			sweet_hid_key(k, 0);
			printf("SWEET CMD: key %d pressed %d ms\n", k, ms);
			continue;
		}
		if (strncmp(cmd, "tap ", 4) == 0 || strncmp(cmd, "swipe ", 6) == 0) {
			ud_touch_cmd(cmd);
			continue;
		}
		if (strncmp(cmd, "replay ", 7) == 0) {       /* GPU-28 */
			size_t l = strlen(cmd);
			while (l > 0 && (cmd[l - 1] == '\n' || cmd[l - 1] == '\r')) {
				cmd[--l] = 0;
			}
			ud_replay_cmd(cmd + 7);
			continue;
		}
		if (strncmp(cmd, "rtc", 3) == 0) {
			extern int sweet_rtc_seconds(uint32_t *secs);   /* SweetPlatformExpert.cpp */
			uint32_t rtc = 0;
			struct timeval tv;
			int rc = sweet_rtc_seconds(&rtc);
			microtime(&tv);
			printf("SWEET CMD: rtc %u%s, time of day %ld\n", rtc, rc ? " (read failed)" : "", (long)tv.tv_sec);
			if (!rc) {
				printf("SWEET RTC: %u\n", rtc);
			}
			continue;
		}
		if (strncmp(cmd, "panic", 5) == 0) {
			/* Tests the panic path: backtraces must reach the persistent log. */
			panic("SWEET CMD: panic requested over USB");
		}
		if (strncmp(cmd, "reboot", 6) == 0) {
			/* Flush dirty file data with a bounded timeout so a wedged VFS cannot block reset. */
			if (ud_sync_bounded(sweet_reboot_sync_ms)) {
				ud_sleep_ms(1000);      /* let HFS finish the journal writes */
			} else {
				printf("SWEET CMD: forcing PSCI SYSTEM_RESET without completed sync\n");
			}
			printf("SWEET CMD: rebooting (PSCI SYSTEM_RESET)\n");
			sweet_netlog_polled();
			ud_sleep_ms(500);       /* let the log go out */
			register uint64_t x0 __asm__("x0") = 0x84000009ULL;
			__asm__ volatile ("smc #0" : "+r"(x0) : : "x1", "x2", "x3", "memory");
			continue;
		}
		sweet_poke_run(cmd, (unsigned)got);
		printf("SWEET CMD: done\n");
	}
}

/*
 * Live console log over USB Ethernet: every 100 ms the new bytes of the
 * console ring (bsd/dev/sweet_ufs.c) go as UDP datagrams to
 * 192.168.7.1:5140 (on the PC: nc -ukl 5140). Starts with the last 64 KiB
 * so the boot is included. Nothing here may print (it would feed itself).
 * Boot-arg sweetusblog=0 disables it.
 */
extern uint32_t sweet_log_copy(uint64_t *pos, char *out, uint32_t max);
extern uint64_t sweet_log_position(void);

static void
ud_log_thread(void *arg __unused, wait_result_t wr __unused)
{
	static char chunk[1400];
	socket_t so = NULL;
	struct sockaddr_in to;
	uint64_t pos = sweet_log_position();

	/* sunfish: replay the whole console ring by default (boot-arg
	 * sweetusblogback = bytes) so early boot (cpufreq, keys) is included. */
	uint32_t back = 4u << 20;
	(void)PE_parse_boot_argn("sweetusblogback", &back, sizeof(back));
	pos = pos > back ? pos - back : 0;
	bzero(&to, sizeof(to));
	to.sin_len = sizeof(to);
	to.sin_family = AF_INET;
	to.sin_port = htons(5140);
	to.sin_addr.s_addr = htonl(0xc0a80701);         /* 192.168.7.1 */
	for (;;) {
		ud_sleep_ms(ud.configured ? 100 : 500);
		if (!ud.configured) {
			continue;
		}
		if (so == NULL && sock_socket(PF_INET, SOCK_DGRAM, IPPROTO_UDP, NULL, NULL, &so) != 0) {
			so = NULL;
			continue;
		}
		uint32_t n, burst = 0;
		while ((n = sweet_log_copy(&pos, chunk, sizeof(chunk))) > 0) {
			struct iovec iov = { .iov_base = chunk, .iov_len = n };
			struct msghdr msg = {
				.msg_name = &to, .msg_namelen = sizeof(to),
				.msg_iov = &iov, .msg_iovlen = 1,
			};
			size_t sent = 0;
			if (sock_send(so, &msg, 0, &sent) != 0) {
				break;          /* no route/ARP yet: retry later */
			}
			if (++burst % 32u == 0) {
				ud_sleep_ms(5);  /* pace a large backlog */
			}
		}
	}
}

/*
 * flame: the DWC3 masters through the apps SMMU (MMU-500 at 0x15000000) as
 * stream 0x140 (DT iommus). ABL removes its stream-match entry when it
 * leaves fastboot, and the SMMU faults unmatched streams (sCR0.USFCFG), so
 * the first DMA (the ep0 TRB fetch) raised a global fault and the SoC
 * reset. A bypass S2CR is refused (it reads back as type 2, fault: the
 * hypervisor's policy), so, like Linux, the stream gets its own stage-1
 * context bank: our tables identity-map the 2 MB block holding the DMA
 * buffers (below 4 GB, see sweetusbdma), as Normal non-cacheable.
 */
#define AS_PA           0x15000000ULL
#define AS_SIZE         0x100000
#define UD_PT_OFF       0x100000        /* page tables 1 MB above the DMA buffers */

static int
ud_smmu_setup(uint64_t dma_pa)
{
	vm_offset_t as = ml_io_map(AS_PA, AS_SIZE);
	if (!as) {
		return -1;
	}
	uint32_t idr0 = usb_rd(as, 0x20), idr1 = usb_rd(as, 0x24);
	unsigned nsmr = idr0 & 0xff, ncb = idr1 & 0xff;
	uint32_t pagesz = (idr1 >> 31) ? 0x10000 : 0x1000;
	uint32_t cbbase = (1u << (((idr1 >> 28) & 7) + 1)) * pagesz;
	uint64_t used[2] = {0, 0};
	int free_smr = -1, cb = -1;
	for (unsigned i = 0; i < nsmr; i++) {
		uint32_t m = usb_rd(as, 0x800 + 4 * i), c = usb_rd(as, 0xc00 + 4 * i);
		if (!(m >> 31)) {
			if (free_smr < 0) {
				free_smr = (int)i;
			}
			continue;
		}
		if (((c >> 16) & 3) == 0) {
			used[(c & 0xff) / 64] |= 1ULL << ((c & 0xff) % 64);
		}
		if (((USB_SID ^ (m & 0x7fff)) & ~((m >> 16) & 0x7fff) & 0x7fff) == 0) {
			printf("SWEET USB: SMMU smr%u %x already matches %#x (s2cr %x)\n", i, m, USB_SID, c);
			return -1;
		}
	}
	/* Lowest free bank, as Linux allocates: the top banks may be secure (sCR1.NSNUMCBO). */
	for (int c = 0; c < (int)ncb; c++) {
		if (!(used[c / 64] & (1ULL << (c % 64))) && !(usb_rd(as, cbbase + c * pagesz) & 1) &&
		    usb_rd(as, pagesz + 4 * c) == 0) {
			cb = c;
			break;
		}
	}
	/*
	 * ABL's own DMA streams (UFS 0x300 etc., SMR0-3) point at banks with
	 * CBAR 0x1f000 (S1, S2 bypass), CBA2R 1 and SCTLR 0xe0: translation
	 * OFF, i.e. physical addresses, the bypass the hypervisor refuses to
	 * take as an S2CR type (poke dump, 2026-10-20). Do the same for 0x140.
	 * (Pointing 0x140 at the UFS bank itself stalled this thread; our own
	 * bank with tables gave translation faults.) sweetusbsmmu=1: tables.
	 */
	int mode = 0;
	PE_parse_boot_argn("sweetusbsmmu", &mode, sizeof(mode));
	if (mode == 0 && free_smr >= 0 && cb >= 0) {
		vm_offset_t cbv = as + cbbase + cb * pagesz;
		*(volatile uint32_t *)(cbv + 0x00) = 0xe0;                      /* SCTLR: M=0, like ABL */
		*(volatile uint32_t *)(as + pagesz + 0x800 + 4 * cb) = 1;      /* CBA2R: AArch64 */
		*(volatile uint32_t *)(as + pagesz + 4 * cb) = 0x1f000;        /* CBAR as ABL's banks */
		__asm__ volatile ("dsb sy" ::: "memory");
		*(volatile uint32_t *)(as + 0xc00 + 4 * free_smr) = (uint32_t)cb;
		*(volatile uint32_t *)(as + 0x800 + 4 * free_smr) = (1u << 31) | USB_SID;
		__asm__ volatile ("dsb sy" ::: "memory");
		ud_smmu_cb = cbv;
		printf("SWEET USB: SMMU smr%d %x s2cr %x -> cb%d cbar %x cba2r %x sctlr %x (translation off, as ABL)\n",
		    free_smr, usb_rd(as, 0x800 + 4 * free_smr), usb_rd(as, 0xc00 + 4 * free_smr), cb,
		    usb_rd(as, pagesz + 4 * cb), usb_rd(as, pagesz + 0x800 + 4 * cb), usb_rd(cbv, 0));
		return 0;
	}
	if (free_smr < 0 || cb < 0 || (dma_pa >> 39)) {
		printf("SWEET USB: SMMU: smr %d cb %d dma 0x%llx unusable\n", free_smr, cb, dma_pa);
		return -1;
	}
	/*
	 * Tables in kernel memory (like the GPU SMMU setup that works, whose
	 * tables were in high RAM): L1 (T0SZ 25, 39-bit input) -> L2 -> one
	 * 2 MB identity block holding the DMA buffers. Walks non-cacheable;
	 * the tables are cleaned to the point of coherency.
	 */
	vm_offset_t pt = 0;
	if (kmem_alloc_contig(kernel_map, &pt, 0x2000, PAGE_MASK, 0, 0,
	    KMA_DATA | KMA_ZERO | KMA_PERMANENT, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return -1;
	}
	uint64_t pt_pa = ptoa_64(pmap_find_phys(kernel_pmap, (addr64_t)pt)) + (pt & PAGE_MASK);
	uint64_t pt2_pa = ptoa_64(pmap_find_phys(kernel_pmap, (addr64_t)(pt + 0x1000))) + ((pt + 0x1000) & PAGE_MASK);
	uint64_t blk = dma_pa & ~0x1fffffULL;
	((volatile uint64_t *)pt)[(blk >> 30) & 0x1ff] = pt2_pa | 3;
	((volatile uint64_t *)(pt + 0x1000))[(blk >> 21) & 0x1ff] =
	    blk | (1u << 10) | (3u << 8) | (1u << 6) | 1u;      /* AF, ISH, AP=01, attr0, block */
	flush_dcache64((addr64_t)pt_pa, 0x1000, TRUE);
	flush_dcache64((addr64_t)pt2_pa, 0x1000, TRUE);
	__asm__ volatile ("dsb sy" ::: "memory");

	vm_offset_t c = as + cbbase + cb * pagesz;
	ud_smmu_cb = c;
#define CBW(off, v) (*(volatile uint32_t *)(c + (off)) = (v))
	CBW(0x00, 0);                                           /* SCTLR off while programming */
	*(volatile uint32_t *)(as + pagesz + 0x800 + 4 * cb) = 1;       /* CBA2R: AArch64 */
	*(volatile uint32_t *)(as + pagesz + 4 * cb) = (1u << 16) | (0xfu << 12) | (3u << 8) | (cb + 1);
	CBW(0x10, 2);                                           /* TCR2: 40-bit PA */
	CBW(0x20, (uint32_t)pt_pa);
	CBW(0x24, (uint32_t)(pt_pa >> 32));
	/*
	 * Non-cacheable, non-shareable table walks: the tables are written
	 * through an uncached mapping, and ABL may have left cache lines for
	 * this RAM (a cacheable walk found no valid entry: translation fault
	 * at the first TRB fetch while the descriptors read back right).
	 */
	CBW(0x30, 25 | (1u << 23));
	CBW(0x38, 0x0000ff44);                                  /* MAIR0: attr0 Normal NC */
	CBW(0x58, 0xffffffff);                                  /* clear FSR */
	CBW(0x00, 1 | 2 | 4 | 0x20 | 0x40);                     /* M TRE AFE CFRE CFIE */
#undef CBW
	*(volatile uint32_t *)(as + 0x68) = 0;                  /* TLBIALLNSNH */
	*(volatile uint32_t *)(as + 0x70) = 0;                  /* TLBGSYNC */
	for (int i = 0; i < 1000 && (usb_rd(as, 0x74) & 1); i++) {
		delay(1);
	}
	*(volatile uint32_t *)(as + 0xc00 + 4 * free_smr) = (uint32_t)cb;      /* translate via cb */
	*(volatile uint32_t *)(as + 0x800 + 4 * free_smr) = (1u << 31) | USB_SID;
	__asm__ volatile ("dsb sy" ::: "memory");
	/* Self-test: read back our descriptors and ask the SMMU to translate (ATS1PR). */
	printf("SWEET USB: SMMU pt L1[%llu] %llx L2[%llu] %llx tcr %x tcr2 %x mair0 %x ttbr0 %x:%x\n",
	    (blk >> 30) & 0x1ff, ((volatile uint64_t *)pt)[(blk >> 30) & 0x1ff], (blk >> 21) & 0x1ff,
	    ((volatile uint64_t *)(pt + 0x1000))[(blk >> 21) & 0x1ff], usb_rd(c, 0x30), usb_rd(c, 0x10),
	    usb_rd(c, 0x38), usb_rd(c, 0x24), usb_rd(c, 0x20));
	*(volatile uint32_t *)(c + 0x800) = (uint32_t)dma_pa + 0x1000;       /* ATS1PR lo */
	*(volatile uint32_t *)(c + 0x804) = 0;
	__asm__ volatile ("dsb sy" ::: "memory");
	for (int i = 0; i < 1000 && (usb_rd(c, 0x8f0) & 1); i++) {
		delay(1);
	}
	printf("SWEET USB: SMMU ATS1PR(0x%llx): atsr %x par %08x%08x fsr %x\n", dma_pa + 0x1000,
	    usb_rd(c, 0x8f0), usb_rd(c, 0x54), usb_rd(c, 0x50), usb_rd(c, 0x58));
	*(volatile uint32_t *)(c + 0x58) = 0xffffffff;
	printf("SWEET USB: SMMU smr%d %x s2cr %x -> cb%d cbar %x sctlr %x ttbr0 0x%llx (identity 2 MB at 0x%llx)\n",
	    free_smr, usb_rd(as, 0x800 + 4 * free_smr), usb_rd(as, 0xc00 + 4 * free_smr), cb,
	    usb_rd(as, pagesz + 4 * cb), usb_rd(as, cbbase + cb * pagesz), pt_pa, blk);
	return 0;
}

/*
 * flame: the Synopsys femto HS PHY of the primary port (hsphy@88e2000, the
 * DWC3 node's usb-phy; 88e3000 is the second, disabled controller's). ABL runs fastboot at
 * SuperSpeed and leaves this PHY in an unknown power state; the device
 * controller ran but no host ever saw a connection. Same register sequence
 * as Linux qcom_snps_hsphy_init (phy-qcom-snps-femto-v2.c) minus the
 * regulators and the GCC block reset.
 */
/* redfin (lito): the primary port's femto PHY is hsphy@88e3000; 0x088e2000 is the
 * EUD enable register there, never written. */
#define HSPHY_PA        0x088e3000
#define HP_UTMI_CTRL0   0x3c
#define HP_UTMI_CTRL5   0x50
#define HP_COMMON0      0x54
#define HP_COMMON1      0x58
#define HP_COMMON2      0x5c
#define HP_CTRL1        0x60
#define HP_CTRL2        0x64
#define HP_CFG0         0x94
#define HP_REFCLK       0xa0

static void
hp_rmw(vm_offset_t p, uint32_t off, uint32_t mask, uint32_t val)
{
	uint32_t v = usb_rd(p, off);
	*(volatile uint32_t *)(p + off) = (v & ~mask) | (val & mask);
	__asm__ volatile ("dsb sy" ::: "memory");
}

static void
ud_hsphy_dump(vm_offset_t p, const char *when)
{
	printf("SWEET USB: hsphy %s: utmi0 %x utmi5 %x common0 %x common1 %x common2 %x ctrl1 %x ctrl2 %x cfg0 %x refclk %x\n",
	    when, usb_rd(p, HP_UTMI_CTRL0), usb_rd(p, HP_UTMI_CTRL5), usb_rd(p, HP_COMMON0),
	    usb_rd(p, HP_COMMON1), usb_rd(p, HP_COMMON2), usb_rd(p, HP_CTRL1), usb_rd(p, HP_CTRL2),
	    usb_rd(p, HP_CFG0), usb_rd(p, HP_REFCLK));
}

static void
ud_hsphy_init(void)
{
	int doinit = 1;
	PE_parse_boot_argn("sweethsphy", &doinit, sizeof(doinit));
	if (!ud.hsphy) {
		ud.hsphy = ml_io_map(HSPHY_PA, 0x1000);
	}
	vm_offset_t p = ud.hsphy;
	if (!p) {
		return;
	}
	ud_hsphy_dump(p, "as ABL left it");
	if (!doinit) {
		return;
	}
	hp_rmw(p, HP_CFG0, 1u << 1, 1u << 1);           /* UTMI_PHY_CMN_CTRL_OVERRIDE_EN */
	hp_rmw(p, HP_UTMI_CTRL5, 1u << 1, 1u << 1);     /* POR */
	hp_rmw(p, HP_COMMON0, 7u << 4, 0);              /* FSEL */
	hp_rmw(p, HP_COMMON1, 1u << 5, 1u << 5);        /* PLLBTUNE */
	hp_rmw(p, HP_REFCLK, 3u, 2u);                   /* REFCLK_SEL default */
	hp_rmw(p, HP_COMMON1, 1u << 4, 1u << 4);        /* VBUSVLDEXTSEL0 */
	hp_rmw(p, HP_CTRL1, 1u << 0, 1u << 0);          /* VBUSVLDEXT0 */
	hp_rmw(p, HP_COMMON2, 1u << 0, 1u << 0);        /* VREGBYPASS */
	hp_rmw(p, HP_CTRL2, (1u << 3) | (1u << 2), (1u << 3) | (1u << 2));     /* SUSPEND_N(_SEL) */
	hp_rmw(p, HP_UTMI_CTRL0, 1u << 0, 1u << 0);     /* SLEEPM */
	hp_rmw(p, HP_COMMON0, 1u << 2, 0);              /* SIDDQ off: power up */
	delay(100);
	hp_rmw(p, HP_UTMI_CTRL5, 1u << 1, 0);           /* POR release */
	hp_rmw(p, HP_CTRL2, 1u << 3, 0);
	hp_rmw(p, HP_CFG0, 1u << 1, 0);
	/* redfin DT qcom,param-override-seq <0xC7 0x6C 0xCC 0x70> (lito-redfin-usb.dtsi) */
	hp_rmw(p, 0x6c, 0xff, 0xc7);
	hp_rmw(p, 0x70, 0xff, 0xcc);
	delay(1000);
	ud_hsphy_dump(p, "after init");
}

/*
 * sunfish: the HS PHY at 0x088e2000 is a QUSB2 v2 (mainline sm7150.dtsi: "qcom,sm7150-qusb2-phy",
 * "qcom,qusb2-v2-phy"), not flame's femto PHY: ud_hsphy_init wrote femto registers into it. This is Linux
 * qusb2_phy_init for qusb2_v2_phy_cfg: GCC_QUSB2PHY_PRIM_BCR pulse (clears what a warm reset leaves),
 * power down, the v2 table, power up, PLL ready check. Boot-arg sweetqusb=0: the old femto path.
 */
#define GCC_QUSB2PHY_PRIM_BCR_PA        0x00126000
static const struct { uint16_t off; uint8_t val; } qusb2_v2_tbl[] = {
	{ 0x004, 0x03 }, { 0x18c, 0x7c }, { 0x02c, 0x80 }, { 0x184, 0x0a }, { 0x0b4, 0x19 }, { 0x194, 0x40 },
	{ 0x198, 0x20 }, { 0x214, 0x21 }, { 0x220, 0x00 }, { 0x224, 0x58 },
	{ 0x240, 0x30 }, { 0x244, 0x29 }, { 0x248, 0xca }, { 0x24c, 0x04 }, { 0x250, 0x03 },   /* PORT_TUNE1..5 */
	{ 0x23c, 0x00 },
};

static int
ud_qusb2_init(void)
{
	/* redfin: the primary HS PHY is the femto hsphy@88e3000 (ud_hsphy_init); there is no QUSB2 v2 and
	 * 0x088e2000 is its eud register. Upstream sunfish 0151 stays off unless sweetqusb=1. */
	int doinit = 0;
	PE_parse_boot_argn("sweetqusb", &doinit, sizeof(doinit));
	if (!doinit) {
		return 0;
	}
	vm_offset_t p = ml_io_map(QUSB2_PA, QUSB2_SIZE);
	vm_offset_t bcr = ml_io_map(GCC_QUSB2PHY_PRIM_BCR_PA, 0x1000);
	if (!p || !bcr) {
		return 0;
	}
	printf("SWEET USB: qusb2 before: PLL_STATUS %x POWERDOWN %x TUNE1 %x\n",
	    usb_rd(p, 0x1a0), usb_rd(p, 0x210), usb_rd(p, 0x240));
	*(volatile uint32_t *)bcr = 1;                  /* block reset assert */
	__asm__ volatile ("dsb sy" ::: "memory");
	delay(150);
	*(volatile uint32_t *)bcr = 0;
	__asm__ volatile ("dsb sy" ::: "memory");
	delay(100);
	/* disable: VREF_SUPPLY_TRIM | CLAMP_N_EN | POWER_DOWN (qusb2_v2_phy_cfg.disable_ctrl) */
	*(volatile uint32_t *)(p + 0x210) = usb_rd(p, 0x210) | (1u << 5) | (1u << 1) | (1u << 0);
	for (unsigned i = 0; i < sizeof(qusb2_v2_tbl) / sizeof(qusb2_v2_tbl[0]); i++) {
		*(volatile uint32_t *)(p + qusb2_v2_tbl[i].off) = qusb2_v2_tbl[i].val;
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	*(volatile uint32_t *)(p + 0x210) = usb_rd(p, 0x210) & ~1u;     /* enable: clear POWER_DOWN */
	__asm__ volatile ("dsb sy" ::: "memory");
	delay(300);
	uint32_t st = usb_rd(p, 0x1a0);
	printf("SWEET USB: qusb2 init: PLL_STATUS %x (%s) POWERDOWN %x TUNE1 %x\n", st,
	    (st & 1) ? "core ready" : "NOT READY", usb_rd(p, 0x210), usb_rd(p, 0x240));
	return 1;
}

/*
 * SYS-10: SM7250 (lito/redfin) QMP USB3-DP combo PHY cold-boot init (ssphy@88e8000).
 * Register table generated directly from AOSP lito-usb.dtsi + qcom,lito-qmp-usb3.h;
 * init sequence follows AOSP phy-msm-ssusb-qmp.c (msm_ssphy_qmp_init).
 */
static const struct { uint16_t off; uint8_t val; } ud_qmp_init_tbl[] = {
	{ 0x1010, 0x01 }, { 0x101c, 0x31 }, { 0x1020, 0x01 }, { 0x1024, 0xDE }, { 0x1028, 0x07 }, { 0x1030, 0xDE },
	{ 0x1034, 0x07 }, { 0x1050, 0x0A }, { 0x1060, 0x20 }, { 0x1074, 0x06 }, { 0x1078, 0x06 }, { 0x107c, 0x16 },
	{ 0x1080, 0x16 }, { 0x1084, 0x36 }, { 0x1088, 0x36 }, { 0x1094, 0x1A }, { 0x10a4, 0x04 }, { 0x10ac, 0x14 },
	{ 0x10b0, 0x34 }, { 0x10b4, 0x34 }, { 0x10b8, 0x82 }, { 0x10bc, 0x82 }, { 0x10c4, 0x82 }, { 0x10cc, 0xAB },
	{ 0x10d0, 0xEA }, { 0x10d4, 0x02 }, { 0x10d8, 0xAB }, { 0x10dc, 0xEA }, { 0x10e0, 0x02 }, { 0x110c, 0x02 },
	{ 0x1110, 0x24 }, { 0x1118, 0x24 }, { 0x111c, 0x02 }, { 0x1158, 0x01 }, { 0x116c, 0x08 }, { 0x11ac, 0xCA },
	{ 0x11b0, 0x1E }, { 0x11b4, 0xCA }, { 0x11b8, 0x1E }, { 0x11bc, 0x11 }, { 0x1234, 0x00 }, { 0x1238, 0x00 },
	{ 0x123c, 0x16 }, { 0x1240, 0x05 }, { 0x1284, 0x55 }, { 0x1288, 0x02 }, { 0x1290, 0x2A }, { 0x1294, 0x3F },
	{ 0x12a4, 0x12 }, { 0x12e4, 0x20 }, { 0x1414, 0x05 }, { 0x1430, 0x2F }, { 0x1434, 0x7F }, { 0x143c, 0xFF },
	{ 0x1440, 0x0F }, { 0x1444, 0x99 }, { 0x144c, 0x04 }, { 0x1450, 0x08 }, { 0x1454, 0x05 }, { 0x1458, 0x05 },
	{ 0x14d4, 0x54 }, { 0x14d8, 0x08 }, { 0x14ec, 0x0F }, { 0x14f0, 0x4A }, { 0x14f4, 0x0A }, { 0x14f8, 0xC0 },
	{ 0x14fc, 0x00 }, { 0x1510, 0x77 }, { 0x151c, 0x04 }, { 0x1524, 0x0E }, { 0x155c, 0xBF }, { 0x1560, 0xBF },
	{ 0x1564, 0x3F }, { 0x1568, 0x7F }, { 0x156c, 0x94 }, { 0x1570, 0x5B }, { 0x1574, 0x1B }, { 0x1578, 0xD2 },
	{ 0x157c, 0x13 }, { 0x1580, 0xA9 }, { 0x15a0, 0x04 }, { 0x15a4, 0x00 }, { 0x1460, 0xA0 }, { 0x15a8, 0x0C },
	{ 0x14dc, 0x00 }, { 0x15b0, 0x10 }, { 0x1634, 0x00 }, { 0x1638, 0x00 }, { 0x163c, 0x16 }, { 0x1640, 0x05 },
	{ 0x1684, 0x55 }, { 0x1688, 0x02 }, { 0x1690, 0x2A }, { 0x1694, 0x3F }, { 0x16a4, 0x12 }, { 0x16e4, 0x02 },
	{ 0x1814, 0x05 }, { 0x1830, 0x2F }, { 0x1834, 0x7F }, { 0x183c, 0xFF }, { 0x1840, 0x0F }, { 0x1844, 0x99 },
	{ 0x184c, 0x04 }, { 0x1850, 0x08 }, { 0x1854, 0x05 }, { 0x1858, 0x05 }, { 0x18d4, 0x54 }, { 0x18d8, 0x08 },
	{ 0x18ec, 0x0F }, { 0x18f0, 0x4A }, { 0x18f4, 0x0A }, { 0x18f8, 0xC0 }, { 0x18fc, 0x00 }, { 0x1910, 0x77 },
	{ 0x191c, 0x04 }, { 0x1924, 0x0E }, { 0x195c, 0xBF }, { 0x1960, 0xBF }, { 0x1964, 0x3F }, { 0x1968, 0x7F },
	{ 0x196c, 0x94 }, { 0x1970, 0x5B }, { 0x1974, 0x1B }, { 0x1978, 0xD2 }, { 0x197c, 0x13 }, { 0x1980, 0xA9 },
	{ 0x19a0, 0x04 }, { 0x19a4, 0x00 }, { 0x1860, 0xA0 }, { 0x19a8, 0x0C }, { 0x18dc, 0x00 }, { 0x19b0, 0x10 },
	{ 0x1cc4, 0xD0 }, { 0x1cc8, 0x07 }, { 0x1ccc, 0x20 }, { 0x1cd8, 0x13 }, { 0x1cdc, 0x21 }, { 0x1d88, 0xAA },
	{ 0x1db0, 0x0F }, { 0x1dc0, 0x88 }, { 0x1dc4, 0x13 }, { 0x1dd0, 0x0C }, { 0x1ddc, 0x4B }, { 0x1dec, 0x10 },
	{ 0x1f18, 0xF8 }, { 0x1f38, 0x07 },
};

static bool
ud_qmp_init(void)
{
	if (!ud_gcc_base) {
		return false;
	}
	int e9 = sweet_rpmh_vreg_enable("ldoa9", 1200);
	/* Pulse QMP DP+USB3 global and USB3 PHY block resets, then enable PIPE clock branch. */
	usb_wr(ud_gcc_base, GCC_USB3_DP_PHY_PRIM_BCR, 1u);
	usb_wr(ud_gcc_base, GCC_USB3_PHY_PRIM_BCR, 1u);
	delay(150);
	usb_wr(ud_gcc_base, GCC_USB3_PHY_PRIM_BCR, 0u);
	usb_wr(ud_gcc_base, GCC_USB3_DP_PHY_PRIM_BCR, 0u);
	delay(100);
	usb_wr(ud_gcc_base, GCC_USB3_PRIM_PHY_PIPE_CBCR, usb_rd(ud_gcc_base, GCC_USB3_PRIM_PHY_PIPE_CBCR) | 1u);

	if (!ud.qmp) {
		ud.qmp = ml_io_map(QMP_PA, QMP_SIZE);
	}
	if (!ud.qmp) {
		return false;
	}
	/* Read PM7250B TYPEC_MISC_STATUS (0x150b) bit 0: CC2(1)->0x02 (LANE_A), CC1(0)->0x03 (LANE_B). */
	uint8_t misc = 1; /* default CC2 if SPMI unavailable */
	if (sweet_spmi_init() == 0) {
		(void)sweet_spmi_read(2, 0x150b, &misc);
	}
	uint32_t typec_ctrl = (misc & 1u) ? 0x02u : 0x03u;

	usb_wr(ud.qmp, 0x0008, 0x01); /* USB3_DP_COM_POWER_DOWN_CTRL */
	usb_wr(ud.qmp, 0x001c, 0x0f); /* USB3_DP_COM_RESET_OVRD_CTRL: hold DP+USB3 PCS in reset */
	usb_wr(ud.qmp, 0x0010, typec_ctrl); /* USB3_DP_COM_TYPEC_CTRL */
	usb_wr(ud.qmp, 0x0000, 0x03); /* USB3_DP_COM_PHY_MODE_CTRL: USB3+DP combo */
	usb_wr(ud.qmp, 0x001c, 0x00); /* release RESET_OVRD_CTRL */
	usb_wr(ud.qmp, 0x000c, 0x00); /* USB3_DP_COM_SWI_CTRL */
	usb_wr(ud.qmp, 0x0004, 0x00); /* USB3_DP_COM_SW_RESET: must clear before PCS_POWER_DOWN_CONTROL */
	usb_wr(ud.qmp, 0x1c40, 0x01); /* USB3_DP_PCS_POWER_DOWN_CONTROL: power up USB3 PCS */
	usb_wr(ud.qmp, 0x1c8c, 0x01); /* USB3_DP_PCS_CLAMP_ENABLE: de-assert clamp */

	for (unsigned i = 0; i < sizeof(ud_qmp_init_tbl) / sizeof(ud_qmp_init_tbl[0]); i++) {
		usb_wr(ud.qmp, ud_qmp_init_tbl[i].off, ud_qmp_init_tbl[i].val);
	}
	delay(20);
	usb_wr(ud.qmp, 0x1c00, 0x00); /* USB3_DP_PCS_SW_RESET */
	usb_wr(ud.qmp, 0x1c44, 0x03); /* USB3_DP_PCS_START_CONTROL */

	int i;
	uint32_t st = 0;
	for (i = 0; i < 2000; i++) {
		st = usb_rd(ud.qmp, 0x1c14); /* USB3_DP_PCS_PCS_STATUS1 */
		if ((st & 0x40u) == 0) {     /* PHYSTATUS clear = ready */
			break;
		}
		delay(10);
	}
	bool ok = ((st & 0x40u) == 0);
	printf("SWEET USB: QMP SS PHY init %s after %d0 us (ldoa9=%d cc=%s typec_ctrl=0x%02x pcs_st1=0x%02x)\n",
	    ok ? "ok" : "TIMEOUT", i, e9, (misc & 1u) ? "CC2" : "CC1", typec_ctrl, st & 0xffu);
	return ok;
}

static void
ud_qscratch_select_utmi_clk(void)
{
	if (!ud.qs) {
		return;
	}
	/* Linux dwc3_qcom_select_utmi_clk: route UTMI clk as PIPE clk when QMP SS PHY is off. */
	uint32_t cfg = usb_rd(ud.qs, QSCRATCH_GENERAL_CFG);
	usb_wr(ud.qs, QSCRATCH_GENERAL_CFG, cfg | PIPE_UTMI_CLK_DIS);
	delay(200);
	cfg = usb_rd(ud.qs, QSCRATCH_GENERAL_CFG);
	usb_wr(ud.qs, QSCRATCH_GENERAL_CFG, cfg | PIPE_UTMI_CLK_SEL | PIPE3_PHYSTATUS_SW);
	delay(200);
	cfg = usb_rd(ud.qs, QSCRATCH_GENERAL_CFG);
	usb_wr(ud.qs, QSCRATCH_GENERAL_CFG, cfg & ~PIPE_UTMI_CLK_DIS);
	delay(200);
	printf("SWEET USB: QSCRATCH UTMI clk selected: GENERAL_CFG 0x%08x\n",
	    usb_rd(ud.qs, QSCRATCH_GENERAL_CFG));
}

static void
ud_qscratch_vbus_override(void)
{
	if (!ud.qs) {
		return;
	}
	uint32_t hs = usb_rd(ud.qs, QSCRATCH_HS_PHY_CTRL), ss = usb_rd(ud.qs, QSCRATCH_SS_PHY_CTRL);
	printf("SWEET USB: QSCRATCH HS_PHY_CTRL 0x%08x SS_PHY_CTRL 0x%08x GENERAL_CFG 0x%08x\n",
	    hs, ss, usb_rd(ud.qs, QSCRATCH_GENERAL_CFG));
	usb_wr(ud.qs, QSCRATCH_HS_PHY_CTRL, hs | UTMI_OTG_VBUS_VALID | SW_SESSVLD_SEL);
	usb_wr(ud.qs, QSCRATCH_SS_PHY_CTRL, ss | LANE0_PWR_PRESENT);
	printf("SWEET USB: VBUS override on: HS_PHY_CTRL 0x%08x SS_PHY_CTRL 0x%08x\n",
	    usb_rd(ud.qs, QSCRATCH_HS_PHY_CTRL), usb_rd(ud.qs, QSCRATCH_SS_PHY_CTRL));
}

static void
sweet_usb_gadget_start(vm_offset_t dwc, bool cold_boot)
{
	thread_t thread;

	ud.dwc = dwc;
	ud.qs = ml_io_map(QSCRATCH_PA, 0x100);
	/*
	 * flame: DMA buffers at a fixed physical address below 4 GB (RAM XNU
	 * does not manage; ABL's own USB buffers were at 0xfd34c000), mapped
	 * write-combining, identity-mapped for the DWC3 in the apps SMMU
	 * (ud_smmu_setup). Boot-arg sweetusbdma=0: kernel memory, no SMMU setup
	 * (the Redmi path).
	 */
	uint64_t lowpa = 0;
	PE_parse_boot_argn("sweetusbdma", &lowpa, sizeof(lowpa));
	if (lowpa) {
		ud.dma = ml_io_map_wcomb((vm_offset_t)lowpa, UD_SIZE);
		if (!ud.dma) {
			printf("SWEET USB: low DMA map failed\n");
			return;
		}
		bzero((void *)ud.dma, UD_SIZE);
		ud.dma_pa = lowpa;
		ud_dma_uncached = true;
	} else {
		if (kmem_alloc_contig(kernel_map, &ud.dma, UD_SIZE, PAGE_MASK, 0, 0,
		    KMA_DATA | KMA_ZERO | KMA_PERMANENT, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
			printf("SWEET USB: no DMA memory\n");
			return;
		}
		ppnum_t pn = pmap_find_phys(kernel_pmap, (addr64_t)ud.dma);
		if (!pn) {
			return;
		}
		ud.dma_pa = ptoa_64(pn);
	}
	/*
	 * 1034: TX batch buffers (UD_TXB_SIZE) in their own contiguous kernel memory. Only with the cached
	 * kernel-memory DMA path and the SMMU in its default bypass mode: sweetusbdma's write-combined window
	 * and sweetusbsmmu=1's single identity-mapped 2 MB block do not cover them.
	 */
	/* 1045: 1034's soaked values are the defaults (sweetusbtxb=0 / sweetusbpollus=0 = the old path) */
	int smmu_mode = 0, txb = 16, pollus = 100;
	PE_parse_boot_argn("sweetusbsmmu", &smmu_mode, sizeof(smmu_mode));
	PE_parse_boot_argn("sweetusbtxb", &txb, sizeof(txb));
	PE_parse_boot_argn("sweetusbpollus", &pollus, sizeof(pollus));
	PE_parse_boot_argn("sweetusbrecover", &ud_recover, sizeof(ud_recover));
	ud_recover = ud_recover ? 1 : 0;
	if (!ud_dma_uncached && smmu_mode == 0) {
		vm_offset_t va = 0;
		if (kmem_alloc_contig(kernel_map, &va, UD_TXB_SIZE, PAGE_MASK, 0, 0,
		    KMA_DATA | KMA_ZERO | KMA_PERMANENT, VM_KERN_MEMORY_IOKIT) == KERN_SUCCESS) {
			ppnum_t pn = pmap_find_phys(kernel_pmap, (addr64_t)va);
			if (pn) {
				ud_txb_pa = ptoa_64(pn);
				ud_txb_va = va;
			}
		}
		vm_offset_t rva = 0;
		if (kmem_alloc_contig(kernel_map, &rva, UD_RXB_SIZE, PAGE_MASK, 0, 0,
		    KMA_DATA | KMA_ZERO | KMA_PERMANENT, VM_KERN_MEMORY_IOKIT) == KERN_SUCCESS) {
			ppnum_t rpn = pmap_find_phys(kernel_pmap, (addr64_t)rva);
			if (rpn) {
				ud_rxb_pa = ptoa_64(rpn);
				ud_rxb_va = rva;
			}
		}
	}
	ud_txbatch = (txb >= 2 && txb <= UD_TXB_MAX && ud_txb_va) ? txb : 0;
	ud_poll_us = (pollus >= 50 && pollus <= 1000) ? pollus : 0;
	printf("SWEET USB: fast path: txbatch %d (0x%llx) rxring %d (%s at 0x%llx) poll_us %d; recover %d\n",
	    ud_txbatch, ud_txb_pa, ud_rxring, ud_rxb_va ? "ok" : "none", ud_rxb_pa, ud_poll_us, ud_recover);
	ud_if_create();
	if (ud_smmu_setup(ud.dma_pa) != 0) {
		printf("SWEET USB: SMMU setup failed; not starting the device\n");
		return;
	}

	ud_qmp_active = !cold_boot;
	if (cold_boot) {
		/*
		 * SYS-08/SYS-10 cold-boot init: bring up the femto HS PHY, then attempt
		 * QMP SuperSpeed PHY init (with CC orientation from PM7250B). If QMP PHY
		 * comes ready (PHYSTATUS=0), use its PIPE clock for 5 Gbps SuperSpeed;
		 * otherwise fall back to QSCRATCH UTMI clock for 480 Mbps High-Speed.
		 */
		if (!ud_qusb2_init()) {
			ud_hsphy_init();
		}
		if (ud_superspeed && ud_qmp_init()) {
			ud_qmp_active = true;
			if (ud.qs) {
				uint32_t cfg = usb_rd(ud.qs, QSCRATCH_GENERAL_CFG);
				usb_wr(ud.qs, QSCRATCH_GENERAL_CFG,
				    cfg & ~(PIPE_UTMI_CLK_SEL | PIPE3_PHYSTATUS_SW | PIPE_UTMI_CLK_DIS));
			}
		} else {
			ud_qmp_active = false;
			ud_qscratch_select_utmi_clk();
		}
		dwc_wr(GCTL, dwc_rd(GCTL) | (1u << 11));          /* CORESOFTRESET */
		dwc_wr(GUSB2PHYCFG, dwc_rd(GUSB2PHYCFG) | (1u << 31)); /* PHYSOFTRST */
		dwc_wr(GUSB3PIPECTL, dwc_rd(GUSB3PIPECTL) | (1u << 31));
		delay(1000);
		dwc_wr(GUSB2PHYCFG, dwc_rd(GUSB2PHYCFG) & ~(1u << 31));
		dwc_wr(GUSB3PIPECTL, dwc_rd(GUSB3PIPECTL) & ~(1u << 31));
		dwc_wr(GCTL, dwc_rd(GCTL) & ~(1u << 11));
		delay(1000);
		dwc_wr(GUSB2PHYCFG, 0x00002400u);                 /* 8-bit UTMI, USBTRDTIM=9, SUSPHY=0 */
		uint32_t gctl = dwc_rd(GCTL);
		gctl &= ~((3u << 12) | (3u << 4) | (0x1fffu << 19));
		gctl |= (2u << 12) | (1u << 16) | (1u << 0) | (2u << 19); /* PRTCAPDIR=dev, U2RSTECN, DSBLCLKGTNG, PWRDNSCALE=2 */
		dwc_wr(GCTL, gctl);
		printf("SWEET USB: cold-boot core init: GCTL 0x%08x GUSB2PHYCFG 0x%08x qmp=%d\n",
		    dwc_rd(GCTL), dwc_rd(GUSB2PHYCFG), ud_qmp_active ? 1 : 0);
	}

	/* Device controller soft reset (on fastboot boot, PHY and global setup stay as ABL left them). */
	dwc_wr(DCTL, DCTL_CSFTRST);
	int i;
	for (i = 0; i < 500 && (dwc_rd(DCTL) & DCTL_CSFTRST); i++) {
		delay(1000);
	}
	printf("SWEET USB: soft reset %s after %d ms, GCTL 0x%08x DCFG 0x%08x\n",
	    (dwc_rd(DCTL) & DCTL_CSFTRST) ? "STUCK" : "done", i, dwc_rd(GCTL), dwc_rd(DCFG));
	if (dwc_rd(DCTL) & DCTL_CSFTRST) {
		return;
	}

	printf("SWEET USB: step event buffer at 0x%llx\n", ud.dma_pa + UD_EVT);
	dwc_wr(GEVNTADRLO, (uint32_t)(ud.dma_pa + UD_EVT));
	dwc_wr(GEVNTADRHI, (uint32_t)((ud.dma_pa + UD_EVT) >> 32));
	dwc_wr(GEVNTSIZ, (1u << 31) | UD_EVT_SIZE);     /* interrupt masked: polled */
	dwc_wr(GEVNTCOUNT, dwc_rd(GEVNTCOUNT) & 0xffff);
	ud.evt_pos = 0;

	printf("SWEET USB: step dcfg\n");
	/* SuperSpeed (4, with HW fallback to HS) when QMP SS PHY is active and ud_superspeed=1; else HS (0). */
	uint32_t dcfg = dwc_rd(DCFG) & ~(7u | (0x7fu << 3));
	uint32_t devspd = (ud_qmp_active && ud_superspeed) ? 4u : 0u;
	dwc_wr(DCFG, dcfg | devspd);
	/* Events: disconnect, USB reset, connect done, wakeup, suspend, erratic error */
	dwc_wr(DEVTEN, UD_DEVTEN_MASK);

	printf("SWEET USB: step ep0 commands\n");
	/* Endpoint 0 OUT/IN: start config, control type, max packet 512 until connect done. */
	if (ud_epcmd(0, DEPCMD_DEPSTARTCFG, 0, 0, 0) ||
	    ud_epcmd(0, DEPCMD_SETEPCONFIG, (0u << 1) | (512u << 3), (1u << 8) | (1u << 10) | (0u << 25), 0) ||
	    ud_epcmd(0, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0) ||
	    ud_epcmd(1, DEPCMD_SETEPCONFIG, (0u << 1) | (512u << 3), (1u << 8) | (1u << 10) | (1u << 25), 0) ||
	    ud_epcmd(1, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0)) {
		printf("SWEET USB: endpoint 0 setup failed\n");
		return;
	}
	dwc_wr(DALEPENA, 0x3);
	printf("SWEET USB: step start setup\n");
	ud_start_setup();
	printf("SWEET USB: step qscratch\n");
	if (!cold_boot && !ud_qusb2_init()) {
		ud_hsphy_init();
	}
	ud_qscratch_vbus_override();

	dwc_wr(DCTL, dwc_rd(DCTL) | DCTL_RUN_STOP);
	for (i = 0; i < 500 && (dwc_rd(DSTS) & DSTS_DEVCTRLHLT); i++) {
		delay(1000);
	}
	printf("SWEET USB: running (DSTS 0x%08x after %d ms), DMA at 0x%llx\n", dwc_rd(DSTS), i, ud.dma_pa);
	ud_irq_on = sweet_spi_attach(DWC3_IRQ_INTID, false, ud_irq, NULL);
	printf("SWEET USB: event IRQ INTID %u %s\n", DWC3_IRQ_INTID, ud_irq_on ? "attached" : "unavailable (poll)");
	if (kernel_thread_start(ud_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
	int livelog = 1;
	PE_parse_boot_argn("sweetusblog", &livelog, sizeof(livelog));
	if (livelog && ud.ifp != NULL && kernel_thread_start(ud_log_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
	if (ud.ifp != NULL && kernel_thread_start(ud_netlog_thread, NULL, &thread) == KERN_SUCCESS) {   /* 1313 */
		thread_deallocate(thread);
		printf("SWEET NETLOG: klog as UDP 192.168.7.2 -> 192.168.7.1:%d from the kernel (kern.sweet_netlog %d)\n",
		    NL_PORT, sweet_netlog);
	}
	if (ud.ifp != NULL && kernel_thread_start(ud_cmd_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
	if (ud.ifp != NULL) {
		extern void sweet_files_start(void);
		sweet_files_start();    /* tcp 2223: bsd/dev/sweet_files.c */
	}
}
#endif /* ARM64_BOARD_CONFIG_SWEET */
