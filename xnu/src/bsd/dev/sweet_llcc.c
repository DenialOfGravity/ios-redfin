/*
 * redfin 1317: the GPU's system-cache (LLCC) slices on SM7250 (kern.sweet_gpu_llcc, default 1; 0 = none, as before).
 *
 * SM7250's LLCC ("qcom,llcc-v1" in the live DT: banks at 0x9200000, stride 0x80000, broadcast 0x9600000) has slices
 * for the GPU (12) and its page-table walker (GPUHTW, 11). Their configuration is the stock lito table (vendor_boot
 * llcc-lito.ko, read as data): GPU 1024 KB, GPUHTW 256 KB, priority 1, fixed size, bonus ways 0xfff, no reserved
 * ways, retained over power collapse. (Stock Android has the table but its GPU node names no cache slices and no
 * cx_misc block, so Android itself never turns them on for the GPU.)
 *   - the slices: ATTR1 (cache mode 0, fixed, priority, max capacity per bank in 64-byte lines) and ATTR0 (bonus ways)
 *     through the broadcast block, retention bit, then the ACTIVATE opcode with the trigger pulsed, polled on every bank
 *     until the slice reads active.
 *   - the GPU side for an MMU-500 target (the A620's SMMU): the GPU's SCID in the five 5-bit fields of
 *     GBIF_SCACHE_CNTL1 (GPU register 0x3c02); the walker's SCID is the boot chain's NoC override. With MMU-500 the GBIF
 *     cannot override allocation attributes (the CX_MISC write-no-allocate override is for non-MMU-500 targets; this
 *     SoC's cx_misc block is not in its DT): what allocates is what the page tables say. So MAIR0 attribute 2 of the
 *     GPU bank becomes 0xf4 (inner non-cacheable, outer write-back read/write-allocate: the system cache) and the v2
 *     mappings made by 1316's a6_map_pages_big use it while this is on (new mappings; 4K-only maps with
 *     kern.sweet_gpu_bigmap 0 keep attribute 0).
 * Programmed at GPU power-up and after every recovery (GBIF is in the GX domain). 0: the SCID register and the
 * attribute back as they were, the slices deactivated.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <kern/clock.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include "sweet_a6xx.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);

#define LLCC_BASE               0x09200000ULL
#define LLCC_BANK_STRIDE        0x80000ULL
#define LLCC_BCAST              0x09600000ULL
#define LLCC_BCAST_SIZE         0x50000ULL
#define LLCC_ACT_CTRL(n)        (0x1000ULL * (n))
#define LLCC_STATUS(n)          (4 + 0x1000ULL * (n))
#define LLCC_ATTR0(n)           (0x21000ULL + 8 * (n))
#define LLCC_ATTR1(n)           (0x21004ULL + 8 * (n))
#define LLCC_PCB_ACT            0x21F04ULL
#define LLCC_COMMON_STATUS0     0x3000cULL
#define LLCC_OP_ACTIVATE        1u
#define LLCC_OP_DEACTIVATE      2u
#define LLCC_ST_ACTIVE          1u
#define LLCC_ST_DEACTIVE        2u
#define GPU_GBIF_SCACHE_CNTL1   (0x03d00000ULL + 4 * 0x3c02)

static const struct { uint32_t sid, kb, prio, fixed, bonus, res; } llcc_gpu_slices[] = {
	{ 11, 256, 1, 1, 0xfff, 0 },    /* GPUHTW */
	{ 12, 1024, 1, 1, 0xfff, 0 },   /* GPU */
};
#define LLCC_GPU_SCID           12u

int sweet_gpu_llcc = -1;                        /* 1318: start value from boot-arg sweetui90 bit 4 */
int sweet_ui90_on(int bit);
static vm_offset_t llcc_va, llcc_bva;
static uint32_t llcc_banks, llcc_gbif0, llcc_mair0, llcc_status[2];
static bool llcc_saved, llcc_slices_on;
static uint32_t llcc_programs;

static uint32_t llcc_rd(vm_offset_t va, uint64_t off) { return *(volatile uint32_t *)(va + off); }
static void llcc_wr(vm_offset_t va, uint64_t off, uint32_t v) { *(volatile uint32_t *)(va + off) = v; __asm__ volatile ("dsb sy" ::: "memory"); }

static bool
llcc_map(void)
{
	if (llcc_va == 0) {
		llcc_va = ml_io_map((vm_offset_t)LLCC_BASE, (vm_size_t)(2 * LLCC_BANK_STRIDE));
		llcc_bva = ml_io_map((vm_offset_t)LLCC_BCAST, (vm_size_t)LLCC_BCAST_SIZE);
		if (llcc_va != 0) {
			llcc_banks = llcc_rd(llcc_va, LLCC_COMMON_STATUS0) >> 28;
			if (llcc_banks == 0 || llcc_banks > 2) {
				printf("SWEET LLCC: %u banks? taken as 2\n", llcc_banks);
				llcc_banks = 2;
			}
		}
	}
	return llcc_va != 0 && llcc_bva != 0;
}

/* opcode to slice sid, the trigger pulsed; then every bank polled until the slice no longer reads `gone` (<= ~1 ms) */
static int
llcc_act(uint32_t sid, uint32_t op, uint32_t gone)
{
	llcc_wr(llcc_bva, LLCC_ACT_CTRL(sid), (op << 1) | 1);
	llcc_wr(llcc_bva, LLCC_ACT_CTRL(sid), op << 1);
	for (uint32_t b = 0; b < llcc_banks; b++) {
		unsigned i = 0;
		while ((llcc_rd(llcc_va + b * LLCC_BANK_STRIDE, LLCC_STATUS(sid)) & gone) != 0 && i++ < 100) {
			delay(10);
		}
		if (i > 100) {
			return -1;
		}
	}
	return 0;
}

static void
llcc_slices(bool on)
{
	if (!llcc_map()) {
		printf("SWEET LLCC: no map of the LLCC\n");
		return;
	}
	if (on == llcc_slices_on) {
		if (!on || (llcc_rd(llcc_va, LLCC_STATUS(llcc_gpu_slices[0].sid)) & LLCC_ST_ACTIVE) != 0) {
			return;
		}
		printf("SWEET LLCC: slice %u lost active state across sleep, re-activating\n", llcc_gpu_slices[0].sid);
	}
	for (unsigned i = 0; i < sizeof(llcc_gpu_slices) / sizeof(llcc_gpu_slices[0]); i++) {
		uint32_t sid = llcc_gpu_slices[i].sid;
		if (on) {
			uint32_t lines = (llcc_gpu_slices[i].kb * 1024u / llcc_banks) >> 6;
			llcc_wr(llcc_bva, LLCC_ATTR1(sid), (llcc_gpu_slices[i].fixed << 3) | (llcc_gpu_slices[i].prio << 4) | (lines << 16));
			llcc_wr(llcc_bva, LLCC_ATTR0(sid), (llcc_gpu_slices[i].res & 0xfff) | (llcc_gpu_slices[i].bonus << 16));
			llcc_wr(llcc_bva, LLCC_PCB_ACT, llcc_rd(llcc_va, LLCC_PCB_ACT) | (1u << sid));
		}
		int rc = llcc_act(sid, on ? LLCC_OP_ACTIVATE : LLCC_OP_DEACTIVATE, on ? LLCC_ST_DEACTIVE : LLCC_ST_ACTIVE);
		llcc_status[i] = llcc_rd(llcc_va, LLCC_STATUS(sid));
		printf("SWEET LLCC: slice %u %s%s (status %x, %u banks)\n", sid, on ? "activated" : "deactivated",
		    rc ? " -- TIMED OUT" : "", llcc_status[i], llcc_banks);
	}
	llcc_slices_on = on;
}

/* GPU lock held (sweet_gpu.c): at power-up, after each recovery and from the sysctl. cb = the GPU's SMMU context bank. */
void sweet_llcc_gpu_program(uint64_t cb);
void
sweet_llcc_gpu_program(uint64_t cb)
{
	if (sweet_gpu_llcc < 0) {
		sweet_gpu_llcc = sweet_ui90_on(16);
	}
	if (!llcc_saved) {
		llcc_gbif0 = a6_rd(GPU_GBIF_SCACHE_CNTL1);
		llcc_mair0 = a6_rd(cb + 0x38);
		llcc_saved = true;
	}
	if (sweet_gpu_llcc) {
		llcc_slices(true);
		uint32_t s = LLCC_GPU_SCID & 0x1f;
		uint32_t v = s | (s << 5) | (s << 10) | (s << 15) | (s << 20);
		a6_wr(GPU_GBIF_SCACHE_CNTL1, (a6_rd(GPU_GBIF_SCACHE_CNTL1) & ~0x1ffffffu) | v);
		a6_wr(cb + 0x38, (a6_rd(cb + 0x38) & ~0xff0000u) | 0xf40000u);
		a6_map_attridx = 2;
	} else {
		a6_map_attridx = 0;
		if (llcc_saved) {
			a6_wr(GPU_GBIF_SCACHE_CNTL1, llcc_gbif0);
		}
		llcc_slices(false);
	}
	llcc_programs++;
}

int sweet_llcc_info(char *buf, size_t len);
int
sweet_llcc_info(char *buf, size_t len)
{
	return snprintf(buf, len, "llcc %d: slices %s (status %x %x, %u banks), GBIF_SCACHE_CNTL1 %x (was %x), MAIR0 was %x, "
	           "map attr %d, programmed %u times", sweet_gpu_llcc, llcc_slices_on ? "on" : "off", llcc_status[0], llcc_status[1],
	           llcc_banks, a6_rd(GPU_GBIF_SCACHE_CNTL1), llcc_gbif0, llcc_mair0, a6_map_attridx, llcc_programs);
}
