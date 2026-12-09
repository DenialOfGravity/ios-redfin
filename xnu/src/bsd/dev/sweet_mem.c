/*
 * redfin 1314-1317 (ui90-mem): switches of the GPU memory work. Each defaults to on; 0 is the behaviour before it.
 *   kern.sweet_surf_coh        RW int, default 1 (1314): kernel-owned CPU cache coherency for IOSurfaces the GPU uses
 *                              (iokit/Kernel/arm/SweetSurfaceCoh.cpp). Read by hakios-metal at its device open: 1 =
 *                              it flags its submissions NativeAdrenoAbiSubmitKernelCoherent and leaves the dc civac of
 *                              the flagged surfaces to the kernel; 0 = it does all of it itself, as before. Flagged
 *                              submissions are honoured whatever the value (a process opened under 1 keeps working).
 *                              1318: 1 = an IOSurfaceLock of a surface a flagged job is still writing does not wait
 *                              (as before 1314; the invalidate waits for a later lock), 2 = it waits for the job (iOS).
 *   kern.sweet_surf_coh_stats  RD string: cleans before jobs, write marks, invalidates at IOSurfaceLock, lock waits,
 *                              the last 8 lockers of running jobs' surfaces.
 * 1318: boot-arg sweetui90=MASK sets the start value of every ui90-mem switch (default 0x1f, all on):
 *   bit 0 (1)  kern.sweet_surf_coh       bit 1 (2)  kern.sweet_gpu_pool_v2 (sweetgpupool2 still wins)
 *   bit 2 (4)  kern.sweet_gpu_bigmap     bit 3 (8)  kern.sweet_gpu_tlbva      bit 4 (16) kern.sweet_gpu_llcc
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <pexpert/pexpert.h>

static int sweet_ui90_mask = -1;
int sweet_ui90_on(int bit);
int
sweet_ui90_on(int bit)
{
	if (sweet_ui90_mask < 0) {
		int m = 0x1f;
		PE_parse_boot_argn("sweetui90", &m, sizeof(m));
		sweet_ui90_mask = m & 0x1f;
	}
	return (sweet_ui90_mask & bit) != 0;
}

int sweet_surf_coh = -1;
int sweet_surf_coh_get(void);
int
sweet_surf_coh_get(void)
{
	if (sweet_surf_coh < 0) {
		sweet_surf_coh = sweet_ui90_on(1) ? 2 : 0;      /* KMV-08: 2 (locks wait for the GPU) by default */
	}
	return sweet_surf_coh;
}
extern int sweet_surf_coh_stats(char *buf, size_t len);         /* SweetSurfaceCoh.cpp */

static int
sysctl_sweet_surf_coh SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = sysctl_io_number(req, sweet_surf_coh_get(), sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value < 0 || value > 2) {
		return EINVAL;
	}
	sweet_surf_coh = value;
	printf("SWEET MEM: surf_coh %d (1314: 1 kernel-owned IOSurface cache coherency for hakios-metal opened from now)\n",
	    value);
	return 0;
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_surf_coh, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, sysctl_sweet_surf_coh,
    "I", "redfin 1314: kernel-owned IOSurface cache coherency (1, 2 + locks wait for the GPU (default), 0 = userland's, as before)");

static int
sysctl_sweet_surf_coh_stats SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[768];
	sweet_surf_coh_stats(buf, sizeof(buf));
	return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_surf_coh_stats, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0,
    sysctl_sweet_surf_coh_stats, "A", "redfin 1314: kernel IOSurface coherency counters");

extern int sweet_surf_stats(char *buf, size_t len);
extern uint64_t sweet_surface_purge_pressure(int pressure_level);
extern uint64_t sweet_surf_purged_count(void);

static int
sysctl_sweet_surf_stats SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[1024];
	sweet_surf_stats(buf, sizeof(buf));
	return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_surf_stats, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0,
    sysctl_sweet_surf_stats, "A", "GPU-23: IOSurface purgeable, ownership, and shared-event counters");

static int
sysctl_sweet_surf_purge_now SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = (int)sweet_surf_purged_count(), changed = 0;
	int error = sysctl_io_number(req, value, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value <= 0) {
		return EINVAL;
	}
	uint64_t bytes = sweet_surface_purge_pressure(value);
	printf("SWEET MEM: surf_purge_now(%d) reclaimed %llu KB\n", value, (unsigned long long)(bytes >> 10));
	return 0;
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_surf_purge_now, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0,
    sysctl_sweet_surf_purge_now, "I", "GPU-23: volatile IOSurfaces purged (write >0 to trigger pressure purge)");
