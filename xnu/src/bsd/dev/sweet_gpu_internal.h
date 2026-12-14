/*
 * sweet_gpu_internal.h — kernel-internal declarations shared across sweet_gpu*.c (GPU-38).
 */
#ifndef _SWEET_GPU_INTERNAL_H_
#define _SWEET_GPU_INTERNAL_H_

#if defined(ARM64_BOARD_CONFIG_SWEET)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <vm/pmap.h>
#include <sys/sysctl.h>
#include "sweet_a6xx.h"

extern struct a6_gpu sweet_gpu_dev;
extern volatile bool sweet_gpu_is_ready;
extern lck_mtx_t sweet_gpu_lock;
extern boolean_t pmap_valid_address(uint64_t pa);
extern vm_map_address_t phystokv(uint64_t pa);

bool sweet_gpu_in_pool(uint64_t pa, size_t len);
void sweet_gpu_ensure_awake_locked(void);
void gpuperf_program_locked(const char *why);
void gpuhang_dump_locked(const char *why);
uint64_t sweet_gpu_recoveries(void);

/* Shared FB/present/pace sysctl globals defined in sweet_fb_sysctl.c */
extern int sweet_fb_early_retire;
extern int sweet_scangate_flag;
extern int sweet_present_gate;
extern int sweet_app_gpu_gate;
extern uint32_t sweet_pace_trace;
extern uint32_t sweet_touch_trace;
void sweet_touch_trace_submit(int pid, uint64_t now);
void sweet_pace_trace_submit(int pid, uint32_t gf, uint64_t t0, uint64_t t1);

#endif /* ARM64_BOARD_CONFIG_SWEET */
#endif /* _SWEET_GPU_INTERNAL_H_ */
