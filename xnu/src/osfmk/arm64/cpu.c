/*
 * Copyright (c) 2007-2021 Apple Inc. All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 *
 * This file contains Original Code and/or Modifications of Original Code
 * as defined in and that are subject to the Apple Public Source License
 * Version 2.0 (the 'License'). You may not use this file except in
 * compliance with the License. The rights granted to you under the License
 * may not be used to create, or enable the creation or redistribution of,
 * unlawful or unlicensed copies of an Apple operating system, or to
 * circumvent, violate, or enable the circumvention or violation of, any
 * terms of an Apple operating system software license agreement.
 *
 * Please obtain a copy of the License at
 * http://www.opensource.apple.com/apsl/ and read it before using this file.
 *
 * The Original Code and all software distributed under the License are
 * distributed on an 'AS IS' basis, WITHOUT WARRANTY OF ANY KIND, EITHER
 * EXPRESS OR IMPLIED, AND APPLE HEREBY DISCLAIMS ALL SUCH WARRANTIES,
 * INCLUDING WITHOUT LIMITATION, ANY WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE, QUIET ENJOYMENT OR NON-INFRINGEMENT.
 * Please see the License for the specific language governing rights and
 * limitations under the License.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 */
/*
 *	File:	arm64/cpu.c
 *
 *	cpu specific routines
 */

#include <pexpert/arm64/board_config.h>
#include <kern/kalloc.h>
#include <kern/machine.h>
#include <kern/cpu_number.h>
#include <kern/percpu.h>
#include <kern/thread.h>
#include <kern/timer_queue.h>
#include <arm/cpu_data.h>
#include <arm/cpuid.h>
#include <arm/caches_internal.h>
#include <arm/cpu_data_internal.h>
#include <arm/cpu_internal.h>
#include <arm/misc_protos.h>
#include <arm/machine_cpu.h>
#include <arm/rtclock.h>
#include <arm64/proc_reg.h>
#include <mach/processor_info.h>
#include <vm/pmap.h>
#include <vm/vm_kern.h>
#include <vm/vm_map.h>
#include <pexpert/arm/protos.h>
#include <pexpert/device_tree.h>
#include <sys/kdebug.h>
#include <arm/machine_routines.h>

#include <machine/atomic.h>
#if defined(SWEET)
#include <kern/sched_prim.h>
#include <pexpert/pexpert.h>
#endif

#include <san/kasan.h>

#if KPC
#include <kern/kpc.h>
#endif

#if MONOTONIC
#include <kern/monotonic.h>
#endif /* MONOTONIC */

#if KPERF
#include <kperf/kptimer.h>
#endif /* KPERF */

#if HIBERNATION
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOHibernatePrivate.h>
#endif /* HIBERNATION */


#include <libkern/section_keywords.h>

extern boolean_t        idle_enable;
extern uint64_t         wake_abstime;

#if WITH_CLASSIC_S2R
void sleep_token_buffer_init(void);
#endif

extern uintptr_t resume_idle_cpu;
extern uintptr_t start_cpu;
vm_address_t   start_cpu_paddr;

#if __ARM_KERNEL_PROTECT__
extern void exc_vectors_table;
#endif /* __ARM_KERNEL_PROTECT__ */

#if APPLEVIRTUALPLATFORM
extern void __attribute__((noreturn)) arm64_prepare_for_sleep(boolean_t deep_sleep, unsigned int cpu, uint64_t entry_pa);
#else
extern void __attribute__((noreturn)) arm64_prepare_for_sleep(boolean_t deep_sleep);
#endif
extern void arm64_force_wfi_clock_gate(void);
#if defined(APPLETYPHOON)
// <rdar://problem/15827409>
extern void typhoon_prepare_for_wfi(void);
extern void typhoon_return_from_wfi(void);
#endif

#if HAS_RETENTION_STATE
extern void arm64_retention_wfi(void);
#endif

sysreg_restore_t sysreg_restore __attribute__((section("__DATA, __const"))) = {
	.tcr_el1 = TCR_EL1_BOOT,
};

// wfi - wfi mode
//  0 : disabled
//  1 : normal
//  2 : overhead simulation (delay & flags)
TUNABLE(unsigned int, wfi, "wfi", 1);
#if DEVELOPMENT || DEBUG

// wfi_flags
//  1 << 0 : flush L1s
//  1 << 1 : flush TLBs
static int wfi_flags = 0;

// wfi_delay - delay ticks after wfi exit
static uint64_t wfi_delay = 0;

#endif /* DEVELOPMENT || DEBUG */

#define CPUPM_IDLE_WFE 0x5310300
#define CPUPM_IDLE_TIMER_WFE 0x5310304

/* When recommended, issue WFE with [FI]IRQ unmasked in the idle
 * loop. The default.
 */
uint32_t idle_proximate_io_wfe_unmasked = 1;
#if DEVELOPMENT || DEBUG
uint32_t idle_proximate_timer_wfe = 1;
uint32_t idle_proximate_io_wfe_masked = 0;
#else
/* Issue WFE in lieu of WFI when awaiting a proximate timer. */
static uint32_t idle_proximate_timer_wfe = 1;
/* When recommended, issue WFE with [FI]IRQ masked in the idle loop.
 * Non-default, retained for experimentation.
 */
static uint32_t idle_proximate_io_wfe_masked = 0;
#endif

#if __ARM_GLOBAL_SLEEP_BIT__
volatile boolean_t arm64_stall_sleep = TRUE;
#endif

#if WITH_CLASSIC_S2R
/*
 * These must be aligned to avoid issues with calling bcopy_phys on them before
 * we are done with pmap initialization.
 */
static const uint8_t __attribute__ ((aligned(8))) suspend_signature[] = {'X', 'S', 'O', 'M', 'P', 'S', 'U', 'S'};
static const uint8_t __attribute__ ((aligned(8))) running_signature[] = {'X', 'S', 'O', 'M', 'N', 'N', 'U', 'R'};
#endif

#if WITH_CLASSIC_S2R
static vm_offset_t sleepTokenBuffer = (vm_offset_t)NULL;
#endif
static boolean_t coresight_debug_enabled = FALSE;

#if defined(CONFIG_XNUPOST)
void arm64_ipi_test_callback(void *);
void arm64_immediate_ipi_test_callback(void *);

void
arm64_ipi_test_callback(void *parm)
{
	volatile uint64_t *ipi_test_data = parm;
	cpu_data_t *cpu_data;

	cpu_data = getCpuDatap();

	*ipi_test_data = cpu_data->cpu_number;
}

void
arm64_immediate_ipi_test_callback(void *parm)
{
	volatile uint64_t *ipi_test_data = parm;
	cpu_data_t *cpu_data;

	cpu_data = getCpuDatap();

	*ipi_test_data = cpu_data->cpu_number + MAX_CPUS;
}

uint64_t arm64_ipi_test_data[MAX_CPUS * 2];

MACHINE_TIMEOUT(arm64_ipi_test_timeout, "arm64-ipi-test", 100, MACHINE_TIMEOUT_UNIT_MSEC, NULL);

void
arm64_ipi_test()
{
	volatile uint64_t *ipi_test_data, *immediate_ipi_test_data;
	uint64_t timeout_ms = os_atomic_load(&arm64_ipi_test_timeout, relaxed);
	uint64_t then, now, delta;
	int current_cpu_number = getCpuDatap()->cpu_number;

	/*
	 * probably the only way to have this on most systems is with the
	 * cpus=1 boot-arg, but nonetheless, if we only have 1 CPU active,
	 * IPI is not available
	 */
	if (real_ncpus == 1) {
		return;
	}

	const unsigned int max_cpu_id = ml_get_max_cpu_number();
	for (unsigned int i = 0; i <= max_cpu_id; ++i) {
		ipi_test_data = &arm64_ipi_test_data[i];
		immediate_ipi_test_data = &arm64_ipi_test_data[i + MAX_CPUS];
		*ipi_test_data = ~i;
		kern_return_t error = cpu_xcall((int)i, (void *)arm64_ipi_test_callback, (void *)(uintptr_t)ipi_test_data);
		if (error != KERN_SUCCESS) {
			panic("CPU %d was unable to IPI CPU %u: error %d", current_cpu_number, i, error);
		}

		while ((error = cpu_immediate_xcall((int)i, (void *)arm64_immediate_ipi_test_callback,
		    (void *)(uintptr_t)immediate_ipi_test_data)) == KERN_ALREADY_WAITING) {
			now = mach_absolute_time();
			absolutetime_to_nanoseconds(now - then, &delta);
			if ((delta / NSEC_PER_MSEC) > timeout_ms) {
				panic("CPU %d was unable to immediate-IPI CPU %u within %lldms", current_cpu_number, i, timeout_ms);
			}
		}

		if (error != KERN_SUCCESS) {
			panic("CPU %d was unable to immediate-IPI CPU %u: error %d", current_cpu_number, i, error);
		}

		then = mach_absolute_time();

		while ((*ipi_test_data != i) || (*immediate_ipi_test_data != (i + MAX_CPUS))) {
			now = mach_absolute_time();
			absolutetime_to_nanoseconds(now - then, &delta);
			if ((delta / NSEC_PER_MSEC) > timeout_ms) {
				panic("CPU %d tried to IPI CPU %d but didn't get correct responses within %lldms, responses: %llx, %llx",
				    current_cpu_number, i, timeout_ms, *ipi_test_data, *immediate_ipi_test_data);
			}
		}
	}
}
#endif /* defined(CONFIG_XNUPOST) */

static void
configure_coresight_registers(cpu_data_t *cdp)
{
	int             i;

	assert(cdp);
	vm_offset_t     coresight_regs = ml_get_topology_info()->cpus[cdp->cpu_number].coresight_regs;

	/*
	 * ARMv8 coresight registers are optional. If the device tree did not
	 * provide either cpu_regmap_paddr (from the legacy "reg-private" EDT property)
	 * or coresight_regs (from the new "coresight-reg" property), assume that
	 * coresight registers are not supported.
	 */
	if (cdp->cpu_regmap_paddr || coresight_regs) {
		for (i = 0; i < CORESIGHT_REGIONS; ++i) {
			if (i == CORESIGHT_CTI) {
				continue;
			}
			/* Skip debug-only registers on production chips */
			if (((i == CORESIGHT_ED) || (i == CORESIGHT_UTT)) && !coresight_debug_enabled) {
				continue;
			}

			if (!cdp->coresight_base[i]) {
				if (coresight_regs) {
					cdp->coresight_base[i] = coresight_regs + CORESIGHT_OFFSET(i);
				} else {
					uint64_t addr = cdp->cpu_regmap_paddr + CORESIGHT_OFFSET(i);
					cdp->coresight_base[i] = (vm_offset_t)ml_io_map(addr, CORESIGHT_SIZE);
				}
			}
			/* Unlock EDLAR, CTILAR, PMLAR */
			if (i != CORESIGHT_UTT) {
				*(volatile uint32_t *)(cdp->coresight_base[i] + ARM_DEBUG_OFFSET_DBGLAR) = ARM_DBG_LOCK_ACCESS_KEY;
			}
		}
	}
}


/*
 *	Routine:	cpu_bootstrap
 *	Function:
 */
void
cpu_bootstrap(void)
{
}

/*
 *	Routine:	cpu_sleep
 *	Function:
 */
void
cpu_sleep(void)
{
	cpu_data_t     *cpu_data_ptr = getCpuDatap();

	cpu_data_ptr->cpu_active_thread = current_thread();
	cpu_data_ptr->cpu_reset_handler = (uintptr_t) start_cpu_paddr;
	cpu_data_ptr->cpu_flags |= SleepState;

	if (cpu_data_ptr->cpu_user_debug != NULL) {
		arm_debug_set(NULL);
	}

#if KPC
	kpc_idle();
#endif /* KPC */
#if MONOTONIC
	mt_cpu_down(cpu_data_ptr);
#endif /* MONOTONIC */
#if KPERF
	kptimer_stop_curcpu();
#endif /* KPERF */

	CleanPoC_Dcache();

#if USE_APPLEARMSMP
	if (ml_is_quiescing()) {
		PE_cpu_machine_quiesce(cpu_data_ptr->cpu_id);
	} else {
		bool deep_sleep = PE_cpu_down(cpu_data_ptr->cpu_id);
		cpu_data_ptr->cpu_sleep_token = ARM_CPU_ON_SLEEP_PATH;
		// hang CPU on spurious wakeup
		cpu_data_ptr->cpu_reset_handler = (uintptr_t)0;
		__builtin_arm_dsb(DSB_ISH);
		CleanPoU_Dcache();
#if APPLEVIRTUALPLATFORM
		arm64_prepare_for_sleep(deep_sleep, cpu_data_ptr->cpu_number, ml_vtophys((vm_offset_t)&LowResetVectorBase));
#else
		arm64_prepare_for_sleep(deep_sleep);
#endif
	}
#else
	PE_cpu_machine_quiesce(cpu_data_ptr->cpu_id);
#endif
	/*NOTREACHED*/
}

/*
 *	Routine:	cpu_interrupt_is_pending
 *	Function:	Returns a bool signifying a non-zero ISR_EL1,
 *			indicating a pending IRQ, FIQ or external abort.
 */

bool
cpu_interrupt_is_pending(void)
{
	uint64_t isr_value;
	isr_value = __builtin_arm_rsr64("ISR_EL1");
	return isr_value != 0;
}

static bool
cpu_proximate_timer(void)
{
	return !SetIdlePop();
}

#ifdef ARM64_BOARD_CONFIG_T6000
int wfe_allowed = 0;
#else
int wfe_allowed = 1;
#endif /* ARM64_BOARD_CONFIG_T6000 */

#if DEVELOPMENT || DEBUG
#define WFE_STAT(x)     \
	do {            \
	        (x);    \
	} while(0)
#else
#define WFE_STAT(x)     do {} while(0)
#endif /* DEVELOPMENT || DEBUG */

bool
wfe_to_deadline_or_interrupt(uint32_t cid, uint64_t wfe_deadline, cpu_data_t *cdp, bool unmask)
{
	bool ipending = false;
	uint64_t irqc = 0, nirqc = 0;

	/* The ARMv8 architecture permits a processor dwelling in WFE
	 * with F/IRQ masked to ignore a pending interrupt, i.e.
	 * not classify it as an 'event'. This is potentially
	 * problematic with AICv2's IRQ distribution model, as
	 * a transient interrupt masked interval can cause an SIQ
	 * query rejection, possibly routing the interrupt to
	 * another core/cluster in a powergated state.
	 * Hence, optionally unmask IRQs+FIQs across WFE.
	 */
	if (unmask) {
		/* Latch SW IRQ+FIQ counter prior to unmasking
		 * interrupts.
		 */
		irqc = nirqc = os_atomic_load(&cdp->cpu_stat.irq_ex_cnt_wake, relaxed);
		/* Unmask IRQ+FIQ. Mirrors mask used by machine_idle()
		 * with ASYNCF omission. Consider that this could
		 * delay recognition of an async abort, including
		 * those triggered by ISRs
		 */
		__builtin_arm_wsr("DAIFClr", (DAIFSC_IRQF | DAIFSC_FIQF));
	}

	while ((ipending = (cpu_interrupt_is_pending())) == false) {
		if (unmask) {
			/* If WFE was issued with IRQs unmasked, an
			 * interrupt may have been processed.
			 * Consult the SW IRQ counter to determine
			 * whether the 'idle loop' must be
			 * re-evaluated.
			 */
			nirqc = os_atomic_load(&cdp->cpu_stat.irq_ex_cnt_wake, relaxed);
			if (nirqc != irqc) {
				break;
			}
		}

		if (__probable(wfe_allowed)) {
			/*
			 * If IRQs are unmasked, there's a small window
			 * where an 'extra' WFE may be issued after
			 * the consultation of the SW interrupt counter
			 * and new interrupt arrival. Hence this WFE
			 * relies on the [FI]RQ interrupt handler
			 * epilogue issuing a 'SEVL', to post an
			 * event which causes the next WFE on the same
			 * PE to retire immediately.
			 */

			__builtin_arm_wfe();
		}

		WFE_STAT(cdp->wfe_count++);
		if (wfe_deadline != ~0ULL) {
			WFE_STAT(cdp->wfe_deadline_checks++);
			/* Check if the WFE recommendation has expired.
			 * We do not recompute the deadline here.
			 */
			if ((ml_cluster_wfe_timeout(cid) == 0) ||
			    mach_absolute_time() >= wfe_deadline) {
				WFE_STAT(cdp->wfe_terminations++);
				break;
			}
		}
	}

	if (unmask) {
		/* Re-mask IRQ+FIQ
		 * Mirrors mask used by machine_idle(), with ASYNCF
		 * omission
		 */
		__builtin_arm_wsr64("DAIFSet", (DAIFSC_IRQF | DAIFSC_FIQF));
		/* Refetch SW interrupt counter with IRQs masked
		 * It is important that this routine accurately flags
		 * any observed interrupts via its return value,
		 * inaccuracy may lead to an erroneous WFI fallback.
		 */
		nirqc = os_atomic_load(&cdp->cpu_stat.irq_ex_cnt_wake, relaxed);
	}

	return ipending || (nirqc != irqc);
}

#if defined(SWEET)
/*
 * redfin (0965): PSCI CPU_SUSPEND power collapse instead of WFI for CPUs 1-7,
 * boot-arg sweetidle=1 (default 0 = WFI only, as before). The state is the
 * lpm-levels per-CPU "pc" level, 0x40000003 (power down, CPU level only; never
 * a cluster/notify-rpm state such as 0x41002244 / 0x4100C244), used only when
 * the CPU's next timer is further away than the level's minimum residency
 * (A55 1774 us, A76 2207 us). The core comes back through
 * sweet_secondary_entry -> reset_vector -> resume_idle_cpu -> arm_init_idle_cpu
 * (XNU's own non-retention idle path), where sweet_idle_resume() restores the
 * GIC CPU interface and re-arms the virtual timer. CPU0 stays in WFI.
 *
 * The architected timer does not wake a collapsed core (lpm-levels:
 * qcom,use-broadcast-timer), so, like Linux, a broadcast timer does: frame 0
 * of the always-on arm,armv7-timer-mem block (0x17c21000, physical timer SPI 8,
 * routed to CPU0) is armed at the earliest deadline of the sleeping CPUs; its
 * interrupt sends those CPUs an IPI. A PSCI error turns the feature off.
 */
#define SWEET_IDLE_PC           0x40000003u
#define SWEET_IDLE_RAIL_PC      0x40000004u
#define SWEET_IDLE_CLUSTER_PC   0x41002244u
#define SWEET_IDLE_AOSS_SLEEP   0x4100c244u
#define SWEET_BC_CTL_PA         0x17c20000u     /* CNTCTLBase */
#define SWEET_BC_FRAME_PA       0x17c21000u     /* frame 0 CNTBase */
#define SWEET_BC_INTID          (32u + 8u)      /* frame 0 physical timer, SPI 8, level */
#define SWEET_BC_CVAL_LO        0x20u
#define SWEET_BC_CVAL_HI        0x24u
#define SWEET_BC_CTL            0x2cu           /* bit 0 enable, 1 mask, 2 status */

extern void sweet_secondary_entry(void);
extern void sweet_gic_cpu_resume(void);
extern void sweet_rpmh_sw_pre_collapse(void);
extern bool sweet_spi_attach(uint32_t intid, bool edge, void (*fn)(void *arg), void *arg);
void sweet_idle_setup(void);
void sweet_idle_resume(cpu_data_t *cdp);
void sweet_idle_stats(char *buf, size_t len);
int sweet_idle_mode_get(void);
int sweet_idle_mode_set(int mode);

static volatile int sweet_idle_on;
static int sweet_idle_err;
static uint64_t sweet_idle_entry_pa;
static uint64_t sweet_idle_min_abs[MAX_CPUS], sweet_idle_exit_abs[MAX_CPUS];
static uint64_t sweet_idle_rail_min_abs[MAX_CPUS], sweet_idle_rail_exit_abs[MAX_CPUS];
static vm_offset_t sweet_bc;
static uint64_t sweet_bc_off;                   /* mach_absolute_time() - frame count */
static uint64_t sweet_idle_deadline[MAX_CPUS];  /* abs: when a sleeping CPU must be woken; 0 = awake */
static uint64_t sweet_bc_armed;
static _Atomic uint32_t sweet_bc_lock;
static uint64_t sweet_idle_enters[MAX_CPUS], sweet_idle_rail[MAX_CPUS];
static uint64_t sweet_idle_resumes[MAX_CPUS], sweet_idle_early[MAX_CPUS];
static uint64_t sweet_bc_fires, sweet_bc_kicks;
static uint64_t sweet_idle_cl_min_abs, sweet_idle_aoss_min_abs, sweet_idle_cl_exit_abs;
static uint32_t sweet_idle_mask, sweet_idle_all_mask;
static uint64_t sweet_idle_cpu0_res, sweet_idle_cl_enters, sweet_idle_aoss_enters;
static uint64_t sweet_idle_cl_res, sweet_idle_aoss_res, sweet_idle_denied;
static uint64_t sweet_idle_all8, sweet_idle_max_cre_us;
static uint32_t sweet_idle_req_state[MAX_CPUS];
static int64_t sweet_psci_smode_feat, sweet_psci_smode_rc;

static int64_t
sweet_psci(uint64_t fn, uint64_t a1, uint64_t a2, uint64_t a3)
{
	register uint64_t x0 __asm__("x0") = fn;
	register uint64_t x1 __asm__("x1") = a1;
	register uint64_t x2 __asm__("x2") = a2;
	register uint64_t x3 __asm__("x3") = a3;
	__asm__ volatile ("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) : :
	    "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13",
	    "x14", "x15", "x16", "x17", "cc", "memory");
	return (int64_t)(int32_t)x0;
}

static void
sweet_bc_lock_take(void)
{
	while (!os_atomic_cmpxchg(&sweet_bc_lock, 0, 1, acquire)) {
		while (os_atomic_load(&sweet_bc_lock, relaxed)) {
			;
		}
	}
}

static void
sweet_bc_lock_drop(void)
{
	os_atomic_store(&sweet_bc_lock, 0, release);
}

static void
sweet_bc_wr(uint32_t off, uint32_t v)
{
	__builtin_arm_dmb(DMB_OSHST);
	*(volatile uint32_t *)(sweet_bc + off) = v;
	__builtin_arm_dsb(DSB_OSH);
}

/* Lock held: arm the broadcast timer at the earliest sleeper deadline (or stop it). */
static void
sweet_bc_program_locked(void)
{
	uint64_t min = EndOfAllTime;
	for (unsigned i = 0; i < MAX_CPUS; i++) {
		if (sweet_idle_deadline[i] && sweet_idle_deadline[i] < min) {
			min = sweet_idle_deadline[i];
		}
	}
	if (min == sweet_bc_armed) {
		return;
	}
	sweet_bc_wr(SWEET_BC_CTL, 0);
	sweet_bc_armed = min;
	if (min == EndOfAllTime) {
		return;
	}
	uint64_t hw = min - sweet_bc_off;
	sweet_bc_wr(SWEET_BC_CVAL_LO, (uint32_t)hw);
	sweet_bc_wr(SWEET_BC_CVAL_HI, (uint32_t)(hw >> 32));
	sweet_bc_wr(SWEET_BC_CTL, 1);
}

/* The broadcast timer's interrupt (CPU0): wake every sleeper whose deadline has come. */
static void
sweet_bc_fire(void *arg __unused)
{
	uint64_t now = mach_absolute_time() + sweet_idle_exit_abs[0] / 32;    /* ~30 us slack */
	uint32_t kick = 0;
	sweet_bc_lock_take();
	sweet_bc_wr(SWEET_BC_CTL, 0);   /* level interrupt: drop it */
	sweet_bc_armed = 0;
	sweet_bc_fires++;
	for (unsigned i = 0; i < MAX_CPUS; i++) {
		if (sweet_idle_deadline[i] && sweet_idle_deadline[i] <= now) {
			sweet_idle_deadline[i] = 0;
			kick |= 1u << i;
		}
	}
	sweet_bc_armed = 1;     /* force a reprogram */
	sweet_bc_program_locked();
	sweet_bc_lock_drop();
	unsigned me = (unsigned)cpu_number();
	for (unsigned i = 0; i < MAX_CPUS; i++) {
		if ((kick & (1u << i)) && i != me) {
			sweet_bc_kicks++;
			(void)cpu_signal(cpu_datap((int)i), SIGPnop, NULL, NULL);
		}
	}
}

/* From cpu_idle() with interrupts masked; true if the CPU idled (and woke) without WFI. */
static bool
sweet_idle_enter(cpu_data_t *cdp)
{
	int mode = sweet_idle_on;
	unsigned cpu = cdp->cpu_number;
	if (!mode || (cpu == 0 && mode < 3) || cpu >= MAX_CPUS) {
		return false;
	}
	uint64_t now = mach_absolute_time(), pop = cdp->rtcPop;
	if (pop <= now) {
		return false;
	}
	uint64_t rem = pop - now, exit_abs;
	uint32_t state;
	if (mode >= 2 && rem >= sweet_idle_rail_min_abs[cpu]) {
		state = SWEET_IDLE_RAIL_PC;
		exit_abs = sweet_idle_rail_exit_abs[cpu];
		sweet_idle_rail[cpu]++;
	} else if (rem >= sweet_idle_min_abs[cpu]) {
		state = SWEET_IDLE_PC;
		exit_abs = sweet_idle_exit_abs[cpu];
		sweet_idle_enters[cpu]++;
	} else {
		return false;
	}
	sweet_bc_lock_take();
	sweet_idle_deadline[cpu] = pop - exit_abs;     /* wake early by the exit latency */
	sweet_idle_mask |= (1u << cpu);
	if (mode >= 3 && sweet_idle_all_mask && sweet_idle_mask == sweet_idle_all_mask) {
		sweet_idle_all8++;
		uint64_t earliest = EndOfAllTime;
		for (unsigned i = 0; i < MAX_CPUS; i++) {
			if (sweet_idle_deadline[i] && sweet_idle_deadline[i] < earliest) {
				earliest = sweet_idle_deadline[i];
			}
		}
		if (earliest > now) {
			uint64_t cre = earliest - now;
			uint64_t cre_ns = 0;
			absolutetime_to_nanoseconds(cre, &cre_ns);
			uint64_t cre_us = cre_ns / NSEC_PER_USEC;
			if (cre_us > sweet_idle_max_cre_us) {
				sweet_idle_max_cre_us = cre_us;
			}
			if (mode >= 5 && cre >= sweet_idle_aoss_min_abs) {
				state = SWEET_IDLE_AOSS_SLEEP;
				sweet_idle_aoss_enters++;
			} else if (mode >= 4 && cre >= sweet_idle_cl_min_abs) {
				state = SWEET_IDLE_CLUSTER_PC;
				sweet_idle_cl_enters++;
			}
		}
	}
	sweet_idle_req_state[cpu] = state;
	sweet_bc_program_locked();
	sweet_bc_lock_drop();
	if (state == SWEET_IDLE_AOSS_SLEEP) {
		sweet_rpmh_sw_pre_collapse();
	}
	__builtin_arm_dsb(DSB_SY);
	int64_t rc = sweet_psci(0xC4000001ULL, state, sweet_idle_entry_pa, cpu);
	/* Back here: the core did not power down (a wake-up was pending), or an error. */
	sweet_bc_lock_take();
	sweet_idle_req_state[cpu] = 0;
	sweet_idle_mask &= ~(1u << cpu);
	sweet_idle_deadline[cpu] = 0;
	sweet_bc_program_locked();
	sweet_bc_lock_drop();
	if (rc != 0) {
		if (rc == -3 && (state == SWEET_IDLE_CLUSTER_PC || state == SWEET_IDLE_AOSS_SLEEP)) {
			sweet_idle_denied++;
			return false;
		}
		sweet_idle_err = (int)rc;
		if (state == SWEET_IDLE_AOSS_SLEEP) {
			sweet_idle_on = 4;
		} else if (state == SWEET_IDLE_CLUSTER_PC) {
			sweet_idle_on = 3;
		} else {
			sweet_idle_on = 0;
		}
		return false;
	}
	sweet_idle_early[cpu]++;
	return true;
}

/* arm_init_idle_cpu() after a power collapse: the GIC CPU interface and the timer are per core. */
void
sweet_idle_resume(cpu_data_t *cdp)
{
	unsigned cpu = cdp->cpu_number;
	sweet_gic_cpu_resume();
	if (cpu < MAX_CPUS && sweet_bc) {
		sweet_bc_lock_take();
		uint32_t req_st = sweet_idle_req_state[cpu];
		sweet_idle_req_state[cpu] = 0;
		sweet_idle_mask &= ~(1u << cpu);
		sweet_idle_deadline[cpu] = 0;
		sweet_bc_program_locked();
		sweet_bc_lock_drop();
		sweet_idle_resumes[cpu]++;
		if (cpu == 0) {
			sweet_idle_cpu0_res++;
		}
		if (req_st == SWEET_IDLE_CLUSTER_PC) {
			sweet_idle_cl_res++;
		} else if (req_st == SWEET_IDLE_AOSS_SLEEP) {
			sweet_idle_aoss_res++;
		}
	}
	cdp->rtcPop = EndOfAllTime;
	timer_resync_deadlines();
}

/* Called once from the SweetCPU startup thread when every CPU is up. */
void
sweet_idle_setup(void)
{
	unsigned want = 2;
	PE_parse_boot_argn("sweetidle", &want, sizeof(want));
	if (want > 2) {
		want = 1;
	}
	int64_t feat = sweet_psci(0x8400000AULL, 0xC4000001ULL, 0, 0);  /* PSCI_FEATURES(CPU_SUSPEND) */
	sweet_psci_smode_feat = sweet_psci(0x8400000AULL, 0x8400000FULL, 0, 0); /* PSCI_FEATURES(SET_SUSPEND_MODE) */
	sweet_psci_smode_rc = (sweet_psci_smode_feat == 0) ? sweet_psci(0x8400000FULL, 1, 0, 0) : -1;
	printf("SWEET IDLE: PSCI_FEATURES(CPU_SUSPEND) = %lld, SET_SUSPEND_MODE feat=%lld rc=%lld\n",
	    feat, sweet_psci_smode_feat, sweet_psci_smode_rc);
	if (feat < 0) {
		return;
	}
	/* the broadcast timer's interrupt must reach CPU0, which never collapses */
	thread_bind(master_processor);
	thread_block(THREAD_CONTINUE_NULL);
	vm_offset_t ctl = ml_io_map(SWEET_BC_CTL_PA, 0x1000);
	sweet_bc = ml_io_map(SWEET_BC_FRAME_PA, 0x1000);
	if (!ctl || !sweet_bc) {
		printf("SWEET IDLE: timer map failed\n");
		sweet_bc = 0;
		goto out;
	}
	uint32_t tidr = *(volatile uint32_t *)(ctl + 0x08), acr0 = *(volatile uint32_t *)(ctl + 0x40);
	*(volatile uint32_t *)(ctl + 0x40) = 0x3f;      /* CNTACR0: RPCT RVCT RFRQ RVOFF RWVT RWPT (as Linux) */
	__builtin_arm_dsb(DSB_OSH);
	uint32_t acr = *(volatile uint32_t *)(ctl + 0x40);
	*(volatile uint32_t *)(sweet_bc + SWEET_BC_CTL) = 0;
	uint32_t lo = *(volatile uint32_t *)(sweet_bc + 0x00), hi = *(volatile uint32_t *)(sweet_bc + 0x04);
	uint64_t cnt = ((uint64_t)hi << 32) | lo;
	sweet_bc_off = mach_absolute_time() - cnt;
	printf("SWEET IDLE: timer-mem CNTTIDR %x CNTACR0 %x -> %x, frame0 CNTFRQ %u count %llx, abs - count %lld, cpu%d\n",
	    tidr, acr0, acr, *(volatile uint32_t *)(sweet_bc + 0x10), cnt, (long long)sweet_bc_off, cpu_number());
	if ((acr & 0x21) != 0x21 || cnt == 0 || cpu_number() != 0) {
		printf("SWEET IDLE: no usable broadcast timer: power collapse stays off\n");
		sweet_bc = 0;
		goto out;
	}
	if (!sweet_spi_attach(SWEET_BC_INTID, false, sweet_bc_fire, NULL)) {
		printf("SWEET IDLE: SPI %u attach failed\n", SWEET_BC_INTID);
		sweet_bc = 0;
		goto out;
	}
	for (unsigned i = 0; i < MAX_CPUS; i++) {
		/* lpm-levels "pc": min 1774 / 2207 us, exit 901 / 1244 us; "rail-pc": min 4001 / 5555 us, exit 915 / 1854 us */
		nanoseconds_to_absolutetime((i >= 6 ? 2207ULL : 1774ULL) * NSEC_PER_USEC, &sweet_idle_min_abs[i]);
		nanoseconds_to_absolutetime((i >= 6 ? 1244ULL : 901ULL) * NSEC_PER_USEC, &sweet_idle_exit_abs[i]);
		nanoseconds_to_absolutetime((i >= 6 ? 5555ULL : 4001ULL) * NSEC_PER_USEC, &sweet_idle_rail_min_abs[i]);
		nanoseconds_to_absolutetime((i >= 6 ? 1854ULL : 915ULL) * NSEC_PER_USEC, &sweet_idle_rail_exit_abs[i]);
	}
	nanoseconds_to_absolutetime(4000ULL * NSEC_PER_USEC, &sweet_idle_cl_min_abs);
	nanoseconds_to_absolutetime(6000ULL * NSEC_PER_USEC, &sweet_idle_aoss_min_abs);
	nanoseconds_to_absolutetime(3000ULL * NSEC_PER_USEC, &sweet_idle_cl_exit_abs);
	sweet_idle_all_mask = (real_ncpus > 0 && real_ncpus <= MAX_CPUS) ? ((1u << real_ncpus) - 1u) : 0xFFu;
	CleanPoC_DcacheRegion_Force((vm_offset_t)&BootCpuData, sizeof(cpu_data_t));
	__builtin_arm_dsb(DSB_SY);
	sweet_idle_entry_pa = ml_static_vtop((vm_offset_t)&sweet_secondary_entry);
	__builtin_arm_dmb(DMB_ISH);
	sweet_idle_on = (int)want;
	printf("SWEET IDLE: power collapse %s (mode %d, state %#x, entry %#llx)\n",
	    want ? "on" : "off", (int)want, want >= 2 ? SWEET_IDLE_RAIL_PC : SWEET_IDLE_PC, sweet_idle_entry_pa);
out:
	thread_bind(PROCESSOR_NULL);
	thread_block(THREAD_CONTINUE_NULL);
}

int
sweet_idle_mode_get(void)
{
	return sweet_idle_on;
}

int
sweet_idle_mode_set(int mode)
{
	if (mode < 0 || mode > 5) {
		return -1;
	}
	if (mode > 0 && (!sweet_bc || !sweet_idle_entry_pa)) {
		return -2;
	}
	__builtin_arm_dmb(DMB_ISH);
	sweet_idle_on = mode;
	printf("SWEET IDLE: mode=%d\n", mode);
	return 0;
}

/* For the 5 s "SWEET CPUFREQ:" line. */
void
sweet_idle_stats(char *buf, size_t len)
{
	uint64_t e = 0, rl = 0, r = 0, x = 0;
	for (unsigned i = 0; i < MAX_CPUS; i++) {
		e += sweet_idle_enters[i];
		rl += sweet_idle_rail[i];
		r += sweet_idle_resumes[i];
		x += sweet_idle_early[i];
	}
	snprintf(buf, len, "idle m%d: p%llu rl%llu res%llu c0:%llu a8:%llu/%lluus cl:%llu/%llu ao:%llu/%llu d%llu e%llu sm%lld err%d",
	    sweet_idle_on, e, rl, r, sweet_idle_cpu0_res, sweet_idle_all8, sweet_idle_max_cre_us,
	    sweet_idle_cl_res, sweet_idle_cl_enters, sweet_idle_aoss_res, sweet_idle_aoss_enters,
	    sweet_idle_denied, x, sweet_psci_smode_rc, sweet_idle_err);
}

/*
 * PWR-09: System sleep (AP suspend via IOPMrootDomain / IOCPUSleepKernel).
 * Controlled by kern.sweet_syssleep (boot-arg sweetsyssleep, default 0):
 *   0 = off (baseline; IOPMrootDomain refuses sleep)
 *   1 = WFI sleep on CPU 0 (CPUs 1..7 PSCI CPU_OFF)
 *   2 = PSCI Cluster PC (0x41002244) on CPU 0 (WFI fallback)
 *   3 = PSCI AOSS Sleep (0x4100c244) + RPMh SLEEP/WAKE TCS flush on CPU 0 (WFI fallback)
 */
#define SWEET_SYSSLEEP_WAKE_PWRKEY  (1u << 0)
#define SWEET_SYSSLEEP_WAKE_ALARM   (1u << 1)
#define SWEET_SYSSLEEP_WAKE_MODEM   (1u << 2)
#define SWEET_SYSSLEEP_WAKE_USB     (1u << 3)
#define SWEET_SYSSLEEP_WAKE_WLAN    (1u << 4)
#define SWEET_SYSSLEEP_WAKE_ALL     0x1fu

#define SWEET_WAKE_NONE   0u
#define SWEET_WAKE_PWRKEY 1u
#define SWEET_WAKE_ALARM  2u
#define SWEET_WAKE_MODEM  3u
#define SWEET_WAKE_USB    4u
#define SWEET_WAKE_WLAN   5u
#define SWEET_WAKE_OTHER  6u

#define SWEET_PSCI_CPU_OFF       0x84000002ULL
#define SWEET_PSCI_AFFINITY_INFO 0xC4000004ULL

extern void sweet_syssleep_psci_resume_entry(void);
extern int64_t sweet_syssleep_psci_suspend(uint32_t state, uint64_t entry_pa,
    uint64_t context_id, uint64_t *ctx_buf);
extern void sweet_gic_syssleep_enter(uint32_t wake_mask);
extern void sweet_gic_syssleep_cpu0_reinit(void);
extern void sweet_gic_syssleep_exit(void);
extern bool sweet_gic_is_wlan_intid(uint32_t intid);
extern bool sweet_keys_power_pressed_nosleep(void);
extern void sweet_keys_mark_wake_pending(void);
extern bool sweet_ipcc_pending_nosleep(void);
extern void sweet_ipcc_syssleep_enter(void);
extern void sweet_ipcc_syssleep_exit(void);
extern bool sweet_wdt_pet_nosleep(void);
extern int sweet_rpmh_sw_syssleep_flush(void);
extern void sweet_pm_notify_syssleep_changed(void);
extern uint32_t sweet_vtimer_intid;

/* Saved callee-saved registers + SP + TPIDR_EL1 for PSCI resume in start.s */
uint64_t sweet_syssleep_ctx[16] __attribute__((aligned(64)));
static uint8_t sweet_syssleep_tramp_stack[2048] __attribute__((aligned(64)));

static volatile int sweet_syssleep_on;
static bool sweet_syssleep_inited;
static volatile uint32_t sweet_syssleep_wake_mask = SWEET_SYSSLEEP_WAKE_ALL;
static volatile int sweet_syssleep_poll_ms = 200;
static volatile uint64_t sweet_syssleep_alarm_hw;    /* absolute CNTVCT_EL0 deadline, 0 = none */
static volatile uint32_t sweet_syssleep_rel_alarm_s; /* relative alarm from sleep entry, 0 = none */

static uint64_t syssleep_cnt, syssleep_total_ms, syssleep_last_ms;
static uint32_t syssleep_last_wake, syssleep_last_intid;
static uint64_t syssleep_w_pwr, syssleep_w_alm, syssleep_w_ipcc, syssleep_w_usb, syssleep_w_wlan, syssleep_w_other;
static uint64_t syssleep_psci_aoss, syssleep_psci_cl, syssleep_wfi_iters, syssleep_psci_denied, syssleep_psci_err;
static uint64_t syssleep_psci_skip;        /* PWR-11: PSCI skipped, non-wake interrupt pending -> WFI */
static uint32_t syssleep_last_nonwake;     /* PWR-11: INTID of the last pending non-wake interrupt */
static uint64_t syssleep_wdt_off;          /* PWR-13: sleep-loop pets that found the watchdog disabled */
static int syssleep_last_psci_err;
static uint64_t syssleep_cpu_off_err, syssleep_cpu_on_err, syssleep_aff_to, syssleep_rpmh_flushes;

static uint64_t
sweet_bc_read_cnt(void)
{
	if (!sweet_bc) {
		return 0;
	}
	uint32_t hi1, lo, hi2;
	do {
		hi1 = *(volatile uint32_t *)(sweet_bc + 0x04);
		lo  = *(volatile uint32_t *)(sweet_bc + 0x00);
		hi2 = *(volatile uint32_t *)(sweet_bc + 0x04);
	} while (hi1 != hi2);
	return ((uint64_t)hi1 << 32) | lo;
}

/* Re-sync broadcast timer offset after cpu_timebase_init(FALSE) shifts rtclock_base_abstime. */
void sweet_bc_resync_offset(void);
void
sweet_bc_resync_offset(void)
{
	if (!sweet_bc) {
		return;
	}
	uint64_t cnt = sweet_bc_read_cnt();
	if (cnt != 0) {
		sweet_bc_off = mach_absolute_time() - cnt;
	}
}

int32_t sweet_psci_affinity_info(uint64_t mpidr);
int32_t
sweet_psci_affinity_info(uint64_t mpidr)
{
	return (int32_t)sweet_psci(SWEET_PSCI_AFFINITY_INFO, mpidr, 0, 0);
}

void sweet_syssleep_note_cpu_on_err(void);
void
sweet_syssleep_note_cpu_on_err(void)
{
	os_atomic_inc(&syssleep_cpu_on_err, relaxed);
}

int sweet_syssleep_mode_get(void);
int
sweet_syssleep_mode_get(void)
{
	if (!sweet_syssleep_inited) {
		int want = 0;
		(void)PE_parse_boot_argn("sweetsyssleep", &want, sizeof(want));
		if (want < 0 || want > 3) {
			want = 0;
		}
		sweet_syssleep_on = want;
		sweet_syssleep_inited = true;
	}
	return sweet_syssleep_on;
}

int sweet_syssleep_mode_set(int mode);
int
sweet_syssleep_mode_set(int mode)
{
	if (mode < 0 || mode > 3) {
		return -1;
	}
	sweet_syssleep_inited = true;
	__builtin_arm_dmb(DMB_ISH);
	sweet_syssleep_on = mode;
	printf("SWEET SYSSLEEP: mode=%d (wake_mask=%#x poll_ms=%d)\n",
	    mode, sweet_syssleep_wake_mask, sweet_syssleep_poll_ms);
	sweet_pm_notify_syssleep_changed();
	return 0;
}

uint32_t sweet_syssleep_wake_get(void);
uint32_t
sweet_syssleep_wake_get(void)
{
	return sweet_syssleep_wake_mask;
}

int sweet_syssleep_wake_set(uint32_t mask);
int
sweet_syssleep_wake_set(uint32_t mask)
{
	if (mask > SWEET_SYSSLEEP_WAKE_ALL) {
		return -1;
	}
	sweet_syssleep_wake_mask = mask;
	return 0;
}

int sweet_syssleep_poll_ms_get(void);
int
sweet_syssleep_poll_ms_get(void)
{
	return sweet_syssleep_poll_ms;
}

int sweet_syssleep_poll_ms_set(int ms);
int
sweet_syssleep_poll_ms_set(int ms)
{
	if (ms < 0 || ms > 60000) {
		return -1;
	}
	sweet_syssleep_poll_ms = ms;
	return 0;
}

void sweet_syssleep_set_alarm_rel(uint32_t secs);
void
sweet_syssleep_set_alarm_rel(uint32_t secs)
{
	/*
	 * PWR-11: only remember the delay. sweet_boot_cpu_sleep() turns it into a deadline at the next
	 * AP sleep entry. Setting the absolute deadline here as well counted from the sysctl write, so
	 * powerd's 30-45 s sleep notification phase used up the delay and the alarm fired at once.
	 */
	sweet_syssleep_rel_alarm_s = secs;
}

void sweet_syssleep_set_alarm_delta(uint32_t delta_s);
void
sweet_syssleep_set_alarm_delta(uint32_t delta_s)
{
	if (delta_s == 0) {
		delta_s = 1;
	}
	uint64_t ticks = 0;
	nanoseconds_to_absolutetime((uint64_t)delta_s * NSEC_PER_SEC, &ticks);
	uint64_t dl = ml_get_hwclock() + ticks;
	uint64_t cur = sweet_syssleep_alarm_hw;
	if (cur == 0 || dl < cur) {
		sweet_syssleep_alarm_hw = dl;
	}
}

void sweet_syssleep_clear_alarm(void);
void
sweet_syssleep_clear_alarm(void)
{
	sweet_syssleep_alarm_hw = 0;
	sweet_syssleep_rel_alarm_s = 0;
}

uint32_t sweet_syssleep_alarm_rel_get(void);
uint32_t
sweet_syssleep_alarm_rel_get(void)
{
	return sweet_syssleep_rel_alarm_s;
}

static const char *
sweet_wake_name(uint32_t w)
{
	switch (w) {
	case SWEET_WAKE_PWRKEY: return "pwrkey";
	case SWEET_WAKE_ALARM:  return "alarm";
	case SWEET_WAKE_MODEM:  return "modem";
	case SWEET_WAKE_USB:    return "usb";
	case SWEET_WAKE_WLAN:   return "wlan";
	case SWEET_WAKE_OTHER:  return "other";
	default:                return "none";
	}
}

void sweet_syssleep_stats(char *buf, size_t len);
void
sweet_syssleep_stats(char *buf, size_t len)
{
	uint64_t now_hw = ml_get_hwclock();
	uint64_t alm_s = 0;
	if (sweet_syssleep_alarm_hw > now_hw) {
		uint64_t ns = 0;
		absolutetime_to_nanoseconds(sweet_syssleep_alarm_hw - now_hw, &ns);
		alm_s = (ns + NSEC_PER_SEC - 1) / NSEC_PER_SEC;
	} else if (sweet_syssleep_rel_alarm_s) {
		alm_s = sweet_syssleep_rel_alarm_s;
	}
	snprintf(buf, len,
	    "mode=%d wake=%#x poll=%dms sleeps=%llu total_ms=%llu last_ms=%llu last_wake=%s intid=%u | "
	    "wakes pwr=%llu alm=%llu ipcc=%llu usb=%llu wlan=%llu oth=%llu | "
	    "psci aoss=%llu cl=%llu wfi=%llu den=%llu err=%llu(%d) | "
	    "cpu off_e=%llu on_e=%llu aff_to=%llu | rpmh_fl=%llu alm_s=%llu | skip=%llu nwk=%u | wdt_off=%llu",
	    sweet_syssleep_mode_get(), sweet_syssleep_wake_mask, sweet_syssleep_poll_ms,
	    syssleep_cnt, syssleep_total_ms, syssleep_last_ms,
	    sweet_wake_name(syssleep_last_wake), syssleep_last_intid,
	    syssleep_w_pwr, syssleep_w_alm, syssleep_w_ipcc, syssleep_w_usb, syssleep_w_wlan, syssleep_w_other,
	    syssleep_psci_aoss, syssleep_psci_cl, syssleep_wfi_iters, syssleep_psci_denied,
	    syssleep_psci_err, syssleep_last_psci_err,
	    syssleep_cpu_off_err, syssleep_cpu_on_err, syssleep_aff_to,
	    syssleep_rpmh_flushes, alm_s, syssleep_psci_skip, syssleep_last_nonwake, syssleep_wdt_off);
}

/* Called on secondary CPUs (1..7) from SweetCPU::quiesceCPU() with DAIF masked. */
void __attribute__((noreturn)) sweet_secondary_cpu_off(void);
void __attribute__((noreturn))
sweet_secondary_cpu_off(void)
{
	cpu_data_t *cdp = getCpuDatap();
	__builtin_arm_wsr64("CNTV_CTL_EL0", 0);
	__builtin_arm_isb(ISB_SY);
	cdp->cpu_sleep_token = ARM_CPU_ON_SLEEP_PATH;
	CleanPoC_DcacheRegion_Force((vm_offset_t)cdp, sizeof(cpu_data_t));
	__builtin_arm_dsb(DSB_SY);
	int64_t rc = sweet_psci(SWEET_PSCI_CPU_OFF, 0, 0, 0);
	/* PSCI_CPU_OFF does not return on success. */
	os_atomic_inc(&syssleep_cpu_off_err, relaxed);
	(void)rc;
	for (;;) {
		__builtin_arm_wfi();
	}
}

static void
sweet_syssleep_ack_timer_intid(uint32_t expected_intid)
{
	uint64_t hppir = __builtin_arm_rsr64("ICC_HPPIR1_EL1") & 0xFFFFFFULL;
	if ((uint32_t)hppir == expected_intid) {
		uint64_t iar = __builtin_arm_rsr64("ICC_IAR1_EL1");
		uint32_t id = (uint32_t)(iar & 0xFFFFFFULL);
		if (id < 1020) {
			__builtin_arm_wsr64("ICC_EOIR1_EL1", iar);
			__builtin_arm_isb(ISB_SY);
		}
	}
}

static uint32_t
sweet_syssleep_classify_intid(uint32_t intid, uint32_t wake_mask)
{
	if (intid == 261 && (wake_mask & SWEET_SYSSLEEP_WAKE_MODEM)) {
		return SWEET_WAKE_MODEM;
	}
	if (intid == 272 && (wake_mask & SWEET_SYSSLEEP_WAKE_USB)) {
		return SWEET_WAKE_USB;
	}
	if ((wake_mask & SWEET_SYSSLEEP_WAKE_WLAN) && sweet_gic_is_wlan_intid(intid)) {
		return SWEET_WAKE_WLAN;
	}
	return SWEET_WAKE_NONE;
}

/* Called on boot CPU 0 from SweetCPU::quiesceCPU() with DAIF masked and CPUs 1..7 offline. */
void __attribute__((noreturn)) sweet_boot_cpu_sleep(void);
void __attribute__((noreturn))
sweet_boot_cpu_sleep(void)
{
	cpu_data_t *cdp = getCpuDatap();
	int max_cpu = ml_get_max_cpu_number();
	const ml_topology_info_t *topo = ml_get_topology_info();

	/* Wait for all secondary CPUs to mark sleep token and finish PSCI CPU_OFF. */
	for (int cpu = 0; cpu <= max_cpu; cpu++) {
		cpu_data_t *tcdp = (cpu_data_t *)CpuDataEntries[cpu].cpu_data_vaddr;
		if (tcdp == NULL || tcdp == cdp) {
			continue;
		}
		while (tcdp->cpu_sleep_token != ARM_CPU_ON_SLEEP_PATH) {
			__builtin_arm_yield();
		}
		if (topo && (unsigned)cpu < topo->num_cpus) {
			uint64_t mpidr = topo->cpus[cpu].phys_id;
			uint64_t lim = 0;
			nanoseconds_to_absolutetime(50ULL * NSEC_PER_MSEC, &lim);
			uint64_t dl = ml_get_hwclock() + lim;
			while (sweet_psci_affinity_info(mpidr) != 1) {
				if (ml_get_hwclock() >= dl) {
					syssleep_aff_to++;
					break;
				}
				__builtin_arm_yield();
			}
		}
	}

	/* Freeze mach_absolute_time across sleep; hwclock (CNTVCT_EL0) keeps ticking. */
	wake_abstime = ml_get_timebase();
	ml_set_reset_time(UINT64_MAX);
	cdp->cpu_sleep_token = ARM_CPU_ON_SLEEP_PATH;

	uint64_t sleep_start_hw = ml_get_hwclock();
	/*
	 * PWR-13: the APSS watchdog stays armed through system sleep. The loop below wakes at least every
	 * wdt_pet_interval and pets it, so a hang anywhere in the sleep path bites and resets the phone into
	 * fastboot, where `pa boot` recovers it. (PWR-09's Mode 2 reset_vector hang on rtr-0057 sat for 7 h
	 * with the watchdog paused.)
	 */
	bool wdt_armed = sweet_wdt_pet_nosleep();
	uint64_t wdt_pet_interval = 0;
	nanoseconds_to_absolutetime(4ULL * NSEC_PER_SEC, &wdt_pet_interval);

	/* Stop per-CPU idle broadcast timer and clear stale idle deadlines. */
	if (sweet_bc) {
		sweet_bc_wr(SWEET_BC_CTL, 0);
		sweet_bc_armed = EndOfAllTime;
	}
	sweet_idle_mask = 0;
	for (unsigned i = 0; i < MAX_CPUS; i++) {
		sweet_idle_deadline[i] = 0;
		sweet_idle_req_state[i] = 0;
	}
	__builtin_arm_wsr64("CNTV_CTL_EL0", 0);
	__builtin_arm_isb(ISB_SY);

	int mode = sweet_syssleep_mode_get();
	uint32_t wake_mask = sweet_syssleep_wake_mask;
	int poll_ms = sweet_syssleep_poll_ms;

	/*
	 * Resolve relative alarm (WakeRelativeToSleep or kern.sweet_syssleep_alarm_s) from this sleep entry.
	 * PWR-11: convert it once into the absolute deadline, so later short sleeps (USB/WLAN wakes) keep
	 * the original deadline instead of restarting the delay at every entry.
	 */
	uint64_t alarm_hw = sweet_syssleep_alarm_hw;
	if (sweet_syssleep_rel_alarm_s > 0) {
		uint64_t rel_ticks = 0;
		nanoseconds_to_absolutetime((uint64_t)sweet_syssleep_rel_alarm_s * NSEC_PER_SEC, &rel_ticks);
		uint64_t rel_dl = sleep_start_hw + rel_ticks;
		if (alarm_hw == 0 || rel_dl < alarm_hw) {
			alarm_hw = rel_dl;
		}
		sweet_syssleep_alarm_hw = alarm_hw;
		sweet_syssleep_rel_alarm_s = 0;
	}

	uint64_t poll_ticks = 0;
	if (poll_ms > 0) {
		nanoseconds_to_absolutetime((uint64_t)poll_ms * NSEC_PER_MSEC, &poll_ticks);
	}

	uint32_t wake_reason = SWEET_WAKE_NONE;
	uint32_t wake_intid = 0;

	/* PWR-14: mask ADSP (LPASS) on shared IPCC INTID 261 so only MPSS modem wakes AP sleep. */
	sweet_ipcc_syssleep_enter();

	/* Race checks right before entering sleep: pending modem IPCC or held power key. */
	if ((wake_mask & SWEET_SYSSLEEP_WAKE_MODEM) && sweet_ipcc_pending_nosleep()) {
		wake_reason = SWEET_WAKE_MODEM;
		wake_intid = 261;
	} else if ((wake_mask & SWEET_SYSSLEEP_WAKE_PWRKEY) && sweet_keys_power_pressed_nosleep()) {
		sweet_keys_mark_wake_pending();
		wake_reason = SWEET_WAKE_PWRKEY;
	}

	sweet_gic_syssleep_enter(wake_mask);

	/* Drain any stale pre-sleep vtimer / broadcast timer interrupt. */
	sweet_syssleep_ack_timer_intid(sweet_vtimer_intid);
	sweet_syssleep_ack_timer_intid(SWEET_BC_INTID);

	uint64_t entry_pa = sweet_idle_entry_pa ? sweet_idle_entry_pa :
	    ml_static_vtop((vm_offset_t)&sweet_secondary_entry);
	vm_offset_t resume_paddr = ml_static_vtop((vm_offset_t)&sweet_syssleep_psci_resume_entry);
	vm_offset_t saved_intstack_top = cdp->intstack_top;

	if (wake_reason == SWEET_WAKE_NONE && mode >= 3) {
		if (sweet_rpmh_sw_syssleep_flush() == 0) {
			syssleep_rpmh_flushes++;
		}
	}

	unsigned psci_empty_streak = 0;
	while (wake_reason == SWEET_WAKE_NONE) {
		uint64_t now_hw = ml_get_hwclock();
		if (!sweet_wdt_pet_nosleep() && wdt_armed) {
			syssleep_wdt_off++;
		}

		/* Check alarm before sleeping again. */
		if ((wake_mask & SWEET_SYSSLEEP_WAKE_ALARM) && alarm_hw != 0 && now_hw >= alarm_hw) {
			sweet_syssleep_alarm_hw = 0;
			sweet_syssleep_rel_alarm_s = 0;
			wake_reason = SWEET_WAKE_ALARM;
			break;
		}

		/* Peek if a wake SPI is already pending (without acking it!). */
		uint32_t pre_hppir = (uint32_t)(__builtin_arm_rsr64("ICC_HPPIR1_EL1") & 0xFFFFFFULL);
		uint32_t pre_cls = sweet_syssleep_classify_intid(pre_hppir, wake_mask);
		if (pre_cls != SWEET_WAKE_NONE) {
			wake_reason = pre_cls;
			wake_intid = pre_hppir;
			break;
		}

		/* Compute next timer delta (0 = no timer armed, sleep purely on wake SPIs). */
		uint64_t delta_ticks = 0;
		if ((wake_mask & SWEET_SYSSLEEP_WAKE_PWRKEY) && poll_ticks > 0) {
			delta_ticks = poll_ticks;
		}
		if ((wake_mask & SWEET_SYSSLEEP_WAKE_ALARM) && alarm_hw > now_hw) {
			uint64_t rem = alarm_hw - now_hw;
			if (delta_ticks == 0 || rem < delta_ticks) {
				delta_ticks = rem;
			}
		}
		/* PWR-13: never sleep past the watchdog pet interval (also with poll 0 or no power-key wake). */
		if (wdt_armed && (delta_ticks == 0 || delta_ticks > wdt_pet_interval)) {
			delta_ticks = wdt_pet_interval;
		}

		/*
		 * PWR-11: a pending non-wake interrupt sits at priority 0xA0, below ICC_PMR_EL1 (0x80), so it
		 * never wakes WFI. Once CPU0 is powered down its CPU interface and PMR are gone, and the GIC
		 * wakes it at once for any enabled pending interrupt. Nothing services that interrupt while
		 * asleep, so PSCI bounced thousands of times a second (rtr-0058, wake 0x3: 522506 AOSS entries
		 * in ~140 s). Sleep in WFI while one is pending; drivers' enables stay untouched (PWR-09).
		 */
		bool nonwake_pending = (pre_hppir < 1020) && (pre_hppir != sweet_vtimer_intid) &&
		    (pre_hppir != SWEET_BC_INTID);
		if (nonwake_pending) {
			syssleep_last_nonwake = pre_hppir;
		}

		bool try_psci = (mode >= 2) && (sweet_bc != 0) && (entry_pa != 0) && (psci_empty_streak < 2) &&
		    !nonwake_pending;
		if ((mode >= 2) && nonwake_pending) {
			syssleep_psci_skip++;
		}
		bool used_psci_pd = false;
		uint64_t psci_dl_hw = 0;

		if (try_psci) {
			uint32_t pstate = (mode >= 3) ? SWEET_IDLE_AOSS_SLEEP : SWEET_IDLE_CLUSTER_PC;
			if (delta_ticks > 0) {
				psci_dl_hw = now_hw + delta_ticks;
				uint64_t bc_dl = sweet_bc_read_cnt() + delta_ticks;
				sweet_bc_wr(SWEET_BC_CTL, 0);
				sweet_bc_wr(SWEET_BC_CVAL_LO, (uint32_t)bc_dl);
				sweet_bc_wr(SWEET_BC_CVAL_HI, (uint32_t)(bc_dl >> 32));
				sweet_bc_wr(SWEET_BC_CTL, 1);
			} else {
				sweet_bc_wr(SWEET_BC_CTL, 0);
			}
			cdp->cpu_reset_handler = (uintptr_t)resume_paddr;
			cdp->intstack_top = (vm_offset_t)(sweet_syssleep_tramp_stack + sizeof(sweet_syssleep_tramp_stack));
			CleanPoC_DcacheRegion_Force((vm_offset_t)cdp, sizeof(cpu_data_t));
			CleanPoC_DcacheRegion_Force((vm_offset_t)sweet_syssleep_ctx, sizeof(sweet_syssleep_ctx));
			__builtin_arm_dsb(DSB_SY);

			int64_t prc = sweet_syssleep_psci_suspend(pstate, entry_pa, 0, sweet_syssleep_ctx);

			cdp->intstack_top = saved_intstack_top;
			cdp->cpu_reset_handler = (uintptr_t)start_cpu_paddr;
			CleanPoC_DcacheRegion_Force((vm_offset_t)cdp, sizeof(cpu_data_t));
			__builtin_arm_dsb(DSB_SY);

			if (prc == 1) {
				/* Resumed from real PSCI power collapse! Restore CPU0 minimal EL1 + GIC state. */
#if __ARM_PAN_AVAILABLE__
				__builtin_arm_wsr("pan", 1);
#endif
				pmap_clear_user_ttb();
				flush_mmu_tlb();
				sweet_gic_syssleep_cpu0_reinit();
				used_psci_pd = true;
				if (pstate == SWEET_IDLE_AOSS_SLEEP) {
					syssleep_psci_aoss++;
				} else {
					syssleep_psci_cl++;
				}
			} else if (prc == -3) {
				syssleep_psci_denied++;
			} else if (prc < 0) {
				syssleep_psci_err++;
				syssleep_last_psci_err = (int)prc;
			}
			if (sweet_bc) {
				sweet_bc_wr(SWEET_BC_CTL, 0);
			}
			sweet_syssleep_ack_timer_intid(SWEET_BC_INTID);
		}

		if (!used_psci_pd) {
			/* WFI sleep (mode 1, or clean fallback when PSCI denied/non-wake SPI pending). */
			if (delta_ticks > 0) {
				__builtin_arm_wsr64("CNTV_CVAL_EL0", ml_get_hwclock() + delta_ticks);
				__builtin_arm_wsr64("CNTV_CTL_EL0", 1);
				__builtin_arm_isb(ISB_SY);
			} else {
				__builtin_arm_wsr64("CNTV_CTL_EL0", 0);
				__builtin_arm_isb(ISB_SY);
			}
			__builtin_arm_dsb(DSB_SY);
			__builtin_arm_wfi();
			syssleep_wfi_iters++;
			__builtin_arm_wsr64("CNTV_CTL_EL0", 0);
			__builtin_arm_isb(ISB_SY);
			sweet_syssleep_ack_timer_intid(sweet_vtimer_intid);
			psci_empty_streak = 0;
		}

		/* Check wake sources after WFI / PSCI wake. */
		uint32_t hppir = (uint32_t)(__builtin_arm_rsr64("ICC_HPPIR1_EL1") & 0xFFFFFFULL);
		uint32_t cls = sweet_syssleep_classify_intid(hppir, wake_mask);
		if (cls != SWEET_WAKE_NONE) {
			wake_reason = cls;
			wake_intid = hppir;
			break;
		}
		if ((wake_mask & SWEET_SYSSLEEP_WAKE_PWRKEY) && sweet_keys_power_pressed_nosleep()) {
			sweet_keys_mark_wake_pending();
			wake_reason = SWEET_WAKE_PWRKEY;
			break;
		}
		if ((wake_mask & SWEET_SYSSLEEP_WAKE_ALARM) && alarm_hw != 0 && ml_get_hwclock() >= alarm_hw) {
			sweet_syssleep_alarm_hw = 0;
			sweet_syssleep_rel_alarm_s = 0;
			wake_reason = SWEET_WAKE_ALARM;
			break;
		}
		/* PWR-11: a wake at the poll/alarm deadline is our own timer, not an empty wake. */
		bool timer_wake = (psci_dl_hw != 0) && (ml_get_hwclock() >= psci_dl_hw);
		if (used_psci_pd && hppir >= 1020 && !timer_wake) {
			/* PSCI woke with nothing pending (consumed or spurious); avoid a tight PSCI loop. */
			psci_empty_streak++;
		} else {
			psci_empty_streak = 0;
		}
	}

	/* Clean up timers, GIC priority/routing, WDT, and record telemetry. */
	__builtin_arm_wsr64("CNTV_CTL_EL0", 0);
	__builtin_arm_isb(ISB_SY);
	if (sweet_bc) {
		sweet_bc_wr(SWEET_BC_CTL, 0);
	}
	sweet_syssleep_ack_timer_intid(sweet_vtimer_intid);
	sweet_syssleep_ack_timer_intid(SWEET_BC_INTID);

	cdp->intstack_top = saved_intstack_top;
	cdp->cpu_reset_handler = (uintptr_t)start_cpu_paddr;

	uint64_t slept_hw = ml_get_hwclock() - sleep_start_hw;
	uint64_t slept_ns = 0;
	absolutetime_to_nanoseconds(slept_hw, &slept_ns);
	uint64_t slept_ms = slept_ns / NSEC_PER_MSEC;

	syssleep_cnt++;
	syssleep_total_ms += slept_ms;
	syssleep_last_ms = slept_ms;
	syssleep_last_wake = wake_reason;
	syssleep_last_intid = wake_intid;
	switch (wake_reason) {
	case SWEET_WAKE_PWRKEY: syssleep_w_pwr++; break;
	case SWEET_WAKE_ALARM:  syssleep_w_alm++; break;
	case SWEET_WAKE_MODEM:  syssleep_w_ipcc++; break;
	case SWEET_WAKE_USB:    syssleep_w_usb++; break;
	case SWEET_WAKE_WLAN:   syssleep_w_wlan++; break;
	default:                syssleep_w_other++; break;
	}

	sweet_ipcc_syssleep_exit();
	sweet_gic_syssleep_exit();
	sweet_wdt_pet_nosleep();

	/* Return through XNU's standard S2R warm-wake path (updates timebase, GIC, timers, slave_main). */
	arm_init_cpu(cdp);
	__builtin_unreachable();
}
#endif /* SWEET */

/*
 *	Routine:	cpu_idle
 *	Function:
 */
void __attribute__((noreturn))
cpu_idle(void)
{
	cpu_data_t     *cpu_data_ptr = getCpuDatap();
	uint64_t        new_idle_timeout_ticks = 0x0ULL, lastPop;
	bool idle_disallowed = false;

	if (__improbable((!idle_enable))) {
		idle_disallowed = true;
	} else if (__improbable(cpu_data_ptr->cpu_signal & SIGPdisabled)) {
		idle_disallowed = true;
	}

	if (__improbable(idle_disallowed)) {
		Idle_load_context();
	}

	bool ipending = false;
	uint32_t cid = cpu_data_ptr->cpu_cluster_id;

	if (idle_proximate_io_wfe_masked == 1) {
		uint64_t wfe_deadline = 0;
		/* Check for an active perf. controller generated
		 * WFE recommendation for this cluster.
		 */
		uint64_t wfe_ttd = 0;
		if ((wfe_ttd = ml_cluster_wfe_timeout(cid)) != 0) {
			wfe_deadline = mach_absolute_time() + wfe_ttd;
		}

		if (wfe_deadline != 0) {
			/* Poll issuing event-bounded WFEs until an interrupt
			 * arrives or the WFE recommendation expires
			 */
			KDBG(CPUPM_IDLE_WFE | DBG_FUNC_START, ipending, cpu_data_ptr->wfe_count, wfe_ttd, cid);
			ipending = wfe_to_deadline_or_interrupt(cid, wfe_deadline, cpu_data_ptr, false);
			KDBG(CPUPM_IDLE_WFE | DBG_FUNC_END, ipending, cpu_data_ptr->wfe_count, wfe_deadline);
			if (ipending == true) {
				/* Back to machine_idle() */
				Idle_load_context();
			}
		}
	}

	if (__improbable(cpu_proximate_timer())) {
		if (idle_proximate_timer_wfe == 1) {
			/* Poll issuing WFEs until the expected
			 * timer FIQ arrives.
			 */
			KDBG(CPUPM_IDLE_TIMER_WFE | DBG_FUNC_START, ipending, cpu_data_ptr->wfe_count, ~0ULL);
			ipending = wfe_to_deadline_or_interrupt(cid, ~0ULL, cpu_data_ptr, false);
			KDBG(CPUPM_IDLE_TIMER_WFE | DBG_FUNC_END, ipending, cpu_data_ptr->wfe_count, ~0ULL);
			assert(ipending == true);
		}
		Idle_load_context();
	}

	lastPop = cpu_data_ptr->rtcPop;

	cpu_data_ptr->cpu_active_thread = current_thread();

	if (wfi && (cpu_data_ptr->cpu_idle_notify != NULL)) {
		cpu_data_ptr->cpu_idle_notify(cpu_data_ptr->cpu_id, TRUE, &new_idle_timeout_ticks);
	}

	if (cpu_data_ptr->idle_timer_notify != NULL) {
		if (new_idle_timeout_ticks == 0x0ULL) {
			/* turn off the idle timer */
			cpu_data_ptr->idle_timer_deadline = 0x0ULL;
		} else {
			/* set the new idle timeout */
			clock_absolutetime_interval_to_deadline(new_idle_timeout_ticks, &cpu_data_ptr->idle_timer_deadline);
		}
		timer_resync_deadlines();
		if (cpu_data_ptr->rtcPop != lastPop) {
			SetIdlePop();
		}
	}

#if KPC
	kpc_idle();
#endif
#if MONOTONIC
	mt_cpu_idle(cpu_data_ptr);
#endif /* MONOTONIC */

	if (wfi) {
#if !defined(APPLE_ARM64_ARCH_FAMILY) && !defined(SWEET)
		/*
		 * (Not on SWEET: the caches stay coherent and powered while a core
		 * waits; this cleaned and invalidated the whole D-cache by set/way
		 * on every idle entry. HackiOS's generic boards skip it too.)
		 */
		platform_cache_idle_enter();
#endif

#if DEVELOPMENT || DEBUG
		// When simulating wfi overhead,
		// force wfi to clock gating only
		if (wfi == 2) {
			arm64_force_wfi_clock_gate();
		}
#endif /* DEVELOPMENT || DEBUG */

#if defined(APPLETYPHOON)
		// <rdar://problem/15827409> CPU1 Stuck in WFIWT Because of MMU Prefetch
		typhoon_prepare_for_wfi();
#endif
#if defined(SWEET)
		if (!sweet_idle_enter(cpu_data_ptr))    /* 0965 */
#endif
		{
		__builtin_arm_dsb(DSB_SY);
#if HAS_RETENTION_STATE
		arm64_retention_wfi();
#else
		__builtin_arm_wfi();
#endif
		}

#if defined(APPLETYPHOON)
		// <rdar://problem/15827409> CPU1 Stuck in WFIWT Because of MMU Prefetch
		typhoon_return_from_wfi();
#endif

#if DEVELOPMENT || DEBUG
		// Handle wfi overhead simulation
		if (wfi == 2) {
			uint64_t deadline;

			// Calculate wfi delay deadline
			clock_absolutetime_interval_to_deadline(wfi_delay, &deadline);

			// Flush L1 caches
			if ((wfi_flags & 1) != 0) {
				InvalidatePoU_Icache();
				FlushPoC_Dcache();
			}

			// Flush TLBs
			if ((wfi_flags & 2) != 0) {
				flush_core_tlb();
			}

			// Wait for the ballance of the wfi delay
			clock_delay_until(deadline);
		}
#endif /* DEVELOPMENT || DEBUG */
	}

	ClearIdlePop(TRUE);

	cpu_idle_exit(FALSE);
}

/*
 *	Routine:	cpu_idle_exit
 *	Function:
 */
void
cpu_idle_exit(boolean_t from_reset)
{
	uint64_t        new_idle_timeout_ticks = 0x0ULL;
	cpu_data_t     *cpu_data_ptr = getCpuDatap();

	assert(exception_stack_pointer() != 0);

	/* Back from WFI, unlock OSLAR and EDLAR. */
	if (from_reset) {
		configure_coresight_registers(cpu_data_ptr);
	}

#if KPC
	kpc_idle_exit();
#endif

#if MONOTONIC
	mt_cpu_run(cpu_data_ptr);
#endif /* MONOTONIC */

	if (wfi && (cpu_data_ptr->cpu_idle_notify != NULL)) {
		cpu_data_ptr->cpu_idle_notify(cpu_data_ptr->cpu_id, FALSE, &new_idle_timeout_ticks);
	}

	if (cpu_data_ptr->idle_timer_notify != NULL) {
		if (new_idle_timeout_ticks == 0x0ULL) {
			/* turn off the idle timer */
			cpu_data_ptr->idle_timer_deadline = 0x0ULL;
		} else {
			/* set the new idle timeout */
			clock_absolutetime_interval_to_deadline(new_idle_timeout_ticks, &cpu_data_ptr->idle_timer_deadline);
		}
		timer_resync_deadlines();
	}

#if KASAN_TBI
	kasan_unpoison_curstack(false);
#endif /* KASAN_TBI */

	Idle_load_context();
}

void
cpu_init(void)
{
	cpu_data_t     *cdp = getCpuDatap();
	arm_cpu_info_t *cpu_info_p;

	assert(exception_stack_pointer() != 0);

	if (cdp->cpu_type != CPU_TYPE_ARM64) {
		cdp->cpu_type = CPU_TYPE_ARM64;

		timer_call_queue_init(&cdp->rtclock_timer.queue);
		cdp->rtclock_timer.deadline = EndOfAllTime;

		if (cdp == &BootCpuData) {
			do_cpuid();
			do_mvfpid();
		} else {
			/*
			 * We initialize non-boot CPUs here; the boot CPU is
			 * dealt with as part of pmap_bootstrap.
			 */
			pmap_cpu_data_init();
		}

		do_cacheid();

		/* ARM_SMP: Assuming identical cpu */
		do_debugid();

		cpu_info_p = cpuid_info();

		/* switch based on CPU's reported architecture */
		switch (cpu_info_p->arm_info.arm_arch) {
		case CPU_ARCH_ARMv8:
			cdp->cpu_subtype = CPU_SUBTYPE_ARM64_V8;
			break;
		case CPU_ARCH_ARMv8E:
			cdp->cpu_subtype = CPU_SUBTYPE_ARM64E;
			break;
		default:
			//cdp->cpu_subtype = CPU_SUBTYPE_ARM64_ALL;
			/* this panic doesn't work this early in startup */
			panic("Unknown CPU subtype...");
			break;
		}

		cdp->cpu_threadtype = CPU_THREADTYPE_NONE;
	}
	cdp->cpu_stat.irq_ex_cnt_wake = 0;
	cdp->cpu_stat.ipi_cnt_wake = 0;
#if MONOTONIC
	cdp->cpu_stat.pmi_cnt_wake = 0;
#endif /* MONOTONIC */
	cdp->cpu_running = TRUE;
	cdp->cpu_sleep_token_last = cdp->cpu_sleep_token;
	cdp->cpu_sleep_token = 0x0UL;
#if KPC
	kpc_idle_exit();
#endif /* KPC */
#if MONOTONIC
	mt_cpu_up(cdp);
#endif /* MONOTONIC */
}

void
cpu_stack_alloc(cpu_data_t *cpu_data_ptr)
{
	vm_offset_t irq_stack = 0;
	vm_offset_t exc_stack = 0;

	kmem_alloc(kernel_map, &irq_stack,
	    INTSTACK_SIZE + ptoa(2), KMA_NOFAIL | KMA_PERMANENT | KMA_ZERO |
	    KMA_GUARD_FIRST | KMA_GUARD_LAST | KMA_KSTACK | KMA_KOBJECT,
	    VM_KERN_MEMORY_STACK);

	cpu_data_ptr->intstack_top = irq_stack + PAGE_SIZE + INTSTACK_SIZE;
	cpu_data_ptr->istackptr = cpu_data_ptr->intstack_top;

	kmem_alloc(kernel_map, &exc_stack,
	    EXCEPSTACK_SIZE + ptoa(2), KMA_NOFAIL | KMA_PERMANENT | KMA_ZERO |
	    KMA_GUARD_FIRST | KMA_GUARD_LAST | KMA_KSTACK | KMA_KOBJECT,
	    VM_KERN_MEMORY_STACK);

	cpu_data_ptr->excepstack_top = exc_stack + PAGE_SIZE + EXCEPSTACK_SIZE;
	cpu_data_ptr->excepstackptr = cpu_data_ptr->excepstack_top;
}

void
cpu_data_free(cpu_data_t *cpu_data_ptr)
{
	if ((cpu_data_ptr == NULL) || (cpu_data_ptr == &BootCpuData)) {
		return;
	}

	int cpu_number = cpu_data_ptr->cpu_number;

	if (CpuDataEntries[cpu_number].cpu_data_vaddr == cpu_data_ptr) {
		CpuDataEntries[cpu_number].cpu_data_vaddr = NULL;
		CpuDataEntries[cpu_number].cpu_data_paddr = 0;
		__builtin_arm_dmb(DMB_ISH); // Ensure prior stores to cpu array are visible
	}
	kmem_free(kernel_map,
	    cpu_data_ptr->intstack_top - INTSTACK_SIZE - PAGE_SIZE,
	    INTSTACK_SIZE + 2 * PAGE_SIZE);
	kmem_free(kernel_map,
	    cpu_data_ptr->excepstack_top - EXCEPSTACK_SIZE - PAGE_SIZE,
	    EXCEPSTACK_SIZE + 2 * PAGE_SIZE);
}

void
cpu_data_init(cpu_data_t *cpu_data_ptr)
{
	uint32_t i;

	cpu_data_ptr->cpu_flags = 0;
	cpu_data_ptr->cpu_int_state = 0;
	cpu_data_ptr->cpu_pending_ast = AST_NONE;
	cpu_data_ptr->cpu_cache_dispatch = NULL;
	cpu_data_ptr->rtcPop = EndOfAllTime;
	cpu_data_ptr->rtclock_datap = &RTClockData;
	cpu_data_ptr->cpu_user_debug = NULL;


	cpu_data_ptr->cpu_base_timebase = 0;
	cpu_data_ptr->cpu_idle_notify = NULL;
	cpu_data_ptr->cpu_idle_latency = 0x0ULL;
	cpu_data_ptr->cpu_idle_pop = 0x0ULL;
	cpu_data_ptr->cpu_reset_type = 0x0UL;
	cpu_data_ptr->cpu_reset_handler = 0x0UL;
	cpu_data_ptr->cpu_reset_assist = 0x0UL;
	cpu_data_ptr->cpu_regmap_paddr = 0x0ULL;
	cpu_data_ptr->cpu_phys_id = 0x0UL;
	cpu_data_ptr->cpu_l2_access_penalty = 0;
	cpu_data_ptr->cpu_cluster_type = CLUSTER_TYPE_SMP;
	cpu_data_ptr->cpu_cluster_id = 0;
	cpu_data_ptr->cpu_l2_id = 0;
	cpu_data_ptr->cpu_l2_size = 0;
	cpu_data_ptr->cpu_l3_id = 0;
	cpu_data_ptr->cpu_l3_size = 0;

	cpu_data_ptr->cpu_signal = SIGPdisabled;

	cpu_data_ptr->cpu_get_fiq_handler = NULL;
	cpu_data_ptr->cpu_tbd_hardware_addr = NULL;
	cpu_data_ptr->cpu_tbd_hardware_val = NULL;
	cpu_data_ptr->cpu_get_decrementer_func = NULL;
	cpu_data_ptr->cpu_set_decrementer_func = NULL;
	cpu_data_ptr->cpu_sleep_token = ARM_CPU_ON_SLEEP_PATH;
	cpu_data_ptr->cpu_sleep_token_last = 0x00000000UL;
	cpu_data_ptr->cpu_xcall_p0 = NULL;
	cpu_data_ptr->cpu_xcall_p1 = NULL;
	cpu_data_ptr->cpu_imm_xcall_p0 = NULL;
	cpu_data_ptr->cpu_imm_xcall_p1 = NULL;

	for (i = 0; i < CORESIGHT_REGIONS; ++i) {
		cpu_data_ptr->coresight_base[i] = 0;
	}

#if !XNU_MONITOR
	pmap_cpu_data_t * pmap_cpu_data_ptr = &cpu_data_ptr->cpu_pmap_cpu_data;

	pmap_cpu_data_ptr->cpu_number = PMAP_INVALID_CPU_NUM;
	pmap_cpu_data_ptr->pv_free.list = NULL;
	pmap_cpu_data_ptr->pv_free.count = 0;
	pmap_cpu_data_ptr->pv_free_spill_marker = NULL;
	pmap_cpu_data_ptr->cpu_nested_pmap = (struct pmap *) NULL;
	bzero(&(pmap_cpu_data_ptr->cpu_sw_asids[0]), sizeof(pmap_cpu_data_ptr->cpu_sw_asids));
#endif /* !XNU_MONITOR */
	cpu_data_ptr->halt_status = CPU_NOT_HALTED;
#if __ARM_KERNEL_PROTECT__
	cpu_data_ptr->cpu_exc_vectors = (vm_offset_t)&exc_vectors_table;
#endif /* __ARM_KERNEL_PROTECT__ */

#if defined(HAS_APPLE_PAC)
	cpu_data_ptr->rop_key = 0;
	cpu_data_ptr->jop_key = ml_default_jop_pid();
#endif
}

kern_return_t
cpu_data_register(cpu_data_t *cpu_data_ptr)
{
	int     cpu = cpu_data_ptr->cpu_number;

#if KASAN
	for (int i = 0; i < CPUWINDOWS_MAX; i++) {
		kasan_notify_address_nopoison(pmap_cpu_windows_copy_addr(cpu, i), PAGE_SIZE);
	}
#endif

	__builtin_arm_dmb(DMB_ISH); // Ensure prior stores to cpu data are visible
	CpuDataEntries[cpu].cpu_data_vaddr = cpu_data_ptr;
	CpuDataEntries[cpu].cpu_data_paddr = (void *)ml_vtophys((vm_offset_t)cpu_data_ptr);
	return KERN_SUCCESS;
}

#if defined(KERNEL_INTEGRITY_CTRR)
/* Hibernation needs to reset this state, so data and text are in the hib segment;
 * this allows them be accessed and executed early.
 */
LCK_GRP_DECLARE(ctrr_cpu_start_lock_grp, "ctrr_cpu_start_lock");
LCK_SPIN_DECLARE(ctrr_cpu_start_lck, &ctrr_cpu_start_lock_grp);
enum ctrr_cluster_states ctrr_cluster_locked[MAX_CPU_CLUSTERS] MARK_AS_HIBERNATE_DATA;

MARK_AS_HIBERNATE_TEXT
void
init_ctrr_cluster_states(void)
{
	for (int i = 0; i < MAX_CPU_CLUSTERS; i++) {
		ctrr_cluster_locked[i] = CTRR_UNLOCKED;
	}
}
#endif

kern_return_t
cpu_start(int cpu)
{
	cpu_data_t *cpu_data_ptr = CpuDataEntries[cpu].cpu_data_vaddr;
	processor_t processor = PERCPU_GET_RELATIVE(processor, cpu_data, cpu_data_ptr);

	if (processor_should_kprintf(processor, true)) {
		kprintf("cpu_start() cpu: %d\n", cpu);
	}

	if (cpu == cpu_number()) {
		cpu_machine_init();
		configure_coresight_registers(cpu_data_ptr);
	} else {
		thread_t first_thread;
		cpu_data_ptr->cpu_reset_handler = (vm_offset_t) start_cpu_paddr;
#if !XNU_MONITOR
		cpu_data_ptr->cpu_pmap_cpu_data.cpu_nested_pmap = NULL;
#endif

		if (processor->startup_thread != THREAD_NULL) {
			first_thread = processor->startup_thread;
		} else {
			first_thread = processor->idle_thread;
		}
		cpu_data_ptr->cpu_active_thread = first_thread;
		first_thread->machine.CpuDatap = cpu_data_ptr;
		first_thread->machine.pcpu_data_base =
		    (vm_address_t)cpu_data_ptr - __PERCPU_ADDR(cpu_data);

		configure_coresight_registers(cpu_data_ptr);

		flush_dcache((vm_offset_t)&CpuDataEntries[cpu], sizeof(cpu_data_entry_t), FALSE);
		flush_dcache((vm_offset_t)cpu_data_ptr, sizeof(cpu_data_t), FALSE);
#if defined(SWEET)
		/* The reset stub loads these through physical addresses with caches off.
		 * Use VA range cleans to PoC, including on coherent-I/O builds. */
		extern uint8_t bootstrap_pagetables[BOOTSTRAP_TABLE_SIZE];
		CleanPoC_DcacheRegion_Force((vm_offset_t)CpuDataEntries, sizeof(CpuDataEntries));
		CleanPoC_DcacheRegion_Force((vm_offset_t)cpu_data_ptr, sizeof(cpu_data_t));
		CleanPoC_DcacheRegion_Force((vm_offset_t)&ResetHandlerData, sizeof(ResetHandlerData));
		CleanPoC_DcacheRegion_Force((vm_offset_t)BootArgs, sizeof(*BootArgs));
		CleanPoC_DcacheRegion_Force((vm_offset_t)&sysreg_restore, sizeof(sysreg_restore));
		CleanPoC_DcacheRegion_Force((vm_offset_t)&cpu_ttep, sizeof(cpu_ttep));
		CleanPoC_DcacheRegion_Force((vm_offset_t)bootstrap_pagetables, BOOTSTRAP_TABLE_SIZE);
		__builtin_arm_dsb(DSB_SY);
#endif
#if defined(KERNEL_INTEGRITY_CTRR)

		/* First CPU being started within a cluster goes ahead to lock CTRR for cluster;
		 * other CPUs block until cluster is locked. */
		lck_spin_lock(&ctrr_cpu_start_lck);
		switch (ctrr_cluster_locked[cpu_data_ptr->cpu_cluster_id]) {
		case CTRR_UNLOCKED:
			ctrr_cluster_locked[cpu_data_ptr->cpu_cluster_id] = CTRR_LOCKING;
			lck_spin_unlock(&ctrr_cpu_start_lck);
			break;
		case CTRR_LOCKING:
			assert_wait(&ctrr_cluster_locked[cpu_data_ptr->cpu_cluster_id], THREAD_UNINT);
			lck_spin_unlock(&ctrr_cpu_start_lck);
			thread_block(THREAD_CONTINUE_NULL);
			assert(ctrr_cluster_locked[cpu_data_ptr->cpu_cluster_id] != CTRR_LOCKING);
			break;
		default:         // CTRR_LOCKED
			lck_spin_unlock(&ctrr_cpu_start_lck);
			break;
		}
#endif
		(void) PE_cpu_start(cpu_data_ptr->cpu_id, (vm_offset_t)NULL, (vm_offset_t)NULL);
	}

	return KERN_SUCCESS;
}


#if defined(SWEET)
/* Bring-up observer: the self-SGI clears SIGPdisabled after IRQs unmask. */
boolean_t sweet_cpu_signal_is_enabled(unsigned int cpu);
boolean_t
sweet_cpu_signal_is_enabled(unsigned int cpu)
{
	if (cpu >= MAX_CPUS) {
		return FALSE;
	}
	cpu_data_t *cdp = CpuDataEntries[cpu].cpu_data_vaddr;
	return cdp != NULL && !(os_atomic_load(&cdp->cpu_signal, acquire) & SIGPdisabled);
}
#endif


void
cpu_timebase_init(boolean_t from_boot)
{
	cpu_data_t *cdp = getCpuDatap();

	if (cdp->cpu_get_fiq_handler == NULL) {
		cdp->cpu_get_fiq_handler = rtclock_timebase_func.tbd_fiq_handler;
		cdp->cpu_get_decrementer_func = rtclock_timebase_func.tbd_get_decrementer;
		cdp->cpu_set_decrementer_func = rtclock_timebase_func.tbd_set_decrementer;
		cdp->cpu_tbd_hardware_addr = (void *)rtclock_timebase_addr;
		cdp->cpu_tbd_hardware_val = (void *)rtclock_timebase_val;
	}

	if (!from_boot && (cdp == &BootCpuData)) {
		/*
		 * When we wake from sleep, we have no guarantee about the state
		 * of the hardware timebase.  It may have kept ticking across sleep, or
		 * it may have reset.
		 *
		 * To deal with this, we calculate an offset to the clock that will
		 * produce a timebase value wake_abstime at the point the boot
		 * CPU calls cpu_timebase_init on wake.
		 *
		 * This ensures that mach_absolute_time() stops ticking across sleep.
		 */
		rtclock_base_abstime = wake_abstime - ml_get_hwclock();
	} else if (from_boot) {
		/* On initial boot, initialize time_since_reset to CNTPCT_EL0. */
		ml_set_reset_time(ml_get_hwclock());
	}

	cdp->cpu_decrementer = 0x7FFFFFFFUL;
	cdp->cpu_timebase = 0x0UL;
	cdp->cpu_base_timebase = rtclock_base_abstime;
}

int
cpu_cluster_id(void)
{
	return getCpuDatap()->cpu_cluster_id;
}

__attribute__((noreturn))
void
ml_arm_sleep(void)
{
	cpu_data_t              *cpu_data_ptr = getCpuDatap();

	if (cpu_data_ptr == &BootCpuData) {
		cpu_data_t      *target_cdp;
		int             cpu;
		int             max_cpu;

		max_cpu = ml_get_max_cpu_number();
		for (cpu = 0; cpu <= max_cpu; cpu++) {
			target_cdp = (cpu_data_t *)CpuDataEntries[cpu].cpu_data_vaddr;

			if ((target_cdp == NULL) || (target_cdp == cpu_data_ptr)) {
				continue;
			}

			while (target_cdp->cpu_sleep_token != ARM_CPU_ON_SLEEP_PATH) {
				;
			}
		}

		/*
		 * Now that the other cores have entered the sleep path, set
		 * the abstime value we'll use when we resume.
		 */
		wake_abstime = ml_get_timebase();
		ml_set_reset_time(UINT64_MAX);
	} else {
		CleanPoU_Dcache();
	}

	cpu_data_ptr->cpu_sleep_token = ARM_CPU_ON_SLEEP_PATH;

	if (cpu_data_ptr == &BootCpuData) {
#if WITH_CLASSIC_S2R
		// Classic suspend to RAM writes the suspend signature into the
		// sleep token buffer so that iBoot knows that it's on the warm
		// boot (wake) path (as opposed to the cold boot path). Newer SoC
		// do not go through SecureROM/iBoot on the warm boot path. The
		// reconfig engine script brings the CPU out of reset at the kernel's
		// reset vector which points to the warm boot initialization code.
		if (sleepTokenBuffer != (vm_offset_t) NULL) {
			platform_cache_shutdown();
			bcopy((const void *)suspend_signature, (void *)sleepTokenBuffer, sizeof(SleepToken));
		} else {
			panic("No sleep token buffer");
		}
#endif

#if __ARM_GLOBAL_SLEEP_BIT__
		/* Allow other CPUs to go to sleep. */
		arm64_stall_sleep = FALSE;
		__builtin_arm_dmb(DMB_ISH);
#endif

		/* Architectural debug state: <rdar://problem/12390433>:
		 *      Grab debug lock EDLAR and clear bit 0 in EDPRCR,
		 *      tell debugger to not prevent power gating .
		 */
		if (cpu_data_ptr->coresight_base[CORESIGHT_ED]) {
			*(volatile uint32_t *)(cpu_data_ptr->coresight_base[CORESIGHT_ED] + ARM_DEBUG_OFFSET_DBGLAR) = ARM_DBG_LOCK_ACCESS_KEY;
			*(volatile uint32_t *)(cpu_data_ptr->coresight_base[CORESIGHT_ED] + ARM_DEBUG_OFFSET_DBGPRCR) = 0;
		}

#if HIBERNATION
		uint32_t mode = hibernate_write_image();
		if (mode == kIOHibernatePostWriteHalt) {
			HIBLOG("powering off after writing hibernation image\n");
			int halt_result = -1;
			if (PE_halt_restart) {
				/**
				 * Drain serial FIFOs now as the normal call further down won't
				 * be hit when the CPU halts here for hibernation. Here, it'll
				 * make sure the preceding HIBLOG is flushed as well.
				 */
				serial_go_to_sleep();
				halt_result = (*PE_halt_restart)(kPEHaltCPU);
			}
			panic("can't shutdown: PE_halt_restart returned %d", halt_result);
		}
#endif /* HIBERNATION */

		serial_go_to_sleep();

#if MONOTONIC
		mt_sleep();
#endif /* MONOTONIC */
		/* ARM64-specific preparation */
#if APPLEVIRTUALPLATFORM
		arm64_prepare_for_sleep(true, cpu_data_ptr->cpu_number, ml_vtophys((vm_offset_t)&LowResetVectorBase));
#else
		arm64_prepare_for_sleep(true);
#endif
	} else {
#if __ARM_GLOBAL_SLEEP_BIT__
		/*
		 * With the exception of the CPU revisions listed above, our ARM64 CPUs have a
		 * global register to manage entering deep sleep, as opposed to a per-CPU
		 * register.  We cannot update this register until all CPUs are ready to enter
		 * deep sleep, because if a CPU executes WFI outside of the deep sleep context
		 * (by idling), it will hang (due to the side effects of enabling deep sleep),
		 * which can hang the sleep process or cause memory corruption on wake.
		 *
		 * To avoid these issues, we'll stall on this global value, which CPU0 will
		 * manage.
		 */
		while (arm64_stall_sleep) {
			__builtin_arm_wfe();
		}
#endif
		CleanPoU_DcacheRegion((vm_offset_t) cpu_data_ptr, sizeof(cpu_data_t));

		/* Architectural debug state: <rdar://problem/12390433>:
		 *      Grab debug lock EDLAR and clear bit 0 in EDPRCR,
		 *      tell debugger to not prevent power gating .
		 */
		if (cpu_data_ptr->coresight_base[CORESIGHT_ED]) {
			*(volatile uint32_t *)(cpu_data_ptr->coresight_base[CORESIGHT_ED] + ARM_DEBUG_OFFSET_DBGLAR) = ARM_DBG_LOCK_ACCESS_KEY;
			*(volatile uint32_t *)(cpu_data_ptr->coresight_base[CORESIGHT_ED] + ARM_DEBUG_OFFSET_DBGPRCR) = 0;
		}

		/* ARM64-specific preparation */
#if APPLEVIRTUALPLATFORM
		arm64_prepare_for_sleep(true, cpu_data_ptr->cpu_number, ml_vtophys((vm_offset_t)&LowResetVectorBase));
#else
		arm64_prepare_for_sleep(true);
#endif
	}
}

void
cpu_machine_idle_init(boolean_t from_boot)
{
	static vm_address_t     resume_idle_cpu_paddr = (vm_address_t)NULL;
	cpu_data_t              *cpu_data_ptr   = getCpuDatap();

	if (from_boot) {
		uint32_t        production = 1;
		DTEntry         entry;

		unsigned long   jtag = 0;

		if (PE_parse_boot_argn("jtag", &jtag, sizeof(jtag))) {
			if (jtag != 0) {
				idle_enable = FALSE;
			} else {
				idle_enable = TRUE;
			}
		} else {
			idle_enable = TRUE;
		}

#if DEVELOPMENT || DEBUG
		uint32_t wfe_mode = 0;
		if (PE_parse_boot_argn("wfe_mode", &wfe_mode, sizeof(wfe_mode))) {
			idle_proximate_timer_wfe = ((wfe_mode & 1) == 1);
			idle_proximate_io_wfe_masked = ((wfe_mode & 2) == 2);
			extern uint32_t idle_proximate_io_wfe_unmasked;
			idle_proximate_io_wfe_unmasked = ((wfe_mode & 4) == 4);
		}
#endif

		// bits 7..0 give the wfi type
		switch (wfi & 0xff) {
		case 0:
			// disable wfi
			wfi = 0;
			break;

#if DEVELOPMENT || DEBUG
		case 2:
			// wfi overhead simulation
			// 31..16 - wfi delay is us
			// 15..8  - flags
			// 7..0   - 2
			wfi = 2;
			wfi_flags = (wfi >> 8) & 0xFF;
			nanoseconds_to_absolutetime(((wfi >> 16) & 0xFFFF) * NSEC_PER_MSEC, &wfi_delay);
			break;
#endif /* DEVELOPMENT || DEBUG */

		case 1:
		default:
			// do nothing
			break;
		}
		ResetHandlerData.assist_reset_handler = 0;
		ResetHandlerData.cpu_data_entries = ml_static_vtop((vm_offset_t)CpuDataEntries);

#ifdef MONITOR
		monitor_call(MONITOR_SET_ENTRY, (uintptr_t)ml_static_vtop((vm_offset_t)&LowResetVectorBase), 0, 0);
#elif !defined(NO_MONITOR)
#error MONITOR undefined, WFI power gating may not operate correctly
#endif /* MONITOR */

		// Determine if we are on production or debug chip
		if (kSuccess == SecureDTLookupEntry(NULL, "/chosen", &entry)) {
			unsigned int    size;
			void const      *prop;

			if (kSuccess == SecureDTGetProperty(entry, "effective-production-status-ap", &prop, &size)) {
				if (size == 4) {
					bcopy(prop, &production, size);
				}
			}
		}
		if (!production) {
#if defined(APPLE_ARM64_ARCH_FAMILY)
			// Enable coresight debug registers on debug-fused chips
			coresight_debug_enabled = TRUE;
#endif
		}
		start_cpu_paddr = ml_static_vtop((vm_offset_t)&start_cpu);
		resume_idle_cpu_paddr = ml_static_vtop((vm_offset_t)&resume_idle_cpu);
	}

#if WITH_CLASSIC_S2R
	if (cpu_data_ptr == &BootCpuData) {
		static addr64_t SleepToken_low_paddr = (addr64_t)NULL;
		if (sleepTokenBuffer != (vm_offset_t) NULL) {
			SleepToken_low_paddr = ml_vtophys(sleepTokenBuffer);
		} else {
			panic("No sleep token buffer");
		}

		bcopy_phys((addr64_t)ml_static_vtop((vm_offset_t)running_signature),
		    SleepToken_low_paddr, sizeof(SleepToken));
		flush_dcache((vm_offset_t)SleepToken, sizeof(SleepToken), TRUE);
	}
	;
#endif
	cpu_data_ptr->cpu_reset_handler = resume_idle_cpu_paddr;
	clean_dcache((vm_offset_t)cpu_data_ptr, sizeof(cpu_data_t), FALSE);
}

_Atomic uint32_t cpu_idle_count = 0;

void
machine_track_platform_idle(boolean_t entry)
{
	if (entry) {
		os_atomic_inc(&cpu_idle_count, relaxed);
	} else {
		os_atomic_dec(&cpu_idle_count, relaxed);
	}
}

#if WITH_CLASSIC_S2R
void
sleep_token_buffer_init(void)
{
	cpu_data_t      *cpu_data_ptr = getCpuDatap();
	DTEntry         entry;
	size_t          size;
	void const * const *prop;

	if ((cpu_data_ptr == &BootCpuData) && (sleepTokenBuffer == (vm_offset_t) NULL)) {
		/* Find the stpage node in the device tree */
		if (kSuccess != SecureDTLookupEntry(0, "stram", &entry)) {
			return;
		}

		if (kSuccess != SecureDTGetProperty(entry, "reg", (const void **)&prop, (unsigned int *)&size)) {
			return;
		}

		/* Map the page into the kernel space */
		sleepTokenBuffer = ml_io_map(((vm_offset_t const *)prop)[0], ((vm_size_t const *)prop)[1]);
	}
}
#endif
