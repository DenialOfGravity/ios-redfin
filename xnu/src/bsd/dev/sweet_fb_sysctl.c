/*
 * sweet_fb_sysctl.c — display, framebuffer, surface, backlight, color-management, and pacing sysctls.
 * Split from sweet_gpu.c (GPU-38).
 */
#if defined(ARM64_BOARD_CONFIG_SWEET)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <kern/task.h>
#include <libkern/libkern.h>
#include "sweet_gpu_internal.h"

/*
 * redfin 1258: kern.sweet_surfkeep 0|1 (default 0 = as before; boot-arg sweetsurfkeep=1): surfaces from a recorded key
 * set (<= 9 keys, explicit IOSurfaceBytesPerRow) keep their row, no 0159/0940 rounding (iokit/Kernel/arm/SweetSurface.cpp,
 * sweet_surface_layout). Takes effect for surfaces created after the change.
 */
extern uint32_t sweet_surfkeep;
extern uint32_t sweet_surface_keep_row(void);
static int
sysctl_sweet_surfkeep SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = sysctl_io_number(req, (int)sweet_surface_keep_row(), sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value < 0 || value > 2) {      /* 1096: 2 = CA archive-decode surfaces only (default) */
		return EINVAL;
	}
	sweet_surfkeep = (uint32_t)value;
	printf("SWEET SURF: surfkeep %d (%s; new surfaces)\n", value, value == 2 ? "1096: archive-decode surfaces keep their row" :
	    value == 1 ? "1258: recorded key sets keep their row" : "every row 64-aligned");
	return 0;
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_surfkeep, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_surfkeep, "I", "SWEET SURF: explicit rows kept: 0 none, 1 <= 9 keys (1258), 2 CA archive decode only (1096, default)");

/* redfin 1096: kern.sweet_surfpad (iokit/Kernel/arm/SweetSurface.cpp sweet_surface_pad): allocations cover whole 4-row groups */
extern uint32_t sweet_surfpad, sweet_surfpad_grew;
extern uint32_t sweet_surface_pad(void);
static int
sysctl_sweet_surfpad SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = sysctl_io_number(req, (int)sweet_surface_pad(), sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value < 0 || value > 1) {
		return EINVAL;
	}
	sweet_surfpad = (uint32_t)value;
	printf("SWEET SURF: surfpad %d (1096: allocations padded to 4-row groups; new surfaces)\n", value);
	return 0;
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_surfpad, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_surfpad, "I", "SWEET SURF: pad allocations to whole 4-row groups for GMEM 16x4 blits (1096, default 1)");
SYSCTL_UINT(_kern, OID_AUTO, sweet_surfpad_grew, CTLFLAG_RD | CTLFLAG_LOCKED, &sweet_surfpad_grew, 0,
    "SWEET SURF: surfaces whose allocation grew by kern.sweet_surfpad (1096)");

/* redfin 1096: kern.sweet_surfalign_limits: the alignment masks of IOSurfaceRootUserClient selector 13 */
extern uint32_t sweet_surfalign_limits;
extern uint32_t sweet_surface_limits_mask(void);
static int
sysctl_sweet_surfalign_limits SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	(void)sweet_surface_limits_mask();     /* reads the boot-arg once */
	int error = sysctl_io_number(req, (int)sweet_surfalign_limits, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value < 0 || value > 65536 || (value > 1 && (value & (value - 1)) != 0)) {
		return EINVAL;
	}
	sweet_surfalign_limits = (uint32_t)value;
	printf("SWEET SURF: surfalign_limits %d: selector 13 answers row mask %u (1096; processes that start IOSurface now)\n",
	    value, sweet_surface_limits_mask());
	return 0;
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_surfalign_limits, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_surfalign_limits, "I",
    "SWEET SURF: IOSurface limits row alignment: 1 = 0159's (64, default), 0 = none, 2^n = that (1096)");

/*
 * 1035: kern.sweet_fb_early_retire MASK (SweetFramebuffer.cpp, the 0944 swap queue + GPU present; default 0 = as
 * before). A swap counts as retired once its present blit is accepted onto the ring (present() queued it), not when
 * the blit's fence lands or the flip latches:
 *   1  swap-complete tick (type-5 notification, as sweetswapdone 1) at acceptance, without needing sweetswapdone;
 *      no tick at the fence; at least sweetpace_min after the last notification
 *   2  re-kick: a queued frame that was put off (flip not latched, IB slot busy) is tried again at each vsync tick
 *      and as soon as the previous blit's fence is seen, instead of 1 ms later
 *   4  SwapWait polls (scalar 1 bit 31, CA's can_update_) answer kIOReturnBusy while that swap still waits in the
 *      queue or is being presented, 0 once its blit is on the ring (100 ms cap); today they answer 0 at once
 */
int sweet_fb_early_retire;
static int
sysctl_sweet_fb_early_retire SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = sysctl_io_number(req, sweet_fb_early_retire, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value < 0 || value > 7) {
		return EINVAL;
	}
	sweet_fb_early_retire = value;
	printf("SWEET FB: early retire %d (1 tick at ring, 2 rekick, 4 honest SwapWait poll)\n", value);
	return 0;
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_fb_early_retire, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_fb_early_retire, "I", "SWEET FB: early swap retire mask (1 tick, 2 rekick, 4 SwapWait poll)");

/*
 * 1126: sysctls over the swap-ring pokes (SweetFramebuffer.cpp), so SweetControl boot pins can hold them:
 *   kern.sweet_swapdone   MASK, as p swapdone N / boot-arg sweetswapdone (0987: 1 tick at swap done, 2 trace); default 0
 *   kern.sweet_pace       MODE, as p pace N / boot-arg sweetpace (0977/0984: &7 mode 0..3, 16 gate on queue); default 0
 *   kern.sweet_pace_min   US,   as p pace MODE MIN / boot-arg sweetpace_min (0983); default 8000. 0 is refused
 *                         (EINVAL): the poke reads MIN 0 as "keep"; the pace code clamps below 1000 us to 1000
 * A write goes through the poke handler (fbCmd), so the pace timer/owed tick are handled exactly as for the poke.
 * Unsigned decimal like the poke: negative values are refused.
 */
extern uint32_t sweet_fb_knob_get(int k);
extern void sweet_fb_knob_set(int k, uint32_t v);
static int
sysctl_sweet_fb_knob SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1)
	int k = arg2;
	int value = (int)sweet_fb_knob_get(k), changed = 0;
	int error = sysctl_io_number(req, value, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value < 0 || (k == 2 && value == 0)) {
		return EINVAL;
	}
	sweet_fb_knob_set(k, (uint32_t)value);
	return 0;
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_swapdone, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_fb_knob, "I", "SWEET FB: swapdone mask (1 tick at swap done, 2 trace) = p swapdone");
SYSCTL_PROC(_kern, OID_AUTO, sweet_pace, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 1, sysctl_sweet_fb_knob, "I", "SWEET FB: pace mode = p pace N");
SYSCTL_PROC(_kern, OID_AUTO, sweet_pace_min, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 2, sysctl_sweet_fb_knob, "I", "SWEET FB: pace min interval in us (>0) = p pace MODE MIN");

/*
 * 1042: kern.sweet_vsync_lock 0|1 (default 0 = as before): 0995's vsync options as a runtime switch (the cmdline is full):
 * 1 = sweetvsync 7 + sweetfb_refresh 1 (SweetFramebuffer.cpp sweet_vlock): ticks without slop on the panel's measured
 * period (INTF1 frame counter), IOMFBDisplayRefresh published from it. 0 = the values from before.
 */
extern int sweet_fb_vsync_lock(int on);         /* iokit/Kernel/arm/SweetFramebuffer.cpp */
static int sweet_vsync_lock = 1;
int sweet_scan_adapt = 1;
SYSCTL_INT(_kern, OID_AUTO, sweet_scan_adapt, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_scan_adapt, 0,
    "SWEET SCANOUT: 1 (default) double buffer when on time, 3rd buffer after a miss");
static int
sysctl_sweet_vsync_lock SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = sysctl_io_number(req, sweet_vsync_lock, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value < 0 || value > 1) {
		return EINVAL;
	}
	error = sweet_fb_vsync_lock(value);
	if (error == 0) {
		sweet_vsync_lock = value;
	}
	return error;
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_vsync_lock, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_vsync_lock, "I", "SWEET FB: vsync ticks + IOMFBDisplayRefresh on the measured panel period (0995 mask 7)");

/*
 * redfin 1049: kern.sweet_vsyncphase US (0 = off, default; boot-arg sweetvsyncphase): vsync ticks US us before CA's
 * display-link grid (Yofuness 0274/0275, sunfish 5000), kern.sweet_vsyncphase_grid 0 auto | Hz (<= 1000) | ns: the grid
 * (iokit/Kernel/arm/SweetFramebuffer.cpp, vsyncPhaseNext). Live from the next tick.
 */
extern uint32_t sweet_vsyncphase, sweet_vsyncphase_grid;
static int
sysctl_sweet_vsyncphase SYSCTL_HANDLER_ARGS
{
#pragma unused(arg2)
	uint32_t *var = (uint32_t *)arg1;
	int value = 0, changed = 0;
	int error = sysctl_io_number(req, (int)*var, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value < 0 || value > 100000000) {
		return EINVAL;
	}
	*var = (uint32_t)value;
	printf("SWEET FB: %s %d (1049: vsync phase %u us, grid %u: 0 auto, <= 1000 Hz, else ns)\n", oidp->oid_name, value,
	    sweet_vsyncphase, sweet_vsyncphase_grid);
	return 0;
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_vsyncphase, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    &sweet_vsyncphase, 0, sysctl_sweet_vsyncphase, "I", "SWEET FB: vsync ticks US before CA's display-link grid (0 off)");
SYSCTL_PROC(_kern, OID_AUTO, sweet_vsyncphase_grid, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    &sweet_vsyncphase_grid, 0, sysctl_sweet_vsyncphase, "I", "SWEET FB: 1049 grid: 0 auto, <= 1000 Hz, else ns");
/* PWR-12: iokit/Kernel/arm/SweetFramebuffer.cpp, the clock of the vsync notification's host time */
extern uint32_t sweet_vsync_cont;
SYSCTL_UINT(_kern, OID_AUTO, sweet_vsync_cont, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_vsync_cont, 0,
    "PWR-12: 1 (default) vsync notification host time as mach_continuous_time (CA's display clock), 0 mach_absolute_time "
    "(before PWR-12; stale frames after an AP system sleep); 2 also GetCurrentAbsoluteTime continuous");

/* redfin 1060: read-only frame counter for the FPS overlay (iokit/Kernel/arm/SweetFramebuffer.cpp) */
extern uint64_t sweet_fb_frames;
extern uint32_t sweet_fb_hz;
/*
 * 1099: the cold-boot brightness bug (SweetFramebuffer.cpp, SweetHID.cpp). kern.sweet_bl_trace bit 0 property
 * reads/writes of AppleARMBacklight + AppleCLCD, bit 1 IOMFB calls ("SWEET BLT:", rate-limited); kern.sweet_bl_fix
 * bit 0 IOMFBBrightnessLevel = factor (no DCS), bit 1 boot value 1.0, bit 2 ALS keep-alive until sensd.
 */
extern uint32_t sweet_bl_trace, sweet_bl_fix;
SYSCTL_UINT(_kern, OID_AUTO, sweet_bl_trace, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_bl_trace, 0,
    "SWEET BLT: 1 backlight/AppleCLCD property reads+writes, 2 IOMFB user-client calls (1099)");
/* 1101: kern.sweet_bl_fix is a handler: bit 8 (backlight-calibration-parameters) publishes/removes at once */
extern void sweet_bl_fix_changed(void);
static int
sysctl_sweet_bl_fix SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = (int)sweet_bl_fix, changed = 0;
	int error = sysctl_io_number(req, value, sizeof(value), &value, &changed);
	if (error == 0 && changed) {
		sweet_bl_fix = (uint32_t)value;
		sweet_bl_fix_changed();
	}
	return error;
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_bl_fix, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, sysctl_sweet_bl_fix, "I",
    "1099: 1 IOMFBBrightnessLevel is a factor (no DCS), 2 boot IOMFBBrightnessLevel 1.0, 4 ALS keep-alive until sensd; "
    "1100/1101: 8 backlight-calibration-parameters (live; restart backboardd)");
extern uint32_t sweet_present_honest;      /* 1260 */
SYSCTL_INT(_kern, OID_AUTO, sweet_present_honest, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_present_honest, 0,
    "SWEET FB 1260: 1 = only presents that drew count as shown (5 s stats, kern.sweet_fb_frames); 0 = every present");
extern uint32_t sweet_present_nolayer;     /* 1261 */
SYSCTL_INT(_kern, OID_AUTO, sweet_present_nolayer, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_present_nolayer, 0,
    "SWEET FB 1261: 1 = a swap's layer naming no surface is off (not a layer), bits above 3 ignored; 0 = raw mask");
extern uint32_t sweet_present_layers;      /* 1262 */
SYSCTL_INT(_kern, OID_AUTO, sweet_present_layers, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_present_layers, 0,
    "SWEET FB 1262: bit 0 = a swap keeps the layers it does not set and its 2-4 live layers are composited by the GPU (0 = one layer only); 1263: bit 1 (2) premultiplied blend, bit 2 (4) third panel buffer");
extern uint32_t sweet_mdp_layers;          /* DSP-01/02/05 */
SYSCTL_UINT(_kern, OID_AUTO, sweet_mdp_layers, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_mdp_layers, 0,
    "SWEET FB DSP-01/02/05: bit 0=2L, bit 1=1L, bit 2=trace, bit 3=DMA0-2 1:1 (VIG1 free), bit 4=3L (DMA2), bit 5=VIG0 NV12/scaled");
/* 1186: display off blanks the panel (DCS 0x28 + 0x51 0), display on restores it (SweetFramebuffer.cpp) */
extern uint32_t sweet_fb_sleep_blank;
SYSCTL_UINT(_kern, OID_AUTO, sweet_fb_sleep_blank, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_fb_sleep_blank, 0,
    "SWEET FB 1186/1624: bit 0 = DCS 0x28 + backlight 0, bit 1 = MDP autorefresh pause + DCS 0x10/0x11 Sleep In/Out");
extern uint32_t sweet_wakefix;              /* 1264 (SweetFramebuffer.cpp) */
SYSCTL_UINT(_kern, OID_AUTO, sweet_wakefix, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_wakefix, 0,
    "SWEET FB 1264: bit 0 = p disp on while iOS's own display is off presses the power key (1.5 s later, unless iOS woke); "
    "bit 1 = klog watch (panel on with iOS off, swaps without frames); 0 = as before");
SYSCTL_QUAD(_kern, OID_AUTO, sweet_fb_frames, CTLFLAG_RD | CTLFLAG_LOCKED, &sweet_fb_frames,
    "SWEET FB: frames that reached the panel (panel-buffer shown + direct-scanout latched)");
SYSCTL_INT(_kern, OID_AUTO, sweet_fb_hz, CTLFLAG_RD | CTLFLAG_LOCKED, &sweet_fb_hz, 0, "SWEET FB: panel refresh, Hz");

/*
 * 1258: kern.sweet_surf_inuse 0..15 (boot-arg sweetsurfinuse sets the start value; default 0 = 0983 exactly): non-zero
 * = every IOSurface publishes its use count at state page +0x18 (what IOSurfaceIsInUse reads): userland's use counts,
 * the display's holds and the GPU jobs that use it (until their fence lands). +2 a 5 s klog line "SWEET SURF INUSE:
 * 5s: ...", +4 no GPU holds, +8 IOSurfaceLock waits for the GPU. SweetSurface.cpp sweet_surface_inuse_set.
 */
extern int sweet_surface_inuse_mode(void);
extern int sweet_surface_inuse_set(int mode);
static int
sysctl_sweet_surf_inuse SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = sysctl_io_number(req, sweet_surface_inuse_mode(), sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	return sweet_surface_inuse_set(value);
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_surf_inuse, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_surf_inuse, "I", "SWEET SURF: IOSurface use counts (0 slots only, 1 all + GPU holds, +2 log, +4 no GPU, +8 lock waits)");

/* 1107: SweetFramebuffer.cpp (touch -> latch stages); kern.sweet_touch_trace 0|1, default 1 */
void sweet_touch_trace_submit(int pid, uint64_t now);
extern uint32_t sweet_touch_trace;
/* 1113: SweetFramebuffer.cpp, per-frame pacing trace (SWEET PACE lines); 0 off (default), 1 5 s lines, 2 + slow frames */
void sweet_pace_trace_submit(int pid, uint32_t gf, uint64_t t0, uint64_t t1);
extern uint32_t sweet_pace_trace;
/*
 * 1114: kern.sweet_pace_trace bits: 1 5 s lines, 2 one line per 3+ vsync frame (16 per 5 s; 1113), 4 tick classes,
 * thread run/wait, touch state into a ring of frames (3+ vsyncs; 8 = every frame) printed by kern.sweet_pace_dump=1
 * (SweetFramebuffer.cpp). Writing a value with 4 looks up SpringBoard's main thread for the scheduler accounting
 * (osfmk/kern/sched_prim.c sweet_pace_sched). Default 0.
 */
extern uint32_t sweet_pace_sched;
extern uint32_t sweet_pace_dump(void);
extern uint64_t sweet_pace_set_sb(task_t task);
extern task_t sweet_prof_find_task(const char *name, size_t len, int pid, int *pid_out, char *name_out, size_t name_len);

static void
sweet_pace_sb_refresh(void)
{
	int pid = -1;
	char nm[32] = "";
	task_t t = sweet_prof_find_task("SpringBoard", 11, -1, &pid, nm, sizeof(nm));
	uint64_t tid = sweet_pace_set_sb(t);
	printf("SWEET PACE: SpringBoard pid %d main thread %llu (1114 scheduler accounting)\n", t != TASK_NULL ? pid : -1, tid);
}

static int
sysctl_sweet_pace_trace SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = (int)sweet_pace_trace, changed = 0;
	int error = sysctl_io_number(req, value, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value < 0 || value > 15) {
		return EINVAL;
	}
	if (value & 4) {
		sweet_pace_sb_refresh();
	}
	sweet_pace_sched = (value & 4) ? 1 : 0;
	sweet_pace_trace = (uint32_t)value;
	printf("SWEET PACE: trace %d (1113: 1 5 s lines, 2 slow lines; 1114: 4 ring + tick classes + threads + touch, "
	    "8 ring keeps every frame; kern.sweet_pace_dump=1 prints the ring)\n", value);
	return 0;
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_pace_trace, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, sysctl_sweet_pace_trace, "I",
    "SWEET PACE: 1 5 s lines, 2 slow lines (1113); 4 frame ring + ticks/threads/touch, 8 every frame (1114); default 0");

static int
sysctl_sweet_pace_dump SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = sysctl_io_number(req, 0, sizeof(value), &value, &changed);
	if (error || !changed || value <= 0) {
		return error;
	}
	if (sweet_pace_trace & 4) {
		uint32_t n = sweet_pace_dump();
		sweet_pace_sb_refresh();        /* SpringBoard may have restarted */
		printf("SWEET PACE: dump done, %u frames\n", n);
	}
	return 0;
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_pace_dump, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, sysctl_sweet_pace_dump, "I",
    "SWEET PACE: write 1 = print the frame ring since the last dump (1114; needs kern.sweet_pace_trace & 4)");
SYSCTL_UINT(_kern, OID_AUTO, sweet_touch_trace, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_touch_trace, 0,
    "SWEET TOUCH: touch -> latch stage statistics (1107, default 1)");

/*
 * 1116: colour management (SweetFramebuffer.cpp sweet_cm_st). kern.sweet_cm_trace (default 0): 1 "SWEET CM:" lines for
 * the IOMFB colour selectors (17/27/50/54/55/57/68/84 ...) and PCC commits, 2 (on write) a DSPP0/1 + CTL0 dump.
 * kern.sweet_cm (default 3): 1 CoreBrightness's SetMatrix (sel 55) on DSPP0/1 PCC at the next frame and GetMatrix /
 * GetGammaTable answer what was set; + 2 (GPU-23) the linear-light matrix turned into its gamma-domain equivalent
 * (PCC runs on gamma-encoded pixels); 0 PCC bypass (identity) at the next frame.
 */
extern uint32_t sweet_cm_trace, sweet_cm;
extern void sweet_cm_ctl(uint32_t what);
extern uint32_t sweet_edr;
SYSCTL_UINT(_kern, OID_AUTO, sweet_edr, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_edr, 0,
    "GPU-23: 1 (default) while CoreAnimation's HDR layer is on a VIG pipe, hold the panel at the SDR level and give that layer the EDR boost as gain; 0 the panel follows CoreBrightness's EDR ramp");
extern uint32_t sweet_fb_recdiff;
SYSCTL_UINT(_kern, OID_AUTO, sweet_fb_recdiff, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_fb_recdiff, 0,
    "GPU-23: log the next N swaps' changed swap-record words (SWEET FBREC; EDR factor hunt), default 0");

static int
sysctl_sweet_cm_trace SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = (int)sweet_cm_trace, changed = 0;
	int error = sysctl_io_number(req, value, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value < 0 || value > 3) {
		return EINVAL;
	}
	sweet_cm_trace = (uint32_t)value;
	printf("SWEET CM: trace %d (1116: 1 colour selectors + PCC commits, 2 DSPP/CTL0 dump now)\n", value);
	if (value & 2) {
		sweet_cm_ctl(2);
	}
	return 0;
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_cm_trace, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, sysctl_sweet_cm_trace, "I",
    "SWEET CM: 1 trace the IOMFB colour selectors and PCC commits, 2 dump DSPP0/1 + CTL0 once (1116, default 0)");

static int
sysctl_sweet_cm SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = (int)sweet_cm, changed = 0;
	int error = sysctl_io_number(req, value, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value < 0 || value > 3) {
		return EINVAL;
	}
	sweet_cm = (uint32_t)value;
	sweet_cm_ctl(1);
	return 0;
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_cm, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, sysctl_sweet_cm, "I",
    "SWEET CM: 1 SetMatrix (sel 55) on DSPP0/1 PCC + GetMatrix/GetGammaTable read-back, +2 gamma-domain matrix (GPU-23); 0 PCC bypass (1116, default 3)");

/*
 * 1111: UBWC display surfaces (iokit/Kernel/arm/SweetSurface.cpp, SweetFramebuffer.cpp, SweetAccelerator.cpp). Inert
 * unless the kernel booted with boot-arg sweetubwc=1|2 (UBWC-sized scanout slots). kern.sweet_ubwc_disp 1: scanout-slot
 * surfaces created from now on are UBWC-ready, and a GPU client asking such a surface's BO metadata gets its UBWC
 * layout and makes it compressed (default 0; sweetubwc=2 boots with 1). kern.sweet_ubwc_sspp / _mdss: the pipes'
 * UBWC_STATIC value (0 auto) and the MDSS UBWC_STATIC (0 auto: written only if it reads 0; 1 never; else that value),
 * read at each switch of the pipes to a compressed surface.
 */
int sweet_ubwc_disp = 0;
int sweet_ubwc_sspp = 0;
int sweet_ubwc_mdss = 0;
SYSCTL_INT(_kern, OID_AUTO, sweet_ubwc_disp, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_ubwc_disp, 0,
    "SWEET SURF: new display surfaces UBWC-ready, compressed once hakios-metal asks (1111, needs boot-arg sweetubwc; default 0)");
SYSCTL_INT(_kern, OID_AUTO, sweet_ubwc_sspp, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_ubwc_sspp, 0,
    "SWEET MDP: VIG UBWC_STATIC value for compressed scanout (1111, 0 = by decoder version)");
SYSCTL_INT(_kern, OID_AUTO, sweet_ubwc_mdss, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_ubwc_mdss, 0,
    "SWEET MDP: MDSS UBWC_STATIC (1111, 0 = auto if zero, 1 = never write, else the value)");
/*
 * 1120: kern.sweet_ubwc_errclr how SSPP_UBWC_ERROR_STATUS is cleared (0 BIT(31) as upstream, 1 BIT(31) then 0, 2 write
 * back the value read); kern.sweet_ubwc_mdss2 0x1XY writes MDSS UBWC_CTRL_2 = Y, PREDICTION_MODE = X at the next switch
 * to compressed (0 = never written, default).
 */
int sweet_ubwc_errclr = 0;
int sweet_ubwc_mdss2 = 0;
SYSCTL_INT(_kern, OID_AUTO, sweet_ubwc_errclr, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_ubwc_errclr, 0,
    "SWEET MDP: UBWC error clear 0 BIT31 (upstream) 1 BIT31 then 0 2 write-1-to-clear (1120)");
SYSCTL_INT(_kern, OID_AUTO, sweet_ubwc_mdss2, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_ubwc_mdss2, 0,
    "SWEET MDP: 0x1XY = MDSS UBWC_CTRL_2 Y, PREDICTION_MODE X at the next UBWC switch (1120, 0 never)");

int sweet_scangate_flag = 1;
static volatile int scangate_flag_pid = -1;
SYSCTL_INT(_kern, OID_AUTO, sweet_scangate_flag, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_scangate_flag, 0,
    "SWEET SCANOUT: gate only display-writing submits of processes that flag them (1104, default 1)");

/* 1325: present-path GPU ring gate (0 off, 1..3 max display submits in flight when !sweet_scan_geom_active()) */
static int sweet_present_gate = 1;
static uint32_t present_disp_fences[4];
static uint32_t present_disp_idx;
SYSCTL_INT(_kern, OID_AUTO, sweet_present_gate, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_present_gate, 0,
    "SWEET GPU: max backboardd display submits in flight on 2D present path (1325, default 1)");

/* 1326: per-app GPU ring backlog gate: 0 off, 1 depth-1, 2 depth-2, 3 adaptive (1 if backboardd busy, else 2) */
static int sweet_app_gpu_gate = 3;
SYSCTL_INT(_kern, OID_AUTO, sweet_app_gpu_gate, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_app_gpu_gate, 0,
    "SWEET GPU: non-backboardd app submit gate (1326: 0 off, 1 depth-1, 2 depth-2, 3 adaptive)");

/*
 * 1105: kern.sweet_scangate_mode 0|1|2|3 (= p scanout gate N; boot default 1 = boot-arg sweetscangate): 0 SwapEnd back
 * pressure, 1 the swapper's GPU submits wait on the CPU for the last swap's latch, 2 the CP waits for it, 3 per surface:
 * a display submit that names its surface (flags bits 8..31) waits only while that surface is on screen or queued for a
 * latch; one that does not is gated as 1. kern.sweet_scangate_tribuf 0|1 (= p scanout tribuf; default 0 = boot sweetfbx
 * 0x40): honest SwapWait polls, so CoreAnimation keeps K-1's ring entry until K is latched and draws K+1 into a third
 * surface (its swap ring holds 3). Either may be set before the scanout starts (then it is the start value).
 */
extern int sweet_scan_gate_get(int what);               /* iokit/Kernel/arm/SweetFramebuffer.cpp */
extern int sweet_scan_gate_put(int what, int value);
static int
sysctl_sweet_scangate SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg2)
	int what = (int)(uintptr_t)arg1;
	int value = 0, changed = 0;
	int error = sysctl_io_number(req, sweet_scan_gate_get(what), sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value < 0 || value > (what == 0 ? 4 : (what == 1 ? 2 : 1))) {    /* 1109: gate 4, tribuf 2; 1110: queue 0|1 */
		return EINVAL;
	}
	return sweet_scan_gate_put(what, value);
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_scangate_mode, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    (void *)0, 0, sysctl_sweet_scangate, "I", "SWEET SCANOUT: gate 0 back pressure, 1 CPU, 2 CP, 3 per surface (1105), 4 none (1109)");
/*
 * 1110: kern.sweet_scangate_queue 0|1 (default 0): a SwapEnd that finds the previous swap still pending (its GPU fence not
 * landed) queues behind it (up to 3, flipped in order at the following latches) instead of replacing it, with any gate.
 * With tribuf 2 the queued swaps answer Busy, so CA's 3-page ring throttles it to one pending frame behind the one on screen.
 */
SYSCTL_PROC(_kern, OID_AUTO, sweet_scangate_queue, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    (void *)2, 0, sysctl_sweet_scangate, "I", "SWEET SCANOUT: newer swaps queue behind a pending one (1110; default 1 since 1112, boot-arg sweetframeq=0: 0)");
SYSCTL_PROC(_kern, OID_AUTO, sweet_scangate_tribuf, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    (void *)1, 0, sysctl_sweet_scangate, "I", "SWEET SCANOUT: SwapWait polls 1 busy until latched (0996), 2 until off screen (1109; default 2 since 1112)");

#endif /* ARM64_BOARD_CONFIG_SWEET */
