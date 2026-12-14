/*
 * redfin 1067 (P4 phase 1, research/cc/P4-design.md s.2/s.7): the kernel owns the GLINK edge to the modem (MPSS) and QRTR
 * node 1 on it, instead of wland's userland link (phone/wifi/glink.c + link.c, polled through /dev/pmem).
 *
 * Boot-arg sweetbb (bitmask, RO mirror kern.sweet_bb; default 0 = nothing here runs, wland keeps its own link):
 *   0x01  kernel link: SMEM items 478/479/480 with the modem, the IPCRTR channel, QRTR node 1, and /dev/sweet-mqrtr for
 *         wland (raw QRTR packets: wland keeps its own ports, servers and clients: WLFW, cell.c, rmtfs/tftp/pd-mapper, ipaqmi,
 *         ssctl). wland still boots the modem (PAS) and then says MQRTR_IOC_UP; the link is (re)made at each UP.
 *   0x02  kernel QMI router (sweet_qmux.c) behind the AppleBasebandPCI stand-in's qmux1/qmux2 (needs sweetabp & 1);
 *         implies 0x01. /dev/abpbridge refuses to open (wland's abpbridge stays off).
 *   0x04.. later phases (bb_ctl, rfs, data plane): accepted and ignored here.
 *
 * /dev/sweet-mqrtr (root 0600, one opener):
 *   ioctl MQRTR_IOC_UP (u32 timeout ms): (re)make the link after the modem was (re)started: our FIFO ends start over,
 *         GLINK VERSION, wait for the modem's IPCRTR open (as wland's link_up). 0 or ETIMEDOUT / ENXIO.
 *   read()  one packet: struct sbb_qrtr_hdr (32 bytes, as on the wire) + payload (hdr.size bytes). Everything from the
 *         modem that is not for the kernel: DATA to wland's ports, the modem's control packets (NEW/DEL_SERVER, BYE,
 *         DEL_CLIENT, RESUME_TX, ...); HELLO is answered here and not passed on. At open, the servers already known are
 *         given again as NEW_SERVER packets. Blocks unless O_NONBLOCK; select() works. 8192 packets / 4 MiB wait at most,
 *         more are dropped and counted.
 *   write() one packet the same way: header (type, src_port, dst_node, dst_port, size; src_node and version are set here)
 *         + payload. With 0x02, wland may not use the router's ports (0x4000..0x43ff): EPERM.
 * The link is polled by one kernel thread "sweetbb" (1 ms while there was traffic in the last 2 s, else
 * kern.sweet_mlink_idle_us, default 4000), as wland's link_poll did; IPCC interrupt: not used yet (phase 1 = poll).
 * sysctls: RO kern.sweet_bb, RO kern.sweet_bb_state (link + servers + queues), RW kern.sweet_mlink_idle_us,
 *   RW kern.sweet_mdm_up (reads the link state 0 down / 1 version done / 2 IPCRTR open; write 1 = make the link again).
 * Log lines "SWEET BB:". Nothing here returns to fastboot, ever.
 */
#if defined(ARM64_BOARD_CONFIG_SWEET)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/proc.h>
#include <sys/uio.h>
#include <sys/select.h>
#include <sys/ioccom.h>
#include <sys/sysctl.h>
#include <sys/vnode.h>
#include <miscfs/devfs/devfs.h>
#include <kern/locks.h>
#include <kern/kalloc.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <os/atomic_private.h>
#include "sweet_bb.h"
#include "sweet_ssr.h"                  /* 1070 */
#include "sweet_ipa.h"                  /* 1076 */
#include "sweet_stall.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t kernel_thread_start(thread_continue_t, void *, thread_t *);
extern void thread_deallocate(thread_t);
extern lck_mtx_t redwood_smem_alloc_lock;      /* sweet_adsp.c: our side's SMEM allocations, under the TCSR mutex too */

void sweet_bb_init(void);

#define SAY(...)                printf("SWEET BB: " __VA_ARGS__)

uint32_t sweet_bb;

static LCK_GRP_DECLARE(sbb_grp, "sweet-bb");
static LCK_MTX_DECLARE(ml_lock, &sbb_grp);      /* the GLINK FIFOs, intents, channel state */
static LCK_MTX_DECLARE(q_lock, &sbb_grp);       /* the packet queues (taken inside ml_lock, never the other way) */

/* ---- time ---- */

uint64_t
sbb_ms(void)
{
	uint64_t ns;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / NSEC_PER_MSEC;
}

static void
sleep_us(uint32_t us)
{
	delay_for_interval(us, NSEC_PER_USEC);
}

/* ---- registers: SMEM (carve-out, device mapping: 32-bit accesses only), TCSR mutex, IPCC ---- */

#define SMEM_PHYS               0x80900000UL    /* lito smem_mem (wland smem.h) */
#define SMEM_SIZE               0x00200000u
#define SMEM_HOST_APPS          0u
#define SMEM_HOST_MODEM         1u
#define SMEM_HOST_GLOBAL        0xfffeu
#define SMEM_CANARY             0xa5a5u
#define TCSR_MUTEX3_PHYS        0x01f43000UL    /* TCSR hardware mutex 3 (SMEM), as Linux and wland smem.c */
#define APPS_PROC_ID            1u
#define IPCC_PHYS               0x00408000UL
#define IPCC_SEND_ID            0x0c
#define IPCC_RECEIVED           0x10
#define IPCC_ENABLE             0x14
#define IPCC_DISABLE            0x18
#define IPCC_CLEAR              0x1c
#define IPCC_NOBODY             0xffffffffu
#define IPCC_CLIENT_MPSS        2u
#define IPCC_CLIENT_LPASS       3u
#define IPCC_INTID              (32u + 229u)
#define DB_MODEM_GLINK          ((2u << 16) | 0u)       /* client MPSS 2, signal GLINK_QMP 0 (wland ipcc.h) */
#define DB_LPASS_GLINK          ((IPCC_CLIENT_LPASS << 16) | 0u)
#define DB_LPASS_SMP2P          ((IPCC_CLIENT_LPASS << 16) | 2u)
extern bool sweet_spi_attach(uint32_t intid, bool edge, void (*fn)(void *arg), void *arg);
extern void sweet_spi_mask(uint32_t intid, bool masked);
extern volatile int sweet_display_off;
extern uint32_t sweet_pm_idle_flags;
void sbb_wake(void);
void sweet_ipcc_init(void);
void sweet_ipcc_register_adsp(void (*wake_fn)(void));
void sweet_ipcc_drain(void);
void sweet_ipcc_take_adsp(uint32_t *glink_cnt, uint32_t *smp2p_cnt);
#define ITEM_GLINK_DESC         478u
#define ITEM_GLINK_TX           479u            /* ours: apps -> modem */
#define ITEM_GLINK_RX           480u            /* the modem's */
#define GLINK_TX_FIFO_SIZE      16384u

static vm_offset_t smem_va, tcsr_va, ipcc_va;
static LCK_SPIN_DECLARE(ipcc_lock, &sbb_grp);
static volatile uint32_t ipcc_init_once, sbb_woken;
static int sbb_wait_chan;
static bool ipcc_irq_on;
static volatile bool ipcc_irq_armed;    /* 1310: the IPCC SPI is unmasked (an IPCC signal will wake us) */
static volatile bool ipcc_mpss_pending; /* PWR-14: MPSS doorbell seen on IPCC IRQ, not yet drained */
static bool ipcc_syssleep_lpass_masked; /* PWR-14: LPASS IPCC signals disabled while AP is asleep */
extern uint32_t sweet_wake_opt;         /* 1310 (bsd/dev/sweet_wakeprof.c) */
bool sweet_ipcc_irq_live(void);
static void (* volatile ipcc_adsp_wake)(void);
static uint32_t ipcc_adsp_glink, ipcc_adsp_smp2p, ipcc_mpss_glink;
static uint64_t ipcc_irqs, ipcc_tot_adsp_glink, ipcc_tot_adsp_smp2p, ipcc_tot_mpss_glink;
SYSCTL_QUAD(_kern, OID_AUTO, sweet_ipcc_irqs, CTLFLAG_RD | CTLFLAG_LOCKED, &ipcc_irqs, "");
static int
sysctl_sweet_ipcc_stats SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char s[128];
	snprintf(s, sizeof(s), "irqs=%llu mpss_glink=%llu adsp_glink=%llu adsp_smp2p=%llu",
	    ipcc_irqs, ipcc_tot_mpss_glink, ipcc_tot_adsp_glink, ipcc_tot_adsp_smp2p);
	return SYSCTL_OUT(req, s, strlen(s) + 1);
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_ipcc_stats, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, sysctl_sweet_ipcc_stats, "A", "IPCC interrupt and client signal counts");

static inline uint32_t
rd32(vm_offset_t va)
{
	return *(volatile uint32_t *)va;
}

static inline void
wr32(vm_offset_t va, uint32_t v)
{
	*(volatile uint32_t *)va = v;
}

static inline uint32_t
ipcc_rd(uint32_t off)
{
	sweet_mmio_enter("ipcc_rd", (uint64_t)IPCC_PHYS + off);
	uint32_t v = rd32(ipcc_va + off);
	sweet_mmio_exit();
	return v;
}

static inline void
ipcc_wr(uint32_t off, uint32_t v)
{
	sweet_mmio_enter("ipcc_wr", (uint64_t)IPCC_PHYS + off);
	wr32(ipcc_va + off, v);
	sweet_mmio_exit();
}

static inline uint32_t
tcsr_rd(void)
{
	sweet_mmio_enter("tcsr_rd", (uint64_t)TCSR_MUTEX3_PHYS);
	uint32_t v = rd32(tcsr_va);
	sweet_mmio_exit();
	return v;
}

static inline void
tcsr_wr(uint32_t v)
{
	sweet_mmio_enter("tcsr_wr", (uint64_t)TCSR_MUTEX3_PHYS);
	wr32(tcsr_va, v);
	sweet_mmio_exit();
}

static inline uint16_t
rd16(vm_offset_t va)
{
	uint32_t w = rd32(va & ~(vm_offset_t)3);
	return (uint16_t)(w >> (8 * (va & 2)));
}

static inline void
settle(void)
{
	__asm__ volatile ("dsb sy" ::: "memory");
}

static bool
regs_map(void)
{
	if (smem_va == 0) {
		smem_va = ml_io_map(SMEM_PHYS, SMEM_SIZE);
	}
	if (tcsr_va == 0) {
		tcsr_va = ml_io_map(TCSR_MUTEX3_PHYS, 0x1000);
	}
	if (ipcc_va == 0) {
		ipcc_va = ml_io_map(IPCC_PHYS, 0x1000);
	}
	return smem_va && tcsr_va && ipcc_va;
}

static void
ring_modem(void)
{
	ipcc_wr(IPCC_SEND_ID, DB_MODEM_GLINK);
}

static void
sweet_ipcc_irq(__unused void *arg)
{
	sweet_spi_mask(IPCC_INTID, true);
	ipcc_irq_armed = false;
	os_atomic_inc(&ipcc_irqs, relaxed);
	uint32_t who = ipcc_va ? ipcc_rd(IPCC_RECEIVED) : IPCC_NOBODY;
	uint32_t cli = who >> 16;
	void (*fn)(void) = ipcc_adsp_wake;
	if (who != IPCC_NOBODY && cli == IPCC_CLIENT_MPSS) {
		ipcc_mpss_pending = true;
		sbb_wake();
	} else if (who != IPCC_NOBODY && cli == IPCC_CLIENT_LPASS) {
		if (fn) {
			fn();
		} else {
			sbb_wake();
		}
	} else {
		if (who != IPCC_NOBODY) {
			ipcc_mpss_pending = true;
		}
		sbb_wake();
		if (fn) {
			fn();
		}
	}
}

void
sweet_ipcc_init(void)
{
	if (ipcc_va == 0) {
		ipcc_va = ml_io_map(IPCC_PHYS, 0x1000);
	}
	if (ipcc_va && os_atomic_cmpxchg(&ipcc_init_once, 0u, 1u, acq_rel)) {
		ipcc_irq_on = sweet_spi_attach(IPCC_INTID, false, sweet_ipcc_irq, NULL);
		ipcc_irq_armed = ipcc_irq_on;
		SAY("IPCC INTID %u %s\n", IPCC_INTID, ipcc_irq_on ? "attached" : "unavailable (poll)");
	}
}

void
sweet_ipcc_register_adsp(void (*wake_fn)(void))
{
	ipcc_adsp_wake = wake_fn;
	sweet_ipcc_init();
}

void
sweet_ipcc_drain(void)
{
	if (!ipcc_va) {
		return;
	}
	lck_spin_lock(&ipcc_lock);
	bool unknown = false, saw_lpass = false, saw_mpss = false;
	for (unsigned i = 0; i < 32; i++) {
		uint32_t who = ipcc_rd(IPCC_RECEIVED);
		if (who == IPCC_NOBODY) {
			break;
		}
		uint32_t cli = who >> 16, sig = who & 0xffff;
		if (cli == IPCC_CLIENT_LPASS) {
			ipcc_wr(IPCC_CLEAR, who);
			saw_lpass = true;
			if (sig == 0) {
				ipcc_adsp_glink++;
				ipcc_tot_adsp_glink++;
			} else if (sig == 2) {
				ipcc_adsp_smp2p++;
				ipcc_tot_adsp_smp2p++;
			}
		} else if (cli == IPCC_CLIENT_MPSS) {
			ipcc_wr(IPCC_CLEAR, who);
			saw_mpss = true;
			ipcc_mpss_glink++;
			ipcc_tot_mpss_glink++;
		} else {
			unknown = true;
			break;
		}
	}
	if (!unknown) {
		ipcc_mpss_pending = false;
	}
	if (ipcc_irq_on && !unknown && (sweet_pm_idle_flags & 8)) {
		ipcc_irq_armed = true;
		sweet_spi_mask(IPCC_INTID, false);
	}
	lck_spin_unlock(&ipcc_lock);
	if (saw_mpss) {
		sbb_wake();
	}
	if (saw_lpass) {
		void (*fn)(void) = ipcc_adsp_wake;
		if (fn) {
			fn();
		}
	}
}

/*
 * 1310: may a thread woken by IPCC (sbb_thread, the ADSP link_thread, ipa_thread through sbb) wait long? The IRQ is
 * attached, unmasked after the last drain (0x8 of kern.sweet_pm_idle_flags re-arms it there) and not masked again by
 * an IRQ nobody drained yet.
 */
bool
sweet_ipcc_irq_live(void)
{
	return ipcc_irq_on && (sweet_pm_idle_flags & 8) && ipcc_irq_armed;
}

/*
 * PWR-14: isolate ADSP (IPCC_CLIENT_LPASS) from MPSS (IPCC_CLIENT_MPSS) on shared INTID 261 during
 * AP system sleep. Called on CPU0 with DAIF masked and CPUs 1..7 offline: disable LPASS IPCC
 * signals so ADSP chatter cannot bounce AOSS sleep, drain any already-latched LPASS doorbells, and
 * re-arm INTID 261 if only LPASS had masked it so genuine modem calls/SMS still wake AP sleep.
 */
void sweet_ipcc_syssleep_enter(void);
void
sweet_ipcc_syssleep_enter(void)
{
	if (!ipcc_va) {
		return;
	}
	if (ipcc_adsp_wake != NULL) {
		ipcc_wr(IPCC_DISABLE, DB_LPASS_GLINK);
		ipcc_wr(IPCC_DISABLE, DB_LPASS_SMP2P);
		__asm__ volatile ("dsb sy" ::: "memory");
		ipcc_syssleep_lpass_masked = true;
	}
	for (unsigned i = 0; i < 32; i++) {
		uint32_t who = ipcc_rd(IPCC_RECEIVED);
		if (who == IPCC_NOBODY) {
			break;
		}
		uint32_t cli = who >> 16, sig = who & 0xffff;
		if (cli == IPCC_CLIENT_LPASS) {
			ipcc_wr(IPCC_CLEAR, who);
			if (sig == 0) {
				ipcc_adsp_glink++;
				ipcc_tot_adsp_glink++;
			} else if (sig == 2) {
				ipcc_adsp_smp2p++;
				ipcc_tot_adsp_smp2p++;
			}
		} else if (cli == IPCC_CLIENT_MPSS) {
			ipcc_mpss_pending = true;
			break;
		} else {
			break;
		}
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	if (ipcc_irq_on && !ipcc_irq_armed && !ipcc_mpss_pending && (sweet_pm_idle_flags & 8)) {
		ipcc_irq_armed = true;
		sweet_spi_mask(IPCC_INTID, false);
	}
}

void sweet_ipcc_syssleep_exit(void);
void
sweet_ipcc_syssleep_exit(void)
{
	if (ipcc_va && ipcc_syssleep_lpass_masked) {
		ipcc_wr(IPCC_ENABLE, DB_LPASS_GLINK);
		ipcc_wr(IPCC_ENABLE, DB_LPASS_SMP2P);
		__asm__ volatile ("dsb sy" ::: "memory");
		ipcc_syssleep_lpass_masked = false;
	}
}

void sweet_ipcc_syssleep_post_wake(void);
void
sweet_ipcc_syssleep_post_wake(void)
{
	sweet_ipcc_drain();
	void (*fn)(void) = ipcc_adsp_wake;
	if (fn) {
		fn();
	}
}

/* PWR-09 / PWR-14: true only if a modem (MPSS) IPCC doorbell is pending right before sleep. */
bool sweet_ipcc_pending_nosleep(void);
bool
sweet_ipcc_pending_nosleep(void)
{
	if (ipcc_mpss_pending) {
		return true;
	}
	if (ipcc_va) {
		uint32_t who = ipcc_rd(IPCC_RECEIVED);
		if (who != IPCC_NOBODY && (who >> 16) == IPCC_CLIENT_MPSS) {
			return true;
		}
	}
	return false;
}

void
sweet_ipcc_take_adsp(uint32_t *glink_cnt, uint32_t *smp2p_cnt)
{
	lck_spin_lock(&ipcc_lock);
	*glink_cnt = ipcc_adsp_glink;
	ipcc_adsp_glink = 0;
	*smp2p_cnt = ipcc_adsp_smp2p;
	ipcc_adsp_smp2p = 0;
	lck_spin_unlock(&ipcc_lock);
}

/* ---- SMEM (port of wland smem.c: partitions the apps CPU is part of, or the global one, only) ---- */

#define PTABLE_OFF              (SMEM_SIZE - 0x1000u)

struct sbb_part {
	vm_offset_t va;
	uint32_t size, cacheline;
	uint16_t host0, host1;
};

static int
smem_part(unsigned host, struct sbb_part *out)
{
	vm_offset_t pt = smem_va + PTABLE_OFF;
	if (rd32(pt) != 0x434f5424u) {          /* "$TOC" */
		return -1;
	}
	uint32_t n = rd32(pt + 8);
	for (uint32_t i = 0; i < n && i < 32; i++) {
		vm_offset_t e = pt + 32 + 48 * (vm_offset_t)i;
		uint32_t off = rd32(e), size = rd32(e + 4), hosts = rd32(e + 12);
		uint16_t h0 = (uint16_t)hosts, h1 = (uint16_t)(hosts >> 16);
		if (!off || !size || off >= SMEM_SIZE || size > SMEM_SIZE - off) {
			continue;
		}
		bool global = h0 == SMEM_HOST_GLOBAL && h1 == SMEM_HOST_GLOBAL;
		bool ours = (h0 == SMEM_HOST_APPS && h1 == host) || (h1 == SMEM_HOST_APPS && h0 == host);
		if ((host == SMEM_HOST_GLOBAL && global) || (host != SMEM_HOST_GLOBAL && ours)) {
			out->va = smem_va + off;
			out->size = size;
			out->cacheline = rd32(e + 16);
			out->host0 = h0;
			out->host1 = h1;
			return rd32(out->va) == 0x54525024u ? 0 : -1;   /* "$PRT" */
		}
	}
	return -1;
}

static int
part_get(const struct sbb_part *p, unsigned item, vm_offset_t *va, uint32_t *size)
{
	uint32_t free_unc = rd32(p->va + 12), free_cac = rd32(p->va + 16);
	if (free_unc > p->size || free_cac > p->size) {
		return -2;
	}
	for (vm_offset_t e = p->va + 32; e < p->va + free_unc;) {
		if (rd16(e) != SMEM_CANARY) {
			return -2;
		}
		uint16_t it = rd16(e + 2);
		uint32_t sz = rd32(e + 4);
		uint16_t pad_data = rd16(e + 8), pad_hdr = rd16(e + 10);
		if (sz > p->size) {
			return -2;
		}
		if (it == item) {
			*va = e + 16 + pad_hdr;
			*size = sz - pad_data;
			return 0;
		}
		e += 16 + pad_hdr + sz;
	}
	uint32_t cl = p->cacheline ? p->cacheline : 64;
	uint32_t hdr = (16 + cl - 1) & ~(cl - 1);
	for (vm_offset_t e = p->va + p->size - hdr; e > p->va + free_cac;) {
		if (rd16(e) != SMEM_CANARY) {
			return -2;
		}
		uint16_t it = rd16(e + 2);
		uint32_t sz = rd32(e + 4);
		if (sz > p->size) {
			return -2;
		}
		if (it == item) {
			*va = e - sz;
			*size = sz - rd16(e + 8);
			return 0;
		}
		e -= sz + hdr;
	}
	return -1;
}

static int
smem_get(unsigned item, vm_offset_t *va, uint32_t *size)
{
	struct sbb_part p;
	if (smem_part(SMEM_HOST_MODEM, &p) == 0 && part_get(&p, item, va, size) == 0) {
		return 0;
	}
	if (smem_part(SMEM_HOST_GLOBAL, &p) == 0 && part_get(&p, item, va, size) == 0) {
		return 0;
	}
	return -1;
}

static int
smem_alloc(unsigned item, uint32_t size, vm_offset_t *va)
{
	uint32_t got;
	struct sbb_part p;
	int r = -1;
	if (smem_get(item, va, &got) == 0) {
		return 0;
	}
	if (smem_part(SMEM_HOST_MODEM, &p) != 0) {
		return -1;
	}
	lck_mtx_lock(&redwood_smem_alloc_lock);
	bool locked = false;
	for (int i = 0; i < 100000 && !locked; i++) {
		tcsr_wr(APPS_PROC_ID);
		locked = tcsr_rd() == APPS_PROC_ID;
	}
	if (locked) {
		uint32_t free_unc = rd32(p.va + 12), free_cac = rd32(p.va + 16);
		uint32_t asize = (size + 7) & ~7u;
		if (free_unc + 16 + asize <= free_cac && free_cac <= p.size) {
			vm_offset_t e = p.va + free_unc;
			wr32(e, SMEM_CANARY | ((uint32_t)item << 16));
			wr32(e + 4, asize);
			wr32(e + 8, asize - size);              /* padding_data, padding_hdr 0 */
			wr32(e + 12, 0);
			for (uint32_t o = 0; o < asize; o += 4) {
				wr32(e + 16 + o, 0);
			}
			settle();
			wr32(p.va + 12, free_unc + 16 + asize);
			settle();
			*va = e + 16;
			r = 0;
		}
		tcsr_wr(0);
	}
	lck_mtx_unlock(&redwood_smem_alloc_lock);
	return r;
}

/* ---- GLINK (port of wland glink.c + link.c: one channel, IPCRTR) ---- */

#define GLINK_CMD_VERSION       0
#define GLINK_CMD_VERSION_ACK   1
#define GLINK_CMD_OPEN          2
#define GLINK_CMD_CLOSE         3
#define GLINK_CMD_OPEN_ACK      4
#define GLINK_CMD_INTENT        5
#define GLINK_CMD_RX_DONE       6
#define GLINK_CMD_RX_INTENT_REQ 7
#define GLINK_CMD_RX_INTENT_REQ_ACK 8
#define GLINK_CMD_TX_DATA       9
#define GLINK_CMD_CLOSE_ACK     11
#define GLINK_CMD_TX_DATA_CONT  12
#define GLINK_CMD_READ_NOTIF    13
#define GLINK_CMD_RX_DONE_W_REUSE 14
#define GLINK_CMD_SIGNALS       15
#define LCID                    1u
#define N_INTENTS               8u
#define INTENT_SIZE             4096u
#define FEAT_INTENT_REUSE       1u
#define MAX_RINTENTS            256
#define RXBUF_SIZE              65536u

static struct {
	vm_offset_t desc, tx, rx;
	uint32_t tx_len, rx_len;
	uint32_t rcid;
	int state;                      /* 0 down, 1 version done, 2 IPCRTR open both ways */
	bool open_tx, open_acked, opened_by_remote, version_done, intent_req_acked, hello_due;
	struct { uint32_t size, iid; bool busy; } ri[MAX_RINTENTS];
	int nri;
	uint32_t next_iid;
	uint8_t *rxbuf;
	uint32_t rxoff;
	uint32_t ups, reinits;
	uint64_t last_traffic;
	/* counters */
	uint64_t rx_pkts, tx_pkts, rx_bytes, tx_bytes;
	uint32_t intent_reqs, tx_fail, unknown_cmds, rx_other_ch, too_big;
} gl;

#define DESC_TX_TAIL            0
#define DESC_TX_HEAD            4
#define DESC_RX_TAIL            8
#define DESC_RX_HEAD            12

/* one command (8-byte header + a + b, padded to 8) into the TX FIFO and ring; -1 when it does not fit now */
static int
glink_cmd2(uint16_t cmd, uint16_t p1, uint32_t p2, const void *a, uint32_t alen, const void *b, uint32_t blen)
{
	uint8_t h[8];
	uint32_t n = 8 + alen + blen, padded = (n + 7) & ~7u;
	uint32_t head = rd32(gl.desc + DESC_TX_HEAD), tail = rd32(gl.desc + DESC_TX_TAIL);
	if (head >= gl.tx_len || tail >= gl.tx_len || (head & 3)) {
		return -1;
	}
	uint32_t avail = tail <= head ? gl.tx_len - head + tail : tail - head;
	if (avail < padded + 16) {
		return -1;
	}
	memcpy(h, &cmd, 2);
	memcpy(h + 2, &p1, 2);
	memcpy(h + 4, &p2, 4);
	const uint8_t *da = a, *db = b;
	for (uint32_t i = 0; i < padded; i += 4) {
		uint8_t w4[4] = { 0, 0, 0, 0 };
		for (uint32_t k = 0; k < 4; k++) {
			uint32_t at = i + k;
			if (at < 8) {
				w4[k] = h[at];
			} else if (at - 8 < alen) {
				w4[k] = da[at - 8];
			} else if (at - 8 - alen < blen) {
				w4[k] = db[at - 8 - alen];
			}
		}
		uint32_t w;
		memcpy(&w, w4, 4);
		wr32(gl.tx + head, w);
		head += 4;
		if (head >= gl.tx_len) {
			head -= gl.tx_len;
		}
	}
	settle();
	wr32(gl.desc + DESC_TX_HEAD, head);
	ring_modem();
	return 0;
}

static int
glink_cmd(uint16_t cmd, uint16_t p1, uint32_t p2, const void *data, uint32_t len)
{
	return glink_cmd2(cmd, p1, p2, data, len, NULL, 0);
}

static uint32_t
rx_avail(void)
{
	uint32_t head = rd32(gl.desc + DESC_RX_HEAD), tail = rd32(gl.desc + DESC_RX_TAIL);
	if (head >= gl.rx_len || tail >= gl.rx_len) {
		return 0;
	}
	return head < tail ? gl.rx_len - tail + head : head - tail;
}

static void
rx_peek(void *buf, uint32_t off, uint32_t len)
{
	uint32_t t = rd32(gl.desc + DESC_RX_TAIL) + off;
	uint8_t *b = buf;
	uint32_t w = 0, wat = ~0u;
	while (t >= gl.rx_len) {
		t -= gl.rx_len;
	}
	for (uint32_t i = 0; i < len; i++) {
		if ((t & ~3u) != wat) {
			wat = t & ~3u;
			w = rd32(gl.rx + wat);
		}
		b[i] = (uint8_t)(w >> (8 * (t & 3)));
		if (++t >= gl.rx_len) {
			t = 0;
		}
	}
}

static void
rx_advance(uint32_t len)
{
	uint32_t t = rd32(gl.desc + DESC_RX_TAIL) + len;
	while (t >= gl.rx_len) {
		t -= gl.rx_len;
	}
	wr32(gl.desc + DESC_RX_TAIL, t);
}

/* ---- packet queues: to the router (kernel thread) and to wland (/dev/sweet-mqrtr) ---- */

struct sbb_pkt {
	struct sbb_pkt *next;
	struct sbb_qrtr_hdr h;
	uint32_t n;
	uint8_t d[];
};
struct sbb_q {
	struct sbb_pkt *first, *last;
	uint32_t count, bytes, max_count, max_bytes;
	uint64_t in, dropped;
};
struct sbb_chan {
	struct sbb_q q;
	bool open;
	bool drop_when_closed;
	pid_t pid;
	struct selinfo sel;
	uint64_t writes, write_bytes, reads;
	uint32_t refused;
	const char *name;
};
struct sbb_qr_srv {
	uint32_t svc, inst, port;
	bool used;
};
struct sbb_qr_slot {
	uint32_t in_use;
	struct sbb_chan chan;
	uint32_t def_port;
	bool def_used;
	uint32_t nbinds;
	uint32_t binds[SBB_QR_MAX_BINDS];
	struct sbb_qr_srv srvs[SBB_QR_MAX_BINDS];
	uint64_t delcl;
};
static struct sbb_q q_router = { .max_count = 8192, .max_bytes = 4u << 20 };
static struct sbb_chan chan_wland = { .q = { .max_count = 8192, .max_bytes = 4u << 20 }, .drop_when_closed = true, .name = "wland" };
static struct sbb_chan chan_aux = { .q = { .max_count = 1024, .max_bytes = 1u << 20 }, .drop_when_closed = false, .name = "aux" };
static struct sbb_qr_slot qr_slots[SBB_QR_NPORTS];
static uint32_t qr_next;
static uint32_t aux_used;               /* bit i = port SBB_AUX_PORT0 + i sent DATA (DEL_CLIENT at close) */
static uint64_t aux_delcl;
static int mqrtr_aux = 1;               /* 1124: kern.sweet_mqrtr_aux (1670: default 1) */

static bool
aux_port(uint32_t port)
{
	return port >= SBB_AUX_PORT0 && port < SBB_AUX_PORT0 + SBB_AUX_NPORTS;
}

static bool
qr_port(uint32_t port)
{
	return port >= SBB_QR_PORT0 && port < SBB_QR_PORT0 + SBB_QR_NPORTS;
}

/* q_lock held */
static int
qr_owner_locked(uint32_t port)
{
	if (qr_port(port)) {
		int s = (int)(port - SBB_QR_PORT0);
		return qr_slots[s].chan.open ? s : -1;
	}
	for (unsigned s = 0; s < SBB_QR_NPORTS; s++) {
		if (!qr_slots[s].chan.open) {
			continue;
		}
		for (uint32_t i = 0; i < qr_slots[s].nbinds; i++) {
			if (qr_slots[s].binds[i] == port) {
				return (int)s;
			}
		}
	}
	return -1;
}

/* q_lock held */
static bool
qr_slot_owns_locked(unsigned s, uint32_t port)
{
	if (s >= SBB_QR_NPORTS || !qr_slots[s].chan.open) {
		return false;
	}
	if (port == qr_slots[s].def_port) {
		return true;
	}
	for (uint32_t i = 0; i < qr_slots[s].nbinds; i++) {
		if (qr_slots[s].binds[i] == port) {
			return true;
		}
	}
	return false;
}

static int
qr_owner_port(uint32_t port)
{
	lck_mtx_lock(&q_lock);
	int s = qr_owner_locked(port);
	lck_mtx_unlock(&q_lock);
	return s;
}

static void
pkt_free(struct sbb_pkt *p)
{
	kfree_data(p, sizeof(*p) + p->n);
}

/* q_lock held */
static bool
q_put_locked(struct sbb_q *q, const struct sbb_qrtr_hdr *h, const uint8_t *d, uint32_t n)
{
	if (q->count >= q->max_count || q->bytes + n > q->max_bytes) {
		q->dropped++;
		return false;
	}
	struct sbb_pkt *p = kalloc_data(sizeof(*p) + n, Z_WAITOK);
	if (p == NULL) {
		q->dropped++;
		return false;
	}
	p->next = NULL;
	p->h = *h;
	p->n = n;
	if (n) {
		memcpy(p->d, d, n);
	}
	if (q->last) {
		q->last->next = p;
	} else {
		q->first = p;
	}
	q->last = p;
	q->count++;
	q->bytes += n;
	q->in++;
	return true;
}

static struct sbb_pkt *
q_pop(struct sbb_q *q)
{
	lck_mtx_lock(&q_lock);
	struct sbb_pkt *p = q->first;
	if (p) {
		q->first = p->next;
		if (!q->first) {
			q->last = NULL;
		}
		q->count--;
		q->bytes -= p->n;
	}
	lck_mtx_unlock(&q_lock);
	return p;
}

static void
q_clear(struct sbb_q *q)
{
	struct sbb_pkt *p;
	while ((p = q_pop(q)) != NULL) {
		pkt_free(p);
	}
}

static bool
chan_deliver_locked(struct sbb_chan *c, const struct sbb_qrtr_hdr *h, const uint8_t *d, uint32_t n,
    bool *was_open_out, uint32_t *cnt_out, uint32_t *bytes_out, uint64_t *drop_out)
{
	bool was_open = c->open;
	bool ok = was_open && q_put_locked(&c->q, h, d, n);
	if (!was_open && c->drop_when_closed) {
		c->q.dropped++;
	}
	if (ok) {
		wakeup(&c->q);
		selwakeup(&c->sel);
	}
	*was_open_out = was_open;
	*cnt_out = c->q.count;
	*bytes_out = c->q.bytes;
	*drop_out = c->q.dropped;
	return ok;
}

static void
chan_deliver(struct sbb_chan *c, const struct sbb_qrtr_hdr *h, const uint8_t *d, uint32_t n)
{
	bool was_open = false;
	uint32_t cnt = 0, bytes = 0;
	uint64_t drop = 0;
	lck_mtx_lock(&q_lock);
	bool ok = chan_deliver_locked(c, h, d, n, &was_open, &cnt, &bytes, &drop);
	lck_mtx_unlock(&q_lock);
	if (!ok && was_open && (drop < 10 || drop % 1000 == 0)) {
		SAY("%s queue full (%u packets, %u bytes): packet type %u to port %#x dropped (%llu dropped)\n",
		    c->name ? c->name : "chan", cnt, bytes, h->type, h->dst_port, drop);
	}
}

static struct sbb_chan *
dev_chan(unsigned which)
{
	if (which == SBB_DEV_WLAND) {
		return &chan_wland;
	}
	if (which == SBB_DEV_AUX) {
		return &chan_aux;
	}
	if (which >= SBB_DEV_QR_BASE && which - SBB_DEV_QR_BASE < SBB_QR_NPORTS) {
		return &qr_slots[which - SBB_DEV_QR_BASE].chan;
	}
	return NULL;
}

/* 1122: a DATA packet from the kernel (node 1) to wland's port, through wland's read queue only (never the modem) */
int
sbb_wland_data(uint32_t src_port, uint32_t dst_port, const void *data, uint32_t len)
{
	return sbb_dev_data(SBB_DEV_WLAND, src_port, dst_port, data, len);
}

bool
sbb_wland_open(void)
{
	return sbb_dev_open(SBB_DEV_WLAND);
}

int
sbb_dev_data(unsigned which, uint32_t src_port, uint32_t dst_port, const void *data, uint32_t len)
{
	struct sbb_chan *c = dev_chan(which);
	if (c == NULL) {
		return -1;
	}
	struct sbb_qrtr_hdr h = { 1, SBB_QRTR_DATA, SBB_NODE_APPS, src_port, 0, len, SBB_NODE_APPS, dst_port };
	bool was_open = false;
	uint32_t cnt = 0, bytes = 0;
	uint64_t drop = 0;
	lck_mtx_lock(&q_lock);
	bool ok = chan_deliver_locked(c, &h, (const uint8_t *)data, len, &was_open, &cnt, &bytes, &drop);
	lck_mtx_unlock(&q_lock);
	if (!was_open) {
		return -1;
	}
	if (!ok && (drop < 10 || drop % 1000 == 0)) {
		SAY("%s queue full (%u packets, %u bytes): packet type %u to port %#x dropped (%llu dropped)\n",
		    c->name ? c->name : "chan", cnt, bytes, h.type, h.dst_port, drop);
	}
	return 0;
}

bool
sbb_dev_open(unsigned which)
{
	struct sbb_chan *c = dev_chan(which);
	if (c == NULL) {
		return false;
	}
	lck_mtx_lock(&q_lock);
	bool open = c->open;
	lck_mtx_unlock(&q_lock);
	return open;
}

static void
to_router(const struct sbb_qrtr_hdr *h, const uint8_t *d, uint32_t n)
{
	lck_mtx_lock(&q_lock);
	bool ok = q_put_locked(&q_router, h, d, n);
	lck_mtx_unlock(&q_lock);
	if (!ok && (q_router.dropped < 10 || q_router.dropped % 1000 == 0)) {
		SAY("router's queue full: packet type %u to port %#x dropped (%llu dropped)\n", h->type, h->dst_port, q_router.dropped);
	}
}

/* ---- the modem's QRTR servers (for wland's replay at open and for the state sysctl) ---- */

#define NSRV    128
static struct { uint32_t svc, inst, node, port; bool up; } srv[NSRV];

static void
srv_add(uint32_t svc, uint32_t inst, uint32_t node, uint32_t port)
{
	int fr = -1;
	for (int i = 0; i < NSRV; i++) {
		if (srv[i].up && srv[i].svc == svc && srv[i].inst == inst && srv[i].node == node && srv[i].port == port) {
			return;
		}
		if (!srv[i].up && fr < 0) {
			fr = i;
		}
	}
	if (fr >= 0) {
		srv[fr].svc = svc;
		srv[fr].inst = inst;
		srv[fr].node = node;
		srv[fr].port = port;
		srv[fr].up = true;
	}
}

static void
srv_del(uint32_t svc, uint32_t inst, uint32_t node, uint32_t port)
{
	for (int i = 0; i < NSRV; i++) {
		if (srv[i].up && srv[i].svc == svc && srv[i].inst == inst && srv[i].node == node && srv[i].port == port) {
			srv[i].up = false;
		}
	}
}

static void
srv_gone(uint32_t node, uint32_t port)
{
	for (int i = 0; i < NSRV; i++) {
		if (srv[i].up && srv[i].node == node && (port == 0xffffffffu || srv[i].port == port)) {
			srv[i].up = false;
		}
	}
}

static bool
router_port(uint32_t port)
{
	return (sweet_bb & SBB_QMUX) && port >= SBB_QMUX_PORT0 && port < SBB_QMUX_PORT0 + SBB_QMUX_NPORTS;
}

static bool
efs_port(uint32_t port)
{
	return (sweet_bb & SBB_SVC) && (port == SBB_RMTFS_PORT || port == SBB_PDMAP_PORT || port == SBB_TFTP_PORT ||
	    (port >= SBB_TFTP_XFER_PORT0 && port < SBB_TFTP_XFER_PORT0 + SBB_TFTP_XFERS));
}

static bool
port_kernel_reserved(uint32_t port)
{
	return router_port(port) || port == SWEET_SSR_MDM_PORT || ((sweet_bb & SBB_DATA) && sweet_ipa_port(port)) ||
	    efs_port(port) || port == SBB_LOC_PORT || port == SBB_WLFW_PORT || aux_port(port) || qr_port(port);
}

static void
chan_broadcast_ctrl(const struct sbb_qrtr_hdr *h, const uint8_t *d, uint32_t n, int skip_slot)
{
	chan_deliver(&chan_aux, h, d, n);
	for (unsigned s = 0; s < SBB_QR_NPORTS; s++) {
		if ((int)s == skip_slot) {
			continue;
		}
		lck_mtx_lock(&q_lock);
		bool is_open = qr_slots[s].chan.open;
		lck_mtx_unlock(&q_lock);
		if (is_open) {
			chan_deliver(&qr_slots[s].chan, h, d, n);
		}
	}
	if (sweet_bb & SBB_QMUX) {
		to_router(h, d, n);
	}
	chan_deliver(&chan_wland, h, d, n);
}

/* a whole QRTR packet from the modem (ml_lock held): sorted into the queues; nothing is sent from here but GLINK commands */
static void
qrtr_in(const uint8_t *d, uint32_t n)
{
	struct sbb_qrtr_hdr h;
	if (n < sizeof(h)) {
		return;
	}
	memcpy(&h, d, sizeof(h));
	if (h.version != 1) {
		return;
	}
	uint32_t pl = n - (uint32_t)sizeof(h) < h.size ? n - (uint32_t)sizeof(h) : h.size;
	const uint8_t *p = d + sizeof(h);
	gl.rx_pkts++;
	gl.rx_bytes += pl;
	gl.last_traffic = sbb_ms();
	if (h.type == SBB_QRTR_DATA) {
		if ((sweet_bb & SBB_DATA) && sweet_ipa_port(h.dst_port)) {  /* 1076: the kernel IPA QMI ports (sweet_ipa.c) */
			sweet_ipa_qrtr_in(h.type, h.src_node, h.src_port, h.dst_port, h.confirm_rx, p, pl);
			return;
		}
		if (h.dst_port == SWEET_SSR_MDM_PORT) {     /* 1070: the kernel's SSCTL client port (sweet_ssr.c) */
			sweet_ssr_qrtr_in(SWEET_SSR_MODEM, h.type, h.src_node, h.src_port, h.confirm_rx, p, pl);
			return;
		}
		if (efs_port(h.dst_port)) {
			sweet_efs_enqueue(&h, p, pl);
			return;
		}
		if (h.dst_port == SBB_LOC_PORT) {
			sweet_loc_qrtr_enqueue(&h, p, pl);
			return;
		}
		if (h.dst_port == SBB_WLFW_PORT) {
			sweet_wlan_qrtr_enqueue(&h, p, pl);
			return;
		}
		if (aux_port(h.dst_port)) {                 /* 1124: sweetlocd's ports: only its device */
			chan_deliver(&chan_aux, &h, p, pl);
			return;
		}
		int qs = qr_owner_port(h.dst_port);
		if (qs >= 0) {
			chan_deliver(&qr_slots[qs].chan, &h, p, pl);
			return;
		}
		if (router_port(h.dst_port)) {
			to_router(&h, p, pl);
		} else if (!qr_port(h.dst_port)) {
			chan_deliver(&chan_wland, &h, p, pl);
		}
		return;
	}
	uint32_t w[5] = { 0, 0, 0, 0, 0 };
	memcpy(w, p, pl < sizeof(w) ? pl : sizeof(w));
	switch (h.type) {
	case SBB_QRTR_HELLO:
		gl.hello_due = true;                    /* answered by the thread (a DATA needs an intent: not under the pump) */
		SAY("modem node %u says HELLO\n", h.src_node);
		return;
	case SBB_QRTR_NEW_SERVER:
		srv_add(w[1], w[2], w[3], w[4]);
		break;
	case SBB_QRTR_DEL_SERVER:
		srv_gone(w[3], w[4]);
		break;
	case SBB_QRTR_BYE:
		srv_gone(h.src_node, 0xffffffffu);
		break;
	case SBB_QRTR_RESUME_TX:
		if (router_port(h.dst_port) || efs_port(h.dst_port) || h.dst_port == SBB_LOC_PORT || h.dst_port == SBB_WLFW_PORT) {
			return;                         /* the router/efs/loc do not flow-control their sends */
		}
		if (aux_port(h.dst_port)) {
			chan_deliver(&chan_aux, &h, p, pl);
			return;
		}
		int rqs = qr_owner_port(h.dst_port);
		if (rqs >= 0) {
			chan_deliver(&qr_slots[rqs].chan, &h, p, pl);
			return;
		}
		if (!qr_port(h.dst_port)) {
			chan_deliver(&chan_wland, &h, p, pl);
		}
		return;
	default:
		break;
	}
	if (h.type == SBB_QRTR_NEW_SERVER || h.type == SBB_QRTR_DEL_SERVER || h.type == SBB_QRTR_BYE ||
	    h.type == SBB_QRTR_DEL_CLIENT) {
		if (h.type != SBB_QRTR_DEL_CLIENT) {
			sweet_loc_qrtr_enqueue(&h, p, pl);
			sweet_wlan_qrtr_enqueue(&h, p, pl);
		}
		chan_broadcast_ctrl(&h, p, pl, -1);
		return;
	}
	if (sweet_bb & SBB_QMUX) {
		to_router(&h, p, pl);
	}
	chan_deliver(&chan_wland, &h, p, pl);
}

static void
send_open(void)
{
	static const char name[] = "IPCRTR";
	glink_cmd(GLINK_CMD_OPEN, LCID, sizeof(name), name, sizeof(name));
	gl.open_tx = true;
}

static void
advertise_intents(void)
{
	uint32_t p[N_INTENTS * 2];
	for (uint32_t i = 0; i < N_INTENTS; i++) {
		p[2 * i] = INTENT_SIZE;
		p[2 * i + 1] = i + 1;
	}
	glink_cmd(GLINK_CMD_INTENT, LCID, N_INTENTS, p, sizeof(p));
}

/* one command from the FIFO (ml_lock held); 0 if incomplete */
static int
rx_one(void)
{
	uint32_t avail = rx_avail();
	if (avail < 8) {
		return 0;
	}
	uint8_t h[16];
	rx_peek(h, 0, 8);
	uint16_t cmd, p1;
	uint32_t p2;
	memcpy(&cmd, h, 2);
	memcpy(&p1, h + 2, 2);
	memcpy(&p2, h + 4, 4);
	uint32_t adv = 8;

	switch (cmd) {
	case GLINK_CMD_VERSION:
		glink_cmd(GLINK_CMD_VERSION_ACK, 1, p2 & FEAT_INTENT_REUSE, NULL, 0);
		if (!gl.version_done) {
			glink_cmd(GLINK_CMD_VERSION, 1, FEAT_INTENT_REUSE, NULL, 0);
		}
		break;
	case GLINK_CMD_VERSION_ACK:
		gl.version_done = true;
		if (gl.state < 1) {
			gl.state = 1;
		}
		break;
	case GLINK_CMD_OPEN: {
		uint32_t nl = (p2 + 7) & ~7u;
		if (p2 > 256) {                 /* (no channel name is that long: a broken FIFO, not something to wait for) */
			gl.unknown_cmds++;
			adv = avail;
			break;
		}
		if (avail < 8 + nl) {
			return 0;
		}
		char name[64];
		bzero(name, sizeof(name));
		rx_peek(name, 8, p2 < 63 ? p2 : 63);
		adv += nl;
		glink_cmd(GLINK_CMD_OPEN_ACK, p1, 0, NULL, 0);
		if (strcmp(name, "IPCRTR") == 0) {
			gl.rcid = p1;
			gl.opened_by_remote = true;
			if (!gl.open_tx) {
				send_open();
			}
		}
		break;
	}
	case GLINK_CMD_OPEN_ACK:
		if (p1 == LCID && !gl.open_acked) {
			gl.open_acked = true;
			advertise_intents();
		}
		break;
	case GLINK_CMD_CLOSE:
		glink_cmd(GLINK_CMD_CLOSE_ACK, p1, 0, NULL, 0);
		if (p1 == gl.rcid && gl.opened_by_remote) {
			SAY("the modem closed IPCRTR\n");
			gl.opened_by_remote = false;
			gl.state = gl.version_done ? 1 : 0;
		}
		break;
	case GLINK_CMD_CLOSE_ACK:
		break;
	case GLINK_CMD_INTENT: {
		uint32_t len = 8 + p2 * 8;
		if (p2 > 1024) {
			adv = avail;
			break;
		}
		if (avail < len) {
			return 0;
		}
		for (uint32_t i = 0; i < p2; i++) {
			uint32_t pr[2];
			rx_peek(pr, 8 + i * 8, 8);
			if (p1 == gl.rcid && gl.opened_by_remote && gl.nri < MAX_RINTENTS) {
				gl.ri[gl.nri].size = pr[0];
				gl.ri[gl.nri].iid = pr[1];
				gl.ri[gl.nri].busy = false;
				gl.nri++;
			}
		}
		adv = (len + 7) & ~7u;
		break;
	}
	case GLINK_CMD_RX_DONE:
	case GLINK_CMD_RX_DONE_W_REUSE:
		if (p1 != gl.rcid) {
			break;
		}
		for (int i = 0; i < gl.nri; i++) {
			if (gl.ri[i].iid == p2) {
				if (cmd == GLINK_CMD_RX_DONE) {
					gl.ri[i] = gl.ri[--gl.nri];
				} else {
					gl.ri[i].busy = false;
				}
				break;
			}
		}
		break;
	case GLINK_CMD_RX_INTENT_REQ:
		if (p1 == gl.rcid) {
			uint32_t p[2] = { p2 > INTENT_SIZE ? p2 : INTENT_SIZE, gl.next_iid++ };
			glink_cmd(GLINK_CMD_INTENT, LCID, 1, p, sizeof(p));
			glink_cmd(GLINK_CMD_RX_INTENT_REQ_ACK, LCID, 1, NULL, 0);
		} else {
			glink_cmd(GLINK_CMD_RX_INTENT_REQ_ACK, 0, 0, NULL, 0);
		}
		break;
	case GLINK_CMD_RX_INTENT_REQ_ACK:
		gl.intent_req_acked = true;
		break;
	case GLINK_CMD_TX_DATA:
	case GLINK_CMD_TX_DATA_CONT: {
		if (avail < 16) {
			return 0;
		}
		rx_peek(h, 0, 16);
		uint32_t chunk, left;
		memcpy(&chunk, h + 8, 4);
		memcpy(&left, h + 12, 4);
		if (chunk > gl.rx_len) {
			adv = avail;
			gl.unknown_cmds++;
			break;
		}
		uint32_t len = 16 + chunk;
		if (avail < len) {
			return 0;
		}
		if (gl.rxoff + chunk <= RXBUF_SIZE) {
			rx_peek(gl.rxbuf + gl.rxoff, 16, chunk);
		} else {
			gl.too_big++;
		}
		gl.rxoff += chunk;
		adv = (len + 7) & ~7u;
		if (p1 != gl.rcid) {
			gl.rx_other_ch++;
			gl.rxoff = 0;
			break;
		}
		if (!left) {
			rx_advance(adv);
			uint32_t n = gl.rxoff;
			gl.rxoff = 0;
			glink_cmd(GLINK_CMD_RX_DONE_W_REUSE, LCID, p2, NULL, 0);
			if (n <= RXBUF_SIZE) {
				qrtr_in(gl.rxbuf, n);
			}
			return 1;
		}
		break;
	}
	case GLINK_CMD_READ_NOTIF:
		ring_modem();
		break;
	case GLINK_CMD_SIGNALS:
		break;
	default:
		gl.unknown_cmds++;
		if (gl.unknown_cmds <= 10) {
			SAY("glink: unknown command %u (%u %#x): the FIFO's %u bytes dropped\n", cmd, p1, p2, avail);
		}
		adv = avail;
		break;
	}
	rx_advance(adv);
	return 1;
}

/* everything the modem has written (ml_lock held) */
static int
pump_locked(void)
{
	int n = 0;
	if (gl.state == 0 && !gl.version_done && gl.desc == 0) {
		return 0;
	}
	while (n < 4096 && rx_one()) {
		n++;
	}
	return n;
}

bool
sbb_link_open(void)
{
	return gl.state == 2;
}

/* (re)make the link: our FIFO ends start over (Linux qcom_glink_smem_register), VERSION; the modem opens IPCRTR */
static int
link_reinit(uint32_t timeout_ms, const char *why)
{
	vm_offset_t rx;
	uint32_t rxlen = 0, txlen = 0;
	if (!regs_map()) {
		SAY("link: cannot map SMEM/TCSR/IPCC\n");
		return ENXIO;
	}
	lck_mtx_lock(&ml_lock);
	gl.reinits++;
	gl.state = 0;
	gl.open_tx = gl.open_acked = gl.opened_by_remote = gl.version_done = gl.intent_req_acked = gl.hello_due = false;
	gl.nri = 0;
	gl.rxoff = 0;
	gl.next_iid = 100;
	gl.desc = 0;
	if (gl.rxbuf == NULL) {
		gl.rxbuf = kalloc_data(RXBUF_SIZE, Z_WAITOK | Z_ZERO);
	}
	if (gl.rxbuf == NULL || smem_alloc(ITEM_GLINK_DESC, 32, &gl.desc) != 0 ||
	    smem_alloc(ITEM_GLINK_TX, GLINK_TX_FIFO_SIZE, &gl.tx) != 0 || smem_get(ITEM_GLINK_TX, &gl.tx, &txlen) != 0 ||
	    smem_get(ITEM_GLINK_RX, &rx, &rxlen) != 0 || txlen < 64 || rxlen < 64) {
		gl.desc = 0;
		lck_mtx_unlock(&ml_lock);
		SAY("link (%s): SMEM items 478/479/480 not there (the modem not booted?)\n", why);
		return ENXIO;
	}
	gl.rx = rx;
	gl.tx_len = txlen & ~3u;
	gl.rx_len = rxlen & ~3u;
	wr32(gl.desc + DESC_RX_TAIL, 0);
	wr32(gl.desc + DESC_TX_HEAD, 0);
	settle();
	glink_cmd(GLINK_CMD_VERSION, 1, FEAT_INTENT_REUSE, NULL, 0);
	lck_mtx_unlock(&ml_lock);
	/* the router forgets the modem's servers and its clients there (as a BYE) */
	struct sbb_qrtr_hdr bye = { 1, SBB_QRTR_BYE, SBB_NODE_MODEM, SBB_PORT_CTRL, 0, 20, SBB_NODE_APPS, SBB_PORT_CTRL };
	uint32_t byew[5] = { SBB_QRTR_BYE, 0, 0, 0, 0 };
	lck_mtx_lock(&ml_lock);
	for (int i = 0; i < NSRV; i++) {
		if (srv[i].node != SBB_NODE_APPS) {
			srv[i].up = false;
		}
	}
	lck_mtx_unlock(&ml_lock);
	if (sweet_bb & SBB_QMUX) {
		lck_mtx_lock(&q_lock);
		q_put_locked(&q_router, &bye, (const uint8_t *)byew, sizeof(byew));
		lck_mtx_unlock(&q_lock);
	}
	SAY("link (%s): desc %#lx tx fifo %u, rx fifo %u: VERSION sent, waiting for IPCRTR\n", why, (unsigned long)(gl.desc - smem_va +
	    SMEM_PHYS), gl.tx_len, gl.rx_len);
	sbb_wake();
	uint64_t end = sbb_ms() + (timeout_ms ? timeout_ms : 5000);
	while (sbb_ms() < end) {
		lck_mtx_lock(&ml_lock);
		pump_locked();
		bool up = gl.open_acked && gl.opened_by_remote;
		if (up) {
			gl.state = 2;
			gl.ups++;
		}
		lck_mtx_unlock(&ml_lock);
		if (up) {
			SAY("link: IPCRTR open (rcid %u, up #%u)\n", gl.rcid, gl.ups);
			sbb_wake();
			if (sweet_bb & SBB_SVC) {
				sweet_efs_wake();
			}
			sweet_loc_wake();
			sweet_wlan_wake();
			return 0;
		}
		sleep_us(2000);
	}
	SAY("link: IPCRTR not open after %u ms (version %d, remote open %d, ack %d)\n", timeout_ms, gl.version_done, gl.opened_by_remote,
	    gl.open_acked);
	return ETIMEDOUT;
}

static int
find_intent(uint32_t len)
{
	int best = -1;
	for (int i = 0; i < gl.nri; i++) {
		if (!gl.ri[i].busy && gl.ri[i].size >= len && (best < 0 || gl.ri[i].size < gl.ri[best].size)) {
			best = i;
		}
	}
	return best;
}

/*
 * One QRTR packet into one of the modem's intents (requested if none fits), in 8 KiB chunks. ml_lock is held for the whole
 * packet (waits sleep with it held, pumping the modem's FIFO themselves), so packets never interleave and an intent found
 * stays ours; at most 3 s, as wland's link_send.
 */
static int
link_send(const uint8_t *data, uint32_t len)
{
	uint64_t end = sbb_ms() + 3000;
	int asked = 0, i, e;
	uint32_t iid;
	lck_mtx_lock(&ml_lock);
	if (gl.state != 2) {
		lck_mtx_unlock(&ml_lock);
		return ENOTCONN;
	}
	while ((i = find_intent(len)) < 0) {
		if (!asked || gl.intent_req_acked) {
			if (asked > 3) {
				goto fail;
			}
			gl.intent_req_acked = false;
			gl.intent_reqs++;
			glink_cmd(GLINK_CMD_RX_INTENT_REQ, LCID, len, NULL, 0);
			asked++;
		}
		if (sbb_ms() > end || gl.state != 2) {
			goto fail;
		}
		pump_locked();
		if ((i = find_intent(len)) >= 0) {
			break;
		}
		sleep_us(300);
	}
	gl.ri[i].busy = true;
	iid = gl.ri[i].iid;
	for (uint32_t off = 0; off < len;) {
		uint32_t chunk = len - off > 8192 ? 8192 : len - off;
		uint32_t hdr[2] = { chunk, len - off - chunk };
		while (glink_cmd2(off ? GLINK_CMD_TX_DATA_CONT : GLINK_CMD_TX_DATA, LCID, iid, hdr, 8, data + off, chunk) != 0) {
			if (sbb_ms() > end) {
				goto fail;
			}
			pump_locked();
			sleep_us(200);
		}
		off += chunk;
	}
	gl.tx_pkts++;
	gl.tx_bytes += len;
	gl.last_traffic = sbb_ms();
	lck_mtx_unlock(&ml_lock);
	return 0;
fail:
	gl.tx_fail++;
	e = gl.state != 2 ? ENOTCONN : (sbb_ms() > end ? ETIMEDOUT : EIO);
	lck_mtx_unlock(&ml_lock);
	if (gl.tx_fail <= 20 || gl.tx_fail % 100 == 0) {
		SAY("link: cannot send %u bytes (intents %d, failure #%u, error %d)\n", len, gl.nri, gl.tx_fail, e);
	}
	return e;
}

static int
qrtr_send_hdr(const struct sbb_qrtr_hdr *in, const void *payload, uint32_t len)
{
	struct sbb_qrtr_hdr h = *in;
	uint32_t padded = (len + 3) & ~3u;
	if (padded > RXBUF_SIZE) {
		return EMSGSIZE;
	}
	h.version = 1;
	h.src_node = SBB_NODE_APPS;
	h.size = len;
	uint8_t *b = kalloc_data(sizeof(h) + padded, Z_WAITOK | Z_ZERO);
	if (b == NULL) {
		return ENOMEM;
	}
	memcpy(b, &h, sizeof(h));
	if (len) {
		memcpy(b + sizeof(h), payload, len);
	}
	int e = link_send(b, (uint32_t)sizeof(h) + padded);
	kfree_data(b, sizeof(h) + padded);
	return e;
}

int
sbb_qrtr_send(uint32_t type, uint32_t src_port, uint32_t dst_node, uint32_t dst_port, const void *data, uint32_t len)
{
	struct sbb_qrtr_hdr h = { 1, type, SBB_NODE_APPS, src_port, 0, len, dst_node, dst_port };
	return qrtr_send_hdr(&h, data, len);
}

/* ---- 1070 (sweet_ssr.c): SMEM items read-only, the modem's QRTR servers ---- */

/* copies up to max bytes of an item (modem partition, else the global one); its size in *size. 0 or -1 (absent) */
int
sbb_smem_copy(unsigned item, void *buf, uint32_t max, uint32_t *size)
{
	vm_offset_t va;
	uint32_t sz = 0;
	if (!regs_map() || smem_get(item, &va, &sz) != 0) {
		return -1;
	}
	*size = sz;
	uint32_t n = sz < max ? sz : max;
	for (uint32_t o = 0; o < n; o += 4) {          /* device mapping: 32-bit reads */
		uint32_t w = rd32(va + o);
		uint32_t k = n - o < 4 ? n - o : 4;
		memcpy((uint8_t *)buf + o, &w, k);
	}
	return 0;
}

/* 1076: the first server of a service, whatever its instance (DPM 0x2f for the IPA data port) */
bool
sbb_server_svc(uint32_t svc, uint32_t *node, uint32_t *port, uint32_t *verinst)
{
	bool found = false;
	lck_mtx_lock(&ml_lock);
	for (int i = 0; i < NSRV && !found; i++) {
		if (srv[i].up && srv[i].svc == svc) {
			*node = srv[i].node;
			*port = srv[i].port;
			*verinst = srv[i].inst;
			found = true;
		}
	}
	lck_mtx_unlock(&ml_lock);
	return found;
}

bool
sbb_server(uint32_t svc, uint32_t inst, uint32_t *node, uint32_t *port, uint32_t *version)
{
	bool found = false;
	lck_mtx_lock(&ml_lock);
	for (int i = 0; i < NSRV && !found; i++) {
		if (srv[i].up && srv[i].svc == svc && (srv[i].inst >> 8) == inst) {
			*node = srv[i].node;
			*port = srv[i].port;
			*version = srv[i].inst & 0xff;
			found = true;
		}
	}
	lck_mtx_unlock(&ml_lock);
	return found;
}

/* ---- the thread ---- */

static uint32_t idle_us = 4000;
static uint64_t rounds;

void
sbb_wake(void)
{
	os_atomic_store(&sbb_woken, 1u, release);
	thread_wakeup(&sbb_wait_chan);
}

static void
sbb_thread(__unused void *param, __unused wait_result_t wr)
{
	SAY("thread up (sweetbb=0x%x)\n", sweet_bb);
	sweet_ipcc_init();
	if (ipcc_va && ipcc_irq_on) {
		ipcc_wr(IPCC_ENABLE, DB_MODEM_GLINK);
	}
	for (;;) {
		rounds++;
		sweet_ipcc_drain();
		lck_mtx_lock(&ml_lock);
		if (gl.desc != 0) {
			pump_locked();
		}
		bool hello = gl.hello_due && gl.state == 2;
		if (hello) {
			gl.hello_due = false;
		}
		lck_mtx_unlock(&ml_lock);
		if (hello) {
			uint32_t pkt[5] = { SBB_QRTR_HELLO, 0, 0, 0, 0 };
			int e = sbb_qrtr_send(SBB_QRTR_HELLO, SBB_PORT_CTRL, SBB_NODE_MODEM, SBB_PORT_CTRL, pkt, sizeof(pkt));
			SAY("HELLO answered (%d)\n", e);
			if (sweet_bb & SBB_SVC) {
				sweet_efs_wake();
			}
			sweet_loc_wake();
			sweet_wlan_wake();
		}
		if (sweet_bb & SBB_QMUX) {
			struct sbb_pkt *p;
			unsigned k = 0;
			while (k++ < 512 && (p = q_pop(&q_router)) != NULL) {
				if (p->h.type == SBB_QRTR_DATA) {
					if (p->h.confirm_rx) {  /* the sender waits for this (Linux qrtr_port_post) */
						uint32_t rt[5] = { SBB_QRTR_RESUME_TX, SBB_NODE_APPS, p->h.dst_port, 0, 0 };
						sbb_qrtr_send(SBB_QRTR_RESUME_TX, p->h.dst_port, p->h.src_node, p->h.src_port, rt, sizeof(rt));
					}
					sweet_qmux_qrtr(&p->h, p->d, p->n);
				} else {
					uint32_t w[5] = { 0, 0, 0, 0, 0 };
					memcpy(w, p->d, p->n < sizeof(w) ? p->n : sizeof(w));
					if (p->h.type == SBB_QRTR_NEW_SERVER) {
						sweet_qmux_server(w[1], w[2], w[3], w[4]);
					} else if (p->h.type == SBB_QRTR_DEL_SERVER) {
						sweet_qmux_server_gone(w[3], w[4]);
					} else if (p->h.type == SBB_QRTR_BYE) {
						sweet_qmux_server_gone(p->h.src_node, 0xffffffffu);
					}
				}
				pkt_free(p);
			}
			sweet_qmux_poll();
		}
		uint64_t now = sbb_ms(), idle_ms = now >= gl.last_traffic ? now - gl.last_traffic : 0;
		uint32_t us;
		if (gl.desc == 0) {
			us = 100000;
		} else if (sweet_pm_idle_flags & 8) {
			if (idle_ms < 150 && !ipcc_irq_on) {
				us = 1000;
			} else if (idle_ms < 2000) {
				us = 10000;
			} else {
				uint32_t deep_us = sweet_display_off ? 50000u : 20000u;
				us = idle_us > deep_us ? idle_us : deep_us;
			}
			if ((sweet_wake_opt & 2) && sweet_ipcc_irq_live() && us < 250000) {
				us = 250000;    /* 1310: the IPCC IRQ wakes us; the timeout is only a fallback */
			}
		} else {
			us = idle_ms < 2000 ? 1000 : (idle_us < 1000 ? 1000 : idle_us);
		}
		if (!os_atomic_load(&sbb_woken, acquire)) {
			uint64_t dl;
			clock_interval_to_deadline(us, NSEC_PER_USEC, &dl);
			if (assert_wait_deadline(&sbb_wait_chan, THREAD_UNINT, dl) == THREAD_WAITING) {
				sweet_ipcc_drain();
				if (os_atomic_load(&sbb_woken, acquire) || (us >= 250000 && !sweet_ipcc_irq_live())) {
					/* 1310: the drain left the IRQ masked (a client nobody takes): not a long wait, loop again */
					clear_wait(current_thread(), THREAD_AWAKENED);
				} else {
					thread_block(THREAD_CONTINUE_NULL);
				}
			}
		}
		os_atomic_store(&sbb_woken, 0u, relaxed);
	}
}

/* ---- shared character channel helpers (wland, aux, /dev/qrtr) ---- */

/* ml_lock and q_lock both held */
static unsigned
chan_replay_servers_locked(struct sbb_chan *c)
{
	unsigned n = 0;
	for (int i = 0; i < NSRV; i++) {
		if (srv[i].up) {
			struct sbb_qrtr_hdr h = { 1, SBB_QRTR_NEW_SERVER, srv[i].node, SBB_PORT_CTRL, 0, 20, SBB_NODE_APPS, SBB_PORT_CTRL };
			uint32_t w[5] = { SBB_QRTR_NEW_SERVER, srv[i].svc, srv[i].inst, srv[i].node, srv[i].port };
			n += q_put_locked(&c->q, &h, (const uint8_t *)w, sizeof(w));
		}
	}
	return n;
}

/* q_lock held */
static void
chan_close_locked(struct sbb_chan *c)
{
	c->open = false;
	selthreadclear(&c->sel);
	wakeup(&c->q);
}

static int
chan_read(struct sbb_chan *c, struct uio *uio, int ioflag, const char *wmesg)
{
	struct sbb_pkt *p;
	int e = 0;
	lck_mtx_lock(&q_lock);
	while ((p = c->q.first) == NULL) {
		if (ioflag & IO_NDELAY) {
			lck_mtx_unlock(&q_lock);
			return EWOULDBLOCK;
		}
		e = msleep(&c->q, &q_lock, PCATCH | PZERO, wmesg, NULL);
		if (e) {
			lck_mtx_unlock(&q_lock);
			return e;
		}
	}
	if (uio_resid(uio) < (user_ssize_t)(sizeof(p->h) + p->n)) {
		lck_mtx_unlock(&q_lock);
		return EMSGSIZE;
	}
	c->q.first = p->next;
	if (!c->q.first) {
		c->q.last = NULL;
	}
	c->q.count--;
	c->q.bytes -= p->n;
	lck_mtx_unlock(&q_lock);
	p->h.size = p->n;
	e = uiomove((caddr_t)&p->h, sizeof(p->h), uio);
	if (e == 0 && p->n) {
		e = uiomove((caddr_t)p->d, (int)p->n, uio);
	}
	c->reads++;
	pkt_free(p);
	return e;
}

static int
chan_select(struct sbb_chan *c, int which, void *wql, proc_t p)
{
	int ready = 0;
	if (which == FREAD) {
		lck_mtx_lock(&q_lock);
		ready = c->q.first != NULL;
		if (!ready) {
			selrecord(p, &c->sel, wql);
		}
		lck_mtx_unlock(&q_lock);
	} else if (which == FWRITE) {
		ready = 1;
	}
	return ready;
}

/* ---- /dev/sweet-mqrtr ---- */

#define MQRTR_IOC_UP            _IOW('q', 0x21, uint32_t)

static int
mq_open(__unused dev_t d, __unused int flags, __unused int devtype, proc_t p)
{
	lck_mtx_lock(&ml_lock);
	lck_mtx_lock(&q_lock);
	if (chan_wland.open) {
		lck_mtx_unlock(&q_lock);
		lck_mtx_unlock(&ml_lock);
		return EBUSY;
	}
	chan_wland.open = true;
	chan_wland.pid = proc_pid(p);
	unsigned n = chan_replay_servers_locked(&chan_wland);
	lck_mtx_unlock(&q_lock);
	lck_mtx_unlock(&ml_lock);
	SAY("/dev/sweet-mqrtr opened by pid %d (link state %d, %u servers given again)\n", chan_wland.pid, gl.state, n);
	return 0;
}

static int
mq_close(__unused dev_t d, __unused int flags, __unused int devtype, __unused proc_t p)
{
	lck_mtx_lock(&q_lock);
	chan_close_locked(&chan_wland);
	lck_mtx_unlock(&q_lock);
	q_clear(&chan_wland.q);
	SAY("/dev/sweet-mqrtr closed (pid %d): %llu packets read, %llu written (%llu bytes), %u refused, %llu dropped\n",
	    chan_wland.pid, chan_wland.reads, chan_wland.writes, chan_wland.write_bytes, chan_wland.refused, chan_wland.q.dropped);
	return 0;
}

static int
mq_read(__unused dev_t d, struct uio *uio, int ioflag)
{
	return chan_read(&chan_wland, uio, ioflag, "mqrtr");
}

static int
mq_write(__unused dev_t d, struct uio *uio, __unused int ioflag)
{
	struct sbb_qrtr_hdr h = { 0, 0, 0, 0, 0, 0, 0, 0 };
	user_ssize_t n = uio_resid(uio);
	if (n < (user_ssize_t)sizeof(h) || n > (user_ssize_t)(sizeof(h) + 65536)) {
		return EINVAL;
	}
	int e = uiomove((caddr_t)&h, sizeof(h), uio);
	if (e) {
		return e;
	}
	/*
	 * 1072 (was 1069 on ws-n-bb1): the whole write is consumed (header + payload + the sender's padding to 4 bytes); only hdr.size bytes of it are
	 * the payload (qrtr_send_hdr pads again). 1067/1068 consumed header + hdr.size only, so a packet that WAS sent came back
	 * as a short write for every payload not a multiple of 4, and wland reported it failed with a stale errno (r5bb1a:
	 * IPA INIT_DRIVER "link send failed" although the modem answered it). Errors: EPERM (router port / bad type),
	 * ENOTCONN (link down), ETIMEDOUT (no modem intent / FIFO room in 3 s), EIO, ENOMEM; then nothing was sent.
	 * Blocking (at most 3 s, as wland's own link_send) even with O_NONBLOCK; select() says writable always.
	 */
	uint32_t rest = (uint32_t)(n - (user_ssize_t)sizeof(h));
	uint32_t len = h.size < rest ? h.size : rest;
	if (port_kernel_reserved(h.src_port) || qr_owner_port(h.src_port) >= 0 ||
	    h.type == 0 || h.type > SBB_QRTR_DEL_LOOKUP) {
		chan_wland.refused++;
		return EPERM;
	}
	uint8_t *b = NULL;
	if (rest) {
		b = kalloc_data(rest, Z_WAITOK);
		if (b == NULL) {
			return ENOMEM;
		}
		e = uiomove((caddr_t)b, (int)rest, uio);
	}
	if (e == 0 && (sweet_bb & SBB_QMUX) && h.type == SBB_QRTR_DATA && h.dst_node == SBB_NODE_APPS &&
	    h.dst_port == SBB_PDSR_PORT) {
		sweet_qmux_c2w(0, h.src_port, SBB_PDSR_C2W, b, len);    /* 1122: wland's PDS relay records, kept in the kernel */
	} else if (e == 0 && (h.type == SBB_QRTR_DATA || h.type == SBB_QRTR_RESUME_TX) && h.dst_node == SBB_NODE_APPS) {
		int dst = qr_owner_port(h.dst_port);
		if (dst >= 0) {
			struct sbb_qrtr_hdr lh = { 1, h.type, SBB_NODE_APPS, h.src_port, h.confirm_rx, len, SBB_NODE_APPS, h.dst_port };
			chan_deliver(&qr_slots[dst].chan, &lh, b, len);
		} else if (efs_port(h.dst_port)) {
			if (h.type == SBB_QRTR_DATA) {
				struct sbb_qrtr_hdr lh = { 1, h.type, SBB_NODE_APPS, h.src_port, h.confirm_rx, len, SBB_NODE_APPS, h.dst_port };
				sweet_efs_enqueue(&lh, b, len);
			}
		} else {
			e = qrtr_send_hdr(&h, b, len);
		}
	} else if (e == 0) {
		e = qrtr_send_hdr(&h, b, len);
	}
	if (b) {
		kfree_data(b, rest);
	}
	if (e == 0) {
		chan_wland.writes++;
		chan_wland.write_bytes += len;
	}
	return e;
}

static int
mq_ioctl(__unused dev_t d, u_long cmd, caddr_t data, __unused int flag, __unused proc_t p)
{
	if (cmd != MQRTR_IOC_UP) {
		return ENOTTY;
	}
	if ((sweet_bb & SBB_BOOT) && gl.state == 2) {
		return 0;               /* Phase 1: kernel owns boot/link; do not tear down a live IPCRTR session */
	}
	uint32_t ms = *(uint32_t *)(void *)data;
	return link_reinit(ms > 30000 ? 30000 : ms, "MQRTR_IOC_UP");
}

static int
mq_select(__unused dev_t d, int which, void *wql, proc_t p)
{
	return chan_select(&chan_wland, which, wql, p);
}

/* ---- 1124: /dev/sweet-mqrtr-aux (sweetlocd; kern.sweet_mqrtr_aux) ---- */

static int
ax_open(__unused dev_t d, __unused int flags, __unused int devtype, proc_t p)
{
	if (!(mqrtr_aux & 1)) {
		return ENXIO;
	}
	lck_mtx_lock(&ml_lock);
	lck_mtx_lock(&q_lock);
	if (chan_aux.open) {
		lck_mtx_unlock(&q_lock);
		lck_mtx_unlock(&ml_lock);
		return EBUSY;
	}
	chan_aux.open = true;
	chan_aux.pid = proc_pid(p);
	aux_used = 0;
	unsigned n = chan_replay_servers_locked(&chan_aux);
	lck_mtx_unlock(&q_lock);
	lck_mtx_unlock(&ml_lock);
	SAY("/dev/sweet-mqrtr-aux opened by pid %d (link state %d, %u servers given again)\n", chan_aux.pid, gl.state, n);
	return 0;
}

static int
ax_close(__unused dev_t d, __unused int flags, __unused int devtype, __unused proc_t p)
{
	lck_mtx_lock(&q_lock);
	chan_close_locked(&chan_aux);
	uint32_t used = aux_used;
	aux_used = 0;
	lck_mtx_unlock(&q_lock);
	q_clear(&chan_aux.q);
	unsigned sent = 0;
	if (!(mqrtr_aux & 2) && gl.state == 2) {
		for (unsigned i = 0; i < SBB_AUX_NPORTS; i++) {
			if (used & (1u << i)) { /* as Linux qrtr_port_remove: the modem's services drop this client */
				uint32_t w[5] = { SBB_QRTR_DEL_CLIENT, SBB_NODE_APPS, SBB_AUX_PORT0 + i, 0, 0 };
				if (sbb_qrtr_send(SBB_QRTR_DEL_CLIENT, SBB_AUX_PORT0 + i, SBB_NODE_BCAST, SBB_PORT_CTRL, w, sizeof(w)) == 0) {
					sent++;
				}
			}
		}
		aux_delcl += sent;
	}
	SAY("/dev/sweet-mqrtr-aux closed (pid %d): %llu packets read, %llu written (%llu bytes), %u refused, %llu dropped, "
	    "DEL_CLIENT for %u port(s)%s\n", chan_aux.pid, chan_aux.reads, chan_aux.writes, chan_aux.write_bytes, chan_aux.refused,
	    chan_aux.q.dropped, sent, (mqrtr_aux & 2) ? " (off: kern.sweet_mqrtr_aux & 2)" : "");
	return 0;
}

static int
ax_read(__unused dev_t d, struct uio *uio, int ioflag)
{
	return chan_read(&chan_aux, uio, ioflag, "mqrtr_aux");
}

static int
ax_write(__unused dev_t d, struct uio *uio, __unused int ioflag)
{
	struct sbb_qrtr_hdr h = { 0, 0, 0, 0, 0, 0, 0, 0 };
	user_ssize_t n = uio_resid(uio);
	if (n < (user_ssize_t)sizeof(h) || n > (user_ssize_t)(sizeof(h) + 65536)) {
		return EINVAL;
	}
	int e = uiomove((caddr_t)&h, sizeof(h), uio);
	if (e) {
		return e;
	}
	uint32_t rest = (uint32_t)(n - (user_ssize_t)sizeof(h));
	uint32_t len = h.size < rest ? h.size : rest;
	bool pdsr = h.type == SBB_QRTR_DATA && h.dst_node == SBB_NODE_APPS && h.dst_port == SBB_PDSR_PORT;
	if (!aux_port(h.src_port) || (h.type != SBB_QRTR_DATA && h.type != SBB_QRTR_RESUME_TX) ||
	    (h.dst_node == SBB_NODE_APPS && !pdsr) || (pdsr && !(sweet_bb & SBB_QMUX))) {
		chan_aux.refused++;
		return EPERM;
	}
	uint8_t *b = NULL;
	if (rest) {
		b = kalloc_data(rest, Z_WAITOK);
		if (b == NULL) {
			return ENOMEM;
		}
		e = uiomove((caddr_t)b, (int)rest, uio);
	}
	if (e == 0 && pdsr) {
		sweet_qmux_c2w(SBB_DEV_AUX, h.src_port, SBB_PDSR_C2W, b, len);  /* the PDS relay: never to the modem */
	} else if (e == 0) {
		e = qrtr_send_hdr(&h, b, len);
		if (e == 0 && h.type == SBB_QRTR_DATA) {
			lck_mtx_lock(&q_lock);
			aux_used |= 1u << (h.src_port - SBB_AUX_PORT0);
			lck_mtx_unlock(&q_lock);
		}
	}
	if (b) {
		kfree_data(b, rest);
	}
	if (e == 0) {
		chan_aux.writes++;
		chan_aux.write_bytes += len;
	}
	return e;
}

static int
ax_ioctl(__unused dev_t d, __unused u_long cmd, __unused caddr_t data, __unused int flag, __unused proc_t p)
{
	return ENOTTY;                          /* no link control from here */
}

static int
ax_select(__unused dev_t d, int which, void *wql, proc_t p)
{
	return chan_select(&chan_aux, which, wql, p);
}

/* ---- Phase 2: /dev/qrtr cloning multi-client QRTR character device ---- */

static int
qr_clone(__unused dev_t dev, int action)
{
	if (action != DEVFS_CLONE_ALLOC) {
		return 0;
	}
	uint32_t start = (os_atomic_inc(&qr_next, relaxed) - 1u) % SBB_QR_NPORTS;
	for (unsigned i = 0; i < SBB_QR_NPORTS; i++) {
		unsigned s = (start + i) % SBB_QR_NPORTS;
		if (!os_atomic_load(&qr_slots[s].in_use, acquire)) {
			return (int)s;
		}
	}
	return -1;
}

/* never hold q_lock when calling */
static unsigned
qr_teardown_port(uint32_t port, const struct sbb_qr_srv *srvs, unsigned nsrvs, int skip_slot)
{
	for (unsigned i = 0; i < nsrvs; i++) {
		lck_mtx_lock(&ml_lock);
		srv_del(srvs[i].svc, srvs[i].inst, SBB_NODE_APPS, port);
		lck_mtx_unlock(&ml_lock);
		struct sbb_qrtr_hdr dh = { 1, SBB_QRTR_DEL_SERVER, SBB_NODE_APPS, SBB_PORT_CTRL, 0, 20, SBB_NODE_BCAST, SBB_PORT_CTRL };
		uint32_t dw[5] = { SBB_QRTR_DEL_SERVER, srvs[i].svc, srvs[i].inst, SBB_NODE_APPS, port };
		chan_broadcast_ctrl(&dh, (const uint8_t *)dw, sizeof(dw), skip_slot);
		if (gl.state == 2) {
			(void)sbb_qrtr_send(SBB_QRTR_DEL_SERVER, SBB_PORT_CTRL, SBB_NODE_MODEM, SBB_PORT_CTRL, dw, sizeof(dw));
		}
	}
	uint32_t cw[5] = { SBB_QRTR_DEL_CLIENT, SBB_NODE_APPS, port, 0, 0 };
	struct sbb_qrtr_hdr ch = { 1, SBB_QRTR_DEL_CLIENT, SBB_NODE_APPS, SBB_PORT_CTRL, 0, 20, SBB_NODE_BCAST, SBB_PORT_CTRL };
	chan_broadcast_ctrl(&ch, (const uint8_t *)cw, sizeof(cw), skip_slot);
	if (gl.state == 2 && sbb_qrtr_send(SBB_QRTR_DEL_CLIENT, port, SBB_NODE_BCAST, SBB_PORT_CTRL, cw, sizeof(cw)) == 0) {
		return 1u;
	}
	return 0u;
}

static int
qr_open(dev_t d, __unused int flags, __unused int devtype, proc_t p)
{
	unsigned s = (unsigned)minor(d);
	if (s >= SBB_QR_NPORTS) {
		return ENXIO;
	}
	struct sbb_qr_slot *sl = &qr_slots[s];
	if (!os_atomic_cmpxchg(&sl->in_use, 0u, 1u, acq_rel)) {
		return EBUSY;
	}
	lck_mtx_lock(&ml_lock);
	lck_mtx_lock(&q_lock);
	if (sl->chan.open) {
		lck_mtx_unlock(&q_lock);
		lck_mtx_unlock(&ml_lock);
		os_atomic_store(&sl->in_use, 0u, release);
		return EBUSY;
	}
	sl->chan.q.max_count = 1024;
	sl->chan.q.max_bytes = 1u << 20;
	sl->chan.q.in = sl->chan.q.dropped = 0;
	sl->chan.writes = sl->chan.write_bytes = sl->chan.reads = 0;
	sl->chan.refused = 0;
	sl->chan.name = "qrtr";
	sl->chan.open = true;
	sl->chan.pid = proc_pid(p);
	sl->def_port = SBB_QR_PORT0 + s;
	sl->def_used = false;
	sl->nbinds = 0;
	sl->delcl = 0;
	memset(sl->binds, 0, sizeof(sl->binds));
	memset(sl->srvs, 0, sizeof(sl->srvs));
	unsigned n = chan_replay_servers_locked(&sl->chan);
	lck_mtx_unlock(&q_lock);
	lck_mtx_unlock(&ml_lock);
	SAY("/dev/qrtr[%u] opened by pid %d (port %#x, link state %d, %u servers given)\n", s, sl->chan.pid, sl->def_port, gl.state, n);
	return 0;
}

static int
qr_close(dev_t d, __unused int flags, __unused int devtype, __unused proc_t p)
{
	unsigned s = (unsigned)minor(d);
	if (s >= SBB_QR_NPORTS) {
		return 0;
	}
	struct sbb_qr_slot *sl = &qr_slots[s];
	struct sbb_qr_srv srvs[SBB_QR_MAX_BINDS];
	uint32_t ports[1 + SBB_QR_MAX_BINDS];
	unsigned nports = 0, nsrvs = 0;

	lck_mtx_lock(&q_lock);
	chan_close_locked(&sl->chan);
	bool def_has_srv = false;
	for (unsigned i = 0; i < SBB_QR_MAX_BINDS; i++) {
		if (sl->srvs[i].used) {
			srvs[nsrvs++] = sl->srvs[i];
			if (sl->srvs[i].port == sl->def_port) {
				def_has_srv = true;
			}
		}
	}
	if (sl->def_used || def_has_srv) {
		ports[nports++] = sl->def_port;
	}
	for (uint32_t i = 0; i < sl->nbinds && nports < 1 + SBB_QR_MAX_BINDS; i++) {
		ports[nports++] = sl->binds[i];
	}
	sl->def_used = false;
	sl->nbinds = 0;
	memset(sl->srvs, 0, sizeof(sl->srvs));
	lck_mtx_unlock(&q_lock);

	q_clear(&sl->chan.q);
	unsigned sent = 0;
	for (unsigned pi = 0; pi < nports; pi++) {
		struct sbb_qr_srv psrvs[SBB_QR_MAX_BINDS];
		unsigned nps = 0;
		for (unsigned si = 0; si < nsrvs; si++) {
			if (srvs[si].port == ports[pi]) {
				psrvs[nps++] = srvs[si];
			}
		}
		sent += qr_teardown_port(ports[pi], psrvs, nps, (int)s);
	}
	sl->delcl += sent;
	SAY("/dev/qrtr[%u] closed (pid %d, port %#x): %llu read, %llu written (%llu B), %u refused, %llu dropped, DEL_CLIENT %u\n",
	    s, sl->chan.pid, sl->def_port, sl->chan.reads, sl->chan.writes, sl->chan.write_bytes, sl->chan.refused,
	    sl->chan.q.dropped, sent);
	os_atomic_store(&sl->in_use, 0u, release);
	return 0;
}

static int
qr_read(dev_t d, struct uio *uio, int ioflag)
{
	unsigned s = (unsigned)minor(d);
	if (s >= SBB_QR_NPORTS) {
		return ENXIO;
	}
	return chan_read(&qr_slots[s].chan, uio, ioflag, "sbb_qrtr");
}

static int
qr_write(dev_t d, struct uio *uio, __unused int ioflag)
{
	unsigned s = (unsigned)minor(d);
	if (s >= SBB_QR_NPORTS) {
		return ENXIO;
	}
	struct sbb_qr_slot *sl = &qr_slots[s];
	struct sbb_qrtr_hdr h = { 0, 0, 0, 0, 0, 0, 0, 0 };
	user_ssize_t n = uio_resid(uio);
	if (n < (user_ssize_t)sizeof(h) || n > (user_ssize_t)(sizeof(h) + 65536)) {
		return EINVAL;
	}
	int e = uiomove((caddr_t)&h, sizeof(h), uio);
	if (e) {
		return e;
	}
	uint32_t rest = (uint32_t)(n - (user_ssize_t)sizeof(h));
	uint32_t len = h.size < rest ? h.size : rest;
	uint8_t *b = NULL;
	if (rest) {
		b = kalloc_data(rest, Z_WAITOK);
		if (b == NULL) {
			return ENOMEM;
		}
		e = uiomove((caddr_t)b, (int)rest, uio);
		if (e) {
			kfree_data(b, rest);
			return e;
		}
	}

	if (h.type == SBB_QRTR_NEW_SERVER || h.type == SBB_QRTR_DEL_SERVER) {
		uint32_t w[5] = { 0, 0, 0, 0, 0 };
		if (h.src_port != SBB_PORT_CTRL || len < 20 || b == NULL) {
			sl->chan.refused++;
			e = b != NULL && len >= 20 ? EPERM : EINVAL;
			goto out;
		}
		memcpy(w, b, 20);
		if (w[0] != h.type || (w[3] != SBB_NODE_APPS && w[3] != 0)) {
			sl->chan.refused++;
			e = EPERM;
			goto out;
		}
		w[3] = SBB_NODE_APPS;
		lck_mtx_lock(&q_lock);
		bool owned = qr_slot_owns_locked(s, w[4]);
		if (!owned) {
			sl->chan.refused++;
			lck_mtx_unlock(&q_lock);
			e = EPERM;
			goto out;
		}
		if (h.type == SBB_QRTR_NEW_SERVER) {
			int fr = -1, dup = 0;
			for (unsigned i = 0; i < SBB_QR_MAX_BINDS; i++) {
				if (sl->srvs[i].used && sl->srvs[i].svc == w[1] && sl->srvs[i].inst == w[2] && sl->srvs[i].port == w[4]) {
					dup = 1;
					break;
				}
				if (!sl->srvs[i].used && fr < 0) {
					fr = (int)i;
				}
			}
			if (!dup) {
				if (fr < 0) {
					lck_mtx_unlock(&q_lock);
					e = ENOSPC;
					goto out;
				}
				sl->srvs[fr].svc = w[1];
				sl->srvs[fr].inst = w[2];
				sl->srvs[fr].port = w[4];
				sl->srvs[fr].used = true;
			}
			lck_mtx_unlock(&q_lock);
			lck_mtx_lock(&ml_lock);
			srv_add(w[1], w[2], SBB_NODE_APPS, w[4]);
			lck_mtx_unlock(&ml_lock);
		} else {
			for (unsigned i = 0; i < SBB_QR_MAX_BINDS; i++) {
				if (sl->srvs[i].used && sl->srvs[i].svc == w[1] && sl->srvs[i].inst == w[2] && sl->srvs[i].port == w[4]) {
					sl->srvs[i].used = false;
				}
			}
			lck_mtx_unlock(&q_lock);
			lck_mtx_lock(&ml_lock);
			srv_del(w[1], w[2], SBB_NODE_APPS, w[4]);
			lck_mtx_unlock(&ml_lock);
		}
		struct sbb_qrtr_hdr ch = { 1, h.type, SBB_NODE_APPS, SBB_PORT_CTRL, 0, 20, SBB_NODE_BCAST, SBB_PORT_CTRL };
		chan_broadcast_ctrl(&ch, (const uint8_t *)w, 20, (int)s);
		if (gl.state == 2) {
			(void)sbb_qrtr_send(h.type, SBB_PORT_CTRL, SBB_NODE_MODEM, SBB_PORT_CTRL, w, 20);
		}
		goto out;
	}

	if (h.type != SBB_QRTR_DATA && h.type != SBB_QRTR_RESUME_TX) {
		sl->chan.refused++;
		e = EPERM;
		goto out;
	}
	lck_mtx_lock(&q_lock);
	bool src_ok = qr_slot_owns_locked(s, h.src_port);
	lck_mtx_unlock(&q_lock);
	if (!src_ok) {
		sl->chan.refused++;
		e = EPERM;
		goto out;
	}
	bool pdsr = h.type == SBB_QRTR_DATA && h.dst_node == SBB_NODE_APPS && h.dst_port == SBB_PDSR_PORT;
	if (pdsr) {
		if (!(sweet_bb & SBB_QMUX)) {
			sl->chan.refused++;
			e = EPERM;
		} else {
			sweet_qmux_c2w(SBB_DEV_QR_BASE + s, h.src_port, SBB_PDSR_C2W, b, len);
		}
	} else if (h.dst_node == SBB_NODE_APPS) {
		struct sbb_qrtr_hdr lh = { 1, h.type, SBB_NODE_APPS, h.src_port, h.confirm_rx, len, SBB_NODE_APPS, h.dst_port };
		if (aux_port(h.dst_port)) {
			lck_mtx_lock(&q_lock);
			bool aux_ok = chan_aux.open;
			lck_mtx_unlock(&q_lock);
			if (aux_ok) {
				chan_deliver(&chan_aux, &lh, b, len);
			} else {
				e = ECONNREFUSED;
			}
		} else {
			int dst = qr_owner_port(h.dst_port);
			if (dst >= 0) {
				chan_deliver(&qr_slots[dst].chan, &lh, b, len);
				if (h.type == SBB_QRTR_DATA && h.confirm_rx) {
					uint32_t rt[5] = { SBB_QRTR_RESUME_TX, SBB_NODE_APPS, h.dst_port, 0, 0 };
					struct sbb_qrtr_hdr rh = { 1, SBB_QRTR_RESUME_TX, SBB_NODE_APPS, h.dst_port, 0, 20,
					    SBB_NODE_APPS, h.src_port };
					chan_deliver(&sl->chan, &rh, (const uint8_t *)rt, sizeof(rt));
				}
			} else if (efs_port(h.dst_port)) {
				if (h.type == SBB_QRTR_DATA) {
					sweet_efs_enqueue(&lh, b, len);
				}
			} else if (!port_kernel_reserved(h.dst_port)) {
				lck_mtx_lock(&q_lock);
				bool w_ok = chan_wland.open;
				lck_mtx_unlock(&q_lock);
				if (w_ok) {
					chan_deliver(&chan_wland, &lh, b, len);
				} else {
					e = ECONNREFUSED;
				}
			} else {
				e = ECONNREFUSED;
			}
		}
	} else {
		e = qrtr_send_hdr(&h, b, len);
		if (e == 0 && h.type == SBB_QRTR_DATA && h.src_port == sl->def_port) {
			lck_mtx_lock(&q_lock);
			sl->def_used = true;
			lck_mtx_unlock(&q_lock);
		}
	}

out:
	if (b) {
		kfree_data(b, rest);
	}
	if (e == 0) {
		sl->chan.writes++;
		sl->chan.write_bytes += len;
	}
	return e;
}

static int
qr_ioctl(dev_t d, u_long cmd, caddr_t data, __unused int flag, __unused proc_t p)
{
	unsigned s = (unsigned)minor(d);
	if (s >= SBB_QR_NPORTS) {
		return ENXIO;
	}
	struct sbb_qr_slot *sl = &qr_slots[s];
	if (cmd == MQRTR_IOC_PORT) {
		*(uint32_t *)(void *)data = sl->def_port;
		return 0;
	}
	if (cmd == MQRTR_IOC_BIND) {
		uint32_t port = *(uint32_t *)(void *)data;
		lck_mtx_lock(&q_lock);
		if (port == sl->def_port) {
			lck_mtx_unlock(&q_lock);
			return 0;
		}
		if (port == 0 || port == SBB_PORT_CTRL || port_kernel_reserved(port)) {
			sl->chan.refused++;
			lck_mtx_unlock(&q_lock);
			return EPERM;
		}
		int owner = qr_owner_locked(port);
		if (owner == (int)s) {
			lck_mtx_unlock(&q_lock);
			return 0;
		}
		if (owner >= 0) {
			lck_mtx_unlock(&q_lock);
			return EADDRINUSE;
		}
		if (sl->nbinds >= SBB_QR_MAX_BINDS) {
			lck_mtx_unlock(&q_lock);
			return ENOSPC;
		}
		sl->binds[sl->nbinds++] = port;
		lck_mtx_unlock(&q_lock);
		return 0;
	}
	if (cmd == MQRTR_IOC_UNBIND) {
		uint32_t port = *(uint32_t *)(void *)data;
		if (port == sl->def_port) {
			return EINVAL;
		}
		struct sbb_qr_srv psrvs[SBB_QR_MAX_BINDS];
		unsigned nps = 0;
		int idx = -1;
		lck_mtx_lock(&q_lock);
		for (uint32_t i = 0; i < sl->nbinds; i++) {
			if (sl->binds[i] == port) {
				idx = (int)i;
				break;
			}
		}
		if (idx < 0) {
			lck_mtx_unlock(&q_lock);
			return ENOENT;
		}
		sl->binds[idx] = sl->binds[--sl->nbinds];
		for (unsigned i = 0; i < SBB_QR_MAX_BINDS; i++) {
			if (sl->srvs[i].used && sl->srvs[i].port == port) {
				psrvs[nps++] = sl->srvs[i];
				sl->srvs[i].used = false;
			}
		}
		lck_mtx_unlock(&q_lock);
		sl->delcl += qr_teardown_port(port, psrvs, nps, (int)s);
		return 0;
	}
	if (cmd == MQRTR_IOC_LOOKUP) {
		struct sbb_qrtr_lookup *lk = (struct sbb_qrtr_lookup *)(void *)data;
		int best = -1;
		lck_mtx_lock(&ml_lock);
		for (int i = 0; i < NSRV; i++) {
			if (srv[i].up && srv[i].svc == lk->svc && srv[i].inst == lk->inst) {
				best = i;
				break;
			}
		}
		if (best < 0) {
			for (int i = 0; i < NSRV; i++) {
				if (srv[i].up && srv[i].svc == lk->svc &&
				    (lk->inst == 0 || lk->inst == 0xffffffffu || (srv[i].inst >> 8) == lk->inst)) {
					best = i;
					break;
				}
			}
		}
		if (best >= 0) {
			lk->inst = srv[best].inst;
			lk->node = srv[best].node;
			lk->port = srv[best].port;
			lck_mtx_unlock(&ml_lock);
			return 0;
		}
		lk->node = 0;
		lk->port = 0;
		lck_mtx_unlock(&ml_lock);
		return ENOENT;
	}
	return ENOTTY;
}

static int
qr_select(dev_t d, int which, void *wql, proc_t p)
{
	unsigned s = (unsigned)minor(d);
	if (s >= SBB_QR_NPORTS) {
		return 1;
	}
	return chan_select(&qr_slots[s].chan, which, wql, p);
}

static const struct cdevsw ax_cdevsw = {
	.d_open       = ax_open,
	.d_close      = ax_close,
	.d_read       = ax_read,
	.d_write      = ax_write,
	.d_ioctl      = ax_ioctl,
	.d_stop       = eno_stop,
	.d_reset      = eno_reset,
	.d_ttys       = NULL,
	.d_select     = ax_select,
	.d_mmap       = eno_mmap,
	.d_strategy   = eno_strat,
	.d_reserved_1 = eno_getc,
	.d_reserved_2 = eno_putc,
	.d_type       = 0,
};

static const struct cdevsw mq_cdevsw = {
	.d_open       = mq_open,
	.d_close      = mq_close,
	.d_read       = mq_read,
	.d_write      = mq_write,
	.d_ioctl      = mq_ioctl,
	.d_stop       = eno_stop,
	.d_reset      = eno_reset,
	.d_ttys       = NULL,
	.d_select     = mq_select,
	.d_mmap       = eno_mmap,
	.d_strategy   = eno_strat,
	.d_reserved_1 = eno_getc,
	.d_reserved_2 = eno_putc,
	.d_type       = 0,
};

static const struct cdevsw qr_cdevsw = {
	.d_open       = qr_open,
	.d_close      = qr_close,
	.d_read       = qr_read,
	.d_write      = qr_write,
	.d_ioctl      = qr_ioctl,
	.d_stop       = eno_stop,
	.d_reset      = eno_reset,
	.d_ttys       = NULL,
	.d_select     = qr_select,
	.d_mmap       = eno_mmap,
	.d_strategy   = eno_strat,
	.d_reserved_1 = eno_getc,
	.d_reserved_2 = eno_putc,
	.d_type       = 0,
};

/* ---- sysctls ---- */

SYSCTL_UINT(_kern, OID_AUTO, sweet_bb, CTLFLAG_RD | CTLFLAG_LOCKED, &sweet_bb, 0,
    "redfin 1067: boot-arg sweetbb (0x01 kernel modem link + /dev/sweet-mqrtr, 0x02 kernel QMI router; 0 = wland does both)");
SYSCTL_INT(_kern, OID_AUTO, sweet_mqrtr_aux, CTLFLAG_RW | CTLFLAG_LOCKED, &mqrtr_aux, 0,
    "redfin 1124: /dev/sweet-mqrtr-aux for sweetlocd (0 off = open fails, default; bit 0 allowed, bit 1 no DEL_CLIENT at close)");
SYSCTL_UINT(_kern, OID_AUTO, sweet_mlink_idle_us, CTLFLAG_RW | CTLFLAG_LOCKED, &idle_us, 0,
    "redfin 1067: the modem link's poll period after 2 s without traffic (us, >= 1000; 1 ms while there is traffic)");

static int
sysctl_mdm_up SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int v = gl.state, changed = 0;
	int e = sysctl_io_number(req, v, sizeof(v), &v, &changed);
	if (e == 0 && changed) {
		if (proc_suser(req->p) != 0) {
			return EPERM;
		}
		if (!(sweet_bb & SBB_LINK)) {
			return ENXIO;
		}
		if (v == 1) {
			e = link_reinit(5000, "kern.sweet_mdm_up=1");
		}
	}
	return e;
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_mdm_up, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, sysctl_mdm_up, "I",
    "redfin 1067: modem link state (0 down, 1 GLINK version done, 2 IPCRTR open); write 1 = make the link again (after a modem start)");

/* 1071: the same value for the AppleBasebandPCI stand-in's real-boot emulation (SweetABP.cpp, sweetbb & 0x40) */
int
sbb_link_state(void)
{
	return gl.state;
}

static int
sysctl_bb_state SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	size_t cap = 4096;
	char *s = kalloc_data(cap, Z_WAITOK | Z_ZERO);
	if (s == NULL) {
		return ENOMEM;
	}
	unsigned qr_open_cnt = 0;
	lck_mtx_lock(&q_lock);
	for (unsigned i = 0; i < SBB_QR_NPORTS; i++) {
		if (qr_slots[i].chan.open) {
			qr_open_cnt++;
		}
	}
	lck_mtx_unlock(&q_lock);
	int o = snprintf(s, cap, "sweetbb 0x%x | link state %d (ups %u, reinits %u) rcid %u intents %d | rx %llu pkts %llu B, tx %llu pkts %llu B, "
	    "intent reqs %u, tx fail %u, unknown %u, other ch %u, too big %u | wland dev %s pid %d: queued %u (%u B) in %llu dropped %llu, "
	    "read %llu written %llu refused %u | aux dev %s pid %d: queued %u dropped %llu read %llu written %llu refused %u delclient %llu "
	    "| qrtr open %u/%u | router q %u in %llu dropped %llu | thread rounds %llu | servers:",
	    sweet_bb, gl.state, gl.ups, gl.reinits, gl.rcid, gl.nri, gl.rx_pkts, gl.rx_bytes, gl.tx_pkts, gl.tx_bytes, gl.intent_reqs,
	    gl.tx_fail, gl.unknown_cmds, gl.rx_other_ch, gl.too_big, chan_wland.open ? "open" : "closed", chan_wland.pid,
	    chan_wland.q.count, chan_wland.q.bytes, chan_wland.q.in, chan_wland.q.dropped, chan_wland.reads, chan_wland.writes,
	    chan_wland.refused, chan_aux.open ? "open" : "closed", chan_aux.pid, chan_aux.q.count, chan_aux.q.dropped, chan_aux.reads,
	    chan_aux.writes, chan_aux.refused, aux_delcl, qr_open_cnt, SBB_QR_NPORTS, q_router.count, q_router.in, q_router.dropped, rounds);
	for (int i = 0; i < NSRV && o < (int)cap - 32; i++) {
		if (srv[i].up) {
			o += snprintf(s + o, cap - (size_t)o, " %x:%x@%u:%x", srv[i].svc, srv[i].inst, srv[i].node, srv[i].port);
		}
	}
	int e = SYSCTL_OUT(req, s, strlen(s) + 1);
	kfree_data(s, cap);
	return e;
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_bb_state, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, sysctl_bb_state, "A",
    "redfin 1067: kernel modem link, wland device and the modem's QRTR servers (svc:inst@node:port, hex)");

static int
sysctl_bb_stats SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	size_t cap = 8192;
	char *s = kalloc_data(cap, Z_WAITOK | Z_ZERO);
	if (s == NULL) {
		return ENOMEM;
	}
	int o = sweet_qmux_stats(s, cap);
	int e = SYSCTL_OUT(req, s, (size_t)o + 1);
	kfree_data(s, cap);
	return e;
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_bb_stats, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, sysctl_bb_stats, "A",
    "redfin 1068: kernel QMI router counters, per service fwd/local/denied, live clients");

/* ---- Phase 3 helpers for sweet_efs.c ---- */

uint32_t
sbb_link_ups(void)
{
	lck_mtx_lock(&ml_lock);
	uint32_t u = gl.ups;
	lck_mtx_unlock(&ml_lock);
	return u;
}

bool
sbb_srv_lookup(uint32_t svc, uint32_t *node_out, uint32_t *port_out)
{
	bool found = false;
	lck_mtx_lock(&ml_lock);
	for (int i = 0; i < NSRV; i++) {
		if (srv[i].up && srv[i].svc == svc) {
			if (node_out) *node_out = srv[i].node;
			if (port_out) *port_out = srv[i].port;
			found = true;
			break;
		}
	}
	lck_mtx_unlock(&ml_lock);
	return found;
}

void
sbb_srv_register_local(uint32_t svc, uint32_t inst, uint32_t port)
{
	lck_mtx_lock(&ml_lock);
	srv_add(svc, inst, SBB_NODE_APPS, port);
	bool up = (gl.state == 2);
	lck_mtx_unlock(&ml_lock);
	uint32_t w[5] = { SBB_QRTR_NEW_SERVER, svc, inst, SBB_NODE_APPS, port };
	struct sbb_qrtr_hdr ch = { 1, SBB_QRTR_NEW_SERVER, SBB_NODE_APPS, SBB_PORT_CTRL, 0, sizeof(w), SBB_NODE_BCAST, SBB_PORT_CTRL };
	chan_broadcast_ctrl(&ch, (const uint8_t *)w, sizeof(w), -1);
	if (up) {
		(void)sbb_qrtr_send(SBB_QRTR_NEW_SERVER, SBB_PORT_CTRL, SBB_NODE_MODEM, SBB_PORT_CTRL, w, sizeof(w));
	}
}

static int
sbb_deliver_local(uint32_t type, uint32_t src_port, uint32_t dst_port, const void *data, uint32_t len)
{
	struct sbb_qrtr_hdr lh = { 1, type, SBB_NODE_APPS, src_port, 0, len, SBB_NODE_APPS, dst_port };
	if (aux_port(dst_port)) {
		chan_deliver(&chan_aux, &lh, (const uint8_t *)data, len);
		return 0;
	}
	int dst = qr_owner_port(dst_port);
	if (dst >= 0) {
		chan_deliver(&qr_slots[dst].chan, &lh, (const uint8_t *)data, len);
		return 0;
	}
	if (!port_kernel_reserved(dst_port)) {
		lck_mtx_lock(&q_lock);
		bool w_ok = chan_wland.open;
		lck_mtx_unlock(&q_lock);
		if (w_ok) {
			chan_deliver(&chan_wland, &lh, (const uint8_t *)data, len);
			return 0;
		}
	}
	return ECONNREFUSED;
}

int
sbb_efs_reply(uint32_t src_port, uint32_t dst_node, uint32_t dst_port, const void *data, uint32_t len)
{
	if (dst_node == SBB_NODE_APPS) {
		return sbb_deliver_local(SBB_QRTR_DATA, src_port, dst_port, data, len);
	}
	return sbb_qrtr_send(SBB_QRTR_DATA, src_port, dst_node, dst_port, data, len);
}

int
sbb_smem_alloc(unsigned item, uint32_t size, vm_offset_t *va)
{
	lck_mtx_lock(&ml_lock);
	bool mapped = regs_map();
	lck_mtx_unlock(&ml_lock);
	if (!mapped) {
		return -1;
	}
	return smem_alloc(item, size, va);
}

int
sbb_smem_get_va(unsigned item, vm_offset_t *va, uint32_t *size)
{
	lck_mtx_lock(&ml_lock);
	bool mapped = regs_map();
	lck_mtx_unlock(&ml_lock);
	if (!mapped) {
		return -1;
	}
	return smem_get(item, va, size);
}

void
sbb_ipcc_send(uint32_t id)
{
	lck_mtx_lock(&ml_lock);
	bool mapped = regs_map();
	lck_mtx_unlock(&ml_lock);
	if (mapped) {
		ipcc_wr(IPCC_SEND_ID, id);
	}
}

int
sbb_link_up_now(uint32_t timeout_ms, const char *why)
{
	return link_reinit(timeout_ms, why);
}

void
sbb_efs_resume_tx(uint32_t dst_port, uint32_t peer_node, uint32_t peer_port)
{
	uint32_t rt[5] = { SBB_QRTR_RESUME_TX, SBB_NODE_APPS, dst_port, 0, 0 };
	if (peer_node == SBB_NODE_APPS) {
		(void)sbb_deliver_local(SBB_QRTR_RESUME_TX, dst_port, peer_port, rt, sizeof(rt));
		return;
	}
	(void)sbb_qrtr_send(SBB_QRTR_RESUME_TX, dst_port, peer_node, peer_port, rt, sizeof(rt));
}

/* ---- start ---- */

void
sweet_bb_init(void)
{
	uint32_t v = 0;
	thread_t th;
	sweet_ssr_init();                       /* 1070: modem crash reason + SSCTL notices (own boot-args, own thread) */
	PE_parse_boot_argn("sweetbb", &v, sizeof(v));
	if (v & (SBB_QMUX | SBB_SVC | SBB_BOOT | SBB_DATA)) { /* Phase 1/3/1076: kernel router, services, boot and IPA need the kernel link */
		v |= SBB_LINK;
	}
	/* TEL-12: default SBB_REALBOOT on when kernel QMUX is active so CommCenter runs unmodified (sweetrealboot=0 restores fake-boot patch). */
	uint32_t realboot = 1;
	PE_parse_boot_argn("sweetrealboot", &realboot, sizeof(realboot));
	if (realboot) {
		if (v & SBB_QMUX) {
			v |= SBB_REALBOOT;
		}
	} else {
		v &= ~SBB_REALBOOT;
	}
	sweet_bb = v;
	if (!v) {
		return;
	}
	SAY("sweetbb=0x%x: modem link=%s qmux=%s svc=%s boot=%s%s\n", v, (v & SBB_LINK) ? "kernel" : "wland",
	    (v & SBB_QMUX) ? "kernel" : "wland", (v & SBB_SVC) ? "kernel" : "wland", (v & SBB_BOOT) ? "kernel" : "wland",
	    (v & ~SBB_BITS) ? " (later-phase bits ignored by this kernel)" : "");
	int major = cdevsw_add(-1, &mq_cdevsw);
	void *node = major < 0 ? NULL : devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0600, "sweet-mqrtr");
	SAY("/dev/sweet-mqrtr %s (major %d)\n", node ? "made" : "FAILED", major);
	int amajor = cdevsw_add(-1, &ax_cdevsw);       /* 1124: usable only with kern.sweet_mqrtr_aux & 1 */
	void *anode = amajor < 0 ? NULL : devfs_make_node(makedev(amajor, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0600, "sweet-mqrtr-aux");
	SAY("/dev/sweet-mqrtr-aux %s (major %d, kern.sweet_mqrtr_aux %d)\n", anode ? "made" : "FAILED", amajor, mqrtr_aux);
	int qmajor = cdevsw_add(-1, &qr_cdevsw);
	if (qmajor >= 0) {
		cdevsw_setkqueueok(qmajor, &qr_cdevsw, 0);
	}
	void *qnode = qmajor < 0 ? NULL : devfs_make_node_clone(makedev(qmajor, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0600,
	    qr_clone, "qrtr");
	SAY("/dev/qrtr %s (major %d, %u slots, ports %#x..%#x)\n", qnode ? "made" : "FAILED", qmajor, SBB_QR_NPORTS,
	    SBB_QR_PORT0, SBB_QR_PORT0 + SBB_QR_NPORTS - 1);
	if (v & SBB_REALBOOT) {
		SAY("sweetbb & 0x40: real ABM baseband boot (emulated Mav17 BHI/Sahara on pipes pbl/sahara, images discarded)\n");
	}
	if (v & SBB_QMUX) {
		sweet_qmux_start();
	}
	if (kernel_thread_start(sbb_thread, NULL, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
		if (v & SBB_SVC) {
			sweet_efs_init();       /* Phase 3: pd-mapper, rmtfs and tftp services on sweetefs thread */
		}
		if (v & SBB_DATA) {
			sweet_ipa_init();       /* 1076: kernel IPA data path (its own thread) */
		}
		if (v & SBB_BOOT) {
			sweet_mpss_init();      /* Phase 1: kernel MPSS PAS boot, SMP2P, GLINK auto-up, autonomous IPA bring-up */
		}
	} else {
		SAY("no thread: nothing will move\n");
	}
}
#endif /* ARM64_BOARD_CONFIG_SWEET */
