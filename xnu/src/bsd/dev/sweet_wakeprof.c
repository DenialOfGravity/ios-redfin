/*
 * redfin 1310: idle wakeup profiling and idle-timer gates (all default off = behaviour as before 1310).
 *
 * Profiler (core in osfmk/kern/sched_prim.c, hooks in osfmk/kern/waitq.c waitq_assert_wait64_locked, sched_prim.c
 * thread_go and osfmk/arm64/sleh.c sleh_irq):
 *   kern.sweet_wake_prof   RW int, default 0. 1 = count kernel_task wakeups by (wait event, 5 caller PCs, continuation)
 *                          and GIC dispatches per INTID. 0 -> 1 clears the counts first.
 *   kern.sweet_wake_top    RD string: header (ms counted, vm_kernel_slide, entries, overflow, nokey, totals) and the top 32
 *                          "event cont awakened timedout other tid bt0,..,bt4" (raw kernel addresses; wake-top.sh symbolises)
 *   kern.sweet_irq_top     RD string: top 24 "intid count"
 *   kern.sweet_wake_reset  WR int: 1 = clear both (profiling stays as it is)
 *
 * Gates, kern.sweet_wake_opt MASK (default 0), each bit independent:
 *   0x1  ADSP link_thread (sweet_adsp.c): 250 ms wait instead of the 10/25/50 ms backoff while the IPCC IRQ is live
 *   0x2  sbb_thread (sweet_bb.c) the same; ipa_thread (sweet_ipa.c) 250 ms while it only waits for QMI (state < 2 or
 *        state 3 with no data plane / EE1 watch; its QMI arrives through sbb's IPCC IRQ) and that IRQ is live
 *   0x4  AppleCLCD vsync timer (SweetFramebuffer.cpp) stops after kern.sweet_vsync_idle_ms without a swap while no
 *        client has vsync notifications on and nothing is pending; the next swap / vsync-notification on / display
 *        change restarts it (kern.sweet_vsync_idle_stats counts)
 *   0x8  GPU DCVS (sweet_gpu.c) at 100 ms while at the floor level and idle (>= 160 ms < 3 % busy), display on or off
 *   0x10 sweet_keys polls every 50 ms whatever the display state (20 ms while a key is held)
 *   0x20 CPU governor (sweet_cpufreq.c) ticks every 100 ms while every CPU was < 10 % busy in the last tick; back to
 *        kern.sweet_gov period at once on a busier tick, a swap or a boost
 *   0x40 ipa_thread with the data plane up (polled, no IRQ: kern.sweet_pdp_irq is refused) 100 ms after 2 s of no traffic
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <kern/kalloc.h>
#include <libkern/libkern.h>

extern int sweet_wake_prof;
extern void sweet_wake_prof_reset(int on);
extern int sweet_wake_top_fmt(char *buf, size_t len);
extern int sweet_irq_top_fmt(char *buf, size_t len);

uint32_t sweet_wake_opt = 0x7b;         /* 1310/1610: default 0x7b (adsp|bb|gpu_dcvs|keys|gov|ipa_idle; vsync 0x4 off) */
uint32_t sweet_vsync_idle_ms = 100;
uint32_t sweet_vsync_idle_pauses, sweet_vsync_idle_resumes, sweet_vsync_idle_held;     /* SweetFramebuffer.cpp */

static int
sysctl_sweet_wake_prof SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = sysctl_io_number(req, sweet_wake_prof, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value != 0 && value != 1) {
		return EINVAL;
	}
	if (value && !sweet_wake_prof) {
		sweet_wake_prof_reset(1);
	} else {
		sweet_wake_prof = value;
	}
	printf("SWEET WAKE: profiler %s\n", value ? "on (counts cleared)" : "off (counts kept)");
	return 0;
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_wake_prof, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, sysctl_sweet_wake_prof,
    "I", "redfin 1310: 1 = count kernel_task wakeups by wait event/caller and IRQs by INTID (default 0)");

static int
sysctl_sweet_wake_reset SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = sysctl_io_number(req, 0, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value == 1) {
		sweet_wake_prof_reset(sweet_wake_prof);
	}
	return 0;
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_wake_reset, CTLTYPE_INT | CTLFLAG_WR | CTLFLAG_LOCKED, 0, 0, sysctl_sweet_wake_reset,
    "I", "redfin 1310: write 1 = clear kern.sweet_wake_top and kern.sweet_irq_top");

#define SWEET_WAKE_BUF  8192

static int
sysctl_sweet_wake_top SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg2)
	char *s = kalloc_data(SWEET_WAKE_BUF, Z_WAITOK | Z_ZERO);
	if (s == NULL) {
		return ENOMEM;
	}
	int n = arg1 ? sweet_irq_top_fmt(s, SWEET_WAKE_BUF) : sweet_wake_top_fmt(s, SWEET_WAKE_BUF);
	if (n < 0) {
		n = 0;
	}
	if (n > SWEET_WAKE_BUF - 1) {
		n = SWEET_WAKE_BUF - 1;
	}
	int error = SYSCTL_OUT(req, s, (size_t)n + 1);
	kfree_data(s, SWEET_WAKE_BUF);
	return error;
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_wake_top, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0,
    sysctl_sweet_wake_top, "A", "redfin 1310: top 32 kernel_task wakeups: event cont awakened timedout other tid bt");
SYSCTL_PROC(_kern, OID_AUTO, sweet_irq_top, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, (void *)1, 0,
    sysctl_sweet_wake_top, "A", "redfin 1310: top 24 GIC INTIDs: intid count");

static int
sysctl_sweet_wake_opt SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = sysctl_io_number(req, (int)sweet_wake_opt, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value < 0 || value > 0x7f) {
		return EINVAL;
	}
	sweet_wake_opt = (uint32_t)value;
	printf("SWEET WAKE: opt 0x%x (1 adsp 250ms, 2 bb/ipa 250ms, 4 vsync idle stop, 8 gpu dcvs 100ms, 10 keys 50ms, "
	    "20 gov 100ms idle, 40 ipa data idle 100ms)\n", value);
	return 0;
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_wake_opt, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, sysctl_sweet_wake_opt,
    "I", "redfin 1310/1610: idle timer gates MASK (default 0x7b; see bsd/dev/sweet_wakeprof.c)");

static int
sysctl_sweet_vsync_idle_ms SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = sysctl_io_number(req, (int)sweet_vsync_idle_ms, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value < 20 || value > 10000) {
		return EINVAL;
	}
	sweet_vsync_idle_ms = (uint32_t)value;
	return 0;
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_vsync_idle_ms, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0,
    sysctl_sweet_vsync_idle_ms, "I", "redfin 1310: kern.sweet_wake_opt 0x4: ms without a swap before the vsync timer stops (default 100)");

static int
sysctl_sweet_vsync_idle_stats SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char s[160];
	int n = snprintf(s, sizeof(s), "opt 0x%x idle_ms %u | pauses %u resumes %u | held by vsync clients %u",
	    sweet_wake_opt, sweet_vsync_idle_ms, sweet_vsync_idle_pauses, sweet_vsync_idle_resumes, sweet_vsync_idle_held);
	return SYSCTL_OUT(req, s, (size_t)MIN(n, (int)sizeof(s) - 1) + 1);
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_vsync_idle_stats, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0,
    sysctl_sweet_vsync_idle_stats, "A", "redfin 1310: vsync idle stop counters");
