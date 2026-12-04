/*
 * redfin (Pixel 5) vibration motor: TI DRV2624 (LRA, open loop) at I2C 0x5a on GENI SE9
 * (QUPv3 wrapper 1 SE3, 0x0098c000), enable/reset line PM7250B GPIO1.
 *
 * Sources: lito-redfin-haptics.dtsi and drivers/input/misc/drv2624.c (redbull kernel), the
 * live DT (i2c@98c000, pins gpio46/47 "qup13" = TLMM WEST, function 1), gcc-lito.c
 * (wrap1 s3 RCG 0x183a0 / CBCR 0x1839c, vote 0x52008 bits 18-21 + 25). The GENI I2C FIFO
 * code is sweet_touch.c's (sunfish SE7) with this SE's addresses.
 *
 * Boot-arg sweethaptic=1: bring it up (once, on its own thread, 8 s after start);
 * sweethaptic=2: also one 80 ms buzz when it is ready. sweet_haptic_buzz(ms, strength)
 * (strength 1..127, open-loop RTP level) is the kernel API; the poke/command line
 * "v MS [STRENGTH]" calls it (tools/flame-cmd.py 'v 200').
 *
 * 0912: for iOS, sysctl kern.sweet_haptic (write-only, any user) queues one pulse for the
 * driver's thread, which stays up after bring-up and plays requests in order, newest
 * winning: value = ms | strength << 16 (ms 1..2000, strength 1..127; 0 = defaults). The
 * caller never waits on I2C. SweetHaptics.dylib (phone/haptics) maps UIKit's feedback
 * generators and AudioServicesPlaySystemSound(kSystemSoundID_Vibrate) onto it.
 *
 * 0914: the worker follows a level instead of playing fixed pulses: sweet_haptic_drive(strength,
 * ms) keeps the motor on at that RTP level for at least ms more (a newer level replaces it at
 * once), then stops it. /dev/redwood-haptic (bsd/dev/sweet_audio.c) drives it from the waveform
 * iOS plays on its "Actuator" audio device, as on an iPhone X. At most HAP_MAX_ON_MS on without a
 * break, then it rests as long.
 *
 * Writes outside the SE and the motor: GCC branch votes and the SE9 RCG (XO), the two TLMM
 * pin configs, and three PM7250B GPIO1 registers (output high = motor enabled).
 */
#if defined(ARM64_BOARD_CONFIG_SWEET)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include "sweet_spmi.h"

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern kern_return_t thread_terminate(thread_t);
extern kern_return_t kernel_thread_start(thread_continue_t, void *, thread_t *);
extern void thread_deallocate(thread_t);
void sweet_haptic_init(void);
int sweet_haptic_buzz(unsigned ms, unsigned strength);
int sweet_haptic_request(unsigned ms, unsigned strength);
int sweet_haptic_drive(unsigned ms, unsigned strength);

#define HAP_SE_PA       0x0098c000u
#define HAP_GCC_PA      0x00100000u
#define HAP_TLMM_PA     0x0f500000u     /* TLMM 0x0f000000 + WEST tile */
#define HAP_PIN_SDA     46
#define HAP_PIN_SCL     47
#define HAP_GCC_VOTE    0x52008u        /* APCS_CLOCK_BRANCH_ENA_VOTE_1 */
#define HAP_GCC_BITS    ((0xfu << 18) | (1u << 25))     /* wrap1 core_2x, core, m_ahb, s_ahb; s3 */
#define HAP_RCG         0x183a0u
#define HAP_ADDR        0x5au

/* SPMI (PMIC arbiter v5, as shim/spmi.c): PM7250B is SID 2, GPIO1 = peripheral 0xc0 */
#define SP_CORE_PA      0x0c440000u
#define SP_CHNLS_PA     0x0c600000u
#define SP_OBS_PA       0x0e600000u
#define SP_CNFG_PA      0x0c40a000u

/* GENI */
#define SE_STATUS       0x040u
#define SE_MCLK         0x048u
#define SE_FW           0x068u
#define SE_CLK_SEL      0x07cu
#define SE_DMA          0x258u
#define SE_TX_LEN       0x26cu
#define SE_RX_LEN       0x270u
#define SE_SCL          0x278u
#define SE_CMD          0x600u
#define SE_CTRL         0x604u
#define SE_IRQ          0x610u
#define SE_IRQ_EN       0x614u
#define SE_IRQ_CLR      0x618u
#define SE_TX           0x700u
#define SE_RX           0x780u
#define SE_TX_COUNT     0x800u
#define SE_RX_COUNT     0x804u
#define SE_TX_WM        0x80cu
#define SE_HW_TX        0xe24u
#define SE_HW_RX        0xe28u
#define SE_RX_WM_IRQ    (1u << 26)
#define SE_RX_LAST      (1u << 27)
#define SE_TX_WM_IRQ    (1u << 30)
#define SE_DONE         (1u << 0)
#define SE_NACK         (1u << 10)
#define SE_ERRORS       (0x3eu | (1u << 9) | (1u << 10) | (1u << 12) | (1u << 13) | (3u << 24) | (3u << 28))
#define SE_EVENTS       (SE_DONE | SE_ERRORS | SE_RX_WM_IRQ | SE_RX_LAST | SE_TX_WM_IRQ)
#define SE_PACK0        0x0007f8feu
#define SE_PACK1        0x000ffefeu

/* DRV2624 */
#define DRV_ID          0x00
#define DRV_STATUS      0x01
#define DRV_INT_EN      0x02
#define DRV_MODE        0x07
#define DRV_CONTROL1    0x08
#define DRV_GO          0x0c
#define DRV_CONTROL2    0x0d
#define DRV_RTP         0x0e
#define DRV_RATED       0x1f
#define DRV_OD_CLAMP    0x20
#define DRV_CAL_COMP    0x21
#define DRV_CAL_BEMF    0x22
#define DRV_LOOP        0x23
#define DRV_DRIVE_TIME  0x27
#define DRV_BLK_IDISS   0x28
#define DRV_ZC_OD       0x29
#define DRV_LRA_OL_CTRL 0x2c
#define DRV_OL_PERIOD_H 0x2e
#define DRV_OL_PERIOD_L 0x2f

static struct {
	vm_offset_t se, gcc, tlmm, sp_core, sp_cnfg;
	bool ready, dead;
	uint32_t irq_last;
	unsigned sent, got;
} hp;
static LCK_GRP_DECLARE(sweet_haptic_grp, "sweet_haptic");
static LCK_MTX_DECLARE(sweet_haptic_lock, &sweet_haptic_grp);
static int hap_sleep_chan;
static int hap_req_chan;
static volatile uint32_t hap_req;       /* pending: ms | strength << 16; 0 = none */
static volatile uint32_t hap_reqs;
#define HAP_MAX_ON_MS   1500u

static uint32_t
hap_rd(vm_offset_t base, uint32_t off)
{
	uint32_t v = *(volatile uint32_t *)(base + off);
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

static void
hap_wr(vm_offset_t base, uint32_t off, uint32_t val)
{
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(base + off) = val;
	__asm__ volatile("dsb osh" ::: "memory");
}

static void
hap_sleep(unsigned ms)
{
	uint64_t deadline;
	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
	(void)assert_wait_deadline(&hap_sleep_chan, THREAD_UNINT, deadline);
	thread_block(THREAD_CONTINUE_NULL);
}

static bool
hap_wait_clear(vm_offset_t base, uint32_t off, uint32_t mask)
{
	for (unsigned i = 0; i < 5000; ++i) {
		if (!(hap_rd(base, off) & mask)) {
			return true;
		}
		delay(1);
	}
	return false;
}

/* ---- PM7250B GPIO1 through the APPS EE's SPMI channel (shim/spmi.c) ---- */

static int
hap_spmi(unsigned sid, unsigned addr, bool write, uint8_t *val)
{
	unsigned ppid = (sid << 8) | ((addr >> 8) & 0xffu), n = hap_rd(hp.sp_core, 4) & 0x7ffu, apid = 0xffff, own = 7;
	for (unsigned i = 0; i < n && i < 512; i++) {
		uint32_t map = hap_rd(hp.sp_core, 0x900u + 4u * i);
		if (!map || ((map >> 8) & 0xfffu) != ppid) {
			continue;
		}
		unsigned o = hap_rd(hp.sp_cnfg, 0x700u + 4u * i) & 7u;
		if (apid == 0xffff || o == 0) {
			apid = i;
			own = o;
		}
	}
	if (apid == 0xffff || (write && own != 0)) {
		printf("SWEET HAPTIC: spmi %s %x:%x refused (apid %#x owner %u)\n", write ? "write" : "read", sid, addr, apid, own);
		return -1;
	}
	vm_offset_t ch = ml_io_map(write ? SP_CHNLS_PA + 0x10000u * apid : SP_OBS_PA + 0x80u * apid, 0x1000);
	if (!ch) {
		return -1;
	}
	int bus = sweet_spmi_bus_lock();        /* 1062 */
	if (write) {
		hap_wr(ch, 0x10, *val);
	}
	hap_wr(ch, 0x00, ((write ? 0u : 1u) << 27) | ((addr & 0xffu) << 4));
	for (unsigned i = 0; i < 1000; i++) {
		uint32_t st = hap_rd(ch, 0x08);
		if (st & 1u) {
			if (st & 0x0eu) {
				sweet_spmi_bus_unlock(bus);
				printf("SWEET HAPTIC: spmi %x:%x status %#x\n", sid, addr, st);
				return -1;
			}
			if (!write) {
				*val = (uint8_t)hap_rd(ch, 0x18);
			}
			sweet_spmi_bus_unlock(bus);
			return 0;
		}
		delay(1);
	}
	sweet_spmi_bus_unlock(bus);
	printf("SWEET HAPTIC: spmi %x:%x timeout\n", sid, addr);
	return -1;
}

/* GPIO1 (0xc000): DIG_OUT_SOURCE_CTL 0x44 = 0x80 (high), MODE_CTL 0x40 = 1 (output), EN_CTL 0x46 = 0x80 */
static bool
hap_enable_line(void)
{
	uint8_t type = 0, sub = 0;
	if (hap_spmi(2, 0xc004, false, &type) || hap_spmi(2, 0xc005, false, &sub)) {
		return false;
	}
	if (type != 0x10) {
		printf("SWEET HAPTIC: PM7250B 0xc000 is type %#x subtype %#x, not a GPIO\n", type, sub);
		return false;
	}
	static const struct { uint16_t addr; uint8_t val; } seq[] = { { 0xc044, 0x80 }, { 0xc040, 0x01 }, { 0xc046, 0x80 } };
	for (unsigned i = 0; i < sizeof(seq) / sizeof(seq[0]); i++) {
		uint8_t v = seq[i].val;
		if (hap_spmi(2, seq[i].addr, true, &v)) {
			return false;
		}
	}
	uint8_t mode = 0, src = 0, en = 0;
	(void)hap_spmi(2, 0xc040, false, &mode);
	(void)hap_spmi(2, 0xc044, false, &src);
	(void)hap_spmi(2, 0xc046, false, &en);
	printf("SWEET HAPTIC: PM7250B GPIO1 (subtype %#x) mode %#x out %#x en %#x\n", sub, mode, src, en);
	return true;
}

/* ---- SE9 clocks, pins, FIFO mode (sweet_touch.c) ---- */

static bool
hap_clocks(void)
{
	hap_wr(hp.gcc, HAP_GCC_VOTE, hap_rd(hp.gcc, HAP_GCC_VOTE) | HAP_GCC_BITS);
	uint32_t cfg = hap_rd(hp.gcc, HAP_RCG + 4u), dfs = hap_rd(hp.gcc, HAP_RCG + 0x14u);
	printf("SWEET HAPTIC: gcc vote %#x rcg %#x cfg %#x dfs %#x\n", hap_rd(hp.gcc, HAP_GCC_VOTE),
	    hap_rd(hp.gcc, HAP_RCG), cfg, dfs);
	if (dfs & 1u) {
		cfg = hap_rd(hp.gcc, HAP_RCG + 0x1cu);
		if ((cfg & 0x371fu) != 1u) {
			printf("SWEET HAPTIC: DFS level 0 %#x is not XO/1\n", cfg);
			return false;
		}
	} else {
		cfg = (cfg & ~(0x371fu | (1u << 20))) | 1u;      /* XO, divider 1: 19.2 MHz */
		hap_wr(hp.gcc, HAP_RCG + 4u, cfg);
		hap_wr(hp.gcc, HAP_RCG, hap_rd(hp.gcc, HAP_RCG) | 1u);
		if (!hap_wait_clear(hp.gcc, HAP_RCG, 1u)) {
			printf("SWEET HAPTIC: RCG update timeout\n");
			return false;
		}
	}
	/*
	 * 0909: s_ahb (0x18008) is hardware clock gated (gcc-lito hwcg_reg 0x18008, HW_CTL bit 1 set): its
	 * CLK_OFF reads 1 while idle (r9: 0x80000002), so only the other branches must report running.
	 */
	uint32_t sahb = hap_rd(hp.gcc, 0x18008);
	if (sahb & 2u) {
		printf("SWEET HAPTIC: s_ahb %#x is hardware gated: not checked\n", sahb);
	}
	static const uint32_t branches[] = { 0x18004, 0x18008, 0x23138, 0x23140, 0x1839c };
	for (unsigned i = 0; i < sizeof(branches) / sizeof(branches[0]); ++i) {
		if (branches[i] == 0x18008 && (sahb & 2u)) {
			continue;
		}
		if (!hap_wait_clear(hp.gcc, branches[i], 1u << 31)) {
			printf("SWEET HAPTIC: GCC branch %#x halted (%#x)\n", branches[i], hap_rd(hp.gcc, branches[i]));
			return false;
		}
	}
	return true;
}

static void
hap_pins(void)
{
	for (unsigned pin = HAP_PIN_SDA; pin <= HAP_PIN_SCL; pin++) {
		uint32_t off = 0x1000u * pin;           /* pinctrl-lito: tile base + 0x1000 * gpio */
		uint32_t cfg = hap_rd(hp.tlmm, off);
		cfg = (cfg & ~0x3ffu) | (1u << 2);      /* function 1 (qup13), no pull, 2 mA, input */
		hap_wr(hp.tlmm, off, cfg);
	}
}

static bool
hap_se_init(void)
{
	uint32_t fw = hap_rd(hp.se, SE_FW), tx = hap_rd(hp.se, SE_HW_TX), rx = hap_rd(hp.se, SE_HW_RX);
	printf("SWEET HAPTIC: se9 fw %#x proto %u status %#x tx %#x rx %#x\n", fw, (fw >> 8) & 0xffu,
	    hap_rd(hp.se, SE_STATUS), tx, rx);
	if (((fw >> 8) & 0xffu) != 3u || (hap_rd(hp.se, 0x64) & 1u) ||
	    ((tx >> 24) & 0x3fu) != 32u || ((rx >> 24) & 0x3fu) != 32u ||
	    ((tx >> 16) & 0x3fu) < 2u || ((rx >> 16) & 0x3fu) < 2u) {
		printf("SWEET HAPTIC: SE9 has no I2C firmware with 32-bit FIFOs (proto %u)\n", (fw >> 8) & 0xffu);
		return false;
	}
	if (hap_rd(hp.se, SE_STATUS) & 0x1001u) {
		printf("SWEET HAPTIC: SE9 busy (shared with another EE?)\n");
		return false;
	}
	hap_wr(hp.se, 0xe18, 0);
	hap_wr(hp.se, 0xe1c, 0);
	hap_wr(hp.se, 0x644, 0);
	hap_wr(hp.se, SE_IRQ_CLR, 0xffffffffu);
	hap_wr(hp.se, 0x648, 0xffffffffu);
	hap_wr(hp.se, SE_DMA, 0);
	hap_wr(hp.se, 0x28, hap_rd(hp.se, 0x28) | 0x7fu);
	hap_wr(hp.se, 0xe30, hap_rd(hp.se, 0xe30) | 0x0fu);
	hap_wr(hp.se, 0x24, 0x7f);
	hap_wr(hp.se, 0x20, 1);
	hap_wr(hp.se, SE_CLK_SEL, 0);
	hap_wr(hp.se, SE_MCLK, (7u << 4) | 1u);
	hap_wr(hp.se, SE_SCL, (10u << 20) | (11u << 10) | 26u);        /* 100 kHz from 19.2 MHz */
	hap_wr(hp.se, 0x254, 0);
	hap_wr(hp.se, 0x260, SE_PACK0);
	hap_wr(hp.se, 0x264, SE_PACK1);
	hap_wr(hp.se, 0x284, SE_PACK0);
	hap_wr(hp.se, 0x288, SE_PACK1);
	hap_wr(hp.se, SE_TX_WM, 0);
	hap_wr(hp.se, 0x810, 0);
	hap_wr(hp.se, 0x814, ((rx >> 16) & 0x3fu) - 1u);
	hap_wr(hp.se, SE_IRQ_EN, SE_EVENTS);
	return hap_rd(hp.se, 0x260) == SE_PACK0 && hap_rd(hp.se, 0x284) == SE_PACK0 &&
	       !(hap_rd(hp.se, SE_TX_COUNT) & 0xfffffffu) && !(hap_rd(hp.se, SE_RX_COUNT) & 0x1ffffffu);
}

static void
hap_abort(void)
{
	hap_wr(hp.se, SE_CTRL, 2);
	for (unsigned i = 0; i < 5000 && !(hap_rd(hp.se, SE_IRQ) & (1u << 5)); ++i) {
		delay(1);
	}
	for (unsigned i = 0; i < 64 && (hap_rd(hp.se, SE_RX_COUNT) & 0x1ffffffu); ++i) {
		(void)hap_rd(hp.se, SE_RX);
	}
	hap_wr(hp.se, SE_IRQ_CLR, 0xffffffffu);
	if (!hap_wait_clear(hp.se, SE_STATUS, 1u)) {
		hp.dead = true;
		printf("SWEET HAPTIC: abort failed; stopping\n");
	}
}

/* One FIFO message: TX at most 8 bytes or RX at most 8 bytes (sweet_touch.c touch_msg_run). */
static int
hap_msg_to(uint8_t addr, const uint8_t *tx, unsigned nt, uint8_t *rx, unsigned nr, bool stretch)
{
	if (hp.dead || nt > 64 || nr > 8 || (nt && nr) || (!nt && !nr)) {
		return EIO;
	}
	if (!hap_wait_clear(hp.se, SE_STATUS, 1u)) {
		hp.dead = true;
		return EBUSY;
	}
	hp.sent = hp.got = 0;
	hap_wr(hp.se, SE_IRQ_CLR, 0xffffffffu);
	hap_wr(hp.se, SE_TX_WM, nt ? 1u : 0u);
	hap_wr(hp.se, nr ? SE_RX_LEN : SE_TX_LEN, nr ? nr : nt);
	hap_wr(hp.se, SE_CMD, ((nr ? 2u : 1u) << 27) | ((uint32_t)addr << 9) | (stretch ? 4u : 0u));
	int err = ETIMEDOUT;
	for (unsigned i = 0; i < 20000; ++i) {
		uint32_t irq = hp.irq_last = hap_rd(hp.se, SE_IRQ);
		if (irq & SE_ERRORS) {
			err = (irq & SE_NACK) ? ENXIO : EIO;
			for (unsigned j = 0; j < 5000 && !(irq & SE_DONE); ++j) {
				delay(1);
				irq = hap_rd(hp.se, SE_IRQ);
			}
			if ((irq & SE_DONE) && !(hap_rd(hp.se, SE_STATUS) & 1u)) {
				hap_wr(hp.se, SE_IRQ_CLR, irq);
				return err;
			}
			break;
		}
		if (nt && !hp.sent && (irq & SE_TX_WM_IRQ)) {
			for (unsigned w = 0; w * 4u < nt; ++w) {
				uint32_t word = 0;
				for (unsigned j = 0; j < 4 && w * 4u + j < nt; ++j) {
					word |= (uint32_t)tx[w * 4u + j] << (8u * j);
				}
				hap_wr(hp.se, SE_TX, word);
			}
			hp.sent = nt;
			hap_wr(hp.se, SE_TX_WM, 0);
		}
		uint32_t count = hap_rd(hp.se, SE_RX_COUNT) & 0x1ffffffu;
		if (count > 4) {
			err = EIO;
			break;
		}
		while (count--) {
			uint32_t word = hap_rd(hp.se, SE_RX);
			for (unsigned j = 0; j < 4 && hp.got < nr; ++j) {
				rx[hp.got++] = (uint8_t)(word >> (8u * j));
			}
		}
		if (irq & SE_DONE) {
			irq = hap_rd(hp.se, SE_IRQ);
			if (irq & SE_ERRORS) {
				continue;
			}
			hap_wr(hp.se, SE_IRQ_CLR, irq);
			return hp.got == nr && hp.sent == nt ? 0 : EIO;
		}
		hap_wr(hp.se, SE_IRQ_CLR, irq & (SE_RX_WM_IRQ | SE_RX_LAST | SE_TX_WM_IRQ));
		delay(1);
	}
	hap_abort();
	return err;
}

static int
hap_msg(const uint8_t *tx, unsigned nt, uint8_t *rx, unsigned nr, bool stretch)
{
	return hap_msg_to(HAP_ADDR, tx, nt, rx, nr, stretch);
}

static int
drv_read(uint8_t reg, uint8_t *val)
{
	int err = hap_msg(&reg, 1, NULL, 0, true);
	return err ? err : hap_msg(NULL, 0, val, 1, false);
}

static int
drv_write(uint8_t reg, uint8_t val)
{
	uint8_t b[2] = { reg, val };
	return hap_msg(b, 2, NULL, 0, false);
}

static int
drv_bits(uint8_t reg, uint8_t mask, uint8_t val)
{
	uint8_t old = 0;
	int err = drv_read(reg, &old);
	return err ? err : drv_write(reg, (uint8_t)((old & ~mask) | (val & mask)));
}

/* drv2624.c dev_init_platform_data with lito-redfin-haptics.dtsi's values */
static int
drv_config(void)
{
	const unsigned lra = 172, ol_lra = 155;
	uint8_t drive_time = (uint8_t)(5 * (1000 - lra) / lra);
	unsigned ol_period = 1000000000u / (24615u * ol_lra);
	int err = 0;
	err |= drv_bits(DRV_MODE, 0x0c, 0x02 << 2);                     /* pin: interrupt */
	err |= drv_bits(DRV_CONTROL1, 0x80 | 0x40 | 0x10, 0x80 | 0x40 | 0x10);  /* LRA, open loop, auto brake ok */
	err |= drv_bits(DRV_CONTROL2, 0x80, 0x00);                      /* LRA library */
	err |= drv_write(DRV_RATED, 109);
	err |= drv_write(DRV_OD_CLAMP, 161);
	err |= drv_bits(DRV_DRIVE_TIME, 0x1f | 0x80, drive_time);
	err |= drv_bits(DRV_OL_PERIOD_H, 0x03, (uint8_t)((ol_period >> 8) & 3));
	err |= drv_write(DRV_OL_PERIOD_L, (uint8_t)ol_period);
	err |= drv_bits(DRV_LRA_OL_CTRL, 0x01, 1);                      /* sine */
	err |= drv_write(DRV_CAL_COMP, 18);
	err |= drv_write(DRV_CAL_BEMF, 150);
	err |= drv_bits(DRV_LOOP, 0x03, 0);
	err |= drv_bits(DRV_LOOP, 0x0c, 0);
	err |= drv_bits(DRV_LOOP, 0x70, 0);
	err |= drv_bits(DRV_BLK_IDISS, 0xf0, 2 << 4);
	err |= drv_bits(DRV_BLK_IDISS, 0x0f, 2);
	err |= drv_bits(DRV_ZC_OD, 0x03, 0);
	err |= drv_bits(DRV_CONTROL2, 0x20, 1 << 5);                    /* 1 ms waveform interval */
	err |= drv_bits(DRV_MODE, 0x03, 0x00);                          /* RTP */
	return err;
}

int
sweet_haptic_buzz(unsigned ms, unsigned strength)
{
	if (!hp.ready || hp.dead) {
		printf("SWEET HAPTIC: not ready\n");
		return ENXIO;
	}
	if (ms == 0 || ms > 2000) {
		ms = 60;
	}
	if (strength == 0 || strength > 127) {
		strength = 127;
	}
	lck_mtx_lock(&sweet_haptic_lock);
	int err = drv_bits(DRV_MODE, 0x03, 0x00);
	err |= drv_write(DRV_RTP, (uint8_t)strength);
	err |= drv_bits(DRV_GO, 0x01, 0x01);
	if (!err) {
		hap_sleep(ms);
	}
	err |= drv_bits(DRV_GO, 0x01, 0x00);
	uint8_t st = 0;
	(void)drv_read(DRV_STATUS, &st);
	lck_mtx_unlock(&sweet_haptic_lock);
	static unsigned logs;
	if (logs++ < 6 || err) {
		printf("SWEET HAPTIC: buzz %u ms strength %u -> %d (status %#x)\n", ms, strength, err, st);
	}
	return err ? EIO : 0;
}

static void
hap_thread(void *arg __unused, wait_result_t wr __unused)
{
	uint32_t mode = 0;
	PE_parse_boot_argn("sweethaptic", &mode, sizeof(mode));
	hap_sleep(8000);
	hp.gcc = ml_io_map(HAP_GCC_PA, 0x60000);
	hp.se = ml_io_map(HAP_SE_PA, 0x4000);
	hp.tlmm = ml_io_map(HAP_TLMM_PA, 0x40000);
	hp.sp_core = ml_io_map(SP_CORE_PA, 0x2000);
	hp.sp_cnfg = ml_io_map(SP_CNFG_PA, 0x1000);
	if (!hp.gcc || !hp.se || !hp.tlmm || !hp.sp_core || !hp.sp_cnfg) {
		printf("SWEET HAPTIC: mapping failed\n");
		goto out;
	}
	if (!hap_enable_line()) {
		goto out;
	}
	hap_sleep(5);
	if (!hap_clocks()) {
		goto out;
	}
	hap_pins();
	if (!hap_se_init()) {
		goto out;
	}
	uint8_t id = 0xff, st = 0xff;
	int err = drv_read(DRV_ID, &id);
	(void)drv_read(DRV_STATUS, &st);
	printf("SWEET HAPTIC: drv2624 id %#x status %#x (err %d, irq %#x)\n", id, st, err, hp.irq_last);
	if (err || (id & 0xf0) != 0x00) {
		printf("SWEET HAPTIC: no DRV2624 at 0x5a\n");
		goto out;
	}
	err = drv_config();
	printf("SWEET HAPTIC: configured (LRA open loop, rated 109, clamp 161) -> %d\n", err);
	if (!err) {
		hp.ready = true;
		if (mode >= 2) {
			(void)sweet_haptic_buzz(80, 127);
		}
	}
	/* 0912/0914: the worker: the motor on at the newest level until its time is up. */
	{
		bool on = false;
		uint8_t level = 0;
		uint64_t until = 0, on_since = 0, rest_until = 0;
		unsigned drives = 0;
		while (hp.ready && !hp.dead) {
			uint64_t now = mach_absolute_time(), deadline;
			if (on) {
				deadline = until;
			} else {
				clock_interval_to_deadline(60000, NSEC_PER_MSEC, &deadline);
			}
			(void)assert_wait_deadline(&hap_req_chan, THREAD_UNINT, deadline);
			if (hap_req != 0 || (on && now >= until)) {
				clear_wait(current_thread(), THREAD_AWAKENED);
			} else {
				thread_block(THREAD_CONTINUE_NULL);
			}
			now = mach_absolute_time();
			uint32_t req = __atomic_exchange_n(&hap_req, 0, __ATOMIC_ACQ_REL);
			if (req && now >= rest_until) {
				unsigned ms = req & 0xffffu, strength = (req >> 16) & 0xffu;
				uint64_t t;
				clock_interval_to_deadline(ms, NSEC_PER_MSEC, &t);
				int err = 0;
				lck_mtx_lock(&sweet_haptic_lock);
				if (!on) {
					err |= drv_bits(DRV_MODE, 0x03, 0x00);
					err |= drv_write(DRV_RTP, (uint8_t)strength);
					err |= drv_bits(DRV_GO, 0x01, 0x01);
					on = true;
					on_since = now;
					until = t;
				} else {
					if (strength != level) {
						err |= drv_write(DRV_RTP, (uint8_t)strength);
					}
					until = t > until ? t : until;
				}
				lck_mtx_unlock(&sweet_haptic_lock);
				level = (uint8_t)strength;
				if (drives++ < 12 || err) {
					printf("SWEET HAPTIC: drive %u ms level %u%s -> %d\n", ms, strength,
					    on && now != on_since ? " (held)" : "", err);
				}
				if (err) {
					hp.dead = true;
				}
			}
			uint64_t max_on;
			nanoseconds_to_absolutetime((uint64_t)HAP_MAX_ON_MS * NSEC_PER_MSEC, &max_on);
			if (on && (now >= until || hp.dead || now - on_since >= max_on)) {
				lck_mtx_lock(&sweet_haptic_lock);
				(void)drv_bits(DRV_GO, 0x01, 0x00);
				lck_mtx_unlock(&sweet_haptic_lock);
				if (now - on_since >= max_on) {
					rest_until = now + max_on;
					printf("SWEET HAPTIC: on for %u ms: resting as long\n", HAP_MAX_ON_MS);
				}
				on = false;
				level = 0;
			}
		}
	}
out:
	(void)thread_terminate(current_thread());
	thread_block(THREAD_CONTINUE_NULL);
}

/*
 * 0919: another device on SE9 (the SLG51000 camera PMIC at 0x75, bsd/dev/sweet_cam.c): write nt bytes,
 * then (with a repeated start) read nr bytes, under the motor's lock. Only once the bus is up.
 */
int sweet_se9_xfer(uint8_t addr, const uint8_t *tx, unsigned nt, uint8_t *rx, unsigned nr);
int
sweet_se9_xfer(uint8_t addr, const uint8_t *tx, unsigned nt, uint8_t *rx, unsigned nr)
{
	if (!hp.ready || hp.dead || addr == HAP_ADDR || nt == 0 || nt > 64 || nr > 8) {
		return ENXIO;
	}
	lck_mtx_lock(&sweet_haptic_lock);
	int err = hap_msg_to(addr, tx, nt, NULL, 0, nr != 0);
	if (!err && nr) {
		err = hap_msg_to(addr, NULL, 0, rx, nr, false);
	}
	lck_mtx_unlock(&sweet_haptic_lock);
	return err;
}

/* The motor on at strength (1..127) for at least ms more, from the driver's thread; newest wins. */
int
sweet_haptic_drive(unsigned ms, unsigned strength)
{
	if (!hp.ready || hp.dead) {
		return ENXIO;
	}
	ms = ms == 0 ? 1 : ms > 2000 ? 2000 : ms;
	strength = strength == 0 ? 1 : strength > 127 ? 127 : strength;
	__atomic_store_n(&hap_req, ms | (strength << 16), __ATOMIC_RELEASE);
	hap_reqs++;
	thread_wakeup(&hap_req_chan);
	return 0;
}

/* A pulse (kern.sweet_haptic): 0 = defaults (60 ms, full strength). */
int
sweet_haptic_request(unsigned ms, unsigned strength)
{
	if (!hp.ready || hp.dead) {
		return ENXIO;
	}
	if (ms == 0 || ms > 2000) {
		ms = 60;
	}
	if (strength == 0 || strength > 127) {
		strength = 127;
	}
	return sweet_haptic_drive(ms, strength);
}

static int
sysctl_sweet_haptic SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0;
	int changed = 0;
	int error = sysctl_io_number(req, (int)hap_reqs, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	return sweet_haptic_request((unsigned)value & 0xffffu, ((unsigned)value >> 16) & 0xffu);
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_haptic, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_haptic, "I", "SWEET vibration: write ms | strength << 16");

void
sweet_haptic_init(void)
{
	uint32_t mode = 0;
	PE_parse_boot_argn("sweethaptic", &mode, sizeof(mode));
	if (!mode) {
		return;
	}
	thread_t t;
	if (kernel_thread_start(hap_thread, NULL, &t) == KERN_SUCCESS) {
		thread_deallocate(t);
	}
}
#endif /* ARM64_BOARD_CONFIG_SWEET */
