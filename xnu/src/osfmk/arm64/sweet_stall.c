/*
 * redfin 1311: kernel stall detector (debug only; observes and prints, changes nothing else).
 *
 * rwake1 froze and reset into fastboot without panic text; the live klog showed the periodic reporters (ts_thread,
 * SCANOUT, USB, Edge/CLPC, FB, GOV, GPU) going silent one by one over ~17 s. This names what was stuck.
 *
 * Heartbeats (bsd/dev/sweet_stall.h): a static table, one entry per watched thread: name, period, last beat
 * (mach_absolute_time), "where" tag (the step it is in), thread and CPU of the last beat. Plain stores, no locks.
 * MMIO breadcrumbs: per CPU (and a second slot for interrupt context) tag + physical address + time + thread, set
 * just before and cleared just after the hardware accesses of SPMI, cpufreq, TSENS and the GPU/GMU/MDP helpers.
 *
 * Detector: two timer_calls (interrupt context, so they run while threads are stuck), placed on CPU 1 (silver) and
 * CPU 6 (gold) by an immediate cross-call, each re-armed every 1 s on its own CPU; whichever fires first in a
 * 0.9 s window checks. A heartbeat is overdue after max(3 s, 2.5 x period). Then (at most 8 dumps per boot, every
 * 2 s while anything stays overdue) klog:
 *   SWEET STALL: dump K/8 at T s: N overdue (detector cpu C; timers cpu1 X ms, cpu6 Y ms ago; slide S)
 *   SWEET STALL: NAME overdue N ms where=TAG last cpu C | tid .. state .. hint .. event .. pri .. on cpu ..|bt ...
 *   SWEET STALL: cpuN: TID pid NAME "thread" (hb ..) | idle/busy since N ms | mmio TAG@PA N ms tid .. |
 *                irq-mmio .. | ping OK N us pc .. lr .. (or PENDING N ms: the CPU takes no interrupt)
 * "busy since" is the CPU's last idle exit (recount): a CPU stuck in a load never goes idle again. Pings are
 * immediate cross-calls (SIGPxcallImm: never waited for, refused while one is pending); the answer records the
 * interrupted pc/lr. Stacks of the overdue threads (not on a CPU) come from their saved switch context.
 * Output from interrupt context goes straight into the klog ring (sweet_log_append), never through printf.
 * After each dump: dsb sy (the uncached klog mirror, sweet_ufs.c) and a kick of the UFS log writer.
 *
 * kern.sweet_stall (boot-arg sweetstall): 1 (default) detect + print, 0 off (timers stop, breadcrumbs skipped).
 * kern.sweet_stall_test N (1-60): the test heartbeat stops beating for N s (4 test dumps per write, not counted in
 * the 8). kern.sweet_stall_dump 1: one full dump (every watched heartbeat, "age") at the next check, not counted.
 * kern.sweet_stall_dbg MASK (default 0xf): dump parts, 1 per-CPU lines, 2 pings, 4 names, 8 UFS log kick.
 *
 * 1312: the APSS watchdog bark (20 s without a pet; bite unchanged at 30 s) writes the same full dump from whichever
 * CPU takes SPI 0 (see sweet_stall_wdt_setup); kern.sweet_stall_dump 2 rehearses it from the detector timer. The
 * klog, dumps included, is also copied into a reset-surviving slot in alt_ramoops (bsd/dev/sweet_ufs.c, LASTLOG).
 * kern.sweet_stall_stats: counters.
 */
#if defined(ARM64_BOARD_CONFIG_SWEET)
#include <mach/mach_types.h>
#include <mach/mach_time.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <kern/timer_call.h>
#include <kern/processor.h>
#include <kern/recount.h>
#include <kern/clock.h>
#include <kern/misc_protos.h>
#include <arm/cpu_data_internal.h>
#include <arm/cpu_internal.h>
#include <arm/cpu_number.h>
#include <arm64/proc_reg.h>
#include <machine/atomic.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <stdarg.h>
#include "../../bsd/dev/sweet_stall.h"

extern char *proc_name_address(void *p);
extern int proc_pid(void *p);
extern vm_offset_t vm_kernel_slide;
extern void sweet_log_kick(void);       /* bsd/dev/sweet_ufs.c (1311) */
extern void sweet_netlog_polled(void);  /* bsd/dev/sweet_usb.c (1313): the dump out over ue0, polled */
extern void sweet_log_append(const char *c, int size);  /* bsd/dev/sweet_ufs.c: the klog ring, lock-free */
extern int vsnprintf(char *, size_t, const char *, va_list);

/* append to a line buffer `line` of length `len` (never past its end) */
#define SS_ADD(...) do { \
	if (len < (int)sizeof(line) - 1) { \
	        len += snprintf(line + len, sizeof(line) - (size_t)len, __VA_ARGS__); \
	} \
} while (0)

/*
 * Interrupt context output: printf from the timer callout reset the phone (rstall1/rstall2 test dumps), so the
 * detector writes its lines straight into the klog ring (sweet_log_append: what printf ends in, lock-free; it
 * timestamps each line and feeds the uncached mirror and the USB live log).
 */
static void ss_emitf(const char *fmt, ...) __printflike(1, 2);
static void
ss_emitf(const char *fmt, ...)
{
	char b[480];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(b, sizeof(b) - 1, fmt, ap);
	va_end(ap);
	if (n < 0) {
		return;
	}
	if (n > (int)sizeof(b) - 2) {
		n = (int)sizeof(b) - 2;
	}
	b[n++] = '\n';
	sweet_log_append(b, n);
}

#define SS_NCPU         8
#define SS_NTMR         2
#define SS_MAX_DUMPS    8
#define SS_TEST_DUMPS   4

struct sweet_stall_hb sweet_stall_hb[SWEET_STALL_N] = {
	[SWEET_STALL_TS] = { .name = "ts_thread", .period_ms = 1000, .deref = 1 },
	[SWEET_STALL_GOV] = { .name = "cf_gov", .period_ms = 100, .deref = 1 },
	[SWEET_STALL_EDGE] = { .name = "edge_tick", .period_ms = 5000, .deref = 0 },    /* a thread_call worker */
	[SWEET_STALL_GPU] = { .name = "gpu_dcvs", .period_ms = 100, .deref = 1 },
	[SWEET_STALL_SCAN] = { .name = "fb_scan", .period_ms = 1000, .deref = 1 },
	[SWEET_STALL_USB] = { .name = "usb_ud", .period_ms = 1000, .deref = 1 },
	[SWEET_STALL_WLAN] = { .name = "wlan", .period_ms = 1000, .deref = 1 },
	[SWEET_STALL_FB] = { .name = "fb_vsync", .period_ms = 100, .deref = 1 },
	[SWEET_STALL_TEST] = { .name = "test", .period_ms = 1000, .deref = 0 },
};

int sweet_stall_on = 1;
/* SYS-12: kern.sweet_stall_cpu (default 1): probe CPUs busy >= 15 s and dump if IPI ping stays PENDING >= 3 s */
int sweet_stall_cpu = 1;
/* kern.sweet_stall_dbg: parts of a dump (default all): 1 per-CPU lines, 2 pings, 4 thread/process names, 8 UFS log kick */
int sweet_stall_dbg = 0xf;

struct ss_crumb {
	const char *volatile tag;
	volatile uint64_t pa;
	volatile uint64_t t;
	void *volatile thr;
};
static struct ss_crumb ss_crumb[SS_NCPU][2];    /* [cpu][0 thread, 1 interrupt context] */

static timer_call_data_t ss_tmr[SS_NTMR];
static const int ss_home[SS_NTMR] = { 1, 6 };
static volatile uint64_t ss_tmr_last[SS_NTMR];
static volatile int ss_tmr_cpu[SS_NTMR] = { -1, -1 };
static volatile uint32_t ss_tmr_armed[SS_NTMR];
static uint64_t ss_period_abs, ss_inited;
static uint64_t ss_chk_next;
static uint32_t ss_dumping;
static thread_call_t ss_start_tc;

/* episode / counters */
static bool ss_ep_active;
static uint64_t ss_ep_start, ss_last_dump, ss_test_until;
static uint32_t ss_dumps, ss_test_left, ss_episodes, ss_checks, ss_test_dumps;
static uint64_t ss_max_overdue_ms;
static volatile uint32_t ss_force;     /* kern.sweet_stall_dump: 1 one full dump at the next check, 2 the same as a bark */
static bool ss_force_all;
static const char *ss_bark_why;         /* non-NULL: a WDT bark dump (or its kern.sweet_stall_dump 2 rehearsal) */

/* pings */
static volatile uint64_t ss_ping_sent[SS_NCPU], ss_ping_ans[SS_NCPU];
static volatile uint64_t ss_ping_pc[SS_NCPU], ss_ping_lr[SS_NCPU];
static volatile uint32_t ss_ping_user[SS_NCPU];
static uint32_t ss_pings, ss_pings_busy;
static uint32_t ss_cpu_probes, ss_cpu_stalls;
static uint32_t ss_stuck_mask;
static uint64_t ss_probe_last[SS_NCPU];
static int ss_ping_param;

static uint64_t
ss_ms(uint64_t abs)
{
	uint64_t ns;
	absolutetime_to_nanoseconds(abs, &ns);
	return ns / NSEC_PER_MSEC;
}

static uint64_t
ss_us(uint64_t abs)
{
	uint64_t ns;
	absolutetime_to_nanoseconds(abs, &ns);
	return ns / NSEC_PER_USEC;
}

void
sweet_stall_beat(unsigned id, const char *where)
{
	if (id >= SWEET_STALL_N) {
		return;
	}
	struct sweet_stall_hb *h = &sweet_stall_hb[id];
	h->where = where;
	h->thread = current_thread();
	h->cpu = (uint32_t)cpu_number();
	h->last = mach_absolute_time();
}

void
sweet_stall_idle(unsigned id, const char *where)
{
	if (id >= SWEET_STALL_N) {
		return;
	}
	sweet_stall_hb[id].where = where;
	sweet_stall_hb[id].last = 0;
}

void
sweet_mmio_enter(const char *tag, uint64_t pa)
{
	if (!sweet_stall_on) {
		return;
	}
	disable_preemption();
	int c = cpu_number();
	if (c >= 0 && c < SS_NCPU) {
		struct ss_crumb *s = &ss_crumb[c][ml_at_interrupt_context() ? 1 : 0];
		s->thr = current_thread();
		s->pa = pa;
		s->t = mach_absolute_time();
		os_atomic_thread_fence(release);
		s->tag = tag;
	}
	enable_preemption();
}

void
sweet_mmio_exit(void)
{
	disable_preemption();
	int c = cpu_number(), irq = ml_at_interrupt_context() ? 1 : 0;
	void *me = current_thread();
	if (irq) {
		if (c >= 0 && c < SS_NCPU && ss_crumb[c][1].thr == me) {
			ss_crumb[c][1].tag = NULL;
		}
	} else {
		/* every thread slot of ours: the thread may have been preempted and moved between enter and exit */
		for (int i = 0; i < SS_NCPU; i++) {
			if (ss_crumb[i][0].thr == me && ss_crumb[i][0].tag != NULL) {
				ss_crumb[i][0].tag = NULL;
			}
		}
	}
	enable_preemption();
}

/* ---- dump ---- */

static const char *
ss_hb_of(void *th)
{
	if (th == NULL) {
		return NULL;
	}
	for (unsigned i = 0; i < SWEET_STALL_N; i++) {
		if (sweet_stall_hb[i].name && sweet_stall_hb[i].thread == th && sweet_stall_hb[i].last != 0) {
			return sweet_stall_hb[i].name;
		}
	}
	return NULL;
}

static int
ss_oncpu(thread_t th)
{
	int maxc = ml_get_max_cpu_number();
	for (int i = 0; i <= maxc && i < SS_NCPU; i++) {
		cpu_data_t *cd = cpu_datap(i);
		if (cd != NULL && cd->cpu_active_thread == th) {
			return i;
		}
	}
	return -1;
}

static void
ss_ping(__unused void *arg)
{
	int c = cpu_number();
	if (c < 0 || c >= SS_NCPU) {
		return;
	}
	arm_saved_state_t *is = (arm_saved_state_t *)getCpuDatap()->cpu_int_state;
	if (is != NULL) {
		ss_ping_pc[c] = get_saved_state_pc(is);
		ss_ping_lr[c] = get_saved_state_lr(is);
		ss_ping_user[c] = PSR64_IS_USER(get_saved_state_cpsr(is)) ? 1 : 0;
	} else {
		ss_ping_pc[c] = ss_ping_lr[c] = 0;
		ss_ping_user[c] = 2;
	}
	os_atomic_thread_fence(release);
	ss_ping_ans[c] = mach_absolute_time();
}

static void
ss_hb_line(unsigned id, uint64_t now, bool overdue)
{
	struct sweet_stall_hb *h = &sweet_stall_hb[id];
	char line[400];
	uint64_t last = h->last;
	const char *where = h->where;
	thread_t th = (thread_t)h->thread;
	int len = snprintf(line, sizeof(line), "SWEET STALL: %s %s %llu ms where=%s last cpu %u", h->name,
	    overdue ? "overdue" : "age", last && last <= now ? ss_ms(now - last) : 0, where ? where : "-", h->cpu);
	if (th != NULL && h->deref) {
		int on = ss_oncpu(th);
		processor_t lp = th->last_processor;
		char onb[16];
		if (on >= 0) {
			snprintf(onb, sizeof(onb), "ON cpu %d", on);
		} else {
			snprintf(onb, sizeof(onb), "off cpu");
		}
		SS_ADD(" | tid %llu state %#x hint %d event %#llx pri %d last proc %d %s",
		    thread_tid(th), th->state, (int)th->block_hint, (unsigned long long)th->wait_event, th->sched_pri,
		    lp != PROCESSOR_NULL ? lp->cpu_id : -1, onb);
		vm_offset_t stk = th->kernel_stack;
		if (on < 0 && stk != 0 && th->machine.kstackptr != 0) {
			arm_kernel_saved_state_t *ks = &((thread_kernel_state_t)th->machine.kstackptr)->machine.ss;
			uint64_t fp = ks->fp, lr = ks->lr;
			SS_ADD(" | bt %#llx", lr);
			for (int k = 0; k < 10 && len < (int)sizeof(line) - 24; k++) {
				if (fp < stk || fp + 16 > stk + kernel_stack_size || (fp & 7)) {
					break;
				}
				uint64_t nfp = *(volatile uint64_t *)fp, ret = *(volatile uint64_t *)(fp + 8);
				if (ret == 0) {
					break;
				}
				SS_ADD(" %#llx", ret);
				if (nfp <= fp) {
					break;
				}
				fp = nfp;
			}
		}
	}
	ss_emitf("%s", line);
}

static void
ss_cpu_line(int i, int me, uint64_t now, bool ping_wait)
{
	char line[420];
	int len = snprintf(line, sizeof(line), "SWEET STALL: cpu%d:", i);
	cpu_data_t *cd = cpu_datap(i);
	processor_t pr = processor_array[i];
	if (cd == NULL || pr == PROCESSOR_NULL) {
		ss_emitf("%s absent", line);
		return;
	}
	thread_t at = cd->cpu_active_thread;
	if (at == pr->idle_thread) {
		SS_ADD(" idle thread");
	} else if (at != THREAD_NULL && !(sweet_stall_dbg & 4)) {
		const char *hb = ss_hb_of(at);
		SS_ADD(" tid %llu%s%s%s", thread_tid(at), hb ? " (hb " : "",
		    hb ? hb : "", hb ? ")" : "");
	} else if (at != THREAD_NULL) {
		char tn[MAXTHREADNAMESIZE];
		tn[0] = 0;
		thread_get_thread_name(at, tn);
		tn[sizeof(tn) - 1] = 0;
		task_t tk = get_threadtask(at);
		void *p = tk != TASK_NULL ? get_bsdtask_info(tk) : NULL;
		const char *hb = ss_hb_of(at);
		SS_ADD(" tid %llu pid %d %s \"%s\"%s%s%s", thread_tid(at),
		    p ? proc_pid(p) : -1, p ? proc_name_address(p) : "?", tn, hb ? " (hb " : "", hb ? hb : "", hb ? ")" : "");
	}
	uint64_t st = os_atomic_load_wide(&pr->pr_recount.rpr_state_last_abs_time, relaxed);
	uint64_t st_t = st & ~(1ULL << 63);
	if (st_t != 0 && st_t <= now) {
		SS_ADD(" | %s since %llu ms", (st >> 63) ? "idle" : "busy",
		    ss_ms(now - st_t));
	}
	if (!cd->cpu_running) {
		SS_ADD(" | not running");
	}
	for (int k = 0; k < 2 && i < SS_NCPU; k++) {
		struct ss_crumb *s = &ss_crumb[i][k];
		const char *tag = s->tag;
		if (tag == NULL) {
			SS_ADD(" | %s -", k ? "irq-mmio" : "mmio");
			continue;
		}
		uint64_t t = s->t;
		void *thr = s->thr;
		const char *hb = ss_hb_of(thr);
		SS_ADD(" | %s %s@%#llx %llu ms%s%s%s", k ? "irq-mmio" : "mmio",
		    tag, s->pa, t <= now ? ss_ms(now - t) : 0, thr != (void *)at && !k ? " (other thread)" : "",
		    hb ? " hb " : "", hb ? hb : "");
	}
	if (i == me) {
		SS_ADD(" | detector here, pc %#llx lr %#llx%s", ss_ping_pc[i],
		    ss_ping_lr[i], ss_ping_user[i] == 1 ? " (user)" : "");
	} else if (i < SS_NCPU) {
		uint64_t sent = ss_ping_sent[i], ans = ss_ping_ans[i];
		if (sent == 0) {
			SS_ADD(" | ping not sent%s", ping_wait ? "" : " (busy)");
		} else if (ans >= sent) {
			SS_ADD(" | ping ok %llu us pc %#llx lr %#llx%s",
			    ss_us(ans - sent), ss_ping_pc[i], ss_ping_lr[i], ss_ping_user[i] == 1 ? " (user)" : "");
		} else {
			SS_ADD(" | ping PENDING %llu ms", ss_ms(now - sent));
		}
	}
	ss_emitf("%s", line);
}

static void
ss_dump(uint64_t now, int me, uint32_t mask, bool real)
{
	int maxc = ml_get_max_cpu_number();
	if (maxc >= SS_NCPU) {
		maxc = SS_NCPU - 1;
	}
	/* pings first: each CPU without an unanswered one gets a new one; then up to 500 us for the answers */
	if (me >= 0 && me < SS_NCPU && (sweet_stall_dbg & 2)) {
		ss_ping(NULL);  /* our own interrupted pc */
	}
	for (int i = 0; i <= maxc && (sweet_stall_dbg & 2); i++) {
		cpu_data_t *cd = cpu_datap(i);
		if (i == me || cd == NULL) {
			continue;
		}
		if (ss_ping_sent[i] != 0 && ss_ping_ans[i] < ss_ping_sent[i]) {
			continue;       /* still pending: keep its age */
		}
		if (cd->cpu_signal & (SIGPxcallImm | SIGPdisabled)) {
			ss_pings_busy++;
			continue;
		}
		uint64_t t = mach_absolute_time();
		if (cpu_immediate_xcall(i, ss_ping, &ss_ping_param) == KERN_SUCCESS) {
			ss_ping_sent[i] = t;
			ss_pings++;
		} else {
			ss_pings_busy++;
		}
	}
	/* 2 ms (big cores wake from power collapse in ~0.8 ms); a bark waits 50 ms: the last word before the bite */
	uint64_t until = mach_absolute_time() + (ss_bark_why ? ss_period_abs / 20 : ss_period_abs / 500);
	for (;;) {
		bool open = false;
		for (int i = 0; i <= maxc; i++) {
			if (i != me && ss_ping_sent[i] != 0 && ss_ping_ans[i] < ss_ping_sent[i]) {
				open = true;
			}
		}
		if (!open || mach_absolute_time() >= until) {
			break;
		}
	}
	uint64_t ns;
	absolutetime_to_nanoseconds(now, &ns);
	unsigned n = (unsigned)__builtin_popcount(mask);
	char tmr[96];
	int tl = 0;
	tmr[0] = 0;
	for (int k = 0; k < SS_NTMR; k++) {
		uint64_t l = ss_tmr_last[k];
		tl += snprintf(tmr + tl, sizeof(tmr) - (size_t)(tl < (int)sizeof(tmr) ? tl : (int)sizeof(tmr) - 1), "%s cpu%d %llu ms", k ? "," : "", ss_tmr_cpu[k],
		    l && l <= now ? ss_ms(now - l) : 0);
	}
	if (ss_bark_why) {
		ss_emitf("SWEET STALL: WDT BARK dump (%s) at %llu.%03llu s: %u overdue (cpu %d; timers%s ago; slide %#lx)",
		    ss_bark_why, ns / NSEC_PER_SEC, (ns / NSEC_PER_MSEC) % 1000, n, me, tmr, (unsigned long)vm_kernel_slide);
	} else if (real) {
		ss_emitf("SWEET STALL: dump %u/%u at %llu.%03llu s: %u overdue (detector cpu %d; timers%s ago; slide %#lx)",
		    ss_dumps, SS_MAX_DUMPS, ns / NSEC_PER_SEC, (ns / NSEC_PER_MSEC) % 1000, n, me, tmr, (unsigned long)vm_kernel_slide);
	} else if (ss_force_all) {
		ss_emitf("SWEET STALL: requested dump (kern.sweet_stall_dump) at %llu.%03llu s: %u overdue (detector cpu %d; timers%s ago; slide %#lx)",
		    ns / NSEC_PER_SEC, (ns / NSEC_PER_MSEC) % 1000, n, me, tmr, (unsigned long)vm_kernel_slide);
	} else {
		ss_emitf("SWEET STALL: TEST dump %u/%u at %llu.%03llu s: %u overdue (detector cpu %d; timers%s ago; slide %#lx)",
		    SS_TEST_DUMPS - ss_test_left, SS_TEST_DUMPS, ns / NSEC_PER_SEC, (ns / NSEC_PER_MSEC) % 1000, n, me, tmr,
		    (unsigned long)vm_kernel_slide);
	}
	if (ss_stuck_mask != 0) {
		ss_emitf("SWEET STALL: stuck cpu mask %#x (busy >= 15 s, ping PENDING >= 3 s)", ss_stuck_mask);
	}
	for (unsigned id = 0; id < SWEET_STALL_N; id++) {
		if (mask & (1u << id)) {
			ss_hb_line(id, now, true);
		} else if (ss_force_all && sweet_stall_hb[id].name != NULL && sweet_stall_hb[id].last != 0) {
			ss_hb_line(id, now, false);     /* kern.sweet_stall_dump: every watched one */
		}
	}
	for (int i = 0; i <= maxc && (sweet_stall_dbg & 1); i++) {
		ss_cpu_line(i, me, mach_absolute_time(), true);
	}
	__asm__ volatile ("dsb sy" ::: "memory");      /* the write-combining klog mirror (sweet_ufs.c) */
	sweet_netlog_polled();                          /* 1313: out over ue0 now, polled (no thread needed) */
	if ((sweet_stall_dbg & 8) && !ss_bark_why) {
		sweet_log_kick();
	}
}

static void
ss_check(uint64_t now, int me)
{
	uint32_t mask = 0;
	bool real = false;
	ss_checks++;
	for (unsigned id = 0; id < SWEET_STALL_N; id++) {
		struct sweet_stall_hb *h = &sweet_stall_hb[id];
		uint64_t last = h->last;
		if (h->name == NULL || last == 0 || last > now) {
			continue;
		}
		if (id == SWEET_STALL_TEST && now >= ss_test_until) {
			h->last = 0;
			ss_emitf("SWEET STALL: test heartbeat over (kern.sweet_stall_test)");
			continue;
		}
		uint64_t age = ss_ms(now - last), thr = h->period_ms * 5ull / 2;
		if (thr < 3000) {
			thr = 3000;
		}
		if (age > thr) {
			mask |= 1u << id;
			if (id != SWEET_STALL_TEST) {
				real = true;
				if (age > ss_max_overdue_ms) {
					ss_max_overdue_ms = age;
				}
			}
		}
	}
	/* SYS-12: detect a single wedged/bus-stalled CPU even when no periodic heartbeat is overdue. */
	uint32_t stuck = 0;
	if (sweet_stall_cpu && (sweet_stall_dbg & 2)) {
		int maxc = ml_get_max_cpu_number();
		if (maxc >= SS_NCPU) {
			maxc = SS_NCPU - 1;
		}
		for (int i = 0; i <= maxc; i++) {
			if (i == me) {
				continue;
			}
			cpu_data_t *cd = cpu_datap(i);
			processor_t pr = processor_array[i];
			if (cd == NULL || pr == PROCESSOR_NULL || !cd->cpu_running) {
				continue;
			}
			uint64_t st = os_atomic_load_wide(&pr->pr_recount.rpr_state_last_abs_time, relaxed);
			uint64_t st_t = st & ~(1ULL << 63);
			bool is_busy = ((st >> 63) == 0) && st_t != 0 && st_t <= now;
			if (!is_busy || ss_ms(now - st_t) < 15000) {
				continue;
			}
			uint64_t sent = ss_ping_sent[i], ans = ss_ping_ans[i];
			if (sent != 0 && ans < sent) {
				if (ss_ms(now - sent) >= 3000) {
					stuck |= 1u << i;
				}
			} else if (ss_probe_last[i] == 0 || ss_ms(now - ss_probe_last[i]) >= 5000) {
				if (!(cd->cpu_signal & (SIGPxcallImm | SIGPdisabled))) {
					uint64_t t = mach_absolute_time();
					if (cpu_immediate_xcall(i, ss_ping, &ss_ping_param) == KERN_SUCCESS) {
						ss_ping_sent[i] = t;
						ss_probe_last[i] = t;
						ss_pings++;
						ss_cpu_probes++;
					} else {
						ss_pings_busy++;
					}
				}
			}
		}
	}
	if (stuck != 0) {
		if (ss_stuck_mask == 0) {
			ss_cpu_stalls++;
		}
		real = true;
	}
	ss_stuck_mask = stuck;

	if (ss_force) {
		ss_bark_why = ss_force == 2 ? "rehearsal: kern.sweet_stall_dump 2, no bark" : NULL;
		ss_force = 0;
		ss_force_all = true;
		ss_test_dumps++;
		ss_dump(now, me, mask, false);
		ss_force_all = false;
		ss_bark_why = NULL;
		return;
	}
	if (mask == 0 && stuck == 0) {
		if (ss_ep_active) {
			ss_emitf("SWEET STALL: every heartbeat/cpu back after %llu ms", ss_ms(now - ss_ep_start));
			ss_ep_active = false;
		}
		return;
	}
	if (!ss_ep_active) {
		ss_ep_active = true;
		ss_ep_start = now;
		ss_last_dump = 0;
		ss_episodes++;
	}
	if (ss_last_dump != 0 && ss_ms(now - ss_last_dump) < 1800) {
		return;
	}
	if (real) {
		if (ss_dumps >= SS_MAX_DUMPS) {
			return;
		}
		ss_dumps++;
	} else {
		if (ss_test_left == 0) {
			return;
		}
		ss_test_left--;
		ss_test_dumps++;
	}
	ss_last_dump = now;
	ss_dump(now, me, mask, real);
}

static void ss_arm_here(int k);

static void
ss_tick(timer_call_param_t p0, __unused timer_call_param_t p1)
{
	int k = (int)(uintptr_t)p0;
	uint64_t now = mach_absolute_time();
	int me = cpu_number();
	ss_tmr_last[k] = now;
	ss_tmr_cpu[k] = me;
	if (!sweet_stall_on) {
		ss_tmr_armed[k] = 0;
		return;
	}
	uint64_t next = os_atomic_load(&ss_chk_next, relaxed);
	if (now >= next && os_atomic_cmpxchg(&ss_chk_next, next, now + ss_period_abs * 9 / 10, relaxed) &&
	    os_atomic_cmpxchg(&ss_dumping, 0u, 1u, acquire)) {
		ss_check(now, me);
		os_atomic_store(&ss_dumping, 0u, release);
	}
	ss_arm_here(k);
}

static void
ss_arm_here(int k)
{
	uint64_t dl = mach_absolute_time() + ss_period_abs;
	ss_tmr_armed[k] = 1;
	timer_call_enter(&ss_tmr[k], dl, TIMER_CALL_SYS_NORMAL);       /* queued on this CPU (arm_timer.c) */
}

static int ss_tmr_param[SS_NTMR] = { 0, 1 };

static void
ss_arm_xcall(void *arg)
{
	ss_arm_here(*(int *)arg);
}

static void
ss_arm(void)
{
	for (int k = 0; k < SS_NTMR; k++) {
		if (ss_tmr_armed[k]) {
			continue;
		}
		int c = ss_home[k];
		cpu_data_t *cd = c <= ml_get_max_cpu_number() ? cpu_datap(c) : NULL;
		disable_preemption();
		bool done = false;
		if (cd != NULL && c != cpu_number() && !(cd->cpu_signal & (SIGPxcallImm | SIGPdisabled))) {
			done = cpu_immediate_xcall(c, ss_arm_xcall, &ss_tmr_param[k]) == KERN_SUCCESS;
		}
		if (!done) {
			ss_arm_here(k);         /* its home CPU is busy or this one: here */
		}
		enable_preemption();
	}
}

static void
ss_start_fn(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	ss_arm();
	printf("SWEET STALL: detector on (1311): timers on cpu %d and %d, overdue after max(3 s, 2.5 x period); "
	    "kern.sweet_stall 0 = off, kern.sweet_stall_test N = test\n", ss_home[0], ss_home[1]);
}

/* SweetPlatformExpert start / sweet_cpufreq_init (thread context, boot; first call wins): set up, arm 1 s later */
void sweet_stall_start(void);
void
sweet_stall_start(void)
{
	if (ss_inited) {
		return;
	}
	ss_inited = 1;
	int v = 1;
	if (PE_parse_boot_argn("sweetstall", &v, sizeof(v))) {
		sweet_stall_on = v != 0;
	}
	int vcpu = 1;
	if (PE_parse_boot_argn("sweetstallcpu", &vcpu, sizeof(vcpu))) {
		sweet_stall_cpu = vcpu != 0;
	}
	nanoseconds_to_absolutetime(NSEC_PER_SEC, &ss_period_abs);
	for (int k = 0; k < SS_NTMR; k++) {
		timer_call_setup(&ss_tmr[k], ss_tick, (timer_call_param_t)(uintptr_t)k);
	}
	if (!sweet_stall_on) {
		printf("SWEET STALL: off (sweetstall=0)\n");
		return;
	}
	ss_start_tc = thread_call_allocate_with_options(ss_start_fn, NULL, THREAD_CALL_PRIORITY_KERNEL, 0);
	uint64_t dl;
	clock_interval_to_deadline(1, NSEC_PER_SEC, &dl);      /* 1313: 1 s (was 15 s): watch from early boot */
	thread_call_enter_delayed(ss_start_tc, dl);
}

/* ---- sysctl helpers (bsd/dev/sweet_stall_ctl.c, thread context) ---- */
int sweet_stall_set(int on);
int sweet_stall_test(int secs);
int sweet_stall_stats(char *buf, size_t len);
int sweet_stall_dump_req(int how);

int
sweet_stall_dump_req(int how)
{
	if (!ss_inited || !sweet_stall_on) {
		return -1;
	}
	ss_force = (uint32_t)how;
	return 0;
}

/*
 * APSS watchdog bark (1311). The shim arms qcom,wdt@17c10000 with the bite at 30 s (bark 28 s, its interrupt off);
 * SweetPlatformExpert's thread pets it every 5 s. Right after its first pet: BARK_TIME = 20 s, the bark interrupt
 * enabled (WDT_EN bit 1; bit 0 and BITE_TIME untouched), bark SPI 0 (INTID 32, level, stock DT
 * interrupts = <0 0 4>) attached and routed 1-of-N. No pet for 20 s: the CPU that takes it writes a full dump (every
 * heartbeat, every CPU with breadcrumbs and a 50 ms ping) into the klog (and so into the lastlog slot), masks the
 * SPI (a level interrupt that stays up until a pet) and returns; the bite still comes at 30 s as before.
 */
#define SS_WDT_HZ       32765u
#define SS_WDT_INTID    32u
extern bool sweet_spi_attach(uint32_t intid, bool edge, void (*fn)(void *arg), void *arg);
extern void sweet_spi_mask(uint32_t intid, bool masked);
extern bool sweet_spi_route_any(uint32_t intid);
static volatile uint32_t *ss_wdt;
static uint32_t ss_barks;

static void
ss_bark_irq(__unused void *arg)
{
	sweet_spi_mask(SS_WDT_INTID, true);
	uint64_t now = mach_absolute_time();
	int me = cpu_number();
	ss_barks++;
	ss_emitf("SWEET STALL: WDT BARK on cpu %d: no pet for %u s, bite at %u s (sts %#x)", me,
	    ss_wdt ? ss_wdt[0x10 / 4] / SS_WDT_HZ : 0, ss_wdt ? ss_wdt[0x14 / 4] / SS_WDT_HZ : 0, ss_wdt ? ss_wdt[0x0c / 4] : 0);
	/* the 1 s detector may be mid-dump on another CPU: wait up to 50 ms for it, then go anyway */
	uint64_t until = now + ss_period_abs / 20;
	while (!os_atomic_cmpxchg(&ss_dumping, 0u, 1u, acquire) && mach_absolute_time() < until) {
	}
	uint32_t mask = 0;
	for (unsigned id = 0; id < SWEET_STALL_N; id++) {
		struct sweet_stall_hb *h = &sweet_stall_hb[id];
		uint64_t thr = h->period_ms * 5ull / 2;
		if (h->name != NULL && h->last != 0 && h->last <= now && ss_ms(now - h->last) > (thr < 3000 ? 3000 : thr)) {
			mask |= 1u << id;
		}
	}
	ss_bark_why = "no WDT pet for 20 s";
	ss_force_all = true;
	ss_dump(now, me, mask, false);
	ss_force_all = false;
	ss_bark_why = NULL;
	ss_emitf("SWEET STALL: WDT BARK dump done on cpu %d (SPI %u masked; bite unchanged)", me, SS_WDT_INTID);
	__asm__ volatile ("dsb sy" ::: "memory");
	sweet_netlog_polled();          /* 1313 */
	{ extern void sweet_ufs_crash_flush(const char *reason); sweet_ufs_crash_flush("wdt-bark"); }
	os_atomic_store(&ss_dumping, 0u, release);
}

void
sweet_stall_wdt_setup(volatile uint32_t *wdt)
{
	int v = 1;
	if (wdt == NULL || ss_wdt != NULL || (PE_parse_boot_argn("sweetstallbark", &v, sizeof(v)) && v == 0)) {
		return;
	}
	if (ss_period_abs == 0) {
		nanoseconds_to_absolutetime(NSEC_PER_SEC, &ss_period_abs);
	}
	uint32_t en = wdt[0x08 / 4], bark = wdt[0x10 / 4], bite = wdt[0x14 / 4], nb = 20 * SS_WDT_HZ;
	if (!(en & 1) || bite <= nb + 2 * SS_WDT_HZ) {
		printf("SWEET STALL: WDT bark not set up (en %#x bark %#x bite %#x)\n", en, bark, bite);
		return;
	}
	ss_wdt = wdt;
	if (!sweet_spi_attach(SS_WDT_INTID, false, ss_bark_irq, NULL)) {
		printf("SWEET STALL: WDT bark: SPI %u not attached\n", SS_WDT_INTID);
		ss_wdt = NULL;
		return;
	}
	bool any = sweet_spi_route_any(SS_WDT_INTID);
	wdt[0x10 / 4] = nb;             /* BARK_TIME; BITE_TIME untouched */
	wdt[0x08 / 4] = en | 2;         /* bark interrupt on; enable bit kept */
	__asm__ volatile ("dsb sy" ::: "memory");
	printf("SWEET STALL: WDT bark at %u s (was %u s, interrupt off), bite %u s unchanged; en %#x -> %#x; SPI %u %s\n",
	    nb / SS_WDT_HZ, bark / SS_WDT_HZ, bite / SS_WDT_HZ, en, wdt[0x08 / 4], SS_WDT_INTID,
	    any ? "routed 1-of-N" : "routed to the pet thread's CPU (no 1-of-N)");
}

int
sweet_stall_set(int on)
{
	if (!ss_inited) {
		return -1;
	}
	sweet_stall_on = on != 0;
	if (on) {
		ss_arm();
	}
	printf("SWEET STALL: %s (kern.sweet_stall)\n", on ? "on" : "off");
	return 0;
}

int
sweet_stall_test(int secs)
{
	if (!ss_inited || !sweet_stall_on) {
		return -1;
	}
	uint64_t now = mach_absolute_time(), d;
	nanoseconds_to_absolutetime((uint64_t)secs * NSEC_PER_SEC, &d);
	struct sweet_stall_hb *h = &sweet_stall_hb[SWEET_STALL_TEST];
	ss_test_until = now + d;
	ss_test_left = SS_TEST_DUMPS;
	h->where = "test:stale (kern.sweet_stall_test)";
	h->thread = NULL;
	h->cpu = (uint32_t)cpu_number();
	h->last = now;
	printf("SWEET STALL: test heartbeat stale for %d s (overdue after 3 s)\n", secs);
	return 0;
}

int
sweet_stall_stats(char *buf, size_t len)
{
	uint64_t now = mach_absolute_time();
	int n = snprintf(buf, len, "on %d | timers", sweet_stall_on);
	for (int k = 0; k < SS_NTMR; k++) {
		uint64_t l = ss_tmr_last[k];
		n += snprintf(buf + n, len - (size_t)n, " %d:cpu%d %llu ms ago%s", k, ss_tmr_cpu[k], l && l <= now ? ss_ms(now - l) : 0,
		    ss_tmr_armed[k] ? "" : " (stopped)");
	}
	n += snprintf(buf + n, len - (size_t)n, " | checks %u episodes %u dumps %u/%u test dumps %u | pings %u busy %u | "
	    "cpu_det %d probes %u stalls %u | max overdue %llu ms | wdt bark %s, barks %u | watched",
	    ss_checks, ss_episodes, ss_dumps, SS_MAX_DUMPS, ss_test_dumps,
	    ss_pings, ss_pings_busy, sweet_stall_cpu, ss_cpu_probes, ss_cpu_stalls,
	    ss_max_overdue_ms, ss_wdt ? "20 s" : "off", ss_barks);
	for (unsigned id = 0; id < SWEET_STALL_N && n < (int)len - 40; id++) {
		struct sweet_stall_hb *h = &sweet_stall_hb[id];
		if (h->name != NULL && h->last != 0 && h->last <= now) {
			n += snprintf(buf + n, len - (size_t)n, " %s %llu", h->name, ss_ms(now - h->last));
		}
	}
	return n;
}
#endif /* ARM64_BOARD_CONFIG_SWEET */
