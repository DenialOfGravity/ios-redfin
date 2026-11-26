/*
 * redfin 1314-1317 (ui90-mem): switches of the GPU memory work. Each defaults to on; 0 is the behaviour before it.
 *   kern.sweet_surf_coh        RW int, default 1 (1314): kernel-owned CPU cache coherency for IOSurfaces the GPU uses
 *                              (iokit/Kernel/arm/SweetSurfaceCoh.cpp). Read by hakios-metal at its device open: 1 =
 *                              it flags its submissions NativeAdrenoAbiSubmitKernelCoherent and leaves the dc civac of
 *                              the flagged surfaces to the kernel; 0 = it does all of it itself, as before. Flagged
 *                              submissions are honoured whatever the value (a process opened under 1 keeps working).
 *   kern.sweet_surf_coh_stats  RD string: cleans before jobs, write marks, invalidates at IOSurfaceLock, lock waits.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/sysctl.h>

int sweet_surf_coh = 1;
extern int sweet_surf_coh_stats(char *buf, size_t len);         /* SweetSurfaceCoh.cpp */

static int
sysctl_sweet_surf_coh SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = sysctl_io_number(req, sweet_surf_coh, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value != 0 && value != 1) {
		return EINVAL;
	}
	sweet_surf_coh = value;
	printf("SWEET MEM: surf_coh %d (1314: 1 kernel-owned IOSurface cache coherency for hakios-metal opened from now)\n",
	    value);
	return 0;
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_surf_coh, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, sysctl_sweet_surf_coh,
    "I", "redfin 1314: kernel-owned IOSurface cache coherency (1 default, 0 = userland does it, as before)");

static int
sysctl_sweet_surf_coh_stats SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[256];
	sweet_surf_coh_stats(buf, sizeof(buf));
	return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_surf_coh_stats, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0,
    sysctl_sweet_surf_coh_stats, "A", "redfin 1314: kernel IOSurface coherency counters");
