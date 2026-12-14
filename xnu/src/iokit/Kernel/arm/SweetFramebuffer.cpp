/*
 * Built-in IOMobileFramebuffer for SWEET: the ABL's continuous-splash
 * framebuffer (1080x2400 a8r8g8b8 in RAM, the panel scans it out by
 * itself) as the main display, driven by CoreAnimation's CPU renderer.
 *
 * IOMobileFramebuffer.framework (iOS 16.7) counts /arm-io children with
 * device_type "display-subsystem", waits for that many services matching
 * IOServiceMatching("IOMobileFramebuffer"), opens each with type 0 and
 * reads canvas-width/canvas-height from the service's provider. The class
 * here (AppleCLCD, an IOMobileFramebuffer) matches the /arm-io/disp0 nub.
 *
 * User client selectors used by CoreAnimation:
 *   3  GetLayerDefaultSurface [layer, ?] -> [IOSurface port name]
 *   4  SwapBegin -> [swap id]
 *   5  SwapEnd, struct 0x46c: +0x50 swap id, +0x54 IOSurface id per layer
 *      (4 layers), +0x64 rect a / +0xc4 rect b per layer (int x,y,w,h),
 *      +0x104 enabled layer mask
 *   6  SwapWait, 7 GetID, 8 GetDisplaySize -> [w, h],
 *   12 RequestPowerChange [state]: 0 = display off (backboardd, power
 *      button / auto-lock), else on. Off fades the panel out over a few
 *      vsyncs (halving each pixel) and keeps it black until on again;
 *      the panel itself stays powered (AMOLED black pixels are off).
 *   18 IsMainDisplay,
 *   28 GetDotPitch, 72 Enable/DisableNotifications [func, refcon, type, 0]
 * Everything else is accepted and logged once.
 *
 * SwapEnd copies the enabled layers' surfaces into the panel memory (no
 * scaling, CPU copy). Vsync (notification type 5) is a 60 Hz timer that
 * sends (count, mach_absolute_time, period) as 32-bit halves to clients that
 * enabled it, through the port they registered (IOConnectSetNotificationPort).
 *
 * The panel memory itself is published as an IOSurface and returned as the
 * default framebuffer surface. The kernel text console keeps drawing over
 * the GUI by default: boot-arg sweetfb_noconsole=1 stops drawing it from
 * the first swap on (it still reaches the persistent log; panics draw).
 */
#include "SweetSurface.h"
#include "SweetDisplayMask.h"
#include "SweetTrace.h"     /* 0994 */
#include "hid/SweetMotion.h"
#include "../../../bsd/dev/sweet_stall.h"      /* 1311 */

extern "C" int sweet_console_muted;     /* osfmk/console/serial_console.c */
extern "C" {
volatile int sweet_display_off;
uint32_t sweet_pm_idle_flags = 0xff;
void sweet_cpufreq_display_changed(void);
void sweet_pm_notify_display_changed(bool off);
/* 1310 (bsd/dev/sweet_wakeprof.c): kern.sweet_wake_opt 0x4 = the vsync timer stops after kern.sweet_vsync_idle_ms idle */
extern uint32_t sweet_wake_opt, sweet_vsync_idle_ms;
extern uint32_t sweet_vsync_idle_pauses, sweet_vsync_idle_resumes, sweet_vsync_idle_held;
bool sweet_gpu_present_busy(void);
}

/* bsd/dev/sweet_gpu.c: the Adreno 640's 2D engine scales each frame onto the panel (boot-arg sweetgpu=1). */
extern "C" {
bool sweet_gpu_ready(void);
bool sweet_gpu_is_fb_pa(uint64_t pa);
int sweet_gpu_surface_slot(uint64_t key);
int sweet_gpu_map_surface(uint64_t key, const uint64_t *pages, uint32_t npages, uint32_t page_size);
void sweet_gpu_drop_surface(uint64_t key);
int sweet_gpu_present(int slot, uintptr_t kva, uint32_t offset, uint32_t w, uint32_t h, uint32_t pitch,
	uint32_t fb_pitch, uint32_t corner_radius, uint32_t *out_dx, uint32_t *out_dy,
	uint32_t *out_dw, uint32_t *out_dh);
void sweet_gpu_panel_stride(uint32_t stride);
/* 1262: one layer of a composited swap (sweet_gpu_present_layers; the same struct in sweet_gpu.c) */
struct sweet_gpu_layer {
	int       slot;
	uintptr_t kva;
	uint32_t  offset, w, h, pitch;
	uint32_t  sx, sy, sw, sh;
	uint32_t  dx, dy, dw, dh;
	uint32_t  blend;
	uint32_t  ubwc;
	uint32_t  ubwc_meta, ubwc_meta_pitch;
	uint32_t  ubwc_data, ubwc_data_pitch;
};
int sweet_gpu_present_layers(const struct sweet_gpu_layer *ly, uint32_t nl, uint32_t fb_pitch, uint32_t corner_radius);
void sweet_gpu_layers_stats(uint32_t *landed, uint32_t *gpu_us, uint32_t *land_us, uint32_t *flipwait, uint32_t *slotbusy,
    uint32_t *buf3);
void sweet_gpu_flip_poll(void);         /* 0905: sweetfbflip=1 */
void sweet_gpu_scanout_front(void);
void sweet_gpu_panel_reset_front(void); /* DSP-17 */
uint64_t sweet_gpu_flip_count(void);    /* DSP-17 */
bool sweet_gpu_present_poll(void);      /* 0943: a present's blit still out (polls its fence) */
void sweet_gpu_present_landed(uint64_t *sum_abs, uint64_t *n);
uint32_t sweet_mdp_rd(uint32_t off);    /* 0943: MDP registers, offset from 0x0ae00000 */
void sweet_mdp_wr(uint32_t off, uint32_t v);
void sweet_gpu_mdp_own(int on);         /* 0948: p mdp test/scale owns the pipes */
void sweet_gpu_panel_dma(int on);       /* DSP-07 A.1: CTL0 panel fallback on DMA0 (VIG1 permanently free) */
uint32_t sweet_gpu_scan_pa(void);
void sweet_gpu_scan_word(uint32_t v);   /* 0989: the latched-frame word the CP waits on (gate 2) */
uint32_t sweet_gpu_fence_of(int pid);   /* 0989: a process's last GPU fence */
int sweet_gpu_cpu_target(uint64_t *pa);         /* 0946 (sweetfbx & 8) */
void sweet_gpu_cpu_flip(void);
void sweet_gpu_present_tag(uint64_t swap_abs);
void sweet_gpu_present_visible(uint64_t *sum_abs, uint64_t *n);
void sweet_cpufreq_boost(int why);              /* 0970: bsd/dev/sweet_cpufreq.c */
void sweet_cpufreq_frame(void);                 /* 1037: kern.sweet_gov_framehold */
extern int sweet_fb_early_retire;               /* 1035: bsd/dev/sweet_gpu.c, kern.sweet_fb_early_retire */
void flush_dcache64(addr64_t addr, unsigned count, int phys);
int sweet_gpu_pool_alloc(uint64_t bytes, uint64_t *pa);
void sweet_gpu_pool_free(uint64_t pa, uint64_t bytes);
/* DSP-01: MDP SMMU bank-2 stage-1 (bsd/dev/sweet_vmmu.c) */
int sweet_mdpmmu_enable(void);
int sweet_mdpmmu_disable(void);
bool sweet_mdpmmu_active(void);
void sweet_mdpmmu_status(void);
int sweet_mdpmmu_acquire(uint32_t surf_id, uint64_t mem_key, uint32_t *iova_out, int *slot_out);
void sweet_mdpmmu_release(int slot);
void sweet_mdpmmu_reap(bool all_idle);
void sweet_m2scaler_hw_lock(void);
void sweet_m2scaler_hw_unlock(void);
uint32_t sweet_gpu_fence_submitted(void);       /* 0949: CPU present after the GPU has drawn the frame */
int sweet_gpu_fence_wait_soft(uint32_t fence, unsigned ms);
bool sweet_gpu_fence_done(uint32_t fence);      /* 1113: look once */
struct processor;                               /* 0946: the present thread on a big core (osfmk/kern/sched_prim.h) */
struct processor *thread_bind(struct processor *processor);
struct processor *cpu_to_processor(int cpu);
extern int sweet_display_fit_x, sweet_display_fit_y, sweet_display_fit_w, sweet_display_fit_h;
}
#define SWEET_FB_GPU_ROWBYTES           4352    /* the 2D engine writes 64-byte multiples */

#if defined(SWEET)
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/system.h>
#include <pexpert/pexpert.h>
#include <kern/clock.h>
#include <kern/thread_call.h>     /* 1264 */
#include <sys/proc.h>

enum {
	kSweetFBGetLayerDefaultSurface  = 3,
	kSweetFBSwapBegin               = 4,
	kSweetFBSwapEnd                 = 5,
	kSweetFBSwapWait                = 6,
	kSweetFBGetID                   = 7,
	kSweetFBGetDisplaySize          = 8,
	kSweetFBRequestPowerChange      = 12,
	kSweetFBSetGammaTable           = 17,   /* 1116: stored, traced (kern.sweet_cm_trace) */
	kSweetFBIsMainDisplay           = 18,
	kSweetFBGetGammaTable           = 27,   /* 1116: the stored table with kern.sweet_cm & 1 */
	kSweetFBGetDotPitch             = 28,
	kSweetFBSetBrightnessCorrection = 50,   /* 1116: stored */
	kSweetFBSetCanvasSize           = 53,   /* DSP-09 C: IOMobileFramebufferSetCanvasSize (2 scalars: w, h) */
	kSweetFBGetMatrix               = 54,   /* 1116: the stored matrix with kern.sweet_cm & 1 */
	kSweetFBSetMatrix               = 55,   /* 1116: DSPP PCC with kern.sweet_cm & 1 */
	kSweetFBNotifications           = 72,
	kSweetFBGetCurrentAbsoluteTime  = 77,   /* 0943 (sweetfbx & 1) */
	kSweetFBGetBlock                = 79,   /* 0943 (sweetfbx & 1): block 0x40 = the current mode */
};

/*
 * 0943: boot-arg sweetfbx=MASK, display experiments (default 0 = as before 0943, but for the stats line):
 *   0x1  publish TimingElements/ColorElements (SyncRate = the panel Hz), GetBlock(0x40), sel 77 = mach time
 *   0x2  no cache clean of a frame's surface unless the CPU locked it for writing since its last present
 *   0x4  (0944) present at SwapEnd (2 frames queued, SwapEnd held when full), vsync ticks phased to the TE
 *        (0946: or, the TE counter reading 0 on redfin, to INTF1's frame counter)
 *   0x8  (0946) the CPU scales the frame onto the panel (no GPU ring), into the back buffer with sweetfbflip=1
 *   0x10 (0995) sweetvsync |= 3, 0x20 (0995) sweetfb_refresh=1 unless given (boot only; the r45 cmdline is 583 of
 *        591 characters, so no room for new boot-arg names)
 *   0x80 (0998) sweetfb_refresh=1 unless given, and IOMFBDisplayRefresh as a variable-refresh display (DCP's
 *        full key set: min/max interval and step, each with its MachTime twin): max = 3 periods, step = 1 period
 * sweetfb_hz=90: the panel at 90 Hz (DCS 0x53 0x38) and 11.1 ms ticks; anything else is 60 Hz.
 */
#define SWEET_FBX_MODES         0x1
#define SWEET_FBX_NOCLEAN       0x2
#define SWEET_FBX_SWAPQ         0x4
#define SWEET_FBX_CPUPRESENT    0x8
#define SWEET_FBX_VSYNC         0x10    /* 0995: = sweetvsync 3 (ticks without timer slop, calibration keeps its tick) */
#define SWEET_FBX_REFRESH       0x20    /* 0995: = sweetfb_refresh=1 (IOMFBDisplayRefresh from the measured period) */
#define SWEET_FBX_TRIBUF        0x40    /* 0996: = p scanout tribuf 1 at boot (SwapWait polls answer Busy, gate by depth) */
#define SWEET_FBX_VRR           0x80    /* 0998: IOMFBDisplayRefresh with max interval and step (p vsync vrr N [STEP_NS]) */
#define SWEET_FBX_NATIVE        0x200   /* DSP-02: = sweetfb_native=1 (native 1080x2340 panel size, 0 extra cmdline bytes) */
static uint32_t sweet_fbx;
/*
 * DSP-04: 1 = the 1125x2436 (iPhone X) canvas is shrunk to the 1080x2340 panel by the LM-output destination scalers
 * DS0/DS1 while the direct scanout stages layers, so full-canvas layers are 1:1 on DMA pipes and VIG0/VIG1 stay free;
 * 0 = the VIG scaling of before. On by default in the non-native mode; boot-arg sweetmdpds=0 turns it off (A/B).
 * sweet_mdp_lm_half: mixer-space x where LM1 starts (540 on the panel, 563 on the DS canvas: 1 pad column).
 */
static uint32_t sweet_mdp_ds_mode;
static uint32_t sweet_mdp_lm_half = 540;
static uint32_t sweet_mdp_ds_phase = 0; /* DSP-05/07: 1 = LM0 562 | LM1 563 + DS1 init_x +0.5 px (boot-arg sweetdsphase) */
static uint32_t sweet_mdp_dither_mode = 2; /* DSP-10: PP0/PP1 10->8-bit dither: 0 off, 1 always on, 2 auto on P010 (boot-arg sweetdither) */
static int32_t  sweet_mdp_dither_applied = -1;
static void sweet_mdp_pp_dither_apply(bool enable);

/*
 * 0977: boot-arg sweetpace=MASK, poke p pace N (default 0 = as before):
 *   0x1  CA (CA_FORCE_TIMER=1) starts a frame only on a vsync notification. When drawing a frame takes longer than
 *        a tick (encode ~10-14 ms vs 11.1 ms at 90 Hz) the tick in between finds CA busy and is not used, so every
 *        frame took two ticks (22.2 ms) or three. With this bit, while frames flow (a SwapEnd within 3 ticks), a
 *        tick that comes before the SwapEnd of the frame its predecessor started is held, and sent at that SwapEnd
 *        (timestamp = then, period as usual): CA starts its next frame at once. A held tick no SwapEnd took goes at
 *        the next tick (that one, fresh), so CA never waits longer than today.
 */
static uint32_t sweet_pace;
/*
 * 0983 (ws-u-pacing2): p pace N [MIN_US] / boot-args sweetpace=N sweetpace_min=US. N & 7 is the mode:
 *   0  as before 0977: a notification on every tick
 *   1  0977: a tick that finds the frame its predecessor started still in flight is held for that SwapEnd
 *   2  render-ahead: every tick as before, plus one at each SwapEnd (CA wants ticks and none went out for MIN);
 *      a tick less than MIN after the last notification is skipped
 *   3  as 2, but a SwapEnd less than MIN after the last notification arms one at last + MIN:
 *      notifications at max(SwapEnd, last + MIN) and on the ticks, never closer than MIN
 *   4  quiet: no notifications, but for one when CA has them on and none went out for 100 ms (for a CA that keeps
 *      a clock of its own, CA_FORCE_TIMER unset; with it set this caps CA at 10 frames/s, p pace 0 restores)
 *   +16 (gate, modes 1-3) the early tick only while the 0944 swap queue is empty (the GPU has taken the frame
 *      before): r37 Control Centre / Notification Centre frames (GPU 23 ms) got slower with 0977, their present
 *      blits queued behind the next frame's render on the one ring (fence 13 -> 27-37 ms, dropped 1 -> 11)
 * MIN defaults to 8000 us. Line SWEET FB: pace 5s.
 */
static uint32_t sweet_pace_min = 2000;

/*
 * 0987: boot-arg sweetswapdone=MASK, poke p swapdone [MASK | trace]. backboardd only ever turns on notification
 * type 5 (klogs: "notifications type 5 on/off", no other type; ios-sweet NOTES: 0 hotplug, 1 power, 3 frame info,
 * 4 CRC, 5 vsync) and learns that a swap is done from SwapWait (sel 6 [id, 0x80000000, 0], twice per frame: the
 * swap before, then the one just ended). So a swap-complete event can only reach CA as a type-5 tick:
 *   0x1  swap-complete tick: a vsync notification once a frame's present is done (GPU blit fence landed, CPU copy
 *        done, direct scanout latched), at least sweetpace_min after the last notification, while CA has them on
 *   0x2  trace: the next 256 events (SwapBegin/End/Wait, the swapper's GPU submits, ticks, swap-done) with thread
 *        ids and times, printed as SWEET SWAPTRACE lines once full; p swapdone trace arms it again
 */
static uint32_t sweet_swapdone = 1;

/*
 * 0995 (ws-u-pace3): boot-args sweetvsync=MASK sweetvsync_lead=US, poke p vsync [MASK [LEAD_US]] (0 = as 0994).
 * From the 2026-10-28 page-swipe traces (sweet-trace.py --pace): the ticks came 0.7-1.5 ms after the panel edge
 * (INTF1 frame counter) instead of 0.5, and 17-20 ticks per 8 s were lost, one at almost every 33rd tick.
 *   0x1  the tick timer without timer coalescing (THREAD_CALL_DELAY_SYS_CRITICAL through IOTimerEventSource's
 *        kIOTimeOptionsSweetCritical): a kernel thread's 11 ms timer gets min(delay >> 3, 1 ms) of slop
 *        (arm timer_coalesce_kt_shift 3, kt_ns_max 1 ms)
 *   0x2  0946's calibration cannot lose a tick: the calibration tick is put 0.3 ms before the predicted edge and polls
 *        until the counter moves; with the slop it ran after the edge most times and then polled a whole period for
 *        the next one (that edge got no tick). Now a calibration tick that finds its edge gone by goes out as a
 *        normal tick, the next calibration comes 8 ticks later and earlier (margin +250 us, at most 2 ms; -50 us
 *        after a good one, at least 300 us)
 *   0x4  notifications carry the measured panel period (INTF frame counter, 11.143 ms at "90 Hz") instead of 11.111
 *   LEAD (default 500 us): ticks this long after the predicted edge (the 0946 phase)
 * sweetfb_refresh=1|NS (0995), p vsync refresh [NS]: publish IOMFBDisplayRefresh { displayMinRefreshInterval =
 * the period in 2^-32 s }, which CA takes for its heartbeat (the app CADisplayLinks' clock) when CA_HEARTBEAT_RATE is
 * not set (redfin-90fps-sensors-plan, 2026-10-28 13:30): 1 = the measured period (republished when it moves by more
 * than 0.01 %), NS > 1000 = that period in ns (11142700 for this panel). With CA_HEARTBEAT_RATE=90 the app ticks run
 * at 11.111 ms and drift 2.85 ms/s against the panel (a full period every 3.9 s).
 */
static uint32_t sweet_vsync, sweet_vsync_lead = 500, sweet_fb_refresh;
/*
 * 0998 (ws-u-fps): IOMFBDisplayRefresh as the A15 DCP firmware publishes it (IOMobileFramebuffer::
 * setDisplayRefreshProperties(), iphone14d6xdcp, iOS 16.7.2): displayMinRefreshInterval, displayMaxRefreshInterval,
 * displayRefreshStep, each in 2^-32 s and as ...MachTime (mach absolute time units). 0995 published only the minimum,
 * i.e. a fixed-rate panel. sweet_fb_vrr = N (2..16, 0 = off): max = N periods, step = sweet_fb_vrr_step_ns or one
 * period. Aim: UIKit's settle animations (inProcessAnimationManager) run at 30 Hz on the 90 Hz heartbeat (every
 * 3rd tick), presumably a 60 fps request quantised onto 90/n; a display CA treats as variable-rate may quantise it
 * to 90 or 45 instead. Boot: sweetfbx 0x80 (= N 3); poke p vsync vrr N [STEP_NS], then restart backboardd (CA reads
 * the property when it opens the display).
 */
static uint32_t sweet_fb_vrr, sweet_fb_vrr_step_ns;
static uint32_t sweet_vsync_cal_ok, sweet_vsync_cal_late, sweet_vsync_cal_lost;
/*
 * 1042 (kern.sweet_vsync_lock, bsd/dev/sweet_gpu.c; default 0 = as before): a runtime switch over 0995 for a full cmdline.
 * 1 = sweetvsync 7 (ticks without timer slop, calibration keeps its tick, notifications carry the measured period) and
 * sweetfb_refresh 1 (IOMFBDisplayRefresh = the measured INTF1 frame-counter period, republished when it moves > 0.01 %;
 * published at once). The ticks themselves already follow the panel's edges with sweetfbx 0x4 (0944/0946 phase on the
 * INTF1 frame counter); 0 restores the values from before (and removes IOMFBDisplayRefresh if 1042 published it).
 * CA reads IOMFBDisplayRefresh when it opens the display and only when backboardd has no CA_HEARTBEAT_RATE: restart
 * backboardd without CA_HEARTBEAT_RATE=90 for the heartbeat to take the panel's 89.7 Hz.
 * Line every 5 s while on: SWEET FB: vsync lock 5s: period .. | ticks .. | cal ok/late/lost | drift corrected ...
 */
static uint32_t sweet_vlock, sweet_vlock_old_vsync, sweet_vlock_old_refresh;
static bool sweet_vlock_published;
static uint32_t sweet_vlock_ticks, sweet_vlock_ok, sweet_vlock_late, sweet_vlock_lost, sweet_vlock_driftN;
static uint64_t sweet_vlock_drift_abs, sweet_vlock_drift_max;
/*
 * redfin 1049 (Yofuness 0274/0275): kern.sweet_vsyncphase US / boot-arg sweetvsyncphase=US (default 0 = off, as before).
 * Apps' CADisplayLinks fire on a fixed grid of CA's heartbeat period from mach time 0 (no frame-info presentation time);
 * with ticks free on the panel's edges that grid lands anywhere in the frame, and where it falls just before backboardd's
 * render gate edge commits miss it (on sunfish ~30 % of frames skipped at 12.5-14.8 ms after the tick). On: each tick
 * goes US us before a grid point (k * grid - US), so the display link fires US us after the tick; 0944/0946's panel-edge
 * phasing (sweetfbx 0x4) is left out while on (it comes back at the next tick after 0), and the notifications carry
 * the grid period. Sunfish runs 5000. Grid: kern.sweet_vsyncphase_grid / boot-arg sweetvsyncphasegrid, 0 (default) =
 * IOMFBDisplayRefresh's period when published (0995/1042, CA takes it without CA_HEARTBEAT_RATE), else 1 s / panel Hz
 * (CA_HEARTBEAT_RATE=90); 1..1000 = that rate in Hz, > 1000 = that period in ns. Both live (bsd/dev/sweet_gpu.c).
 * Line every 5 s while on: SWEET FB: vsync phase 5s: ... ticks .. | wake late avg/max.
 */
extern "C" uint32_t sweet_vsyncphase, sweet_vsyncphase_grid;
uint32_t sweet_vsyncphase = 7000, sweet_vsyncphase_grid;	/* default 5000 since 2026-11-05 (sweetvsyncphase=0 = off) */
/*
 * PWR-12: kern.sweet_vsync_cont MASK (default 1). The host time a vsync notification carries (a2) is read by CA as
 * mach_continuous_time, the display's always-on clock, which it turns into its media time with the continuous-minus-
 * absolute offset it samples at display wake. Until the first AP system sleep both clocks are equal; after one, a
 * mach_absolute_time stamp put CA's frame clock behind by the time slept: every animation (rotation, app launch,
 * keyboard) finished that much later and UIKit's final layout waited for it (stale, half-rotated frames until reboot).
 *   bit 0  vsync notification host time as mach_continuous_time (0: mach_absolute_time, as before PWR-12)
 *   bit 1  GetCurrentAbsoluteTime (selector 77) answers mach_continuous_time too (off by default)
 * The pacing and statistics inside this driver stay on mach_absolute_time.
 */
extern "C" uint32_t sweet_vsync_cont;
uint32_t sweet_vsync_cont = 1;
/* 1060: RD kern.sweet_fb_frames (frames that reached the panel: statShown + 1044 scanout latches), kern.sweet_fb_hz */
extern "C" uint64_t sweet_fb_frames;
extern "C" uint32_t sweet_fb_hz;
uint64_t sweet_fb_frames;
/*
 * 1260: kern.sweet_present_honest 1 (default): a present that put nothing on the panel (the frame kept, not fitted,
 * UBWC, a p mdp test) is not counted as shown (SWEET FB 5s shown, kern.sweet_fb_frames); 0 = as before 1260.
 * The swap is retired the same either way (SwapWait/queue unchanged).
 */
extern "C" uint32_t sweet_present_honest;
uint32_t sweet_present_honest = 1;
enum { SWEET_PO_DRAWN = 0, SWEET_PO_MDPBUSY, SWEET_PO_UBWC, SWEET_PO_KEEP, SWEET_PO_NOTFIT, SWEET_PO_N };
static uint32_t sweet_po_st[SWEET_PO_N];        /* 1260: present outcomes this 5 s */
static uint32_t sweet_po_masks[16];             /* 1260: layer masks of the presented swaps this 5 s */
static const char *const sweet_po_name[SWEET_PO_N] = { "drawn", "mdp-test", "ubwc", "kept", "not-fitted" };
uint32_t sweet_fb_hz = 60;
static uint32_t sweet_vphase_ticks;
static uint64_t sweet_vphase_late_abs, sweet_vphase_late_max;
#define SWEET_VSYNC_CRIT        0x1
#define SWEET_VSYNC_CAL         0x2
#define SWEET_VSYNC_PERIOD      0x4
#define SWEET_SWAPDONE_TICK     0x1
#define SWEET_SWAPDONE_TRACE    0x2
#define SWEET_ST_N              256
extern "C" uint64_t thread_tid(thread_t thread);
extern "C" thread_t current_thread(void);
extern "C" void sweet_swaptrace(char ev, uint32_t arg);
static struct { uint64_t abs, tid; uint32_t arg; char ev; } sweet_st[SWEET_ST_N];
static volatile SInt32 sweet_st_n;
static uint32_t sweet_swapdone_ticks, sweet_swapdone_events, sweet_swapdone_close;

/* 0987: one trace event (any thread, no lock); the one that fills the buffer prints it */
void
sweet_swaptrace(char ev, uint32_t arg)
{
	if (!(sweet_swapdone & SWEET_SWAPDONE_TRACE) || sweet_st_n >= SWEET_ST_N) {
		return;
	}
	SInt32 i = OSIncrementAtomic(&sweet_st_n);
	if (i >= SWEET_ST_N) {
		return;
	}
	sweet_st[i].abs = mach_absolute_time();
	sweet_st[i].tid = thread_tid(current_thread());
	sweet_st[i].arg = arg;
	sweet_st[i].ev = ev;
	if (i != SWEET_ST_N - 1) {
		return;
	}
	IOSleep(2);     /* the last writers finish their entries */
	IOLog("SWEET SWAPTRACE: %u events: B SwapBegin id, E SwapEnd id, W/w SwapWait id in/out, S GPU submit fence, "
	    "V tick, D swap done (1 blit, 2 CPU, 3 scanout)\n", SWEET_ST_N);
	for (uint32_t k = 0; k < SWEET_ST_N; k++) {
		uint64_t ns;
		absolutetime_to_nanoseconds(sweet_st[k].abs - sweet_st[0].abs, &ns);
		IOLog("SWEET SWAPTRACE: %llu us tid %llu %c %u\n", ns / 1000, sweet_st[k].tid, sweet_st[k].ev, sweet_st[k].arg);
	}
}

/* INTF1 (DSI0) and its tear check, offsets from the MDP (as shim/sde.c): the TE frame counter is INT_COUNT >> 16 */
#define SWEET_INTF1             0x6b800u
#define INTF_FRAME_COUNT        0x0ac
#define INTF_TEAR_EN            0x284
#define INTF_TEAR_SYNC_VSYNC    0x288   /* bits 18:0 vsync_count (19.2 MHz clocks a line), 19 counter on, 20 TE in */
#define INTF_TEAR_SYNC_HEIGHT   0x28c
#define INTF_TEAR_INIT_VAL      0x294
#define INTF_TEAR_INT_COUNT     0x298   /* 31:16 frames (read pointer), 15:0 line */
#define INTF_TEAR_LINE_COUNT    0x2b0
#define INTF_TEAR_AUTOREFRESH   0x2b4
#define SWEET_FB_HIST_FINE      500     /* shown-frame intervals: 0.1 ms bins to 50 ms ... */
#define SWEET_FB_HIST           950     /* ... then 1 ms bins to 500 ms; longer = a pause, not counted */

#define SWEET_FB_SWAP_REC_SIZE          0x46c
#define SWEET_FB_LAYERS                 4
#define SWEET_FB_NOTIFY_TYPES           8
#define SWEET_FB_NOTIFY_VSYNC           5
#define SWEET_FB_VSYNC_US               16667
#define SWEET_FB_DOT_PITCH              458     /* ppi, as the iPhone X panel */
/*
 * The iOS userland only has status bar / layout data for real iPhone
 * screens (UIKit: "No status bar visual provider for screen", the red
 * rdar://45025538 bar for 360x800 points). The display is therefore
 * presented as the iPhone X panel, 1125x2436 (375x812 points @3x), and the
 * centered 1080x2400 part of it is shown on the 1080x2400 panel.
 * Boot-arg sweetfb_native=1 presents the real panel size instead.
 */
#define SWEET_FB_LOGICAL_W              1125
#define SWEET_FB_LOGICAL_H              2436
#define SWEET_FB_FORMAT_BGRA            0x42475241

class IOMobileFramebuffer : public IOService {
	OSDeclareDefaultStructors(IOMobileFramebuffer);
};

OSDefineMetaClassAndStructors(IOMobileFramebuffer, IOService);

class IOMobileFramebufferUserClient;

class AppleCLCD : public IOMobileFramebuffer {
	OSDeclareDefaultStructors(AppleCLCD);

	IOWorkLoop         *fWorkLoop;
	IOTimerEventSource *fVsync;
	uint64_t            fVsyncCount;
	uint64_t            fNextVsync;     /* absolute deadline of the next tick */
	uint64_t            fVsyncAbs;      /* tick period in absolute time units */
	uint64_t            fStatSwaps, fStatPresents, fStatPresentAbs;
	/* 0943: the 5 s frame statistics (fLock) */
	uint64_t            fStWin, fStLastSwap, fStLastShown, fStBlitqAbs;
	uint32_t            fStSwaps, fStShown, fStDropped, fStBlitqN, fStHistN;
	uint32_t            fStBucket[5];
	uint16_t            fStHist[SWEET_FB_HIST];

	static void vsyncFired(OSObject *owner, IOTimerEventSource *sender);
	static IOReturn resumeVsyncAction(OSObject *target, void *arg0, void *arg1, void *arg2, void *arg3);

public:
	uint64_t      fPhys;
	uint32_t      fWidth, fHeight, fRowBytes;
	uint32_t      fLogicalW, fLogicalH;     /* size reported to userland */
	uint32_t      fDotPitch;                /* ppi reported to IOMFB/MobileGestalt */
	int32_t       fOffX, fOffY;             /* logical origin of the panel */
	IOService    *fProvider;                /* DSP-09 C: /arm-io/disp0 for dynamic canvas-width/height */
	bool          applyCanvasSize(uint32_t w, uint32_t h, const char *who); /* DSP-09 C */
	uint32_t      fCornerRadius;    /* panel pixels; boot-arg sweetfb_corner_radius */
	uint32_t      fCornerExt;       /* rows/columns a corner covers */
	uint8_t      *fCornerCov;       /* fCornerExt^2 coverage, top-left corner (CPU copy) */
	uintptr_t     fPixels;          /* kernel mapping of the panel memory */
	IOMemoryMap  *fMap;
	SweetSurface *fSurface;         /* the panel memory as an IOSurface */
	IOLock       *fLock;            /* swaps and client list */
	OSArray      *fClients;
	uint32_t      fSwapID;
	bool          fConsolePaused;
	uint8_t       fPending[SWEET_FB_SWAP_REC_SIZE];     /* latest swap, not yet shown */
	bool          fDirty;
	bool          fPendingValid;  /* DSP-17: fPending holds a fresh non-scanout swap */
	uint32_t      fFlushTicks;    /* vsync ticks between panel copies */
	bool          fPowerOff;      /* RequestPowerChange(0) */
	bool          fVsyncPaused;   /* 1299: paused after fade-out while fPowerOff */
	void          resumeVsync(void);
	bool          fVsyncIdle;     /* 1310: stopped while on, idle (kern.sweet_wake_opt 0x4); with the fLock */
	uint64_t      fVidleKickAbs;  /* 1310: last restart (an idle period counts from the later of it and the last swap) */
	static IOReturn vidleResumeAction(OSObject *target, void *arg0, void *arg1, void *arg2, void *arg3);
	void          vidleKick(void);        /* 1310: restart the ticks if fVsyncIdle (without the fLock held) */
	bool          fWantGPU;       /* sweetgpu=1 boot-arg parsed at start */
	bool          fGPU;           /* panel switched to the GPU's stride; frames scaled to fit */
	uint32_t      fFadeStep;      /* fade-out steps done while off */
	bool          fPresentReq;    /* 0149: vsync asked the present thread for the latest frame */
	bool          fPresentThread; /* 0149: the present thread runs (else: present on the vsync tick) */
	uint8_t      *fPresentRec;    /* 0149: the present thread's copy of the swap record */
	uint64_t      fPendingAbs;    /* 0943: when fPending was swapped */
	uint64_t      fPresentRecAbs; /* 0943: ... and fPresentRec */
	uint32_t      fHz;            /* 0943: panel refresh, 60 or 90 */
	IOLock       *fDsiLock;       /* 0943: one DSI command at a time (brightness, refresh rate) */
	struct { const void *s; uint32_t id, seed; } fSeen[8];  /* 0943: surfaces' seeds at their last present */
	uint32_t      fSeenNext;
	void          publishModes(void);
	void          publishSourceLimits(void);     /* 0990 */
	void          publishScalingLimits(bool on); /* DSP-05 */
	bool          setHz(uint32_t hz, bool tc);
	bool          dsiSend(const uint8_t *pkt, uint32_t size);
	bool          cpuWrote(SweetSurface *s);
	void          statShown(uint64_t swapAbs);
	void          statLine(uint64_t now);
	void          fbCmd(const char *s, const char *end);
	void          mdpCmd(const char *s, const char *end);    /* 0948: p mdp ... */
	/* 0946 */
	uint64_t      fPresentingAbs;         /* SwapEnd of the frame being presented */
	struct { uint64_t abs; uint32_t fence; } fSwapFence[4];      /* 0949: GPU fence submitted at each SwapEnd */
	uint32_t      fSwapFenceNext;
	uint64_t      fStWaitAbs;             /* 0949: CPU present waits for the GPU (fLock) */
	uint32_t      fStWaitN, fStWaitLate;
	uint64_t      fStVisAbs, fStCpuAbs;   /* SwapEnd -> panel-visible, CPU copy time (fLock) */
	uint32_t      fStVisN, fStCpuN;
	uintptr_t     fCpuDst;                /* copyRow's target while the CPU presents (0: fPixels) */
	uint32_t     *fCpuRow;                /* one panel row, built before it goes out */
	uint32_t     *fCpuX;                  /* source column for each panel column */
	uint64_t      fCpuXKey;
	uint64_t      fCpuPa[2];
	IOMemoryMap  *fCpuMap[2];
	uint64_t      fFcEdge, fFcPeriod;     /* INTF1 frame counter: last edge seen, measured period */
	uint32_t      fFcFrame, fFcTicks, fFcMiss;
	bool          fFcCal, fFcDead;
	uint32_t      fFcEarlyUs;             /* 0995: the calibration tick's margin before the edge */
	uint64_t      fRefreshNs;             /* 0995: the period published as IOMFBDisplayRefresh */
	void          publishRefresh(uint64_t ns);
	void          vsyncCmd(const char *s, const char *end);
	int           vsyncLock(int on);             /* 1042 */
	void          vsyncLockLine(void);
	uint64_t      fPhasePeriodAbs;              /* 1049: the grid period of the last phased tick */
	uint64_t      vsyncPhaseNext(uint64_t now);
	void          vsyncPhaseLine(void);
	bool          presentCPU(const uint8_t *rec);
	uintptr_t     cpuBuffer(uint64_t pa);
	uintptr_t     cpuSource(SweetSurface *s);       /* 0978 */
	struct { IOMemoryDescriptor *md; IOMemoryMap *map; } fCpuSrc[4];
	uint32_t      fCpuSrcNext;
	void          phaseFrameCount(uint64_t now);
	/* 0944 (sweetfbx & 4): frames queued at SwapEnd for the present thread, ticks phased to the TE (fLock) */
	bool          fSwapQ;
	uint8_t      *fQ;             /* two swap records */
	uint64_t      fQAbs[2];
	uint32_t      fQHead, fQn;
	uint64_t      fQRetry;        /* a put-off present is tried again from then on */
	uint32_t      fTeFrame, fTeStale, fTeLogs;
	void          phaseTick(uint64_t now);
	bool          queueSwap(const uint8_t *rec, uint64_t now);
	/* 0977 (sweetpace & 1): a tick that comes while CA is still drawing goes at that frame's SwapEnd (fLock) */
	bool          fPaceSwapped;           /* a SwapEnd since the last vsync notification */
	bool          fPaceOwed;              /* a tick held for the SwapEnd of the frame in flight */
	uint64_t      fPaceOwedCount;
	uint32_t      fPaceHeld, fPaceAtSwap, fPaceLapsed;
	uint64_t      fPaceAheadAbs;          /* at-swap ticks: sum of (next tick - delivery) */
	bool          vsyncOn(void);
	void          sendVsync(uint64_t count, uint64_t now);
	void          swapDone(uint64_t now, uint32_t where);     /* 0987 (fLock) */
	IOReturn      erPoll(uint32_t id);                        /* 1035: SwapWait poll with early retire */
	/* 0983 (fLock) */
	IOTimerEventSource *fPaceTimer;       /* mode 3: the notification at last + MIN */
	bool          fPaceArmed;
	uint64_t      fPaceLastAbs;           /* the last notification sent */
	uint64_t      fVsyncContLogged;       /* PWR-12: the continuous - absolute offset last logged */
	uint32_t      fPaceEarly, fPaceSkipped, fPaceGated, fPaceDog;
	static void   paceFired(OSObject *owner, IOTimerEventSource *sender);
	bool          paceGate(void);
	uint64_t      paceMinAbs(void);

	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void addClient(IOMobileFramebufferUserClient *client);
	void removeClient(IOMobileFramebufferUserClient *client);
	void swap(const uint8_t *rec);
	void present(const uint8_t *rec);
	void presentInner(const uint8_t *rec);       /* 1260 */
	bool presentGPULayers(const uint8_t *rec, uint32_t mask);    /* 1262 */
	void presentLayoutLog(const uint8_t *rec);   /* 1260 */
	uint32_t fPresentOut;   /* 1260: SWEET_PO_* of the last present */
	bool presentShown(void) { return fPresentOut == SWEET_PO_DRAWN || !sweet_present_honest; }   /* 1260 */
	bool presentGPU(const uint8_t *rec);
	bool fPresentBusy;	/* 0158: the last present was put off (GPU busy): show fPending on the next tick */
	/* DSP-07 B.2: lazy BGRA staging buffers for NV12 ('420v'/'420f') fallback in presentGPULayers */
	IOBufferMemoryDescriptor *fYuvStage[SWEET_FB_LAYERS];
	uint64_t      fYuvStageKey[SWEET_FB_LAYERS];
	uint32_t      fYuvStageCap[SWEET_FB_LAYERS];
	bool          fYuvStagePrep[SWEET_FB_LAYERS];
	uint32_t     *fYuvX;
	bool          stageYuvLayer(uint32_t idx, SweetSurface *s, uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh,
	    uint32_t dx, uint32_t dy, uint32_t dw, uint32_t dh, bool fullPanel,
	    IOBufferMemoryDescriptor **outMd, uint64_t *outKey, uint32_t *outPitch, uint32_t *outW, uint32_t *outH,
	    uintptr_t *outKva);
	/* 0906: panel brightness (DCS 0x51 over DSI0), on its own thread: a DSI command waits for a gap
	 * between the frames autorefresh sends, and CoreBrightness must not stall on it (as topaz 0107) */
	volatile uint8_t  *fDsi;
	volatile uint32_t *fBlPkt;
	IOLock        *fBlLock;
	uint32_t       fBlWant, fBlHave;        /* panel DBV; fBlHave 0 = not sent yet */
	uint32_t       fBlFails;
	bool           fBlReq;
	bool           fBlSvc;          /* 1099: AppleARMBacklight published (sweetbl=1) */
	bool           fSlpWant, fSlpHave;      /* 1186: panel blanked (DCS 0x28) for display off: wanted / sent */
	bool           fSlpBlanked;             /* DSP-17: DCS 0x28 + 0x51 0 sent for current sleep cycle */
	bool           fSlpSlpInOk;             /* DSP-17: sweet_scan_leave finished; safe to pause autorefresh + DCS 0x10 */
	bool           fSlpInHave;              /* 1624: panel in DCS 0x10 Sleep In + MDP autorefresh paused */
	uint32_t       fSlpAutoRef;             /* 1624: saved INTF_TEAR_AUTOREFRESH value */
	volatile bool  fWakeWaitFrame;          /* DSP-17: hold DCS 0x29 on wake until first fresh frame latches */
	bool           fWakeFrameLatched;       /* DSP-17: first post-wake frame has latched on MDP */
	uint64_t       fWakeFlipBase;           /* DSP-17: sweet_gpu_flip_count() at wake start */
	void           sleepBlank(bool off, bool waitFrame = false);
	void           sleepBlankWaitOff(void);
	void           sleepBlankAllowSlpIn(void);
	void           wakeFrameLatched(void);
	void           sleepBlankSend(bool off);
	bool           blStart(void);
	bool           dsiDcs(const uint8_t *payload, uint32_t len);
	void           blSet(uint32_t level);
	static void    blLoop(void *arg);
	IOReturn setProperties(OSObject *properties) APPLE_KEXT_OVERRIDE;
	using IOMobileFramebuffer::copyProperty;
	OSPtr<OSObject> copyProperty(const char *aKey) const APPLE_KEXT_OVERRIDE;      /* 1099: kern.sweet_bl_trace */
	bool serializeProperties(OSSerialize *s) const APPLE_KEXT_OVERRIDE;            /* 1099 */
	void copyRow(uint32_t x, uint32_t y, const uint32_t *src, uint32_t n);
	static void presentLoop(void *arg);
};

OSDefineMetaClassAndStructors(AppleCLCD, IOMobileFramebuffer);

/* 0976: the direct scanout (below) */
static uint32_t get32(const uint8_t *p, uint32_t off);      /* 0994: the trace reads swap ids before its definition */
static bool sweet_scan_live(void);
static void sweet_scan_wake_locked(AppleCLCD *fb);
static bool sweet_scan_swap(AppleCLCD *fb, const uint8_t *rec, uint64_t now, uint32_t fence);
static void sweet_scan_wait(AppleCLCD *fb, uint32_t id);
static IOReturn sweet_scan_poll(AppleCLCD *fb, uint32_t id);    /* 0996 */
static void sweet_scan_set(AppleCLCD *fb, bool on, const char *why);
static void sweet_wk_tick(AppleCLCD *fb, uint64_t now);        /* 1264 */
static void sweet_tt_tick(uint64_t now);        /* 1107 */
static void sweet_tt_swap(uint32_t id, uint64_t now);
static void sweet_tt_latch(uint32_t swapId, uint64_t now);
static void sweet_pt_begin(uint32_t id, uint64_t now);  /* 1113 */
static void sweet_pt_swap(uint32_t id, uint64_t now, uint32_t fence, uint32_t ahead);
static void sweet_pt_poll(uint64_t now);
static void sweet_pt_flip(uint32_t id, uint64_t now);
static void sweet_pt_latch(uint32_t id, uint64_t now, uint64_t per);
static void sweet_pt_line(void);
extern "C" uint32_t sweet_pace_trace;
static void sweet_pt_tick(uint64_t now, bool on);       /* 1114 */
static void sweet_pt_wait(IOReturn ret);

static AppleCLCD *sweet_fb_instance;    /* 0943: for the poke commands (p fc, p hz) */
static volatile bool sweet_scan_auto_armed;     /* 1046: sweetscanout=2 (default): direct on at the first slot swap */
static void sweet_scan_auto(AppleCLCD *fb, const uint8_t *rec);

class IOMobileFramebufferUserClient : public IOUserClient {
	OSDeclareDefaultStructors(IOMobileFramebufferUserClient);

public:
	AppleCLCD          *fFB;
	task_t              fTask;
	int                 fPid;           /* 0994: for the trace */
	mach_port_t         fPort;
	io_user_reference_t fFunc[SWEET_FB_NOTIFY_TYPES];
	io_user_reference_t fRefcon[SWEET_FB_NOTIFY_TYPES];

	bool initWithTask(task_t owningTask, void *securityID, UInt32 type) APPLE_KEXT_OVERRIDE;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	IOReturn registerNotificationPort(mach_port_t port, UInt32 type,
	    io_user_reference_t refCon) APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target,
	    void *reference) APPLE_KEXT_OVERRIDE;
	void notify(uint32_t type, const uint64_t *values, uint32_t count);
};

OSDefineMetaClassAndStructors(IOMobileFramebufferUserClient, IOUserClient);

/*
 * ---- 0906: panel brightness (redfin: Samsung S6E3HC2, command mode) ----
 *
 * The panel's DCS 0x51 takes a 10-bit level, MSB first (dsi-panel-s6e3hc2-dvt-dsc-1080p-cmd.dtsi:
 * bl_ctrl_dcs, min 0x4, max 0x3ff, high byte offset 8). It goes out as one DCS long write through
 * DSI0's command DMA (DSI ctrl v2.4 at 0x0ae94000, as topaz 0104 on SM6225): the packet sits in the
 * last MB of the cont_splash_region (0xa2200000), memory the display engine already reads through
 * ABL's mapping. The DMA is triggered once the MDP stream is idle between two autorefresh frames.
 * Three failures in a row (no CMD_DMA_DONE) turn it off for the boot. Boot-arg sweetbl_dcs=0: off.
 *
 * CoreBrightness sets IOMFBBrightnessLevel (nits, 16.16) on the framebuffer, and with an
 * AppleARMBacklight service (backlight-control) also "brightness" in IODisplayParameters units
 * (0..1023 here). The service is opt-in (sweetbl=1): with it CoreBrightness also runs digital dimming
 * over every frame, which the CPU renderer could not afford on topaz (<1 fps); with the GPU it is fine.
 */
#define SWEET_BL_DSI0_PA        0x0ae94000ULL
#define SWEET_BL_PKT_PA         0xa2200000ULL
#define SWEET_BL_MIN            0x4u
#define SWEET_BL_MAX            0x3ffu
#define SWEET_BL_MAX_NITS       500u    /* IOMFBBrightnessLevel that maps to SWEET_BL_MAX */

/*
 * redfin 1099: the cold-boot brightness bug (after every cold boot CoreBrightness sets the backlight to 1 of 1023 and
 * ignores the slider; after a backboardd restart it works). Two sysctls, boot-args sweetbltrace= / sweetblfix=.
 *
 * kern.sweet_bl_trace (default 3): "SWEET BLT:" lines, rate-limited (20 a second, bursts of 60; the number dropped
 * is printed with the next line), with the calling process:
 *   bit 0  user-space property reads (IORegistryEntryCreateCFProperty / SearchCFProperty / all properties) and
 *          writes (IORegistryEntrySetCFProperties) of AppleARMBacklight and AppleCLCD, key and value;
 *   bit 1  every IOMobileFramebuffer user-client call except the swap path (selectors 4, 5, 6, 77).
 * kern.sweet_bl_fix (default 7):
 *   bit 0  with AppleARMBacklight published, IOMFBBrightnessLevel is CoreBrightness's display brightness *factor*
 *          (16.16, 0..1.0: -[CBCAManager displayBrightnessPropertyHandler:] divides it by 65536; klogs show exactly
 *          0.00 at display off and 1.00 at display on, together with the ALS's IOHIDBacklightLevel 0x10000), not
 *          nits. 0906 drove the panel from it, so every display on/off put DBV 0x4/0x6 over the backlight's level
 *          (after a backboardd restart: 629 -> 0x275, then 0x4, then 0x6 within 0.4 s). Now it is only stored.
 *   bit 1  AppleCLCD starts with IOMFBBrightnessLevel 1.0 (a lit display's factor) instead of 250 nits when the
 *          backlight service is published, the value it has after a backboardd restart.
 *   bit 2  the ALS sends a neutral 100 lux sample at its client's ReportInterval until sensd's first sample
 *          (SweetHID.cpp), so CoreBrightness starts with ALS samples flowing, as after a backboardd restart.
 *   bit 3  publish backlight-calibration-parameters (500/155/2 nits).
 *   bit 4  fast wake & initial ALS delivery (<250 ms FirstALSSampleTimeout) in SweetHIDALS.
 *   bit 5  True Tone color ALS (crgb, ALSSensorType=8, XYZHIDEvent) + AppleARMBacklight truetone-* props.
 */
extern "C" {
uint32_t sweet_bl_trace = 3;
uint32_t sweet_bl_fix = 59;     /* 1 + 2 + 8 + 16 (wake cached ALS) + 32 (True Tone); bit 4 keep-alive off */
uint32_t sweet_bl_nits = 1;     /* 1520 (SEN-01): new-backlight-architecture + brightness-nits writes */
}
static IOSimpleLock *sweet_blt_lock;
static uint64_t sweet_blt_refill;
static uint32_t sweet_blt_tokens, sweet_blt_dropped;

static bool
sweet_blt_take(uint32_t *dropped)
{
	if (sweet_blt_lock == NULL) {
		return false;
	}
	uint64_t now = mach_absolute_time(), ns;
	IOSimpleLockLock(sweet_blt_lock);
	absolutetime_to_nanoseconds(now - sweet_blt_refill, &ns);
	uint64_t add = ns / 50000000ULL;        /* one line per 50 ms */
	if (add != 0) {
		sweet_blt_tokens = (uint32_t)(sweet_blt_tokens + add > 60 ? 60 : sweet_blt_tokens + add);
		sweet_blt_refill = now;
	}
	bool ok = sweet_blt_tokens != 0;
	if (ok) {
		sweet_blt_tokens--;
		*dropped = sweet_blt_dropped;
		sweet_blt_dropped = 0;
	} else {
		sweet_blt_dropped++;
	}
	IOSimpleLockUnlock(sweet_blt_lock);
	return ok;
}

static void
sweet_blt_fmt(const OSObject *co, char *buf, size_t len)
{
	OSObject *o = const_cast<OSObject *>(co);
	OSNumber *n;
	OSBoolean *b;
	OSString *str;
	OSData *d;
	OSDictionary *dict;
	if (o == NULL) {
		strlcpy(buf, "ABSENT", len);
	} else if ((n = OSDynamicCast(OSNumber, o)) != NULL) {
		snprintf(buf, len, "%llu (%#llx)", n->unsigned64BitValue(), n->unsigned64BitValue());
	} else if ((b = OSDynamicCast(OSBoolean, o)) != NULL) {
		strlcpy(buf, b->isTrue() ? "true" : "false", len);
	} else if ((str = OSDynamicCast(OSString, o)) != NULL) {
		snprintf(buf, len, "\"%.60s\"", str->getCStringNoCopy());
	} else if ((d = OSDynamicCast(OSData, o)) != NULL) {
		snprintf(buf, len, "<data %u bytes>", d->getLength());
	} else if ((dict = OSDynamicCast(OSDictionary, o)) != NULL) {
		OSDictionary *br = OSDynamicCast(OSDictionary, dict->getObject("brightness"));
		OSNumber *v = br ? OSDynamicCast(OSNumber, br->getObject("value")) : NULL;
		if (v != NULL) {
			snprintf(buf, len, "{%u keys, brightness.value %u}", dict->getCount(), v->unsigned32BitValue());
		} else {
			/* GPU-23: name the keys and their numbers (CoreBrightness's DisplayBrightness during an EDR ramp) */
			size_t at = (size_t)snprintf(buf, len, "{%u keys:", dict->getCount());
			OSCollectionIterator *it = OSCollectionIterator::withCollection(dict);
			while (it != NULL && at + 2 < len) {
				OSSymbol *k = OSDynamicCast(OSSymbol, it->getNextObject());
				if (k == NULL) {
					break;
				}
				OSNumber *kn = OSDynamicCast(OSNumber, dict->getObject(k));
				OSDictionary *kd = OSDynamicCast(OSDictionary, dict->getObject(k));
				OSNumber *kv = kd ? OSDynamicCast(OSNumber, kd->getObject("value")) : NULL;
				if (kn != NULL) {
					at += (size_t)snprintf(buf + at, len - at, " %s=%#llx", k->getCStringNoCopy(), kn->unsigned64BitValue());
				} else if (kv != NULL) {
					at += (size_t)snprintf(buf + at, len - at, " %s.value=%#llx", k->getCStringNoCopy(), kv->unsigned64BitValue());
				} else {
					at += (size_t)snprintf(buf + at, len - at, " %s", k->getCStringNoCopy());
				}
			}
			if (it != NULL) {
				it->release();
			}
			if (at + 2 < len) {
				strlcat(buf, "}", len);
			}
		}
	} else {
		snprintf(buf, len, "<%s>", o->getMetaClass()->getClassName());
	}
}

/*
 * 1100: reads are logged once per (process, service, key, present/absent) instead of rate-limited (1099's
 * limiter dropped the 72 lines that mattered at a cold boot); writes are always logged.
 */
static uint32_t sweet_blt_seen[1024];
static uint32_t sweet_blt_nseen;

static bool
sweet_blt_first(int pid, const char *svc, const char *key, bool found)
{
	uint32_t h = 2166136261u;
	for (const char *q = svc; *q; q++) {
		h = (h ^ (uint8_t)*q) * 16777619u;
	}
	for (const char *q = key; *q; q++) {
		h = (h ^ (uint8_t)*q) * 16777619u;
	}
	h = (h ^ (uint32_t)pid) * 16777619u;
	h = (h ^ (found ? 1u : 2u)) * 16777619u;
	h |= 1;
	if (sweet_blt_lock == NULL) {
		return false;
	}
	bool first = true;
	IOSimpleLockLock(sweet_blt_lock);
	for (uint32_t i = 0; i < sweet_blt_nseen; i++) {
		if (sweet_blt_seen[i] == h) {
			first = false;
			break;
		}
	}
	if (first && sweet_blt_nseen < sizeof(sweet_blt_seen) / sizeof(sweet_blt_seen[0])) {
		sweet_blt_seen[sweet_blt_nseen++] = h;
	} else if (first) {
		first = false;  /* table full: no more read lines */
	}
	IOSimpleLockUnlock(sweet_blt_lock);
	return first;
}

/* what: "read", "write", "read-all"; user-space callers only */
static void
sweet_blt_prop(const char *svc, const char *what, const char *key, const OSObject *value)
{
	if (!(sweet_bl_trace & 1)) {
		return;
	}
	int pid = proc_selfpid();
	uint32_t dropped = 0;
	if (pid <= 0) {
		return;
	}
	if (what[0] == 'r' && !sweet_blt_first(pid, svc, key, value != NULL || what[4] == '-')) {
		return;         /* 1100: reads once each */
	}
	char name[32], v[240];
	proc_selfname(name, sizeof(name));
	sweet_blt_fmt(value, v, sizeof(v));
	if (dropped != 0) {
		IOLog("SWEET BLT: (%u lines dropped by the rate limit)\n", dropped);
	}
	bool all = strcmp(what, "read-all") == 0;
	IOLog("SWEET BLT: %s[%d] %s %s %s%s%s\n", name, pid, what, svc, key, all ? "" : " = ", all ? "" : v);
}

static void
sweet_blt_props(const char *svc, OSObject *properties)
{
	OSDictionary *d = OSDynamicCast(OSDictionary, properties);
	if (!(sweet_bl_trace & 1) || d == NULL) {
		return;
	}
	OSCollectionIterator *it = OSCollectionIterator::withCollection(d);
	if (it == NULL) {
		return;
	}
	while (OSSymbol *k = OSDynamicCast(OSSymbol, it->getNextObject())) {
		sweet_blt_prop(svc, "write", k->getCStringNoCopy(), d->getObject(k));
	}
	it->release();
}

#define DSI_CTRL                0x004
#define DSI_STATUS0             0x008   /* bit 2: CMD_MODE_MDP_BUSY */
#define DSI_CMD_DMA_CTRL        0x03c   /* bit 26: low power */
#define DSI_DMA_CMD_OFFSET      0x048
#define DSI_DMA_CMD_LENGTH      0x04c
#define DSI_TRIG_CTRL           0x084   /* bits 2:0: DMA trigger, 4 = software */
#define DSI_DMA_SW_TRIGGER      0x090
#define DSI_INT_CTRL            0x110   /* bit 0: CMD_DMA_DONE (write 1 clears) */

extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);

static inline uint32_t
dsi_rd(volatile uint8_t *b, uint32_t o)
{
	sweet_mmio_enter("dsi_rd", SWEET_BL_DSI0_PA + o);
	uint32_t v = *(volatile uint32_t *)(b + o);
	sweet_mmio_exit();
	return v;
}

static inline void
dsi_wr(volatile uint8_t *b, uint32_t o, uint32_t v)
{
	sweet_mmio_enter("dsi_wr", SWEET_BL_DSI0_PA + o);
	__asm__ volatile ("dsb sy" ::: "memory");
	*(volatile uint32_t *)(b + o) = v;
	__asm__ volatile ("dsb sy" ::: "memory");
	sweet_mmio_exit();
}

bool
AppleCLCD::dsiDcs(const uint8_t *payload, uint32_t len)
{
	if (fDsi == NULL || fBlPkt == NULL || len == 0 || len > 28) {
		return false;
	}
	/* DCS long write (0x39): word count, type, flags last | long; payload padded with 0xff */
	uint8_t pkt[32];
	memset(pkt, 0xff, sizeof(pkt));
	pkt[0] = (uint8_t)len;
	pkt[1] = 0;
	pkt[2] = 0x39;
	pkt[3] = 0xc0;
	memcpy(pkt + 4, payload, len);
	return dsiSend(pkt, (4 + len + 3) & ~3u);
}

/*
 * 0943: one packet (4-byte header [+ payload], a multiple of 4 bytes) through the command DMA, between two
 * autorefresh frames. One at a time: brightness (blLoop) and the refresh rate (setHz) share it.
 */
bool
AppleCLCD::dsiSend(const uint8_t *pkt, uint32_t size)
{
	if (fDsi == NULL || fBlPkt == NULL || size < 4 || size > 32 || (size & 3)) {
		return false;
	}
	if (fDsiLock != NULL) {
		IOLockLock(fDsiLock);
	}
	for (uint32_t i = 0; i < size / 4; i++) {
		uint32_t w;
		memcpy(&w, pkt + 4 * i, 4);
		fBlPkt[i] = w;
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	uint32_t ctrl = dsi_rd(fDsi, DSI_CTRL), trig = dsi_rd(fDsi, DSI_TRIG_CTRL), dma = dsi_rd(fDsi, DSI_CMD_DMA_CTRL);
	if ((trig & 7) != 4) {
		dsi_wr(fDsi, DSI_TRIG_CTRL, (trig & ~7u) | 4);
	}
	dsi_wr(fDsi, DSI_CTRL, ctrl | 4 | 1);                   /* CMD_MODE_EN | DSI_EN (both on already) */
	dsi_wr(fDsi, DSI_INT_CTRL, dsi_rd(fDsi, DSI_INT_CTRL) | 1);
	dsi_wr(fDsi, DSI_DMA_CMD_OFFSET, (uint32_t)SWEET_BL_PKT_PA);
	dsi_wr(fDsi, DSI_DMA_CMD_LENGTH, size);
	dsi_wr(fDsi, DSI_CMD_DMA_CTRL, dma & ~(1u << 26));      /* high speed */
	for (int i = 0; i < 200 && (dsi_rd(fDsi, DSI_STATUS0) & 4); i++) {
		IODelay(100);                                   /* between two frames */
	}
	dsi_wr(fDsi, DSI_DMA_SW_TRIGGER, 1);
	bool done = false;
	for (int i = 0; i < 50 && !done; i++) {
		done = (dsi_rd(fDsi, DSI_INT_CTRL) & 1) != 0;
		if (!done) {
			IODelay(1000);
		}
	}
	dsi_wr(fDsi, DSI_INT_CTRL, dsi_rd(fDsi, DSI_INT_CTRL) | 1);
	dsi_wr(fDsi, DSI_CMD_DMA_CTRL, dma);
	dsi_wr(fDsi, DSI_CTRL, ctrl);
	if ((trig & 7) != 4) {
		dsi_wr(fDsi, DSI_TRIG_CTRL, trig);
	}
	if (fDsiLock != NULL) {
		IOLockUnlock(fDsiLock);
	}
	return done;
}

/*
 * redfin 1186: kern.sweet_fb_sleep_blank (boot-arg sweetfbslp=N), default 0 = as before: at display off the panel
 * keeps its last level (DBV 0x4 after CoreBrightness's backlight 0) and shows the panel buffer (the stale boot frame).
 * 1: display off (RequestPowerChange 0, or p disp off) also blanks the panel on the brightness thread, with the
 * panel's own commands (dsi-panel-s6e3hc2-dvt-dsc-1080p-cmd: the off/lp1 sequences start with DCS 0x28 display off,
 * then 10 ms; post-nolp ends with DCS 0x29 display on): DCS 0x28, 10 ms, DCS 0x51 0x000. No sleep-in (0x10): the
 * panel stays out of sleep, so TE and the MDP's autorefresh keep running and nothing has to be re-initialised.
 * Brightness requests while blanked are only stored. Display on (always, whatever the sysctl says now): two frames
 * for the redraw to reach the panel RAM, DCS 0x29, then the stored level (0x51). klog "SWEET FB sleep-blank on|off".
 */
extern "C" {
uint32_t sweet_fb_sleep_blank = 1;
}

/*
 * redfin 1264: kern.sweet_wakefix (boot-arg sweetwakefix=N, default 2). The "display hang after sleep/wake or a
 * backboardd restart" (kern.sweet_fb_frames stops, swipes not shown, backboardd idle; a second sleep + wake brings it
 * back) is the panel on while iOS's own display is off: `p disp on` (pa wake, 1162) turns the panel on whatever iOS
 * thinks, so with iOS asleep (its last RequestPowerChange was 0) the panel shows the last frame (or the faded black
 * buffer) and CA draws nothing until iOS itself wakes. Reproduced: iOS put to sleep by its power key, then p disp on:
 * frames +0 +0 on two swipes, backboardd idle; pa sleep + pa wake: frames again.
 * A second source, found with r74wake: a touch within ~5 s of a backboardd restart (pa wake's up-swipe) leaves
 * SpringBoard running a 90 Hz display link and sending commits with nothing to draw: vsync notifications delivered
 * 270/270, backboardd's display thread wakes on each, no SwapEnd; touches ignored until a real power off/on. A
 * SpringBoard state, not the display path: no kernel change for it (pa wake should not touch until SpringBoard is up).
 * Bit 0 (1, opt-in: it can race a wake press already in flight, e.g. pa wake's retry): `p disp on` while iOS's own state is off: 1.5 s later, if iOS has not turned its display on meanwhile
 * (an in-flight wake) and the panel is still on, one power key press (60 ms, as 1235's wake press; not within 3 s of
 * the last) so iOS wakes and draws. iOS's state: the last RequestPowerChange (any client), unknown again once the
 * client that sent it closes (a backboardd restart) and before the first one (boot): no press while unknown.
 * Bit 1 (2): watch, klog only: "panel on while iOS's display is off" once per such period (after 3 s), and a stall
 * line (scanout / MDP / queue state) when 3+ swaps came in 1 s with no frame shown (a real display-engine stall).
 * p disp prints iOS's state too. 0 = as before 1264.
 */
extern "C" {
uint32_t sweet_wakefix = 2;
void sweet_hid_key(int key, int down);  /* hid/SweetHID.cpp */
}
static struct {
	IOLock        *lock;
	AppleCLCD     *fb;              /* retained while referenced here */
	int            ios;             /* iOS's own display: -1 unknown, 0 off, 1 on (the last RequestPowerChange) */
	int            iosPid;
	uint64_t       iosAbs;
	uint64_t       forcedAbs;       /* the last p disp on that found iOS's display off */
	uint64_t       pressAbs;
	uint32_t       presses, skipped, offOn, stalls;
	thread_call_t  tc;
} sweet_wk = { NULL, NULL, -1, 0, 0, 0, 0, 0, 0, 0, 0, NULL };

static void
sweet_wk_lock_enter(void)
{
	if (sweet_wk.lock == NULL) {
		IOLock *l = IOLockAlloc();
		if (l != NULL && !OSCompareAndSwapPtr(NULL, l, (void * volatile *)&sweet_wk.lock)) {
			IOLockFree(l);
		}
	}
	if (sweet_wk.lock != NULL) {
		IOLockLock(sweet_wk.lock);
	}
}

static void
sweet_wk_lock_exit(void)
{
	if (sweet_wk.lock != NULL) {
		IOLockUnlock(sweet_wk.lock);
	}
}

static uint32_t
sweet_wk_ms(uint64_t since)
{
	uint64_t ns;
	if (since == 0) {
		return 0xffffffffu;
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - since, &ns);
	return ns / NSEC_PER_MSEC > 0xffffffffull ? 0xffffffffu : (uint32_t)(ns / NSEC_PER_MSEC);
}

static const char *
sweet_wk_ios_name_locked(void)
{
	int s = sweet_wk.ios;
	return s < 0 ? "unknown" : s ? "on" : "off";
}

/* 1264: RequestPowerChange from pid: iOS's own display state */
static void
sweet_wk_ios(bool off, int pid)
{
	sweet_wk_lock_enter();
	sweet_wk.iosPid = pid;
	sweet_wk.iosAbs = mach_absolute_time();
	sweet_wk.ios = off ? 0 : 1;
	sweet_wk_lock_exit();
}

static void
sweet_wk_check(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	sweet_wk_lock_enter();
	AppleCLCD *fb = sweet_wk.fb;
	if (fb != NULL) {
		fb->retain();
	}
	sweet_wk_lock_exit();

	bool panelOff = true;
	if (fb != NULL) {
		IOLockLock(fb->fLock);
		panelOff = fb->fPowerOff;
		IOLockUnlock(fb->fLock);
		fb->release();
	}

	sweet_wk_lock_enter();
	const char *skip = NULL;
	if (!(sweet_wakefix & 1)) {
		skip = "kern.sweet_wakefix bit 0 off";
	} else if (sweet_wk.ios != 0 || sweet_wk.iosAbs > sweet_wk.forcedAbs) {
		skip = "iOS changed its display itself";
	} else if (panelOff) {
		skip = "the panel is off again";
	} else if (sweet_wk_ms(sweet_wk.pressAbs) < 3000) {
		skip = "pressed less than 3 s ago";
	}
	if (skip != NULL) {
		sweet_wk.skipped++;
		const char *ios_name = sweet_wk_ios_name_locked();
		sweet_wk_lock_exit();
		IOLog("SWEET FB: wakefix (1264): no power key (%s; iOS display %s)\n", skip, ios_name);
		return;
	}
	sweet_wk.pressAbs = mach_absolute_time();
	uint32_t presses = ++sweet_wk.presses;
	uint32_t ios_ms = sweet_wk_ms(sweet_wk.iosAbs);
	int ios_pid = sweet_wk.iosPid;
	sweet_wk_lock_exit();
	IOLog("SWEET FB: wakefix (1264): panel on (p disp on) with iOS's display off for %u ms (pid %d's RequestPowerChange 0):"
	    " power key so iOS wakes and draws (%u presses)\n", ios_ms, ios_pid, presses);
	sweet_hid_key(0, 1);
	IOSleep(60);
	sweet_hid_key(0, 0);
}

/* 1264: p disp on */
static void
sweet_wk_forced(AppleCLCD *fb)
{
	sweet_wk_lock_enter();
	if (!(sweet_wakefix & 1) || sweet_wk.ios != 0) {
		sweet_wk_lock_exit();
		return;
	}
	AppleCLCD *old_fb = NULL;
	if (fb != sweet_wk.fb) {
		old_fb = sweet_wk.fb;
		if (fb != NULL) {
			fb->retain();
		}
		sweet_wk.fb = fb;
	}
	if (sweet_wk.tc == NULL) {
		sweet_wk.tc = thread_call_allocate(sweet_wk_check, NULL);
	}
	if (sweet_wk.tc == NULL) {
		sweet_wk_lock_exit();
		OSSafeReleaseNULL(old_fb);
		return;
	}
	sweet_wk.forcedAbs = mach_absolute_time();
	uint64_t dl;
	clock_interval_to_deadline(1500, kMillisecondScale, &dl);
	thread_call_enter_delayed(sweet_wk.tc, dl);
	uint32_t ios_ms = sweet_wk_ms(sweet_wk.iosAbs);
	int ios_pid = sweet_wk.iosPid;
	sweet_wk_lock_exit();
	OSSafeReleaseNULL(old_fb);
	IOLog("SWEET FB: wakefix (1264): p disp on while iOS's display is off (%u ms, pid %d): power key in 1.5 s unless iOS wakes\n",
	    ios_ms, ios_pid);
}

void
AppleCLCD::sleepBlankSend(bool off)
{
	bool ok = true, ok2 = true, ok3 = true, did_slpin = false;
	uint32_t wakeWaitMs = 0;
	bool wakeGotFrame = false, wakeTimedOut = false;
	if (off) {
		const uint8_t dispoff[4] = { 0x28, 0x00, 0x05, 0x80 };     /* DCS short write, no parameter, last */
		ok = dsiSend(dispoff, sizeof(dispoff));
		IOSleep(10);                                    /* the dtsi's 10 ms after 0x28 */
		const uint8_t bl0[3] = { 0x51, 0x00, 0x00 };
		ok2 = dsiDcs(bl0, sizeof(bl0));
		fBlHave = 0;                                    /* the level goes out again at wake */
		IOLockLock(fBlLock);
		fSlpBlanked = true;
		fSlpHave = true;
		IOLockWakeup(fBlLock, &fSlpBlanked, false);
		if (sweet_fb_sleep_blank & 2u) {
			/* DSP-17: wait for sweet_scan_leave() to latch restore-dma0 before pausing autorefresh */
			uint64_t dl;
			clock_interval_to_deadline(80, kMillisecondScale, &dl);
			while (fSlpWant && !fSlpSlpInOk) {
				if (IOLockSleepDeadline(fBlLock, &fSlpSlpInOk, dl, THREAD_UNINT) == THREAD_TIMED_OUT) {
					break;
				}
			}
		}
		bool stillOff = fSlpWant;
		IOLockUnlock(fBlLock);
		if (stillOff && (sweet_fb_sleep_blank & 2u)) {
			uint32_t ar = sweet_mdp_rd(SWEET_INTF1 + INTF_TEAR_AUTOREFRESH);
			if (ar & (1u << 31)) {
				fSlpAutoRef = ar;
				sweet_mdp_wr(SWEET_INTF1 + INTF_TEAR_AUTOREFRESH, ar & ~(1u << 31));
			}
			for (int i = 0; i < 20 && (dsi_rd(fDsi, DSI_STATUS0) & 4u); i++) {
				IOSleep(1);
			}
			const uint8_t slpin[4] = { 0x10, 0x00, 0x05, 0x80 };
			ok3 = dsiSend(slpin, sizeof(slpin));
			IOSleep(120);                           /* tSLPIN */
			fSlpInHave = true;
			did_slpin = true;
		}
	} else {
		if (fSlpInHave) {
			did_slpin = true;
			const uint8_t slpout[4] = { 0x11, 0x00, 0x05, 0x80 };
			ok3 = dsiSend(slpout, sizeof(slpout));
			IOSleep(120);                           /* tSLPOUT */
			const uint8_t hzpkt[4] = { 0x53, (uint8_t)(fHz == 90 ? 0x38 : 0x28), 0x15, 0x80 };
			(void)dsiSend(hzpkt, sizeof(hzpkt));
			if (fSlpAutoRef & (1u << 31)) {
				sweet_mdp_wr(SWEET_INTF1 + INTF_TEAR_AUTOREFRESH, fSlpAutoRef);
			}
			fSlpInHave = false;
		}
		/*
		 * DSP-17: keep the panel blanked (DCS 0x28) until the first fresh post-wake frame has
		 * latched on MDP and finished transferring to panel GRAM (700 ms safety bound so the
		 * display can never stay stuck blanked if no swap arrives).
		 */
		uint64_t t0 = mach_absolute_time();
		IOLockLock(fBlLock);
		bool waited = fWakeWaitFrame;
		if (fWakeWaitFrame && !fWakeFrameLatched && !fSlpWant) {
			uint64_t dl;
			clock_interval_to_deadline(700, kMillisecondScale, &dl);
			while (fWakeWaitFrame && !fWakeFrameLatched && !fSlpWant) {
				if (IOLockSleepDeadline(fBlLock, &fWakeFrameLatched, dl, THREAD_UNINT) == THREAD_TIMED_OUT) {
					wakeTimedOut = true;
					break;
				}
			}
		}
		bool aborted = fSlpWant;
		wakeGotFrame = fWakeFrameLatched;
		fWakeWaitFrame = false;
		IOLockUnlock(fBlLock);
		uint64_t wns = 0;
		absolutetime_to_nanoseconds(mach_absolute_time() - t0, &wns);
		wakeWaitMs = (uint32_t)(wns / NSEC_PER_MSEC);
		if (aborted) {
			IOLog("SWEET FB sleep-blank wake aborted (re-locked after %u ms)\n", wakeWaitMs);
			return;
		}
		if (wakeGotFrame) {
			/* Wait for one INTF1 frame transfer so the fresh frame is settled in panel GRAM. */
			uint32_t fc0 = sweet_mdp_rd(SWEET_INTF1 + INTF_FRAME_COUNT);
			for (int i = 0; i < 25 && sweet_mdp_rd(SWEET_INTF1 + INTF_FRAME_COUNT) == fc0; i++) {
				IOSleep(1);
			}
			IOSleep(2);
		} else if (!waited) {
			IOSleep(34);                            /* p disp on: keep legacy 2-frame settle */
		}
		const uint8_t dispon[4] = { 0x29, 0x00, 0x05, 0x80 };
		ok = dsiSend(dispon, sizeof(dispon));
		fBlHave = 0;
		IOLockLock(fBlLock);
		fSlpBlanked = false;
		fSlpHave = false;
		IOLockUnlock(fBlLock);
	}
	IOLog("SWEET FB sleep-blank %s (1186/1624/DSP-17: DCS %#x %s%s%s; autoref %#x; level %#x %s%u ms)\n",
	    off ? "on" : "off", off ? 0x28 : 0x29,
	    ok ? "sent" : "NO DMA DONE",
	    off ? (ok2 ? ", 0x51 0 sent" : ", 0x51 0 NO DMA DONE") : "",
	    did_slpin ? (off ? (ok3 ? ", 0x10 sent" : ", 0x10 NO DMA DONE") : (ok3 ? ", 0x11 sent" : ", 0x11 NO DMA DONE")) : "",
	    sweet_mdp_rd(SWEET_INTF1 + INTF_TEAR_AUTOREFRESH), fBlWant,
	    off ? "stored, " : (wakeGotFrame ? "follows, frame latched in " : (wakeTimedOut ? "follows, frame TIMEOUT " : "follows, wait ")),
	    wakeWaitMs);
}

void
AppleCLCD::sleepBlank(bool off, bool waitFrame)
{
	if (fBlLock == NULL) {
		return;
	}
	bool want = off && (sweet_fb_sleep_blank & 1);
	IOLockLock(fBlLock);
	if (want) {
		fWakeWaitFrame = false;
		fWakeFrameLatched = false;
		if (!fSlpWant) {
			fSlpBlanked = false;
			fSlpSlpInOk = false;
		}
		fSlpWant = true;
		fBlReq = true;
		IOLockWakeup(fBlLock, &fBlReq, false);
		IOLockWakeup(fBlLock, &fWakeFrameLatched, false);
	} else {
		fSlpSlpInOk = true;
		if (fSlpWant || fSlpHave) {
			fWakeWaitFrame = waitFrame;
			fWakeFrameLatched = false;
			fWakeFlipBase = sweet_gpu_flip_count();
		}
		fSlpWant = false;
		fBlReq = true;
		IOLockWakeup(fBlLock, &fBlReq, false);
		IOLockWakeup(fBlLock, &fSlpSlpInOk, false);
	}
	IOLockUnlock(fBlLock);
}

void
AppleCLCD::sleepBlankWaitOff(void)
{
	if (fBlLock == NULL || !(sweet_fb_sleep_blank & 1)) {
		return;
	}
	IOLockLock(fBlLock);
	uint64_t dl;
	clock_interval_to_deadline(80, kMillisecondScale, &dl);
	while (fSlpWant && !fSlpBlanked && fBlFails < 3) {
		if (IOLockSleepDeadline(fBlLock, &fSlpBlanked, dl, THREAD_UNINT) == THREAD_TIMED_OUT) {
			break;
		}
	}
	IOLockUnlock(fBlLock);
}

void
AppleCLCD::sleepBlankAllowSlpIn(void)
{
	if (fBlLock == NULL) {
		return;
	}
	IOLockLock(fBlLock);
	fSlpSlpInOk = true;
	IOLockWakeup(fBlLock, &fSlpSlpInOk, false);
	IOLockUnlock(fBlLock);
}

void
AppleCLCD::wakeFrameLatched(void)
{
	if (!fWakeWaitFrame || fBlLock == NULL) {
		return;
	}
	IOLockLock(fBlLock);
	if (fWakeWaitFrame && !fWakeFrameLatched) {
		fWakeFrameLatched = true;
		IOLockWakeup(fBlLock, &fWakeFrameLatched, false);
	}
	IOLockUnlock(fBlLock);
}

void
AppleCLCD::blLoop(void *arg)
{
	AppleCLCD *fb = (AppleCLCD *)arg;
	for (;;) {
		IOLockLock(fb->fBlLock);
		while (!fb->fBlReq && fb->fSlpWant == fb->fSlpHave) {
			IOLockSleep(fb->fBlLock, &fb->fBlReq, THREAD_UNINT);
		}
		fb->fBlReq = false;
		uint32_t want = fb->fBlWant;
		bool slp = fb->fSlpWant;        /* 1186 */
		IOLockUnlock(fb->fBlLock);
		if (slp != fb->fSlpHave && fb->fBlFails < 3) {
			fb->sleepBlankSend(slp);
			IOLockLock(fb->fBlLock);
			want = fb->fBlWant;
			bool stillSlp = fb->fSlpHave;
			bool slpChanged = (fb->fSlpWant != fb->fSlpHave);
			IOLockUnlock(fb->fBlLock);
			if (slpChanged || stillSlp) {
				continue;
			}
		}
		if (fb->fSlpHave || want == fb->fBlHave || fb->fBlFails >= 3) {
			continue;               /* 1186: blanked: the level is only stored */
		}
		uint8_t cmd[3] = { 0x51, (uint8_t)(want >> 8), (uint8_t)want };
		bool ok = fb->dsiDcs(cmd, sizeof(cmd));
		static uint32_t logs;
		if (logs++ < 12 || !ok) {
			IOLog("SWEET BL: panel level %#x %s (dsi ctrl %#x status %#x)\n", want, ok ? "set" : "NO DMA DONE",
			    dsi_rd(fb->fDsi, DSI_CTRL), dsi_rd(fb->fDsi, DSI_STATUS0));
		}
		if (ok) {
			fb->fBlHave = want;
			fb->fBlFails = 0;
		} else if (++fb->fBlFails >= 3) {
			IOLog("SWEET BL: three DSI commands without CMD_DMA_DONE: brightness off for this boot\n");
		}
		/* DSP-17: interruptible frame pacing so sleep/wake DCS 0x28/0x29 never stalls behind a 16 ms delay */
		IOLockLock(fb->fBlLock);
		if (fb->fSlpWant == fb->fSlpHave) {
			uint64_t dl;
			clock_interval_to_deadline(fb->fHz == 90 ? 11 : 16, kMillisecondScale, &dl);
			while (fb->fSlpWant == fb->fSlpHave) {
				if (IOLockSleepDeadline(fb->fBlLock, &fb->fBlReq, dl, THREAD_UNINT) == THREAD_TIMED_OUT) {
					break;
				}
			}
		}
		IOLockUnlock(fb->fBlLock);
	}
}

void
AppleCLCD::blSet(uint32_t level)
{
	if (fBlLock == NULL) {
		return;
	}
	level = level < SWEET_BL_MIN ? SWEET_BL_MIN : level > SWEET_BL_MAX ? SWEET_BL_MAX : level;
	IOLockLock(fBlLock);
	fBlWant = level;
	fBlReq = true;
	IOLockWakeup(fBlLock, &fBlReq, false);
	IOLockUnlock(fBlLock);
}

bool
AppleCLCD::blStart(void)
{
	uint32_t on = 1;
	PE_parse_boot_argn("sweetbl_dcs", &on, sizeof(on));
	if (!on) {
		return false;
	}
	fDsi = (volatile uint8_t *)ml_io_map(SWEET_BL_DSI0_PA, 0x1000);
	fBlPkt = (volatile uint32_t *)ml_io_map(SWEET_BL_PKT_PA, 0x1000);
	fBlLock = IOLockAlloc();
	if (fDsi == NULL || fBlPkt == NULL || fBlLock == NULL || IOCreateThread(&AppleCLCD::blLoop, this) == NULL) {
		IOLog("SWEET BL: setup failed\n");
		fBlLock = NULL;
		return false;
	}
	PE_parse_boot_argn("sweetfbslp", &sweet_fb_sleep_blank, sizeof(sweet_fb_sleep_blank));        /* 1186 */
	IOLog("SWEET BL: DSI0 ctrl %#x status %#x trig %#x: brightness via DCS 0x51\n", dsi_rd(fDsi, DSI_CTRL),
	    dsi_rd(fDsi, DSI_STATUS0), dsi_rd(fDsi, DSI_TRIG_CTRL));
	setProperty("IOMFBBrightnessLevel", (unsigned long long)(250u << 16), 32);
	return true;
}

/* CoreBrightness: IOMFBBrightnessLevel, nits as 16.16 */
IOReturn
AppleCLCD::setProperties(OSObject *properties)
{
	OSDictionary *d = OSDynamicCast(OSDictionary, properties);
	OSNumber *n = d ? OSDynamicCast(OSNumber, d->getObject("IOMFBBrightnessLevel")) : NULL;
	sweet_blt_props("AppleCLCD", properties);       /* 1099 */
	if (n == NULL || fBlLock == NULL) {
		return kIOReturnUnsupported;
	}
	uint64_t v = n->unsigned64BitValue();
	setProperty("IOMFBBrightnessLevel", v, 32);
	if ((sweet_bl_fix & 1) && fBlSvc) {
		/* 1099: CoreBrightness's brightness factor (0..1.0), not nits: the panel follows AppleARMBacklight */
		static uint64_t last = ~0ULL;
		if (v != last) {
			char name[32];
			proc_selfname(name, sizeof(name));
			IOLog("SWEET BL: %s sets IOMFBBrightnessLevel %llu.%02llu (1099: a factor, panel unchanged)\n", name,
			    v >> 16, ((v & 0xffff) * 100) >> 16);
			last = v;
		}
		return kIOReturnSuccess;
	}
	static uint32_t logs;
	if (logs++ < 8) {
		char name[32];
		proc_selfname(name, sizeof(name));
		IOLog("SWEET BL: %s sets IOMFBBrightnessLevel %llu.%02llu nits\n", name, v >> 16, ((v & 0xffff) * 100) >> 16);
	}
	blSet(SWEET_BL_MIN + (uint32_t)((v * (SWEET_BL_MAX - SWEET_BL_MIN)) / ((uint64_t)SWEET_BL_MAX_NITS << 16)));
	return kIOReturnSuccess;
}

/* For CoreBrightness: the service with backlight-control = true (ios-sailfish 0168, topaz 0105). sweetbl=1. */
class AppleARMBacklight : public IOService {
	OSDeclareDefaultStructors(AppleARMBacklight);

public:
	AppleCLCD *fFB;
	bool fNitsDone;
	void publish(uint32_t level);
	void publishNits(uint32_t level);
	void publishCalibration(void);  /* 1100 */
	void publishTrueTone(void);     /* 1298 */
	IOReturn setProperties(OSObject *properties) APPLE_KEXT_OVERRIDE;
	using IOService::copyProperty;
	OSPtr<OSObject> copyProperty(const char *aKey) const APPLE_KEXT_OVERRIDE;      /* 1099: kern.sweet_bl_trace */
	bool serializeProperties(OSSerialize *s) const APPLE_KEXT_OVERRIDE;            /* 1099 */
};

OSDefineMetaClassAndStructors(AppleARMBacklight, IOService);

/* 1099: user-space reads of the brightness services (kern.sweet_bl_trace & 1) */
OSPtr<OSObject>
AppleARMBacklight::copyProperty(const char *aKey) const
{
	OSPtr<OSObject> obj = IOService::copyProperty(aKey);
	if (aKey != NULL) {
		sweet_blt_prop("AppleARMBacklight", "read", aKey, obj ? &*obj : NULL);
	}
	return obj;
}

bool
AppleARMBacklight::serializeProperties(OSSerialize *s) const
{
	sweet_blt_prop("AppleARMBacklight", "read-all", "(all properties)", NULL);
	return IOService::serializeProperties(s);
}

OSPtr<OSObject>
AppleCLCD::copyProperty(const char *aKey) const
{
	OSPtr<OSObject> obj = IOMobileFramebuffer::copyProperty(aKey);
	if (aKey != NULL) {
		sweet_blt_prop("AppleCLCD", "read", aKey, obj ? &*obj : NULL);
	}
	return obj;
}

bool
AppleCLCD::serializeProperties(OSSerialize *s) const
{
	sweet_blt_prop("AppleCLCD", "read-all", "(all properties)", NULL);
	return IOMobileFramebuffer::serializeProperties(s);
}

void
AppleARMBacklight::publish(uint32_t level)
{
	OSDictionary *b = OSDictionary::withCapacity(3);
	OSDictionary *p = OSDictionary::withCapacity(1);
	if (b != NULL && p != NULL) {
		OSNumber *n;
		n = OSNumber::withNumber(0ULL, 32); b->setObject("min", n); OSSafeReleaseNULL(n);
		n = OSNumber::withNumber(SWEET_BL_MAX, 32); b->setObject("max", n); OSSafeReleaseNULL(n);
		n = OSNumber::withNumber(level, 32); b->setObject("value", n); OSSafeReleaseNULL(n);
		p->setObject("brightness", b);
		setProperty("IODisplayParameters", p);
	}
	OSSafeReleaseNULL(b);
	OSSafeReleaseNULL(p);
	publishNits(level);
}

/*
 * redfin 0973: the panel's luminance in nits, under the names CoreBrightness's strings have (without them it
 * clamps its target to 1 nit and never updates the backlight: "systemShallUpdateBacklight=false"). The S6E3HC2
 * at its 500 nits <-> level 1023 (SWEET_BL_MAX_NITS), 2 nits the floor. Integer nits; boot-arg sweetnits=0: none.
 */
#define SWEET_BL_MIN_NITS       2u
void
AppleARMBacklight::publishNits(uint32_t level)
{
	static int on = -1;
	if (on < 0) {
		uint32_t v = 1;
		PE_parse_boot_argn("sweetnits", &v, sizeof(v));
		on = v != 0;
	}
	if (!on) {
		return;
	}
	uint32_t nits = level * SWEET_BL_MAX_NITS / SWEET_BL_MAX;
	nits = nits < SWEET_BL_MIN_NITS ? SWEET_BL_MIN_NITS : nits;
	if (!fNitsDone) {
		static const struct {
			const char *key;
			uint32_t value;
		} fixed[] = {
			{ "MinNits", SWEET_BL_MIN_NITS }, { "MaxNits", SWEET_BL_MAX_NITS }, { "MaxNitsPanel", SWEET_BL_MAX_NITS },
			{ "HardwareAccessibleMinNits", SWEET_BL_MIN_NITS }, { "HardwareAccessibleMaxNits", SWEET_BL_MAX_NITS },
			{ "user-accessible-max-nits", SWEET_BL_MAX_NITS }, { "digital-dimming-min-nits", SWEET_BL_MIN_NITS },
			{ "brightness-nits-cap", SWEET_BL_MAX_NITS },
			{ "DisplayPanelLuminanceMin", SWEET_BL_MIN_NITS }, { "DisplayPanelLuminanceMid", SWEET_BL_MAX_NITS / 2 },
			{ "DisplayPanelLuminanceMax", SWEET_BL_MAX_NITS },
			{ "DisplayProductLuminanceMin", SWEET_BL_MIN_NITS }, { "DisplayProductLuminanceMid", SWEET_BL_MAX_NITS / 2 },
			{ "DisplayProductLuminanceMax", SWEET_BL_MAX_NITS },
		};
		for (unsigned i = 0; i < sizeof(fixed) / sizeof(fixed[0]); i++) {
			setProperty(fixed[i].key, (unsigned long long)fixed[i].value, 32);
		}
		publishCalibration();   /* 1100 */
		fNitsDone = true;
		IOLog("SWEET BL: 0973 nits published: %u..%u nits (sweetnits=0: off)\n", SWEET_BL_MIN_NITS, SWEET_BL_MAX_NITS);
	}
	setProperty("brightness-nits", (unsigned long long)nits, 32);
}

/*
 * redfin 1100 (kern.sweet_bl_fix & 8 at boot, default on): the panel luminance CoreBrightness really reads.
 * CBDisplayModuleHIDiOS's Display init (CoreBrightness 0x1af0d8a2c..0x1af0d8c88) takes "backlight-calibration-
 * parameters" from the backlight service (IORegistryEntryCreateCFProperty, no search), a dictionary of numbers read
 * as float: lMaxProduct/lMidProduct/lMinProduct, lMaxPanel/lMidPanel/lMinPanel (nits), current-for-max/mid-backlight,
 * hardware-max-current-limit, milliAmps2NitsScaleFactor. Absent (as with 0973's keys, which it never reads), its panel
 * range stays at the defaults 0..1 nit: backboardd logs "End ramp: ... Lmin = 0.000000, Lmax = 1.000000", "Factor=1
 * ... maxPanel=1.000000 minPanel=0.000000", "Changing nitsCap to 1.000000". At a cold boot auto-brightness turns on
 * at the first ALS sample and ramps to its target clamped to that 1 nit ("Begin ramp: L_target=1.0000 Lmax=1.000000",
 * then backboardd "brightness change:0.000977517 reason:BrightnessSystemDidChange"): DBV 1 of 1023, and every slider
 * position maps to the same 1 nit. After a backboardd restart auto-brightness stays inactive and the slider's
 * DisplayBrightness goes straight to the backlight. D22AP's ADT /backlight has LmaxProduct 674, LmidProduct 155,
 * LminProduct 2 (16.16); here the S6E3HC2 at the 500 nits 0906/0973 assume, mid 155, min 2. The current keys are
 * left out (CoreBrightness keeps its defaults for them, as now).
 */
/*
 * 1101: 1100's dictionary crashed backboardd (NULL deref in CFNumberGetValue, lr = CoreBrightness 0x1af0d8aa4): the
 * Display init does CFNumberGetValue(CFDictionaryGetValue(dict, key), kCFNumberFloatType, &f) WITHOUT a NULL check
 * for nine keys, then divides each by 65536 (16.16 fixed point):
 *   current-for-max-backlight, current-for-mid-backlight, hardware-max-current-limit (mA),
 *   lMaxProduct, lMidProduct, lMinProduct, lMaxPanel, lMidPanel, lMinPanel (nits).
 * Only milliAmps2NitsScaleFactor is checked (left out). All nine are published, as 16.16 integers. Currents: 20 mA
 * at 500 nits, 6.2 mA at 155 (proportional), 25 mA hardware limit; non-zero so no division by zero.
 * kern.sweet_bl_fix & 8 is now live: writing the sysctl publishes or removes the dictionary (then restart
 * backboardd to make CoreBrightness read it again).
 */
static AppleARMBacklight *sweet_bl_service;    /* 1101: for the kern.sweet_bl_fix handler; never released */

void
AppleARMBacklight::publishTrueTone(void)
{
	if (!(sweet_bl_fix & 32)) {
		if (getProperty("default-whitepoint-type") != NULL) {
			removeProperty("default-whitepoint-type");
		}
		if (getProperty("truetone-strength") != NULL) {
			removeProperty("truetone-strength");
		}
		return;
	}
	uint32_t wp = 1;
	static const uint32_t tt[3] = { 0x010e0000u, 0x00c8010eu, 0x00c800c8u };
	OSData *wpd = OSData::withBytes(&wp, sizeof(wp));
	OSData *ttd = OSData::withBytes(tt, sizeof(tt));
	if (wpd != NULL) {
		setProperty("default-whitepoint-type", wpd);
		wpd->release();
	}
	if (ttd != NULL) {
		setProperty("truetone-strength", ttd);
		ttd->release();
	}
	IOLog("SWEET BL: 1298 True Tone properties published (kern.sweet_bl_fix & 32)\n");
}

void
AppleARMBacklight::publishCalibration(void)
{
	publishTrueTone();
	if (!(sweet_bl_fix & 8)) {
		if (getProperty("backlight-calibration-parameters") != NULL) {
			removeProperty("backlight-calibration-parameters");
			IOLog("SWEET BL: 1101 backlight-calibration-parameters removed (kern.sweet_bl_fix & 8 off)\n");
		} else {
			IOLog("SWEET BL: 1101 backlight-calibration-parameters not published (kern.sweet_bl_fix & 8 off)\n");
		}
		return;
	}
#define SWEET_Q16(milli) ((unsigned long long)(((uint64_t)(milli) << 16) / 1000))
	static const struct {
		const char *key;
		uint32_t milli;         /* value x 1000 */
	} cal[] = {
		{ "current-for-max-backlight", 20000 }, { "current-for-mid-backlight", 6200 },
		{ "hardware-max-current-limit", 25000 },
		{ "lMaxProduct", SWEET_BL_MAX_NITS * 1000 }, { "lMidProduct", 155000 }, { "lMinProduct", SWEET_BL_MIN_NITS * 1000 },
		{ "lMaxPanel", SWEET_BL_MAX_NITS * 1000 }, { "lMidPanel", 155000 }, { "lMinPanel", SWEET_BL_MIN_NITS * 1000 },
	};
	OSDictionary *d = OSDictionary::withCapacity(sizeof(cal) / sizeof(cal[0]));
	if (d == NULL) {
		return;
	}
	for (unsigned i = 0; i < sizeof(cal) / sizeof(cal[0]); i++) {
		OSNumber *n = OSNumber::withNumber(SWEET_Q16(cal[i].milli), 32);
		if (n == NULL) {
			d->release();
			return;
		}
		d->setObject(cal[i].key, n);
		n->release();
	}
#undef SWEET_Q16
	setProperty("backlight-calibration-parameters", d);
	d->release();
	IOLog("SWEET BL: 1101 backlight-calibration-parameters published (16.16): lMax/lMid/lMin Panel+Product %u/155/%u nits, "
	    "current max/mid/limit 20/6.2/25 mA\n", SWEET_BL_MAX_NITS, SWEET_BL_MIN_NITS);
}

/* 1101: kern.sweet_bl_fix written (sweet_gpu.c): bit 8 takes effect now */
extern "C" void
sweet_bl_fix_changed(void)
{
	if (sweet_bl_service != NULL) {
		sweet_bl_service->publishCalibration();
	}
	sweet_hid_als_fix_changed();
}

/* brightness-nits (16.16) -> panel level, the 500-nit scale 0906/0973 assume */
static uint32_t
sweet_bl_level_for_nits(uint64_t nits_q16)
{
	uint64_t max_q16 = (uint64_t)SWEET_BL_MAX_NITS << 16;
	if (nits_q16 == 0) {
		return 0;
	}
	if (nits_q16 >= max_q16) {
		return SWEET_BL_MAX;
	}
	return SWEET_BL_MIN + (uint32_t)((nits_q16 * (SWEET_BL_MAX - SWEET_BL_MIN)) / max_q16);
}

/*
 * ---- GPU-23: EDR on a display without a display-side EDR factor (kern.sweet_edr, default 1) ----
 * For HDR video CoreBrightness ramps the panel from its SDR level to near the maximum (35 -> 485 nits in a dim room,
 * DisplayBrightness Nits = NitsPhysical), and CoreAnimation's HDR pass ('CA Forward DM', a 'w30r' surface) renders
 * the video for that boost: its SDR white sits at SDR / boost. On an iPhone the display engine then dims everything
 * else by the same factor (IOMobileFramebuffer SwapSetDisplayEdr; here "brightness control is not enabled", so the
 * factor never arrives), and the panel boost only lifts the video. The DPU here has no per-layer linear dimming for
 * the DMA (UI) pipes, so the driver does the other half of the same arithmetic: while an EDR layer is on a VIG pipe
 * the panel is held at the SDR level and the VIG pipe's RGB matrix multiplies that layer by the boost it was drawn
 * for (in the gamma domain, ^(1/2.2); highlights above the panel's range clip, as on a display with no headroom).
 * The UI keeps its brightness, the video its levels. The SDR level is the plateau CoreBrightness ramped up from,
 * found in the last 30 s of requests (the ramp may finish while a paused HDR frame is still composited, before the
 * layer reaches a VIG pipe; the lowest request is not it, a wake fades in from 0-2 nits). The hold lasts while
 * the layer comes and goes (controls over the video send it back to composition) and ends once CoreBrightness has
 * ramped back near the SDR level, or 10 s after the layer was last seen. 0: the panel follows CoreBrightness as before
 * (UI blown out, video dark).
 */
extern "C" {
uint32_t sweet_edr = 1;
}
/* x^(1/2.2) for x = 1 + i/8 (i = 0..120, x up to 16), 1.0 = 512 */
static const uint16_t sweet_edr_g22[121] = {
	512, 540, 567, 592, 616, 638, 660, 681, 702, 721, 740, 759, 777, 794, 811, 827, 844, 859, 875, 890, 905, 919,
	934, 948, 961, 975, 988, 1001, 1014, 1027, 1040, 1052, 1064, 1076, 1088, 1100, 1111, 1123, 1134, 1145, 1156,
	1167, 1178, 1188, 1199, 1209, 1220, 1230, 1240, 1250, 1260, 1270, 1279, 1289, 1299, 1308, 1318, 1327, 1336,
	1345, 1354, 1363, 1372, 1381, 1390, 1399, 1407, 1416, 1425, 1433, 1442, 1450, 1458, 1466, 1475, 1483, 1491,
	1499, 1507, 1515, 1523, 1531, 1538, 1546, 1554, 1561, 1569, 1577, 1584, 1592, 1599, 1607, 1614, 1621, 1628,
	1636, 1643, 1650, 1657, 1664, 1671, 1678, 1685, 1692, 1699, 1706, 1713, 1720, 1726, 1733, 1740, 1747, 1753,
	1760, 1767, 1773, 1780, 1786, 1793, 1799, 1805,
};
static struct {
	volatile uint64_t seenAbs;      /* the last flip with an EDR layer on a VIG pipe */
	volatile uint64_t reqQ16;       /* CoreBrightness's latest brightness-nits */
	volatile uint64_t sdrQ16;       /* the panel's level while held */
	volatile bool     active;
	volatile uint16_t gainQ9;       /* the EDR layer's gamma-domain gain, 512 = 1 */
	struct { uint64_t abs, q16; } hist[128]; /* requests, one per 250 ms (or a lower one sooner): about 30 s */
	uint32_t          hpos;
	uint64_t          histAbs;
	uint32_t          holds, releases;
} sweet_edr_st = { 0, 0, 0, false, 512, {}, 0, 0, 0, 0 };

static uint16_t
sweet_edr_gain_q9(uint64_t req, uint64_t sdr)
{
	if (sdr == 0 || req <= sdr) {
		return 512;
	}
	uint64_t i = (req * 8u) / sdr;          /* boost in eighths */
	i = i < 8u ? 0u : i - 8u;
	return sweet_edr_g22[i > 120u ? 120u : i];
}

/* The hold ends once the EDR layer has been gone 300 ms and the request is back near the SDR level, or after 3 s */
static void
sweet_edr_maybe_release(uint64_t now)
{
	if (!sweet_edr_st.active) {
		return;
	}
	uint64_t gone = 0;
	absolutetime_to_nanoseconds(now - sweet_edr_st.seenAbs, &gone);
	if (sweet_edr != 0 && gone < 300000000ULL) {
		return;
	}
	if (sweet_edr != 0 && sweet_edr_st.reqQ16 > sweet_edr_st.sdrQ16 * 105u / 100u && gone < 10000000000ULL) {
		return;
	}
	sweet_edr_st.active = false;
	sweet_edr_st.gainQ9 = 512;
	sweet_edr_st.releases++;
	IOLog("SWEET EDR: released (layer gone %llu ms): panel follows CoreBrightness again (%llu nits)\n",
	    gone / 1000000ULL, sweet_edr_st.reqQ16 >> 16);
	if (sweet_bl_service != NULL && sweet_bl_service->fFB != NULL) {
		uint32_t level = sweet_bl_level_for_nits(sweet_edr_st.reqQ16);
		sweet_bl_service->fFB->blSet(level);
		sweet_bl_service->publish(level);
	}
}

/* From the backlight's brightness-nits write: what the panel gets */
static uint64_t
sweet_edr_applied_nits(uint64_t reqQ16)
{
	uint64_t now = mach_absolute_time();
	sweet_edr_st.reqQ16 = reqQ16;
	uint64_t q = 0;
	nanoseconds_to_absolutetime(250000000ULL, &q);
	uint32_t last = (sweet_edr_st.hpos + 127u) % 128u;
	if (now - sweet_edr_st.histAbs >= q || reqQ16 < sweet_edr_st.hist[last].q16) {
		sweet_edr_st.hist[sweet_edr_st.hpos++ % 128u] = { now, reqQ16 };
		sweet_edr_st.histAbs = now;
	}
	sweet_edr_maybe_release(now);
	if (!sweet_edr_st.active) {
		return reqQ16;
	}
	sweet_edr_st.gainQ9 = sweet_edr_gain_q9(reqQ16, sweet_edr_st.sdrQ16);
	return reqQ16 < sweet_edr_st.sdrQ16 ? reqQ16 : sweet_edr_st.sdrQ16;
}

/* From a flip with an EDR layer on a VIG pipe (fLock held): start the hold */
static void
sweet_edr_seen(uint64_t now)
{
	sweet_edr_st.seenAbs = now;
	if (sweet_edr == 0 || sweet_edr_st.active || sweet_edr_st.reqQ16 == 0) {
		return;
	}
	/*
	 * The SDR level: walking back from now through the requests (one per 250 ms), past the boosted plateau (within
	 * 20% of now), down the ramp while each older request is lower still, to the level the ramp started from. The
	 * lowest request is not it: a wake fades in from 0-2 nits before the SDR plateau. No ramp in 30 s: no boost.
	 */
	uint64_t req = sweet_edr_st.reqQ16, sdr = req, win = 0;
	nanoseconds_to_absolutetime(30000000000ULL, &win);
	uint32_t k = 0;
	bool onRamp = false;
	for (; k < 128u; k++) {
		const auto &h = sweet_edr_st.hist[(sweet_edr_st.hpos + 127u - k) % 128u];
		if (h.abs == 0 || now - h.abs > win || h.q16 == 0) {
			break;
		}
		if (!onRamp) {
			if (h.q16 * 5u >= req * 4u) {
				continue;               /* still on the boosted plateau */
			}
			onRamp = true;
			sdr = h.q16;
			continue;
		}
		if (h.q16 * 100u < sdr * 97u) {
			sdr = h.q16;                /* older and lower: still the ramp */
			continue;
		}
		break;                          /* older and not lower: the plateau the ramp left */
	}
	if (sdr * 16u < req) {
		sdr = req / 16u;                /* at most the gain the table holds (16x): never a black panel */
	}
	sweet_edr_st.sdrQ16 = sdr;
	sweet_edr_st.gainQ9 = sweet_edr_gain_q9(sweet_edr_st.reqQ16, sdr);
	sweet_edr_st.active = true;
	sweet_edr_st.holds++;
	IOLog("SWEET EDR: hold: an EDR layer is on screen; panel held at %llu nits (CoreBrightness asks %llu), layer gain %u/512\n",
	    sdr >> 16, sweet_edr_st.reqQ16 >> 16, sweet_edr_st.gainQ9);
	if (sweet_bl_service != NULL && sweet_bl_service->fFB != NULL) {
		uint32_t level = sweet_bl_level_for_nits(sdr);
		sweet_bl_service->fFB->blSet(level);
		sweet_bl_service->publish(level);
	}
}

/* The VIG matrix gain for a layer over S (512 = 1) */
static uint16_t
sweet_edr_layer_gain(const SweetSurface *s)
{
	if (sweet_edr == 0 || s == NULL || !sweet_edr_st.active || __atomic_load_n(&s->edrLayer, __ATOMIC_ACQUIRE) != 1) {
		return 512;
	}
	return sweet_edr_st.gainQ9;
}

IOReturn
AppleARMBacklight::setProperties(OSObject *properties)
{
	OSDictionary *d = OSDynamicCast(OSDictionary, properties);
	OSNumber *b = d ? OSDynamicCast(OSNumber, d->getObject("brightness")) : NULL;
	sweet_blt_props("AppleARMBacklight", properties);       /* 1099 */
	if (b == NULL) {
		OSNumber *bn = (d && sweet_bl_nits) ? OSDynamicCast(OSNumber, d->getObject("brightness-nits")) : NULL;
		if (bn != NULL) {
			uint64_t nits_q16 = sweet_edr_applied_nits(bn->unsigned64BitValue());     /* GPU-23: the EDR hold */
			uint32_t level = sweet_bl_level_for_nits(nits_q16);
			static uint32_t nlogs;
			if (nlogs++ < 8 || (sweet_bl_trace & 1)) {
				IOLog("SWEET BL: backlight brightness-nits %llu.%02llu -> level %u\n",
				    nits_q16 >> 16, ((nits_q16 & 0xffff) * 100) >> 16, level);
			}
			fFB->blSet(level);
			publish(level);
			return kIOReturnSuccess;
		}
		return d ? kIOReturnSuccess : kIOReturnBadArgument;
	}
	int32_t v = (int32_t)b->unsigned32BitValue();
	uint32_t level = v < 0 ? 0 : (uint32_t)v > SWEET_BL_MAX ? SWEET_BL_MAX : (uint32_t)v;
	static uint32_t logs;
	if (logs++ < 8 || (sweet_bl_trace & 1)) {      /* 1099/1100: every one while tracing */
		IOLog("SWEET BL: backlight brightness %u\n", level);
	}
	fFB->blSet(level);
	publish(level);
	return kIOReturnSuccess;
}

extern "C" uint32_t sweet_mdp_layers;

static bool sweet_hw_corners_enable_boot(AppleCLCD *fb);

bool
AppleCLCD::start(IOService *provider)
{
	PE_Video video;

	if (!IOService::start(provider)) {
		return false;
	}
	PE_current_console(&video);
	fPhys = video.v_baseAddr;
	fWidth = (uint32_t)video.v_width;
	fHeight = (uint32_t)video.v_height;
	fRowBytes = (uint32_t)video.v_rowBytes;
	if (fPhys == 0 || fWidth == 0 || fHeight == 0 || fRowBytes < fWidth * 4) {
		IOLog("SWEET FB: no boot framebuffer\n");
		return false;
	}
	fProvider = provider;
	int native = 0;
	uint32_t fbx0 = 0, canvas_pt = 0;
	PE_parse_boot_argn("sweetfb_native", &native, sizeof(native));
	PE_parse_boot_argn("sweetfbx", &fbx0, sizeof(fbx0));
	PE_parse_boot_argn("sweetfb_canvas", &canvas_pt, sizeof(canvas_pt));
	if (fbx0 & SWEET_FBX_NATIVE) {
		native = 1;
	}
	fLogicalW = fWidth;
	fLogicalH = fHeight;
	if (!native && fWidth == 1080u && fHeight == 2340u) {
		if (canvas_pt == 360u) {
			fLogicalW = 1080u;
			fLogicalH = 2340u;
			native = 1;
		} else if (canvas_pt == 390u) {
			fLogicalW = 1170u;
			fLogicalH = 2532u;
		} else if (canvas_pt == 320u) {
			fLogicalW = 960u;
			fLogicalH = 2080u;
		} else {
			fLogicalW = SWEET_FB_LOGICAL_W;
			fLogicalH = SWEET_FB_LOGICAL_H;
		}
	} else if (!native && fWidth <= SWEET_FB_LOGICAL_W && fHeight <= SWEET_FB_LOGICAL_H) {
		fLogicalW = SWEET_FB_LOGICAL_W;
		fLogicalH = SWEET_FB_LOGICAL_H;
	}
	fDotPitch = (fLogicalW == 1080u && fLogicalH == 2340u) ? 476u :
	    (fLogicalW == SWEET_FB_LOGICAL_W && fLogicalH == SWEET_FB_LOGICAL_H) ? SWEET_FB_DOT_PITCH :
	    (uint32_t)((476ULL * fWidth + fLogicalW / 2u) / fLogicalW);
	fOffX = (int32_t)(fLogicalW - fWidth) / 2;
	fOffY = (int32_t)(fLogicalH - fHeight) / 2;
	if (fLogicalW == fWidth && fLogicalH == fHeight) {
		sweet_mdp_ds_mode = 0;
		sweet_mdp_lm_half = fWidth / 2u;
		sweet_mdp_layers |= 8u; /* DSP-02: route 1:1 layers to DMA0/DMA1, freeing VIG0/VIG1 */
	} else if (fWidth == 1080u && fHeight == 2340u) {
		uint32_t ds = 1;
		PE_parse_boot_argn("sweetmdpds", &ds, sizeof(ds));
		if (ds != 0) {
			/* DSP-07 B.4 / DSP-09 C: SM7250 DPU 6.2 requires symmetric LM0==LM1 widths */
			sweet_mdp_ds_phase = 0;
			sweet_mdp_ds_mode = 1;                          /* DSP-04: validated again at the first take */
			sweet_mdp_lm_half = (fLogicalW + 1u) >> 1;      /* 563 / 585 / 480 */
			sweet_mdp_layers |= 8u;                         /* full-canvas 1:1 layers on DMA0/DMA1 */
		}
	}
	if ((fLogicalW != SWEET_FB_LOGICAL_W || fLogicalH != SWEET_FB_LOGICAL_H) && provider != NULL) {
		/*
		 * DSP-02 / DSP-09 C: IOMobileFramebuffer reads canvas-width/canvas-height from /arm-io/disp0
		 * (our IOService parent) and QuartzCore renders at the published canvas size.
		 */
		OSData *cw = OSData::withBytes(&fLogicalW, sizeof(fLogicalW));
		OSData *ch = OSData::withBytes(&fLogicalH, sizeof(fLogicalH));
		if (cw != NULL) {
			provider->setProperty("canvas-width", cw);
			cw->release();
		}
		if (ch != NULL) {
			provider->setProperty("canvas-height", ch);
			ch->release();
		}
	}
	fCornerRadius = SWEET_DISPLAY_CORNER_DEFAULT;
	PE_parse_boot_argn("sweetfb_corner_radius", &fCornerRadius, sizeof(fCornerRadius));
	if (fCornerRadius > SWEET_DISPLAY_CORNER_MAX) {
		fCornerRadius = SWEET_DISPLAY_CORNER_MAX;
	}
	fCornerExt = fCornerRadius ? sweet_display_corner_extent(fCornerRadius) : 0;
	if (2 * fCornerExt >= fWidth || 2 * fCornerExt >= fHeight) {
		fCornerExt = 0;
	}
	fCornerCov = fCornerExt ? (uint8_t *)IOMalloc((vm_size_t)fCornerExt * fCornerExt) : NULL;
	if (fCornerCov != NULL) {
		uint32_t seg = 0;
		for (uint32_t cy = 0; cy < fCornerExt; cy++) {
			sweet_display_corner_row(fCornerRadius, fCornerExt, cy, &seg, fCornerCov + cy * fCornerExt);
		}
	} else {
		fCornerExt = 0;
	}
	fLock = IOLockAlloc();
	fClients = OSArray::withCapacity(4);
	/* With the GPU (sweetgpu=1) the panel later switches to 4352-byte rows: map that much. */
	int gpu = 0;
	PE_parse_boot_argn("sweetgpu", &gpu, sizeof(gpu));
	fWantGPU = gpu != 0;
	uint32_t mapRowBytes = gpu && fRowBytes < SWEET_FB_GPU_ROWBYTES ? SWEET_FB_GPU_ROWBYTES : fRowBytes;
	fSurface = sweet_surface_create_physical(fPhys, fWidth, fHeight, mapRowBytes, SWEET_FB_FORMAT_BGRA);
	fPixels = fSurface != NULL ? fSurface->kernelAddress() : 0;
	fWorkLoop = IOWorkLoop::workLoop();
	if (fLock == NULL || fClients == NULL || fPixels == 0 || fWorkLoop == NULL) {
		IOLog("SWEET FB: setup failed\n");
		OSSafeReleaseNULL(fSurface);    /* stays published: also held by the table */
		OSSafeReleaseNULL(fWorkLoop);
		return false;
	}
	fVsync = IOTimerEventSource::timerEventSource(this, &AppleCLCD::vsyncFired);
	if (fVsync == NULL || fWorkLoop->addEventSource(fVsync) != kIOReturnSuccess) {
		IOLog("SWEET FB: no vsync timer\n");
		return false;
	}
	uint32_t hz = 10;
	PE_parse_boot_argn("sweetfb_hz", &hz, sizeof(hz));
	fFlushTicks = (hz == 0 || hz >= 60) ? 1 : 60 / hz;
	/* 0943: sweetfb_hz=90 also runs the panel and the ticks at 90 Hz (the DCS command goes out below) */
	PE_parse_boot_argn("sweetfbx", &sweet_fbx, sizeof(sweet_fbx));
	PE_parse_boot_argn("sweetpace", &sweet_pace, sizeof(sweet_pace));      /* 0977 */
	PE_parse_boot_argn("sweetpace_min", &sweet_pace_min, sizeof(sweet_pace_min));      /* 0983 */
	PE_parse_boot_argn("sweetswapdone", &sweet_swapdone, sizeof(sweet_swapdone));      /* 0987 */
	PE_parse_boot_argn("sweetvsync", &sweet_vsync, sizeof(sweet_vsync));      /* 0995 */
	PE_parse_boot_argn("sweetvsync_lead", &sweet_vsync_lead, sizeof(sweet_vsync_lead));
	PE_parse_boot_argn("sweetvsyncphase", &sweet_vsyncphase, sizeof(sweet_vsyncphase));             /* 1049 */
	PE_parse_boot_argn("sweetvsyncphasegrid", &sweet_vsyncphase_grid, sizeof(sweet_vsyncphase_grid));
	if (sweet_vsyncphase || sweet_vsyncphase_grid) {
		IOLog("SWEET FB: vsync phase %u us, grid %u (1049: ticks US before CA's display-link grid; grid 0 auto, "
		    "<= 1000 Hz, else ns)\n", sweet_vsyncphase, sweet_vsyncphase_grid);
	}
	PE_parse_boot_argn("sweetfb_refresh", &sweet_fb_refresh, sizeof(sweet_fb_refresh));
	if (sweet_fbx & SWEET_FBX_VSYNC) {
		sweet_vsync |= SWEET_VSYNC_CRIT | SWEET_VSYNC_CAL;     /* 0995: sweetfbx 0x10 (the cmdline is nearly full) */
	}
	if (sweet_fbx & SWEET_FBX_VRR) {
		sweet_fb_vrr = 3;                                       /* 0998: sweetfbx 0x80 */
		if (sweet_fb_refresh == 0) {
			sweet_fb_refresh = 1;
		}
	}
	if ((sweet_fbx & SWEET_FBX_REFRESH) && sweet_fb_refresh == 0) {
		sweet_fb_refresh = 1;                                   /* 0995: sweetfbx 0x20 */
	}
	/* 1321: lock display timer to the panel's real measured refresh rate by default */
	sweet_vlock = 1;
	sweet_vsync |= SWEET_VSYNC_CRIT | SWEET_VSYNC_CAL | SWEET_VSYNC_PERIOD;
	sweet_fb_refresh = 1;
	fFcEarlyUs = 300;
	if (sweet_vsync_lead > 5000) {
		sweet_vsync_lead = 5000;
	}
	if (sweet_vsync || sweet_vsync_lead != 500) {
		IOLog("SWEET FB: vsync %#x lead %u us (0995: 1 no timer slop, 2 calibration keeps its tick, 4 measured period)\n",
		    sweet_vsync, sweet_vsync_lead);
	}
	if (sweet_swapdone) {
		IOLog("SWEET FB: swapdone %#x (0987: 1 tick at swap done, 2 trace)\n", sweet_swapdone);
	}
	fPaceTimer = IOTimerEventSource::timerEventSource(this, &AppleCLCD::paceFired);
	if (fPaceTimer != NULL && fWorkLoop->addEventSource(fPaceTimer) != kIOReturnSuccess) {
		fPaceTimer->release();
		fPaceTimer = NULL;
	}
	if (sweet_pace) {
		IOLog("SWEET FB: pace %u min %u us (0983 modes: 1 hold, 2 at SwapEnd, 3 max(SwapEnd, last+min), 4 quiet; +16 gate)%s\n",
		    sweet_pace, sweet_pace_min, fPaceTimer ? "" : " (no pace timer)");
	}
	fHz = hz == 90 ? 90 : 60;
	sweet_fb_hz = fHz;     /* 1060 */
	fDsiLock = IOLockAlloc();
	fVsync->setTimeoutUS(fHz == 90 ? 11111 : SWEET_FB_VSYNC_US);
	/*
	 * 0149: panel copies on their own thread. On the vsync tick a GPU present waited ~30 ms behind the render
	 * server's GPU jobs, delaying the next vsync notification and capping the panel at ~18 updates/s.
	 */
	fPresentRec = (uint8_t *)IOMallocData(SWEET_FB_SWAP_REC_SIZE);
	int pt = 1;
	PE_parse_boot_argn("sweetfb_thread", &pt, sizeof(pt));
	/* 0944: sweetfbx & 4 (needs the present thread) */
	fQ = pt ? (uint8_t *)IOMallocData(2 * SWEET_FB_SWAP_REC_SIZE) : NULL;    /* 0946: always, for p fbx */
	if (pt && fPresentRec != NULL && IOCreateThread(&AppleCLCD::presentLoop, this) != NULL) {
		fPresentThread = true;
		fSwapQ = fQ != NULL && (sweet_fbx & SWEET_FBX_SWAPQ);
	}
	if ((sweet_fbx & SWEET_FBX_SWAPQ) && !fSwapQ) {
		IOLog("SWEET FB: sweetfbx 0x4 needs the present thread (sweetfb_thread): off\n");
	}

	setProperty(kIOUserClientClassKey, "IOMobileFramebufferUserClient");
	setProperty("external", false);
	/*
	 * 0925: a dictionary, as on an iPhone's AppleCLCD. VideoToolbox's FigGetAlignmentForIOSurfaceOutputToDisplayService
	 * takes CFDictionaryGetValue(property, "PlaneBaseAlignmentLinear"): on a number mediaserverd died
	 * ("-[__NSCFNumber objectForKey:]: unrecognized selector") whenever Camera.app's preview started.
	 */
	OSDictionary *align = OSDictionary::withCapacity(1);
	OSNumber *linear = OSNumber::withNumber(64ULL, 32);
	if (align != NULL && linear != NULL) {
		align->setObject("PlaneBaseAlignmentLinear", linear);
		setProperty("DisplayPipePlaneBaseAlignment", align);
	}
	OSSafeReleaseNULL(linear);
	OSSafeReleaseNULL(align);
	publishSourceLimits();          /* 0990: sweetiomfbprops=1 */
	{
		uint32_t sc = 1;
		PE_parse_boot_argn("sweetscaling", &sc, sizeof(sc));
		publishScalingLimits(sc != 0);
	}
	if (sweet_blt_lock == NULL) {
		sweet_blt_lock = IOSimpleLockAlloc();   /* 1099 */
	}
	PE_parse_boot_argn("sweetbltrace", &sweet_bl_trace, sizeof(sweet_bl_trace));
	PE_parse_boot_argn("sweetblfix", &sweet_bl_fix, sizeof(sweet_bl_fix));
	PE_parse_boot_argn("sweetblnits", &sweet_bl_nits, sizeof(sweet_bl_nits));
	if (blStart()) {
		uint32_t blOn = 0;
		PE_parse_boot_argn("sweetbl", &blOn, sizeof(blOn));
		AppleARMBacklight *bl = blOn ? OSTypeAlloc(AppleARMBacklight) : NULL;
		if (bl != NULL && bl->init() && bl->attach(this)) {
			bl->fFB = this;
			sweet_bl_service = bl;  /* 1101 */
			bl->retain();
			bl->setProperty("backlight-control", true);
			if (sweet_bl_nits) {
				static const uint32_t mkt[101] = {
				0x0020000u, 0x00232c1u, 0x002a4e6u, 0x0034888u, 0x00417c3u, 0x0050eecu, 0x0062b66u, 0x0076b31u,
				0x008ccb2u, 0x00a4e94u, 0x00befb8u, 0x00daf24u, 0x00f8bfdu, 0x0118580u, 0x0139afeu, 0x015cbdcu,
				0x0181788u, 0x01a7d7eu, 0x01cfd47u, 0x01f9670u, 0x0224892u, 0x025134bu, 0x027f63fu, 0x02af118u,
				0x02e0386u, 0x0312d3bu, 0x0346defu, 0x037c55du, 0x03b3344u, 0x03eb765u, 0x0425185u, 0x046016au,
				0x049c6dfu, 0x04da1aeu, 0x05191a5u, 0x0559695u, 0x059b04eu, 0x05ddea4u, 0x062216cu, 0x066787cu,
				0x06ae3abu, 0x06f62d3u, 0x073f5cfu, 0x0789c78u, 0x07d56acu, 0x0822449u, 0x087052du, 0x08bf938u,
				0x091004au, 0x0961a44u, 0x09b4709u, 0x0a0867bu, 0x0a5d87fu, 0x0ab3cf9u, 0x0b0b3cdu, 0x0b63ce1u,
				0x0bbd81du, 0x0c18566u, 0x0c744a4u, 0x0cd15c0u, 0x0d2f8a2u, 0x0d8ed32u, 0x0def35cu, 0x0e50b08u,
				0x0eb3421u, 0x0f16e92u, 0x0f7ba47u, 0x0fe172cu, 0x104852cu, 0x10b0435u, 0x1119432u, 0x1183512u,
				0x11ee6c2u, 0x125a930u, 0x12c7c4bu, 0x1336000u, 0x13a5440u, 0x14158f8u, 0x1486e1au, 0x14f9393u,
				0x156c955u, 0x15e0f50u, 0x1656573u, 0x16ccbb1u, 0x17441fau, 0x17bc840u, 0x1835e73u, 0x18b0486u,
				0x192ba6au, 0x19a8012u, 0x1a25570u, 0x1aa3a77u, 0x1b22f18u, 0x1ba3348u, 0x1c246fau, 0x1ca6a1fu,
				0x1d29cadu, 0x1dade97u, 0x1e32fd0u, 0x1eb904cu, 0x1f40000u,
				};
				bl->setProperty("new-backlight-architecture", true);
				OSData *mktd = OSData::withBytes(mkt, sizeof(mkt));
				if (mktd != NULL) {
					bl->setProperty("backlight-marketing-table", mktd);
					mktd->release();
				}
			}
			bl->publish(SWEET_BL_MAX / 2);
			bl->registerService();
			fBlSvc = true;
			if (sweet_bl_fix & 2) {
				setProperty("IOMFBBrightnessLevel", 1ULL << 16, 32);   /* 1099: a lit display's factor */
			}
			IOLog("SWEET BL: AppleARMBacklight published (sweetbl=1); 1099 kern.sweet_bl_fix %#x kern.sweet_bl_trace %#x\n",
			    sweet_bl_fix, sweet_bl_trace);
		}
		OSSafeReleaseNULL(bl);
	}
	if (fHz == 90 && !setHz(90, false)) {
		IOLog("SWEET FB: sweetfb_hz=90: the panel did not take DCS 0x53 0x38: 60 Hz\n");
		fHz = 60;
		sweet_fb_hz = 60;      /* 1060 */
		fVsync->setTimeoutUS(SWEET_FB_VSYNC_US);
	}
	if (sweet_fbx & SWEET_FBX_MODES) {
		publishModes();
	}
	if (sweet_fb_refresh != 0) {
		/* 0995: a fixed period now, or (1) the nominal one until the frame counter has measured the panel */
		publishRefresh(sweet_fb_refresh > 1000 ? sweet_fb_refresh : (fHz == 90 ? 11111111ULL : SWEET_FB_VSYNC_US * 1000ULL));
	}
	sweet_fb_instance = this;
	PE_parse_boot_argn("sweetwakefix", &sweet_wakefix, sizeof(sweet_wakefix));  /* 1264 */
	sweet_surface_scan_reserve();   /* 0979: the scanout slots' memory before userland (sweetscanout) */
	{
		uint32_t sc = 0;
		PE_parse_boot_argn("sweetcorners", &sc, sizeof(sc));
		if (sc != 0) {
			(void)sweet_hw_corners_enable_boot(this);
		}
		uint32_t sd = 2;
		if (PE_parse_boot_argn("sweetdither", &sd, sizeof(sd)) && sd <= 2) {
			sweet_mdp_dither_mode = sd;
		}
	}
	if (sweet_surface_scan_mode() == 1) {
		sweet_scan_set(this, true, "boot-arg sweetscanout=1");  /* 0976 */
	} else if (sweet_surface_scan_mode() == 2) {
		sweet_scan_auto_armed = true;   /* 1046: on at the first slot surface's swap (AppleCLCD::swap) */
	}
	IOLog("SWEET SCANOUT: sweetscanout=%u (1046: 0 off, 1 on at start, 2 = default: on at the first slot swap, "
	    "3 slots only)%s\n", sweet_surface_scan_mode(), sweet_scan_auto_armed ? ": auto armed" : "");
	IOLog("SWEET FB: sweetfbx %#x, panel %u Hz\n", sweet_fbx, fHz);
	registerService();
	IOLog("SWEET FB: AppleCLCD %ux%u stride %u at 0x%llx, default surface %u, presented as %ux%u (%u ppi)\n",
	    fWidth, fHeight, fRowBytes, fPhys, fSurface->id, fLogicalW, fLogicalH, fDotPitch);
	return true;
}

extern "C" void
sweet_fb_logical_size(uint32_t *w, uint32_t *h)
{
	AppleCLCD *fb = sweet_fb_instance;
	if (w != NULL) {
		*w = (fb != NULL && fb->fLogicalW != 0) ? fb->fLogicalW : SWEET_FB_LOGICAL_W;
	}
	if (h != NULL) {
		*h = (fb != NULL && fb->fLogicalH != 0) ? fb->fLogicalH : SWEET_FB_LOGICAL_H;
	}
}

static uint64_t sweet_fb_swap_count;
/*
 * 1035 (kern.sweet_fb_early_retire): the swap the present thread is presenting (accepted onto the ring when present()
 * returns shown), and the 5 s counters: retired at acceptance, SwapWait polls answered busy / done / stale (pending
 * over 100 ms: done), present-thread re-kicks from the vsync tick. All with the fLock.
 */
static bool sweet_er_presenting;
static uint32_t sweet_er_presenting_id;
static uint32_t sweet_er_acc, sweet_er_busy, sweet_er_done, sweet_er_stale, sweet_er_kick;

IOReturn
AppleCLCD::resumeVsyncAction(OSObject *target, void *arg0 __unused, void *arg1 __unused,
    void *arg2 __unused, void *arg3 __unused)
{
	AppleCLCD *fb = (AppleCLCD *)target;
	if (fb != NULL && fb->fVsync != NULL && !fb->fPowerOff) {
		fb->fNextVsync = 0;
		fb->fVsync->setTimeoutUS(fb->fHz == 90 ? 11111 : SWEET_FB_VSYNC_US);
	}
	return kIOReturnSuccess;
}

void
AppleCLCD::resumeVsync(void)
{
	if (fWorkLoop != NULL) {
		fWorkLoop->runAction(&AppleCLCD::resumeVsyncAction, this);
	}
}

/*
 * 1310: the ticks again after an idle stop (kern.sweet_wake_opt 0x4), display on or off (an off needs its fade ticks;
 * 1299 pauses them after the fade as before). Runs on the work loop like resumeVsyncAction (vsyncFired is a work-loop
 * timer: the gate orders this against a tick that is deciding to stop).
 */
IOReturn
AppleCLCD::vidleResumeAction(OSObject *target, void *arg0 __unused, void *arg1 __unused,
    void *arg2 __unused, void *arg3 __unused)
{
	AppleCLCD *fb = (AppleCLCD *)target;
	if (fb == NULL || fb->fVsync == NULL) {
		return kIOReturnSuccess;
	}
	IOLockLock(fb->fLock);
	bool idle = fb->fVsyncIdle;
	fb->fVsyncIdle = false;
	fb->fVidleKickAbs = mach_absolute_time();
	IOLockUnlock(fb->fLock);
	if (idle) {
		sweet_vsync_idle_resumes++;
		fb->fNextVsync = 0;
		fb->fVsync->setTimeoutUS(fb->fHz == 90 ? 11111 : SWEET_FB_VSYNC_US);
	}
	return kIOReturnSuccess;
}

void
AppleCLCD::vidleKick(void)
{
	if (__improbable(fVsyncIdle) && fWorkLoop != NULL) {
		fWorkLoop->runAction(&AppleCLCD::vidleResumeAction, this);
	}
}

void
AppleCLCD::vsyncFired(OSObject *owner, IOTimerEventSource *sender)
{
	AppleCLCD *fb = (AppleCLCD *)owner;
	uint64_t now = mach_absolute_time();
	sweet_stall_beat(SWEET_STALL_FB, "fb:lock");     /* 1311 */
	IOLockLock(fb->fLock);
	if (fb->fPowerOff && (sweet_pm_idle_flags & 1)) {
		uint32_t step = fb->fFadeStep;
		if (step <= 6) {
			fb->fFadeStep = step + 1;
		}
		if (step < 6) {
			sender->setTimeoutUS(fb->fHz == 90 ? 11111 : SWEET_FB_VSYNC_US);
		} else {
			fb->fVsyncPaused = true;
			sweet_stall_idle(SWEET_STALL_FB, "fb:paused (display off)");   /* 1311 */
		}
		IOLockUnlock(fb->fLock);
		if (step <= 6) {
			for (uint32_t y = 0; y < fb->fHeight; y++) {
				volatile uint32_t *row = (volatile uint32_t *)(fb->fPixels + (uint64_t)y * fb->fRowBytes);
				for (uint32_t x = 0; x < fb->fWidth; x++) {
					row[x] = step < 6 ? (row[x] >> 1) & 0x7f7f7f7f : 0;
				}
			}
		}
		return;
	}
	if (__improbable(sweet_wake_opt & 4) && !fb->fPowerOff) {
		/*
		 * 1310: no swap for kern.sweet_vsync_idle_ms, no client with vsync notifications on (CA turns them on while it
		 * animates and, with CA_FORCE_TIMER, starts a frame only on one), nothing waiting to be shown: no re-arm.
		 * swap(), notifications on, a display change and the fDirty setters outside a tick restart it (vidleKick).
		 */
		uint64_t idle_abs, last = fb->fStLastSwap > fb->fVidleKickAbs ? fb->fStLastSwap : fb->fVidleKickAbs;
		nanoseconds_to_absolutetime((uint64_t)sweet_vsync_idle_ms * NSEC_PER_MSEC, &idle_abs);
		if (last != 0 && now - last >= idle_abs && !fb->fDirty && !fb->fPresentReq && fb->fQn == 0 &&
		    !fb->fPaceOwed && !sweet_gpu_present_busy()) {
			if (fb->vsyncOn()) {
				sweet_vsync_idle_held++;
			} else {
				fb->fVsyncIdle = true;
				sweet_stall_idle(SWEET_STALL_FB, "fb:vsync idle");     /* 1311 */
				sweet_vsync_idle_pauses++;
				IOLockUnlock(fb->fLock);
				return;
			}
		}
	}
	IOLockUnlock(fb->fLock);
	uint64_t count = ++fb->fVsyncCount;
	/*
	 * Fixed-rate ticks: re-arm from the previous deadline before any work.
	 * Re-arming 16.7 ms after the panel copy made "60 Hz" vsync run at
	 * ~40 Hz with jitter, and backboardd paces its frames on it.
	 */
	if (fb->fVsyncAbs == 0) {
		nanoseconds_to_absolutetime(fb->fHz == 90 ? 11111111ULL : SWEET_FB_VSYNC_US * 1000ULL, &fb->fVsyncAbs);
		fb->fNextVsync = now;
	}
	if (sweet_vsyncphase != 0 && fb->fPhasePeriodAbs != 0) {
		/* 1049: how late this tick woke after its grid deadline */
		uint64_t late = now > fb->fNextVsync ? now - fb->fNextVsync : 0;
		sweet_vphase_ticks++;
		sweet_vphase_late_abs += late;
		if (late > sweet_vphase_late_max) {
			sweet_vphase_late_max = late;
		}
	}
	fb->fNextVsync += fb->fVsyncAbs;
	if (fb->fNextVsync <= now) {
		fb->fNextVsync = now + fb->fVsyncAbs;
	}
	if (sweet_vsyncphase != 0) {
		fb->fNextVsync = fb->vsyncPhaseNext(now);	/* 1049: US before CA's grid, not on the panel's edges */
	} else if (sweet_fbx & SWEET_FBX_SWAPQ) {
		fb->fPhasePeriodAbs = 0;
		fb->phaseTick(now);	/* 0944: the next tick just after a TE */
	} else {
		fb->fPhasePeriodAbs = 0;
	}
	if (sweet_vsync & SWEET_VSYNC_CRIT) {
		sender->wakeAtTime(kIOTimeOptionsSweetCritical, fb->fNextVsync, 0);    /* 0995: no coalescing slop */
	} else {
		sender->wakeAtTime(fb->fNextVsync);
	}
	SWEET_WHERE(SWEET_STALL_FB, "fb:flip_poll");    /* 1311 */
	sweet_gpu_flip_poll();	/* 0905: a finished frame in the back buffer goes on screen at this vsync */
	if (fb->fWakeWaitFrame && sweet_gpu_flip_count() != fb->fWakeFlipBase) {
		fb->wakeFrameLatched();
	}
	SWEET_WHERE(SWEET_STALL_FB, "fb:present_poll");
	sweet_gpu_present_poll();	/* 0943: blit->fence latency */
	SWEET_WHERE(SWEET_STALL_FB, "fb:statLine");
	fb->statLine(now);		/* 0943: every 5 s, the frame statistics */
	SWEET_WHERE(SWEET_STALL_FB, "fb:wk_tick");
	sweet_wk_tick(fb, now);		/* 1264 */
	SWEET_WHERE(SWEET_STALL_FB, "fb:notify");
	if ((sweet_fb_early_retire & 2) && fb->fSwapQ) {
		/* 1035: the flip latched at the TE this tick follows: a put-off queued frame is tried now, not 1 ms later */
		IOLockLock(fb->fLock);
		if (fb->fQn != 0 && fb->fQRetry != 0) {
			fb->fQRetry = 0;
			sweet_er_kick++;
			IOLockWakeup(fb->fLock, &fb->fPresentReq, true);
		}
		IOLockUnlock(fb->fLock);
	}
	/*
	 * CA::WindowServer::IOMFBServer::vsync_callback(fb, a1, a2, a3, refcon): a1 only goes to kdebug, a2 is
	 * the vsync's host time and a2 + a3 the next one (a3 = the refresh period, also CA's CVTimeStamp
	 * videoRefreshPeriod). a3 was 0: CA saw every frame's deadline as already past.
	 */
	IOLockLock(fb->fLock);
	bool send = true;
	uint32_t mode = sweet_pace & 7;
	if ((mode == 2 || mode == 3) && !fb->fPowerOff && fb->fPaceLastAbs != 0 && now - fb->fPaceLastAbs < fb->paceMinAbs()) {
		/* 0983: a notification went out at a SwapEnd less than MIN ago */
		fb->fPaceSkipped++;
		send = false;
	} else if (mode == 4 && !fb->fPowerOff) {
		/* 0983 quiet: one only when CA has them on and none went out for 100 ms */
		uint64_t dog;
		nanoseconds_to_absolutetime(100 * NSEC_PER_MSEC, &dog);
		send = fb->vsyncOn() && (fb->fPaceLastAbs == 0 || now - fb->fPaceLastAbs >= dog);
		fb->fPaceDog += send;
		fb->fPaceSkipped += !send;
	}
	if (mode == 1 && !fb->fPowerOff) {
		/* 0977: CA still drawing the frame the last tick started (no SwapEnd since), frames flowing: hold this one */
		bool flowing = fb->fStLastSwap != 0 && now - fb->fStLastSwap < 3 * fb->fVsyncAbs;
		if (fb->fPaceOwed) {
			fb->fPaceOwed = false;  /* no SwapEnd took it: this tick goes, as it would have */
			fb->fPaceLapsed++;
		} else if (flowing && !fb->fPaceSwapped && fb->vsyncOn()) {
			fb->fPaceOwed = true;
			fb->fPaceOwedCount = count;
			fb->fPaceHeld++;
			send = false;
		}
	}
	SWEET_TRACE(SWT_VSYNC, count, send, mode | (sweet_vsync << 8),     /* 0994; 0995: sweetvsync in bits 8+ */
	    fb->fPowerOff ? 0 : sweet_mdp_rd(SWEET_INTF1 + INTF_FRAME_COUNT));
	if (send) {
		SWEET_WHERE(SWEET_STALL_FB, "fb:sendVsync");    /* 1311 */
		fb->sendVsync(count, now);
		sweet_vlock_ticks++;    /* 1042 */
	}
	sweet_scan_wake_locked(fb);    /* 1322: catch INTF_FRAME_COUNT latch at vsync */
	if (fb->fPowerOff) {
		/* Fade out: halve every channel each vsync, then black, then idle. */
		uint32_t step = fb->fFadeStep;
		if (step <= 6) {
			fb->fFadeStep = step + 1;
		}
		IOLockUnlock(fb->fLock);
		if (step <= 6) {
			for (uint32_t y = 0; y < fb->fHeight; y++) {
				volatile uint32_t *row = (volatile uint32_t *)(fb->fPixels + (uint64_t)y * fb->fRowBytes);
				for (uint32_t x = 0; x < fb->fWidth; x++) {
					row[x] = step < 6 ? (row[x] >> 1) & 0x7f7f7f7f : 0;
				}
			}
		}
		return;
	}
	bool flush = fb->fDirty && (count % fb->fFlushTicks) == 0;
	uint8_t *rec = NULL;
	if (flush && fb->fPresentThread) {
		fb->fPresentReq = true;
		IOLockWakeup(fb->fLock, &fb->fPresentReq, true);
		flush = false;
	}
	if (flush) {
		rec = (uint8_t *)IOMallocData(SWEET_FB_SWAP_REC_SIZE);
		if (rec != NULL) {
			memcpy(rec, fb->fPending, SWEET_FB_SWAP_REC_SIZE);
			fb->fDirty = false;
		}
	}
	uint64_t recAbs = fb->fPendingAbs;
	IOLockUnlock(fb->fLock);
	if (rec != NULL) {
		uint64_t t0 = mach_absolute_time();
		fb->fPresentBusy = false;
		fb->fPresentingAbs = recAbs;	/* 0946 */
		SWEET_TRACE_START(SWT_PRESENT, get32(rec, 0x50), 0, 0, 0);       /* 0994 */
		SWEET_WHERE(SWEET_STALL_FB, "fb:present");      /* 1311 */
		fb->present(rec);
		SWEET_TRACE_END(SWT_PRESENT, get32(rec, 0x50), fb->fPresentBusy, 0, 0);
		fb->fStatPresentAbs += mach_absolute_time() - t0;
		if (fb->fPresentBusy) {
			IOLockLock(fb->fLock);
			fb->fDirty = true;	/* not shown: again on the next tick (fPending, maybe newer by then) */
			fb->fStDropped += fb->fPendingAbs != recAbs;	/* 0943: a newer one came meanwhile */
			IOLockUnlock(fb->fLock);
		} else if (fb->presentShown()) {      /* 1260 */
			fb->fStatPresents++;
			fb->statShown(recAbs);
			if (fb->fWakeWaitFrame && (!fb->fGPU || (sweet_fbx & SWEET_FBX_CPUPRESENT))) {
				fb->wakeFrameLatched();
			}
		}
		IOFreeData(rec, SWEET_FB_SWAP_REC_SIZE);
	}
	SWEET_WHERE(SWEET_STALL_FB, "fb:done");         /* 1311 */
}

/* 0977: with the fLock. The vsync notification to every client that has it on (values as 0121). */
void
AppleCLCD::sendVsync(uint64_t count, uint64_t now)
{
	uint64_t period = (sweet_vsync & SWEET_VSYNC_PERIOD) && fFcPeriod != 0 ? fFcPeriod : fVsyncAbs;     /* 0995 */
	if (sweet_vsyncphase != 0 && fPhasePeriodAbs != 0) {
		period = fPhasePeriodAbs;       /* 1049: the grid the ticks are on */
	}
	uint64_t host = (sweet_vsync_cont & 1) ? absolutetime_to_continuoustime(now) : now;     /* PWR-12 */
	if (__improbable(host - now != fVsyncContLogged)) {
		/* PWR-12: once per change of the offset (each AP system sleep): proof of what CA gets */
		uint64_t ns = 0;
		absolutetime_to_nanoseconds(host - now, &ns);
		fVsyncContLogged = host - now;
		IOLog("SWEET FB: vsync host time %s: +%llu ms over mach_absolute_time (time slept, kern.sweet_vsync_cont %u)\n",
		    (sweet_vsync_cont & 1) ? "continuous" : "absolute", ns / NSEC_PER_MSEC, sweet_vsync_cont);
	}
	uint64_t values[6] = {
		(uint32_t)count, (uint32_t)(count >> 32),
		(uint32_t)host, (uint32_t)(host >> 32),
		(uint32_t)period, (uint32_t)(period >> 32),
	};

	fPaceSwapped = false;
	fPaceLastAbs = now;     /* 0983 */
	sweet_tt_tick(now);     /* 1107: vsync -> submit / SwapEnd */
	if (__improbable(sweet_pace_trace & 4)) {
		sweet_pt_tick(now, vsyncOn());  /* 1114: what CA did with the previous tick; is the newest swap still pending */
	}
	sweet_swaptrace('V', (uint32_t)count);  /* 0987 */
	if (SWEET_TRACE_ON()) {        /* 0994 */
		uint32_t on = 0;
		for (unsigned int i = 0; i < fClients->getCount(); i++) {
			IOMobileFramebufferUserClient *c = (IOMobileFramebufferUserClient *)fClients->getObject(i);
			on += c->fFunc[SWEET_FB_NOTIFY_VSYNC] != 0 && c->fPort != MACH_PORT_NULL;
		}
		SWEET_TRACE(SWT_VSYNC_SEND, count, on, now, period);
	}
	for (unsigned int i = 0; i < fClients->getCount(); i++) {
		IOMobileFramebufferUserClient *client =
		    (IOMobileFramebufferUserClient *)fClients->getObject(i);
		client->notify(SWEET_FB_NOTIFY_VSYNC, values, 6);
	}
}

/*
 * 0987: with the fLock. A frame's present is done (where: 1 GPU blit fence landed, 2 CPU copy done, 3 direct scanout
 * latched; 1035: 4 blit accepted onto the ring): with sweetswapdone & 1, the swap-complete tick (type 5, the only notification CA takes).
 */
void
AppleCLCD::swapDone(uint64_t now, uint32_t where)
{
	sweet_swaptrace('D', where);
	SWEET_TRACE(SWT_SWAPDONE, where, 0, 0, 0);     /* 0994 */
	if (!(sweet_swapdone & SWEET_SWAPDONE_TICK) && !(where == 4 && (sweet_fb_early_retire & 1))) {
		return;
	}
	sweet_swapdone_events++;
	if (fPowerOff || !vsyncOn()) {
		return;
	}
	if (fPaceLastAbs != 0 && now - fPaceLastAbs < paceMinAbs()) {
		sweet_swapdone_close++;         /* a tick went out less than MIN ago: CA has one already */
		return;
	}
	sweet_swapdone_ticks++;
	sendVsync(fVsyncCount, now);
}

/*
 * 1035 (kern.sweet_fb_early_retire & 4): SwapWait poll (scalar 1 bit 31: CA's can_update_ frees the swap ring entry
 * before swap id, and the surface it holds, only when this answers 0 for id) on the 0944 queue path. Without it the
 * poll answers 0 at once (as before 1035): CA may draw into the surface of K-1 while K-1's present is still queued,
 * i.e. before its blit is on the ring, and that blit then reads the next frame (out-of-order / torn content). Busy while swap id still waits in the queue or is being presented;
 * 0 once its blit is on the ring (or it was replaced, or anything else). Source hazard: the blit reads CA's surface
 * from the ring, after the swap is retired. CA's next rendering into that surface is queued on the same ring after
 * the blit (one ring, in order, no preemption: sweet_a6xx.c), and the blit IB starts with CACHE_INVALIDATE + WFI and
 * ends with CCU flushes + CACHE_FLUSH_TS, so the GPU finishes reading before it writes the surface again. A CPU
 * write by CA into the surface (software layers) after retirement could still tear the frame: CA draws its
 * framebuffer surfaces with the GPU here (metal2vulkan). Pending over 100 ms: 0 (never stuck). With no queue: 0.
 */
IOReturn
AppleCLCD::erPoll(uint32_t id)
{
	if (!fSwapQ || (sweet_fbx & SWEET_FBX_CPUPRESENT)) {
		return kIOReturnSuccess;
	}
	IOLockLock(fLock);
	bool pending = false;
	uint64_t since = 0;
	if (sweet_er_presenting && sweet_er_presenting_id == id) {
		pending = true;
		since = fPresentRecAbs;
	}
	for (uint32_t i = 0; !pending && i < fQn; i++) {
		uint32_t s = (fQHead + i) % 2;
		if (get32(fQ + s * SWEET_FB_SWAP_REC_SIZE, 0x50) == id) {
			pending = true;
			since = fQAbs[s];
		}
	}
	if (pending && since != 0) {
		uint64_t ns;
		absolutetime_to_nanoseconds(mach_absolute_time() - since, &ns);
		if (ns > 100 * NSEC_PER_MSEC) {
			sweet_er_stale++;
			pending = false;
		}
	}
	if (pending) {
		sweet_er_busy++;
	} else {
		sweet_er_done++;
	}
	IOLockUnlock(fLock);
	return pending ? kIOReturnBusy : kIOReturnSuccess;
}

/* 0977: with the fLock. Does any client take vsync notifications now (CA turns them on while it animates)? */
bool
AppleCLCD::vsyncOn(void)
{
	for (unsigned int i = 0; i < fClients->getCount(); i++) {
		IOMobileFramebufferUserClient *client =
		    (IOMobileFramebufferUserClient *)fClients->getObject(i);
		if (client->fFunc[SWEET_FB_NOTIFY_VSYNC] != 0 && client->fPort != MACH_PORT_NULL) {
			return true;
		}
	}
	return false;
}

/* 0983: with the fLock. MIN in absolute time (at least 1 ms). */
uint64_t
AppleCLCD::paceMinAbs(void)
{
	uint64_t abs;
	nanoseconds_to_absolutetime((uint64_t)(sweet_pace_min < 1000 ? 1000 : sweet_pace_min) * 1000ULL, &abs);
	return abs;
}

/* 0983: with the fLock. May a tick go early (at a SwapEnd)? With +16 only while the swap queue is empty. */
bool
AppleCLCD::paceGate(void)
{
	if (!(sweet_pace & 16) || !fSwapQ || fQn == 0) {
		return true;
	}
	fPaceGated++;
	return false;
}

/* 0983 mode 3: the notification at last + MIN (unless a tick went out meanwhile). On the work loop. */
void
AppleCLCD::paceFired(OSObject *owner, __unused IOTimerEventSource *sender)
{
	AppleCLCD *fb = (AppleCLCD *)owner;
	uint64_t now = mach_absolute_time();
	IOLockLock(fb->fLock);
	if (fb->fPaceArmed) {
		fb->fPaceArmed = false;
		uint64_t min = fb->paceMinAbs();
		if ((sweet_pace & 7) == 3 && !fb->fPowerOff && fb->vsyncOn() &&
		    (fb->fPaceLastAbs == 0 || now - fb->fPaceLastAbs >= min - min / 8)) {
			fb->fPaceEarly++;
			fb->sendVsync(fb->fVsyncCount, now);
		}
	}
	IOLockUnlock(fb->fLock);
}

void
AppleCLCD::presentLoop(void *arg)
{
	AppleCLCD *fb = (AppleCLCD *)arg;
	bool bound = false;
	bool blitOut = false;   /* 0987: a present blit was out at the last look */
	for (;;) {
		/*
		 * 0946: while the CPU presents (sweetfbx & 8), this thread runs on a big core only: CPU6 (A76 gold; the
		 * render server takes CPU7 first, 0147/0962), boot-arg sweetfbcpu=N. Takes effect when it next blocks.
		 */
		bool want = (sweet_fbx & SWEET_FBX_CPUPRESENT) != 0;
		if (want != bound) {
			uint32_t cpu = 6;
			PE_parse_boot_argn("sweetfbcpu", &cpu, sizeof(cpu));
			struct processor *p = want ? cpu_to_processor((int)cpu) : NULL;
			if (!want || p != NULL) {
				thread_bind(p);
				IOLog("SWEET FB: present thread %s CPU%u\n", want ? "bound to" : "unbound from", cpu);
			}
			bound = want;
		}
		IOLockLock(fb->fLock);
		for (;;) {
			/* 0944: a queued frame goes at once (a put-off one again 1 ms later) */
			bool queued = fb->fSwapQ && fb->fQn != 0 && !fb->fPowerOff;
			if (fb->fPresentReq || (queued && mach_absolute_time() >= fb->fQRetry)) {
				break;
			}
			bool out = sweet_gpu_present_poll();
			if (blitOut && !out && !(sweet_fb_early_retire & 1)) {
				fb->swapDone(mach_absolute_time(), 1);  /* 0987: the present blit's fence landed (1035 & 1: at acceptance) */
			}
			if (blitOut && !out && (sweet_fb_early_retire & 2) && queued && fb->fQRetry != 0) {
				fb->fQRetry = 0;                        /* 1035: the IB slot / back buffer is free now: try at once */
				sweet_er_kick++;
				blitOut = out;
				continue;
			}
			blitOut = out;
			if (fb->fSwapQ && out) {
				sweet_gpu_flip_poll();	/* 0944: a landed frame flips at once, latched by the next TE */
				if (fb->fWakeWaitFrame && sweet_gpu_flip_count() != fb->fWakeFlipBase) {
					fb->wakeFrameLatched();
				}
			}
			if (out || queued) {
				/* 0943: a blit is out: look at its fence every 1 ms (the stats' blit->fence latency) */
				uint64_t dl;
				clock_interval_to_deadline(1, kMillisecondScale, &dl);
				IOLockSleepDeadline(fb->fLock, &fb->fPresentReq, dl, THREAD_UNINT);
			} else {
				IOLockSleep(fb->fLock, &fb->fPresentReq, THREAD_UNINT);
			}
		}
		if (!fb->fPresentReq) {
			/* 0944: the oldest queued frame to the panel */
			uint32_t h = fb->fQHead;
			memcpy(fb->fPresentRec, fb->fQ + h * SWEET_FB_SWAP_REC_SIZE, SWEET_FB_SWAP_REC_SIZE);
			fb->fPresentRecAbs = fb->fQAbs[h];
			sweet_er_presenting = true;     /* 1035: still pending for SwapWait until present() has queued it */
			sweet_er_presenting_id = get32(fb->fPresentRec, 0x50);
			IOLockUnlock(fb->fLock);
			uint64_t t0 = mach_absolute_time();
			fb->fPresentBusy = false;
			fb->fPresentingAbs = fb->fPresentRecAbs;	/* 0946 */
			SWEET_TRACE_START(SWT_PRESENT, get32(fb->fPresentRec, 0x50), 0, 0, 0);       /* 0994 */
			fb->present(fb->fPresentRec);
			SWEET_TRACE_END(SWT_PRESENT, get32(fb->fPresentRec, 0x50), fb->fPresentBusy, 0, 0);
			fb->fStatPresentAbs += mach_absolute_time() - t0;
			bool shown = !fb->fPresentBusy, pop = shown;
			IOLockLock(fb->fLock);
			if (!shown) {
				/* the GPU still has the present before last (or a flip is not latched): a newer frame replaces it */
				pop = fb->fQn >= 2;
				fb->fStDropped += pop;
				clock_interval_to_deadline(1, kMillisecondScale, &fb->fQRetry);
			} else {
				fb->fQRetry = 0;
			}
			if (pop && fb->fQn != 0 && fb->fQHead == h) {
				fb->fQHead = (h + 1) % 2;
				fb->fQn--;
				IOLockWakeup(fb->fLock, &fb->fQn, true);   /* a held SwapEnd may go on */
			}
			sweet_er_presenting = false;
			if (shown && (sweet_fb_early_retire & 1) && !(sweet_fbx & SWEET_FBX_CPUPRESENT)) {
				/* 1035: the blit is on the ring, behind the frame's rendering and ahead of anything CA queues next */
				sweet_er_acc++;
				fb->swapDone(mach_absolute_time(), 4);
			}
			IOLockUnlock(fb->fLock);
			if (shown && fb->presentShown()) {      /* 1260 */
				fb->fStatPresents++;
				fb->statShown(fb->fPresentRecAbs);
				if (sweet_fbx & SWEET_FBX_CPUPRESENT) {
					IOLockLock(fb->fLock);
					fb->swapDone(mach_absolute_time(), 2);  /* 0987: the CPU copy is done */
					IOLockUnlock(fb->fLock);
				}
				if (fb->fWakeWaitFrame && (!fb->fGPU || (sweet_fbx & SWEET_FBX_CPUPRESENT))) {
					fb->wakeFrameLatched();
				}
			}
			continue;
		}
		fb->fPresentReq = false;
		if (fb->fSwapQ && fb->fDirty) {
			fb->fQn = 0;    /* 0944: the display came back on: the latest frame, not the queued ones */
			IOLockWakeup(fb->fLock, &fb->fQn, true);
		}
		bool go = fb->fDirty && !fb->fPowerOff;
		if (go) {
			memcpy(fb->fPresentRec, fb->fPending, SWEET_FB_SWAP_REC_SIZE);
			fb->fPresentRecAbs = fb->fPendingAbs;
			fb->fDirty = false;
		}
		IOLockUnlock(fb->fLock);
		if (go) {
			uint64_t t0 = mach_absolute_time();
			fb->fPresentBusy = false;
			fb->fPresentingAbs = fb->fPresentRecAbs;	/* 0946 */
			SWEET_TRACE_START(SWT_PRESENT, get32(fb->fPresentRec, 0x50), 0, 0, 0);       /* 0994 */
			fb->present(fb->fPresentRec);
			SWEET_TRACE_END(SWT_PRESENT, get32(fb->fPresentRec, 0x50), fb->fPresentBusy, 0, 0);
			fb->fStatPresentAbs += mach_absolute_time() - t0;
			if (fb->fPresentBusy) {
				IOLockLock(fb->fLock);
				fb->fDirty = true;
				fb->fStDropped += fb->fPendingAbs != fb->fPresentRecAbs;	/* 0943 */
				IOLockUnlock(fb->fLock);
			} else if (fb->presentShown()) {      /* 1260 */
				fb->fStatPresents++;
				fb->statShown(fb->fPresentRecAbs);
				if (sweet_fbx & SWEET_FBX_CPUPRESENT) {
					IOLockLock(fb->fLock);
					fb->swapDone(mach_absolute_time(), 2);  /* 0987: the CPU copy is done */
					IOLockUnlock(fb->fLock);
				}
				if (fb->fWakeWaitFrame && (!fb->fGPU || (sweet_fbx & SWEET_FBX_CPUPRESENT))) {
					fb->wakeFrameLatched();
				}
			}
		}
	}
}

void
AppleCLCD::addClient(IOMobileFramebufferUserClient *client)
{
	IOLockLock(fLock);
	fClients->setObject(client);
	IOLockUnlock(fLock);
}

void
AppleCLCD::removeClient(IOMobileFramebufferUserClient *client)
{
	IOLockLock(fLock);
	unsigned int i = fClients->getNextIndexOfObject(client, 0);
	if (i != (unsigned int)-1) {
		fClients->removeObject(i);
	}
	IOLockUnlock(fLock);
}

static uint32_t
get32(const uint8_t *p, uint32_t off)
{
	uint32_t v;
	memcpy(&v, p + off, 4);
	return v;
}

/*
 * 1261: the layers a SwapEnd sets. CA (QuartzCore 16.7) sends mask 0x7 / 0x80000007 with layers 1 and 2 naming
 * no surface (id 0) once it has used, or wants off, a second hardware layer: after a tap-to-focus in Camera, a
 * camera switch, a backboardd restart. Those are layers turned off, not content; bit 31 is a flag, not a layer.
 * Every path required exactly one bit, so such frames were neither scanned out nor presented ("not fitted": the
 * panel froze until CA went back to mask 0x1). kern.sweet_present_nolayer 1 (default): the mask without the bits
 * above the layers and without layers that name no surface; 0 = the raw mask (before 1261).
 */
extern "C" uint32_t sweet_present_nolayer;
uint32_t sweet_present_nolayer = 1;
static uint32_t sweet_nolayer_st;       /* 1261: presented swaps whose mask the rule changed, this 5 s */

static uint32_t
sweet_swap_mask(const uint8_t *rec, bool count = false)
{
	uint32_t raw = get32(rec, 0x104);
	if (!sweet_present_nolayer) {
		return raw;
	}
	uint32_t mask = raw & ((1u << SWEET_FB_LAYERS) - 1);
	for (uint32_t l = 0; l < SWEET_FB_LAYERS; l++) {
		if ((mask & (1u << l)) && get32(rec, 0x54 + 4 * l) == 0) {
			mask &= ~(1u << l);
		}
	}
	if (count && mask != raw) {
		sweet_nolayer_st++;
	}
	return mask;
}

/*
 * 1262: a swap's layers as Apple's display driver takes them. The SwapEnd record is IOMFB's swap record (the layout
 * the Asahi DCP driver documents as struct dcp_swap): swap id 0x50, per layer l < 4 the surface id 0x54 + 4l, the
 * source rectangle 0x64 + 16l (x, y, w, h, surface pixels), surface flags 0xa4 + 4l, 0xb4 + 4l, the destination
 * rectangle 0xc4 + 16l (x, y, w, h, display points 1125x2436), the layers this swap sets 0x104. A layer the mask sets
 * takes its new surface (id 0: off, 1261); a layer the mask does not name keeps what it had. Photos' All Photos: l0 =
 * the photo grid (Photos' own surfaces), l1 = backboardd's frame with transparent holes over it; CA sends 0x7 when
 * both change and 0x2 while only l1 does, so every frame has two live layers.
 * kern.sweet_present_layers 1: every SwapEnd is completed with the layers it keeps (its record then names every live
 * layer, so the direct scanout leaves a frame of 2+ layers to the present path) and presentGPU composites 2-4 live
 * layers (sweet_gpu_present_layers: layer 0 copied, the ones above blended source-over, each scaled from its source
 * to its destination rectangle). 1 is the default (2026-11-19); 0 = one layer only, as before 1262. The layer state is kept either way.
 */
extern "C" uint32_t sweet_present_layers;
uint32_t sweet_present_layers = 7;	/* 1263: default 7 since 2026-11-19 (owner): bit 0 composite, bit 1 premultiplied, bit 2 third panel buffer; 3 = two buffers; 1 = 1262's blend; 0 = off */
extern "C" uint32_t sweet_mdp_layers;
uint32_t sweet_mdp_layers = 0x31u;      /* DSP-01/02/05: bit 0=2L, 1=1L, 2=trace, 3=DMA0-2 1:1, 4=3L(DMA2), 5=VIG0 NV12/scaled */
static struct {
	uint32_t id[SWEET_FB_LAYERS];
	uint8_t  src[SWEET_FB_LAYERS][16], dst[SWEET_FB_LAYERS][16];
	uint32_t flags[SWEET_FB_LAYERS], unk[SWEET_FB_LAYERS];
} sweet_lay;
static uint32_t sweet_lay_st[5];        /* 1262, this 5 s: swaps completed, composites, layers in them, failed, busy */

static void
put32(uint8_t *p, uint32_t off, uint32_t v)
{
	memcpy(p + off, &v, 4);
}

/* 1262: with the framebuffer's lock, at SwapEnd, before anything reads the record. */
static void
sweet_swap_layers_fill(uint8_t *rec)
{
	uint32_t raw = get32(rec, 0x104), set = raw & ((1u << SWEET_FB_LAYERS) - 1), add = 0;
	if (set == 0) {
		return;         /* changes no layer */
	}
	for (uint32_t l = 0; l < SWEET_FB_LAYERS; l++) {
		if (set & (1u << l)) {
			sweet_lay.id[l] = get32(rec, 0x54 + 4 * l);
			memcpy(sweet_lay.src[l], rec + 0x64 + 16 * l, 16);
			memcpy(sweet_lay.dst[l], rec + 0xc4 + 16 * l, 16);
			sweet_lay.flags[l] = get32(rec, 0xa4 + 4 * l);
			sweet_lay.unk[l] = get32(rec, 0xb4 + 4 * l);
		} else if (sweet_present_layers && sweet_lay.id[l] != 0) {
			put32(rec, 0x54 + 4 * l, sweet_lay.id[l]);
			memcpy(rec + 0x64 + 16 * l, sweet_lay.src[l], 16);
			memcpy(rec + 0xc4 + 16 * l, sweet_lay.dst[l], 16);
			put32(rec, 0xa4 + 4 * l, sweet_lay.flags[l]);
			put32(rec, 0xb4 + 4 * l, sweet_lay.unk[l]);
			add |= 1u << l;
		}
	}
	if (add != 0) {
		put32(rec, 0x104, raw | add);
		sweet_lay_st[0]++;
	}
}

static uint32_t sweet_fb_swaps_logged;

/* Copy each enabled layer's surface into the panel memory (no scaling). */
/*
 * A swap only records the frame: copying 10 MB into the panel on every
 * swap (backboardd presents at 60 Hz) took the whole CPU. The vsync timer
 * shows the latest frame every fFlushTicks ticks (boot-arg sweetfb_hz,
 * default 10 Hz).
 */
/*
 * GPU-23: kern.sweet_fb_recdiff N (default 0) logs the next N swaps' changed 32-bit words against the previous swap
 * ("SWEET FBREC: +0xOFF old>new", words 0x50 (swap id) and 0x104 left out), to find which field carries the EDR factor
 * QuartzCore hands the display while CoreBrightness boosts the panel for HDR. Each swap counts, logged or not.
 */
extern "C" {
uint32_t sweet_fb_recdiff = 0;
}
static uint32_t sweet_fb_recprev[SWEET_FB_SWAP_REC_SIZE / 4];
static bool sweet_fb_rechave;

static void
sweet_fb_recdiff_log(const uint8_t *rec)
{
	uint32_t left = __atomic_load_n(&sweet_fb_recdiff, __ATOMIC_RELAXED);
	if (left == 0 || !__atomic_compare_exchange_n(&sweet_fb_recdiff, &left, left - 1, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
		return;
	}
	char line[240];
	size_t at = (size_t)snprintf(line, sizeof(line), "SWEET FBREC: swap %u:", get32(rec, 0x50));
	uint32_t n = 0;
	for (uint32_t o = 0; o + 4 <= SWEET_FB_SWAP_REC_SIZE; o += 4) {
		uint32_t v = get32(rec, o);
		if (sweet_fb_rechave && v != sweet_fb_recprev[o / 4] && o != 0x50 && o != 0x104) {
			if (at + 32 < sizeof(line)) {
				at += (size_t)snprintf(line + at, sizeof(line) - at, " +%#x %#x>%#x", o, sweet_fb_recprev[o / 4], v);
			}
			n++;
		}
		sweet_fb_recprev[o / 4] = v;
	}
	if (!sweet_fb_rechave) {
		/* the first one: its non-zero words, so the fields that never change are known too */
		for (uint32_t o = 0; o + 4 <= SWEET_FB_SWAP_REC_SIZE; o += 4) {
			uint32_t v = get32(rec, o);
			if (v != 0 && at + 24 < sizeof(line)) {
				at += (size_t)snprintf(line + at, sizeof(line) - at, " %#x=%#x", o, v);
			} else if (v != 0 && at + 2 < sizeof(line)) {
				IOLog("%s\n", line);
				at = (size_t)snprintf(line, sizeof(line), "SWEET FBREC: (cont)");
				at += (size_t)snprintf(line + at, sizeof(line) - at, " %#x=%#x", o, v);
			}
		}
		sweet_fb_rechave = true;
		IOLog("%s\n", line);
		return;
	}
	if (n != 0) {
		IOLog("%s%s\n", line, at + 32 >= sizeof(line) ? " ..." : "");
	}
}

void
AppleCLCD::swap(const uint8_t *rec)
{
	uint64_t now = mach_absolute_time();
	uint32_t fence = sweet_gpu_fence_submitted();   /* 0949: CA's rendering of this frame is at or before it */
	SWEET_TRACE_START(SWT_SWAP, get32(rec, 0x50), fence, get32(rec, 0x104), 0);      /* 0994 */
	if (__improbable(sweet_fb_recdiff != 0)) {
		sweet_fb_recdiff_log(rec);      /* GPU-23: which swap-record words change (EDR factor hunt) */
	}
	if (__improbable(sweet_scan_auto_armed)) {
		sweet_scan_auto(this, rec);     /* 1046: before this frame's sweet_scan_live() check, so it already counts */
	}
	IOLockLock(fLock);
	fSwapFence[fSwapFenceNext].abs = now;
	fSwapFence[fSwapFenceNext].fence = fence;
	fSwapFenceNext = (fSwapFenceNext + 1) % 4;
	/* 0943: swap->swap interval (ms buckets, pauses over 500 ms not counted), and frames never shown */
	if (fStLastSwap != 0) {
		uint64_t ns;
		absolutetime_to_nanoseconds(now - fStLastSwap, &ns);
		uint64_t t = ns / 100000;       /* 0.1 ms */
		if (t <= 5000) {
			fStBucket[t <= 111 ? 0 : t <= 180 ? 1 : t <= 260 ? 2 : t <= 350 ? 3 : 4]++;
		}
	}
	static uint64_t flowing;
	if (flowing == 0) {
		nanoseconds_to_absolutetime(50 * NSEC_PER_MSEC, &flowing);
	}
	if (fStLastSwap != 0 && now - fStLastSwap < flowing) {
		sweet_cpufreq_boost(1);         /* 0970: frames flowing (< 50 ms apart): animation boost */
	}
	sweet_cpufreq_frame();          /* 1037: frames flow: hold every cluster >= kern.sweet_gov_framehold % (0 = off) */
	fStLastSwap = now;
	fStSwaps++;
	fStDropped += fDirty;
	if ((sweet_pace & 7) == 1) {
		/* 0977: the frame in flight is done: a tick held for it goes now (0983 +16: if the queue is empty) */
		fPaceSwapped = true;
		if (fPaceOwed && !fPowerOff && paceGate()) {
			fPaceOwed = false;
			fPaceAtSwap++;
			if (fNextVsync > now) {
				fPaceAheadAbs += fNextVsync - now;
			}
			sendVsync(fPaceOwedCount, now);
		}
	} else if (((sweet_pace & 7) == 2 || (sweet_pace & 7) == 3) && !fPowerOff && vsyncOn() && paceGate()) {
		/* 0983: render-ahead: CA may start its next frame now rather than at the next tick */
		uint64_t min = paceMinAbs();
		if (fPaceLastAbs == 0 || now - fPaceLastAbs >= min) {
			fPaceEarly++;
			fPaceAtSwap++;
			if (fNextVsync > now) {
				fPaceAheadAbs += fNextVsync - now;
			}
			sendVsync(fVsyncCount, now);
		} else if ((sweet_pace & 7) == 3 && !fPaceArmed && fPaceTimer != NULL && fPaceLastAbs + min < fNextVsync) {
			fPaceArmed = true;
			fPaceTimer->wakeAtTime(fPaceLastAbs + min);
		}
	}
	if (fPowerOff) {
		/* DSP-17: ignore swaps arriving after display off so they never re-enter scanout or poison fPending */
		IOLockUnlock(fLock);
		SWEET_TRACE_END(SWT_SWAP, get32(rec, 0x50), 3, 0, 0);
		return;
	}
	if (sweet_scan_live()) {
		/* 0976: a frame on a scanout-slot surface goes to the display engine itself */
		IOLockUnlock(fLock);
		vidleKick();    /* 1310: a frame (fStLastSwap set under the fLock, so a tick that stopped is seen): ticks again */
		/* 0989: the swapper's own last submit (its frame), not the latest of any client's */
		uint32_t own = sweet_gpu_fence_of(proc_selfpid());
		if (sweet_scan_swap(this, rec, now, own != 0 && (int32_t)(fence - own) >= 0 ? own : fence)) {
			SWEET_TRACE_END(SWT_SWAP, get32(rec, 0x50), 1, 0, 0);    /* 0994 */
			return;
		}
		IOLockLock(fLock);
		if (fPowerOff) {
			IOLockUnlock(fLock);
			SWEET_TRACE_END(SWT_SWAP, get32(rec, 0x50), 3, 0, 0);
			return;
		}
	}
	if (fSwapQ && queueSwap(rec, now)) {
		IOLockUnlock(fLock);
		vidleKick();    /* 1310 */
		SWEET_TRACE_END(SWT_SWAP, get32(rec, 0x50), 2, 0, 0);    /* 0994 */
		return;
	}
	memcpy(fPending, rec, SWEET_FB_SWAP_REC_SIZE);
	fPendingAbs = now;
	fPendingValid = true;
	fDirty = true;
	IOLockUnlock(fLock);
	vidleKick();    /* 1310 */
	SWEET_TRACE_END(SWT_SWAP, get32(rec, 0x50), 0, 0, 0);    /* 0994 */
	if ((++sweet_fb_swap_count % 1000) == 0) {
		IOLog("SWEET FB: %llu swaps\n", sweet_fb_swap_count);
	}
}

/*
 * ---- 0943: frame statistics, display modes, refresh rate ----
 *
 * One line every 5 s while frames come (tools parse it; keep the format):
 *   SWEET FB: 5s: swaps N shown N dropped N | le11 a le18 b le26 c le35 d gt35 e | p50 X.X p95 Y.Y ms |
 *   blitq Q us fence F us | hz H
 * swaps = SwapEnds, shown = frames that went to the panel (blit queued or CPU copy done), dropped = frames
 * replaced before they were shown; le11..gt35 = swap->swap intervals (<= 11.1, 18, 26, 35 ms, longer; pauses
 * over 500 ms not counted); p50/p95 = intervals between shown frames; blitq = mean SwapEnd -> blit queued,
 * fence = mean blit queued -> its fence seen signalled (polled every 1 ms); hz = the panel's rate.
 */
void
AppleCLCD::statShown(uint64_t swapAbs)
{
	uint64_t now = mach_absolute_time();
	SWEET_TRACE(SWT_SHOWN, swapAbs, 0, 0, 0);       /* 0994 */
	IOLockLock(fLock);
	fStShown++;
	OSAddAtomic64(1, &sweet_fb_frames);    /* 1060 */
	if (swapAbs != 0 && now > swapAbs) {
		fStBlitqAbs += now - swapAbs;
		fStBlitqN++;
	}
	if (fStLastShown != 0) {
		uint64_t ns;
		absolutetime_to_nanoseconds(now - fStLastShown, &ns);
		uint64_t t = ns / 100000;       /* 0.1 ms */
		if (t < 5000) {
			fStHist[t < SWEET_FB_HIST_FINE ? t : SWEET_FB_HIST_FINE + (t - SWEET_FB_HIST_FINE) / 10]++;
			fStHistN++;
		}
	}
	fStLastShown = now;
	IOLockUnlock(fLock);
}

/* The interval (0.1 ms) under which pct % of the shown frames' intervals are. With fLock. */
static uint32_t
sweet_fb_pct(const uint16_t *hist, uint32_t n, uint32_t pct)
{
	uint32_t want = (n * pct + 99) / 100, acc = 0;
	for (uint32_t i = 0; n != 0 && i < SWEET_FB_HIST; i++) {
		acc += hist[i];
		if (acc >= want) {
			return i < SWEET_FB_HIST_FINE ? i : SWEET_FB_HIST_FINE + (i - SWEET_FB_HIST_FINE) * 10;
		}
	}
	return 0;
}

void
AppleCLCD::statLine(uint64_t now)
{
	uint64_t win;
	nanoseconds_to_absolutetime(5000000000ULL, &win);
	IOLockLock(fLock);
	if (fStWin == 0) {
		fStWin = now;
	}
	if (now - fStWin < win) {
		IOLockUnlock(fLock);
		return;
	}
	uint32_t swaps = fStSwaps, shown = fStShown, dropped = fStDropped, b[5];
	memcpy(b, fStBucket, sizeof(b));
	uint32_t p50 = sweet_fb_pct(fStHist, fStHistN, 50), p95 = sweet_fb_pct(fStHist, fStHistN, 95);
	uint64_t blitq = 0, fence = 0, fenceN = 0, vis = 0, visN = 0, cpu = 0, cpuN = fStCpuN, cvis = 0, cvisN = fStVisN;
	absolutetime_to_nanoseconds(fStCpuAbs, &cpu);
	absolutetime_to_nanoseconds(fStVisAbs, &cvis);
	fStCpuAbs = fStVisAbs = 0;
	fStCpuN = fStVisN = 0;
	uint64_t gw = 0, gwN = fStWaitN, gwLate = fStWaitLate;  /* 0949 */
	absolutetime_to_nanoseconds(fStWaitAbs, &gw);
	fStWaitAbs = 0;
	fStWaitN = fStWaitLate = 0;
	absolutetime_to_nanoseconds(fStBlitqAbs, &blitq);
	blitq = fStBlitqN ? blitq / 1000 / fStBlitqN : 0;
	uint32_t pHeld = fPaceHeld, pAt = fPaceAtSwap, pLapsed = fPaceLapsed;   /* 0977 */
	uint32_t pEarly = fPaceEarly, pSkip = fPaceSkipped, pGated = fPaceGated, pDog = fPaceDog;      /* 0983 */
	fPaceEarly = fPaceSkipped = fPaceGated = fPaceDog = 0;
	uint64_t pAhead = 0;
	absolutetime_to_nanoseconds(fPaceAheadAbs, &pAhead);
	fPaceHeld = fPaceAtSwap = fPaceLapsed = 0;
	fPaceAheadAbs = 0;
	uint32_t erAcc = sweet_er_acc, erBusy = sweet_er_busy, erDone = sweet_er_done, erStale = sweet_er_stale,
	    erKick = sweet_er_kick;       /* 1035 */
	sweet_er_acc = sweet_er_busy = sweet_er_done = sweet_er_stale = sweet_er_kick = 0;
	fStWin = now;
	fStSwaps = fStShown = fStDropped = fStBlitqN = fStHistN = 0;
	if (sweet_vlock) {
		IOLockUnlock(fLock);
		vsyncLockLine();        /* 1042 */
		IOLockLock(fLock);
	}
	if (sweet_vsyncphase) {
		IOLockUnlock(fLock);
		vsyncPhaseLine();       /* 1049 */
		IOLockLock(fLock);
	}
	fStBlitqAbs = 0;
	bzero(fStBucket, sizeof(fStBucket));
	bzero(fStHist, sizeof(fStHist));
	IOLockUnlock(fLock);
	sweet_gpu_present_landed(&fence, &fenceN);
	absolutetime_to_nanoseconds(fence, &fence);
	fence = fenceN ? fence / 1000 / fenceN : 0;
	/* 0946: SwapEnd -> panel-visible (GPU blit landed, or CPU copy done) over both paths; CPU copy time */
	sweet_gpu_present_visible(&vis, &visN);
	absolutetime_to_nanoseconds(vis, &vis);
	vis = visN + cvisN ? (vis + cvis) / 1000 / (visN + cvisN) : 0;
	cpu = cpuN ? cpu / 1000 / cpuN : 0;
	gw = gwN ? gw / 1000 / gwN : 0;
	if (swaps == 0 && shown == 0) {
		return;
	}
	IOLog("SWEET FB: 5s: swaps %u shown %u dropped %u | le11 %u le18 %u le26 %u le35 %u gt35 %u | "
	    "p50 %u.%u p95 %u.%u ms | blitq %llu us fence %llu us | hz %u | vis %llu us cpu %llu us gpuwait %llu us late %llu\n", swaps, shown,
	    dropped, b[0], b[1], b[2], b[3], b[4], p50 / 10, p50 % 10, p95 / 10, p95 % 10, blitq, fence, fHz, vis, cpu, gw, gwLate);
	{
		/* 1260: what the presents did; the layer masks of the swaps presented (non-direct) */
		uint32_t po[SWEET_PO_N], pm[16];
		IOLockLock(fLock);
		memcpy(po, sweet_po_st, sizeof(po));
		memcpy(pm, sweet_po_masks, sizeof(pm));
		bzero(sweet_po_st, sizeof(sweet_po_st));
		bzero(sweet_po_masks, sizeof(sweet_po_masks));
		IOLockUnlock(fLock);
		uint32_t nl = sweet_nolayer_st;
		sweet_nolayer_st = 0;
		if (po[0] + po[1] + po[2] + po[3] + po[4] != 0) {
			IOLog("SWEET FB: 5s present (1260): drawn %u kept %u not-fitted %u ubwc %u mdp-test %u | masks 0:%u 1:%u 2:%u "
			    "3:%u 4:%u other %u | honest %u | off layers in %u (nolayer %u)\n", po[SWEET_PO_DRAWN], po[SWEET_PO_KEEP],
			    po[SWEET_PO_NOTFIT], po[SWEET_PO_UBWC], po[SWEET_PO_MDPBUSY], pm[0], pm[1], pm[2], pm[3], pm[4],
			    po[0] + po[1] + po[2] + po[3] + po[4] - pm[0] - pm[1] - pm[2] - pm[3] - pm[4], sweet_present_honest,
			    nl, sweet_present_nolayer);
		}
		/* 1262 */
		uint32_t ls[5];
		IOLockLock(fLock);
		memcpy(ls, sweet_lay_st, sizeof(ls));
		bzero(sweet_lay_st, sizeof(sweet_lay_st));
		IOLockUnlock(fLock);
		if (sweet_present_layers || ls[0] + ls[1] + ls[3] + ls[4] != 0) {
			uint32_t gl, gus, lus, fw, sb, b3;
			sweet_gpu_layers_stats(&gl, &gus, &lus, &fw, &sb, &b3);       /* 1263 */
			IOLog("SWEET FB: 5s layers (1262): completed %u | composited %u (layers %u) failed %u busy %u | layers %#x | "
			    "1263: landed %u gpu %u us fence %u us | busy flip %u slot %u | buf3 %u\n",
			    ls[0], ls[1], ls[2], ls[3], ls[4], sweet_present_layers, gl, gus, lus, fw, sb, b3);
		}
	}
	if (sweet_fb_early_retire || erAcc || erBusy || erKick) {
		/* 1035: swaps retired at ring acceptance; SwapWait polls busy/done/stale; present re-kicks at the vsync tick */
		IOLog("SWEET FB: early retire 5s: retired %u | polls busy %u done %u stale %u | rekick %u | mode %d\n",
		    erAcc, erBusy, erDone, erStale, erKick, sweet_fb_early_retire);
	}
	if (sweet_pace) {
		/* 0977: ticks held for a SwapEnd, sent at one (and how much before the next tick), lapsed to the next tick */
		IOLog("SWEET FB: pace 5s: held %u at-swap %u (%llu us before the next tick) lapsed %u | early %u skipped %u "
		    "gated %u dog %u | pace %u min %u\n", pHeld, pAt, pAt ? pAhead / 1000 / pAt : 0, pLapsed, pEarly, pSkip,
		    pGated, pDog, sweet_pace, sweet_pace_min);
	}
}

/* sweetfbx & 2: has the CPU locked the surface for writing (IOSurface seed bumped) since its last present? */
bool
AppleCLCD::cpuWrote(SweetSurface *s)
{
	/* the seed: u32 at +0xc of the shared state page (SweetSurface.cpp SWEET_SURFACE_STATE_SEED), bumped by
	 * every unlock that was not read-only */
	uint32_t seed = s->state != NULL ? *(volatile uint32_t *)((uint8_t *)s->state->getBytesNoCopy() + 0xc) : 0;
	static uint32_t logs;
	for (uint32_t i = 0; i < sizeof(fSeen) / sizeof(fSeen[0]); i++) {
		if (fSeen[i].s == s && fSeen[i].id == s->id) {
			bool wrote = fSeen[i].seed != seed &&
			    (sweet_surf_coh_get() == 0 || !__atomic_load_n(&s->cohClean, __ATOMIC_ACQUIRE));
			fSeen[i].seed = seed;
			if (logs < 6) {
				logs++;
				IOLog("SWEET FB: surface %u seed %u: %s\n", s->id, seed, wrote ? "CPU-written, cleaned" : "clean skipped");
			}
			return wrote;
		}
	}
	fSeen[fSeenNext].s = s;
	fSeen[fSeenNext].id = s->id;
	fSeen[fSeenNext].seed = seed;
	fSeenNext = (fSeenNext + 1) % (sizeof(fSeen) / sizeof(fSeen[0]));
	return true;    /* first present seen: clean */
}

static void
sweet_fb_set_number(OSDictionary *d, const char *key, uint64_t v)
{
	OSNumber *n = OSNumber::withNumber(v, 32);
	if (n != NULL) {
		d->setObject(key, n);
		n->release();
	}
}

/*
 * 0990 (boot-arg sweetiomfbprops=1): the display pipe's source limits. QuartzCore os_logs "kIOMFB... missing!" when
 * the framebuffer service lacks them; the key strings (imgdump grep in QuartzCore and IOMobileFramebuffer, r39):
 * IOMFBMaxSrcPixels = { MaxSrcBufferWidth, MaxSrcBufferHeight, MaxSrcRectWidth, MaxSrcRectTotal } (read by CA's
 * maximumSourceRectPixels / maximumSourceRectWidth) and IOMFBMaxCompressedSizeInBytes. Values: buffers up to 16384,
 * a 4096-wide source rectangle, two 1125x2436 frames of source pixels in all, one uncompressed frame's bytes.
 */
void
AppleCLCD::publishSourceLimits(void)
{
	uint32_t on = 0;
	PE_parse_boot_argn("sweetiomfbprops", &on, sizeof(on));
	if (!on) {
		return;
	}
	OSDictionary *px = OSDictionary::withCapacity(4);
	if (px != NULL) {
		sweet_fb_set_number(px, "MaxSrcBufferWidth", 16384);
		sweet_fb_set_number(px, "MaxSrcBufferHeight", 16384);
		sweet_fb_set_number(px, "MaxSrcRectWidth", 4096);
		sweet_fb_set_number(px, "MaxSrcRectTotal", 2ULL * fLogicalW * fLogicalH);
		setProperty("IOMFBMaxSrcPixels", px);
		px->release();
	}
	OSNumber *n = OSNumber::withNumber(4ULL * fLogicalW * fLogicalH, 32);
	if (n != NULL) {
		setProperty("IOMFBMaxCompressedSizeInBytes", n);
		n->release();
	}
	IOLog("SWEET FB: source limits published (IOMFBMaxSrcPixels, IOMFBMaxCompressedSizeInBytes)\n");
}

/* DSP-05/07 B.2: publish IOMFBScalingLimits + clamp MaxSrcRectWidth=2560 (SM7250 QSEED3LITE max line width) */
void
AppleCLCD::publishScalingLimits(bool on)
{
	if (!on) {
		removeProperty("IOMFBScalingLimits");
		uint32_t iomfbprops = 0;
		PE_parse_boot_argn("sweetiomfbprops", &iomfbprops, sizeof(iomfbprops));
		if (iomfbprops != 0) {
			publishSourceLimits();
		} else {
			removeProperty("IOMFBMaxSrcPixels");
		}
		IOLog("SWEET FB: IOMFBScalingLimits removed\n");
		return;
	}
	OSDictionary *sl = OSDictionary::withCapacity(4);
	if (sl != NULL) {
		sweet_fb_set_number(sl, "RGBLayer_MinScaleFraction", 4);
		sweet_fb_set_number(sl, "RGBLayer_MaxScale", 20);
		sweet_fb_set_number(sl, "YUVLayer_MinScaleFraction", 4);
		sweet_fb_set_number(sl, "YUVLayer_MaxScale", 20);
		setProperty("IOMFBScalingLimits", sl);
		sl->release();
	}
	/* Always clamp MaxSrcRectWidth=2560 even if publishSourceLimits() already set 4096 */
	OSDictionary *px = OSDictionary::withCapacity(4);
	if (px != NULL) {
		sweet_fb_set_number(px, "MaxSrcBufferWidth", 16384);
		sweet_fb_set_number(px, "MaxSrcBufferHeight", 16384);
		sweet_fb_set_number(px, "MaxSrcRectWidth", 2560);
		sweet_fb_set_number(px, "MaxSrcRectTotal", 2ULL * fLogicalW * fLogicalH);
		setProperty("IOMFBMaxSrcPixels", px);
		px->release();
	}
	IOLog("SWEET FB: IOMFBScalingLimits published (RGB/YUV min 1/4 max 20x, MaxSrcRectWidth 2560)\n");
}

/*
 * sweetfbx & 1: the display's mode as CoreAnimation reads it from IOMFB (TimingElements, ColorElements; the
 * current one by GetBlock 0x40): one timing, the presented size at the panel's rate (16.16), 8-bit RGB.
 * As upstream hackios MiniIOMobileFramebuffer (publishModes).
 */
#define SWEET_FB_TIMING_ID      1
#define SWEET_FB_COLOR_ID       1
void
AppleCLCD::publishModes(void)
{
	OSDictionary *timing = OSDictionary::withCapacity(8), *horizontal = OSDictionary::withCapacity(4);
	OSDictionary *vertical = OSDictionary::withCapacity(4), *color = OSDictionary::withCapacity(8);
	OSArray *timings = OSArray::withCapacity(1), *colors = OSArray::withCapacity(1);
	uint64_t rate = (uint64_t)fHz << 16;
	if (timing != NULL && horizontal != NULL && vertical != NULL && color != NULL && timings != NULL && colors != NULL) {
		sweet_fb_set_number(color, "ID", SWEET_FB_COLOR_ID);
		sweet_fb_set_number(color, "PixelEncoding", 0);         /* RGB 4:4:4 */
		sweet_fb_set_number(color, "Depth", 8);
		sweet_fb_set_number(color, "Colorimetry", 1);
		sweet_fb_set_number(color, "EOTF", 1);
		sweet_fb_set_number(color, "DynamicRange", 0);
		sweet_fb_set_number(color, "Score", 1);
		color->setObject("IsVirtual", kOSBooleanFalse);
		colors->setObject(color);
		sweet_fb_set_number(horizontal, "Active", fLogicalW);
		sweet_fb_set_number(horizontal, "Total", fLogicalW);
		sweet_fb_set_number(horizontal, "SyncRate", rate);
		sweet_fb_set_number(horizontal, "PreciseSyncRate", rate);
		sweet_fb_set_number(vertical, "Active", fLogicalH);
		sweet_fb_set_number(vertical, "Total", fLogicalH);
		sweet_fb_set_number(vertical, "SyncRate", rate);
		sweet_fb_set_number(vertical, "PreciseSyncRate", rate);
		sweet_fb_set_number(timing, "ID", SWEET_FB_TIMING_ID);
		sweet_fb_set_number(timing, "Score", 1);
		timing->setObject("IsVirtual", kOSBooleanFalse);
		timing->setObject("IsOverscanned", kOSBooleanFalse);
		timing->setObject("HorizontalAttributes", horizontal);
		timing->setObject("VerticalAttributes", vertical);
		timing->setObject("ColorModes", colors);
		timings->setObject(timing);
		setProperty("TimingElements", timings);
		setProperty("ColorElements", colors);
		IOLog("SWEET FB: TimingElements %ux%u at %u Hz (SyncRate %#llx)\n", fLogicalW, fLogicalH, fHz, rate);
	}
	OSSafeReleaseNULL(timings);
	OSSafeReleaseNULL(colors);
	OSSafeReleaseNULL(timing);
	OSSafeReleaseNULL(horizontal);
	OSSafeReleaseNULL(vertical);
	OSSafeReleaseNULL(color);
}

/*
 * 0995: IOMFBDisplayRefresh { displayMinRefreshInterval } in 2^-32 s (2^32 / 90 = 47721859): CA's heartbeat when the
 * render server's environment has no CA_HEARTBEAT_RATE (the order found in QuartzCore: env, this property, 1/60).
 */
void
AppleCLCD::publishRefresh(uint64_t ns)
{
	if (ns < 1000000 || ns > 100000000) {
		return;
	}
	OSDictionary *d = OSDictionary::withCapacity(6);
	if (d == NULL) {
		return;
	}
	uint64_t v = ((ns << 32) + 500000000ULL) / 1000000000ULL;
	uint64_t abs = 0;
	sweet_fb_set_number(d, "displayMinRefreshInterval", v);
	uint64_t maxNs = 0, stepNs = 0;
	if (sweet_fb_vrr >= 2 && sweet_fb_vrr <= 16) {
		/* 0998: the DCP's full set, so that CA sees a variable-rate display (see sweet_fb_vrr) */
		maxNs = ns * sweet_fb_vrr;
		stepNs = sweet_fb_vrr_step_ns >= 1000000 && sweet_fb_vrr_step_ns <= ns ? sweet_fb_vrr_step_ns : ns;
		nanoseconds_to_absolutetime(ns, &abs);
		sweet_fb_set_number(d, "displayMinRefreshIntervalMachTime", abs);
		sweet_fb_set_number(d, "displayMaxRefreshInterval", ((maxNs << 32) + 500000000ULL) / 1000000000ULL);
		nanoseconds_to_absolutetime(maxNs, &abs);
		sweet_fb_set_number(d, "displayMaxRefreshIntervalMachTime", abs);
		sweet_fb_set_number(d, "displayRefreshStep", ((stepNs << 32) + 500000000ULL) / 1000000000ULL);
		nanoseconds_to_absolutetime(stepNs, &abs);
		sweet_fb_set_number(d, "displayRefreshStepMachTime", abs);
	}
	setProperty("IOMFBDisplayRefresh", d);
	d->release();
	fRefreshNs = ns;
	IOLog("SWEET FB: IOMFBDisplayRefresh displayMinRefreshInterval %llu (period %llu ns, %llu.%03llu Hz)"
	    " max %llu ns step %llu ns (0998 vrr %u)\n", v, ns, 1000000000000ULL / ns / 1000, 1000000000000ULL / ns % 1000,
	    maxNs, stepNs, sweet_fb_vrr);
}

/*
 * 0995: p vsync [MASK [LEAD_US]] | p vsync refresh [NS]: the tick options (see sweet_vsync); no argument: the state and
 * the calibration counts since the last p vsync (ok, late = would have lost a tick, lost = did lose one).
 * 0998: p vsync vrr N [STEP_NS]: IOMFBDisplayRefresh with max = N periods and the step (0 = one period); N 0 = only
 * the minimum again. Republished at once with the last published (else the measured) period.
 */
void
AppleCLCD::vsyncCmd(const char *q, const char *end)
{
	while (q < end && *q == ' ') {
		q++;
	}
	if (end - q >= 7 && !strncmp(q, "refresh", 7)) {
		q += 7;
		while (q < end && *q == ' ') {
			q++;
		}
		uint64_t ns = 0;
		while (q < end && *q >= '0' && *q <= '9') {
			ns = ns * 10 + (uint64_t)(*q++ - '0');
		}
		if (ns == 0 && fFcPeriod != 0) {
			absolutetime_to_nanoseconds(fFcPeriod, &ns);
		}
		publishRefresh(ns);
		return;
	}
	if (end - q >= 3 && !strncmp(q, "vrr", 3)) {
		q += 3;
		uint32_t n = 0, step = 0;
		while (q < end && *q == ' ') {
			q++;
		}
		while (q < end && *q >= '0' && *q <= '9') {
			n = n * 10 + (uint32_t)(*q++ - '0');
		}
		while (q < end && *q == ' ') {
			q++;
		}
		while (q < end && *q >= '0' && *q <= '9') {
			step = step * 10 + (uint32_t)(*q++ - '0');
		}
		sweet_fb_vrr = n >= 2 && n <= 16 ? n : 0;
		sweet_fb_vrr_step_ns = step;
		uint64_t ns = fRefreshNs;
		if (ns == 0 && fFcPeriod != 0) {
			absolutetime_to_nanoseconds(fFcPeriod, &ns);
		}
		if (ns == 0) {
			ns = fHz == 90 ? 11111111ULL : SWEET_FB_VSYNC_US * 1000ULL;
		}
		publishRefresh(ns);
		return;
	}
	bool set = false;
	uint32_t v = 0, lead = 0;
	bool haveLead = false;
	if (q < end && *q >= '0' && *q <= '9') {
		set = true;
		while (q < end && *q >= '0' && *q <= '9') {
			v = v * 10 + (uint32_t)(*q++ - '0');
		}
		while (q < end && *q == ' ') {
			q++;
		}
		while (q < end && *q >= '0' && *q <= '9') {
			haveLead = true;
			lead = lead * 10 + (uint32_t)(*q++ - '0');
		}
	}
	IOLockLock(fLock);
	if (set) {
		sweet_vsync = v;
		if (haveLead) {
			sweet_vsync_lead = lead > 5000 ? 5000 : lead;
		}
		fFcEarlyUs = 300;
	}
	uint32_t ok = sweet_vsync_cal_ok, late = sweet_vsync_cal_late, lost = sweet_vsync_cal_lost;
	sweet_vsync_cal_ok = sweet_vsync_cal_late = sweet_vsync_cal_lost = 0;
	uint64_t pns = 0;
	absolutetime_to_nanoseconds(fFcPeriod, &pns);
	IOLockUnlock(fLock);
	IOLog("SWEET FB: vsync now %#x lead %u us (1 no timer slop, 2 calibration keeps its tick, 4 measured period); "
	    "calibrations since last: ok %u late %u lost %u, margin %u us; panel period %llu ns; refresh published %llu ns\n",
	    sweet_vsync, sweet_vsync_lead, ok, late, lost, fFcEarlyUs, pns, fRefreshNs);
}

/* 1042: kern.sweet_vsync_lock 0|1 (see sweet_vlock). From the sysctl handler (no locks held). */
int
AppleCLCD::vsyncLock(int on)
{
	uint64_t ns = 0;
	IOLockLock(fLock);
	if (on && !sweet_vlock) {
		sweet_vlock_old_vsync = sweet_vsync;
		sweet_vlock_old_refresh = sweet_fb_refresh;
		sweet_vlock_published = fRefreshNs == 0;
		sweet_vsync |= SWEET_VSYNC_CRIT | SWEET_VSYNC_CAL | SWEET_VSYNC_PERIOD;
		sweet_fb_refresh = 1;
		fFcEarlyUs = 300;
		sweet_vlock_ticks = sweet_vlock_ok = sweet_vlock_late = sweet_vlock_lost = sweet_vlock_driftN = 0;
		sweet_vlock_drift_abs = sweet_vlock_drift_max = 0;
		absolutetime_to_nanoseconds(fFcPeriod, &ns);
	} else if (!on && sweet_vlock) {
		sweet_vsync = sweet_vlock_old_vsync;
		sweet_fb_refresh = sweet_vlock_old_refresh;
		fFcEarlyUs = 300;
	}
	bool was = sweet_vlock != 0;
	sweet_vlock = on ? 1 : 0;
	IOLockUnlock(fLock);
	if (on && !was) {
		publishRefresh(ns != 0 ? ns : (fHz == 90 ? 11111111ULL : SWEET_FB_VSYNC_US * 1000ULL));
	} else if (!on && was && sweet_vlock_published && sweet_fb_refresh == 0) {
		removeProperty("IOMFBDisplayRefresh");
		fRefreshNs = 0;
	}
	IOLog("SWEET FB: vsync lock %d (1042: sweetvsync %#x, refresh %u, panel period %llu ns; CA takes IOMFBDisplayRefresh "
	    "at backboardd start, without CA_HEARTBEAT_RATE)\n", sweet_vlock, sweet_vsync, sweet_fb_refresh, ns);
	return 0;
}

/* 1042: from statLine, every 5 s while the lock is on */
void
AppleCLCD::vsyncLockLine(void)
{
	if (!sweet_vlock) {
		return;
	}
	IOLockLock(fLock);
	uint64_t pns = 0, dsum = 0, dmax = 0;
	absolutetime_to_nanoseconds(fFcPeriod, &pns);
	absolutetime_to_nanoseconds(sweet_vlock_drift_abs, &dsum);
	absolutetime_to_nanoseconds(sweet_vlock_drift_max, &dmax);
	uint32_t ticks = sweet_vlock_ticks, ok = sweet_vlock_ok, late = sweet_vlock_late, lost = sweet_vlock_lost;
	uint32_t dn = sweet_vlock_driftN;
	sweet_vlock_ticks = sweet_vlock_ok = sweet_vlock_late = sweet_vlock_lost = sweet_vlock_driftN = 0;
	sweet_vlock_drift_abs = sweet_vlock_drift_max = 0;
	uint64_t rns = fRefreshNs;
	IOLockUnlock(fLock);
	IOLog("SWEET FB: vsync lock 5s: period %llu ns (%llu.%03llu Hz) published %llu ns | ticks %u | cal ok %u late %u lost %u | "
	    "drift corrected %u x avg %llu us max %llu us | dead %d\n", pns, pns ? 1000000000000ULL / pns / 1000 : 0,
	    pns ? 1000000000000ULL / pns % 1000 : 0, rns, ticks, ok, late, lost, dn, dn ? dsum / 1000 / dn : 0, dmax / 1000,
	    fFcDead ? 1 : 0);
}

/*
 * 1049: the first point of CA's display-link grid minus sweet_vsyncphase us that is at least half a grid period after
 * NOW (a late wake skips no grid point and two ticks never come closer than half a period). Exact in ns: the grid
 * period is num / den ns (1 s / 90 is not a whole number of ns, nor of 19.2 MHz ticks).
 */
uint64_t
AppleCLCD::vsyncPhaseNext(uint64_t now)
{
	uint32_t g = sweet_vsyncphase_grid;
	uint64_t num, den, t, pns, at;
	if (g > 1000) {
		num = g;
		den = 1;
	} else if (g > 0) {
		num = NSEC_PER_SEC;
		den = g;
	} else if (fRefreshNs != 0) {
		num = fRefreshNs;
		den = 1;
	} else {
		num = NSEC_PER_SEC;
		den = fHz == 90 ? 90 : 60;
	}
	uint64_t per = num / den;
	if (per < 1000000 || per > 100000000) {         /* outside 10..1000 Hz: the nominal panel rate */
		num = NSEC_PER_SEC;
		den = fHz == 90 ? 90 : 60;
		per = num / den;
	}
	pns = ((uint64_t)sweet_vsyncphase * 1000) % per;
	absolutetime_to_nanoseconds(now, &t);
	t += per / 2;
	uint64_t k = ((t + pns) * den + num - 1) / num;
	nanoseconds_to_absolutetime(k * num / den - pns, &at);
	nanoseconds_to_absolutetime(per, &fPhasePeriodAbs);
	if (at <= now) {
		at = now + fPhasePeriodAbs;
	}
	return at;
}

/* 1049: from statLine, every 5 s while sweet_vsyncphase is on */
void
AppleCLCD::vsyncPhaseLine(void)
{
	uint64_t pns = 0, lsum = 0, lmax = 0;
	absolutetime_to_nanoseconds(fPhasePeriodAbs, &pns);
	absolutetime_to_nanoseconds(sweet_vphase_late_abs, &lsum);
	absolutetime_to_nanoseconds(sweet_vphase_late_max, &lmax);
	uint32_t n = sweet_vphase_ticks;
	sweet_vphase_ticks = 0;
	sweet_vphase_late_abs = sweet_vphase_late_max = 0;
	IOLog("SWEET FB: vsync phase 5s: %u us before a %llu ns grid (grid %u, refresh %llu ns, panel %u Hz) | ticks %u | "
	    "wake late avg %llu us max %llu us\n", sweet_vsyncphase, pns, sweet_vsyncphase_grid, fRefreshNs, fHz, n,
	    n ? lsum / 1000 / n : 0, lmax / 1000);
}

extern "C" int sweet_fb_vsync_lock(int on);
int
sweet_fb_vsync_lock(int on)
{
	if (sweet_fb_instance == NULL) {
		return 19;      /* ENODEV (no errno.h in this file) */
	}
	return sweet_fb_instance->vsyncLock(on);
}

/*
 * The S6E3HC2's refresh rate: DCS short write 0x53 0x28 = 60 Hz, 0x53 0x38 = 90 Hz, same DSI clock and porches
 * (dsi-panel-s6e3hc2-dvt-dsc-1080p-cmd.dtsi, android-msm-redbull-4.19). Autorefresh starts one frame per TE, so
 * the MDP follows the panel. Then the vsync ticks and SyncRate. tc: also scale INTF1's tear-check vsync_count
 * (the line clock of its read pointer) by old/new rate, as the SDE driver does for a mode switch.
 */
bool
AppleCLCD::setHz(uint32_t hz, bool tc)
{
	if (hz != 60 && hz != 90) {
		return false;
	}
	if (fDsi == NULL) {
		fDsi = (volatile uint8_t *)ml_io_map(SWEET_BL_DSI0_PA, 0x1000);
	}
	if (fBlPkt == NULL) {
		fBlPkt = (volatile uint32_t *)ml_io_map(SWEET_BL_PKT_PA, 0x1000);
	}
	const uint8_t pkt[4] = { 0x53, (uint8_t)(hz == 90 ? 0x38 : 0x28), 0x15, 0x80 };   /* short write, last */
	bool ok = dsiSend(pkt, sizeof(pkt));
	IOLog("SWEET FB: hz %u: DCS 0x53 %#x %s\n", hz, pkt[1], ok ? "sent" : "NO DMA DONE");
	if (!ok) {
		return false;
	}
	uint32_t old = fHz;
	uint64_t period;
	nanoseconds_to_absolutetime(hz == 90 ? 11111111ULL : SWEET_FB_VSYNC_US * 1000ULL, &period);
	fHz = hz;
	sweet_fb_hz = hz;      /* 1060 */
	if (fVsyncAbs != 0) {
		fVsyncAbs = period;     /* from the next tick on */
	}
	if (sweet_fbx & SWEET_FBX_MODES) {
		publishModes();
	}
	if (tc && old != hz) {
		uint32_t v = sweet_mdp_rd(SWEET_INTF1 + INTF_TEAR_SYNC_VSYNC), cnt = v & 0x7ffff;
		uint32_t ncnt = cnt * old / hz;
		if (cnt != 0) {
			sweet_mdp_wr(SWEET_INTF1 + INTF_TEAR_SYNC_VSYNC, (v & ~0x7ffffu) | ncnt);
		}
		IOLog("SWEET FB: hz %u: tear-check vsync %#x -> %#x\n", hz, v, sweet_mdp_rd(SWEET_INTF1 + INTF_TEAR_SYNC_VSYNC));
	}
	return true;
}

/*
 * ---- 0948: direct-scanout experiments, steps (a)-(c) of docs/redfin/scanout-plan.md; inert unless poked ----
 *
 *   p mdp dump          log the display engine as ABL left it (and as we changed it): MDSS/MDP top, CTL0-3, VIG0/1
 *                       with their QSEED3LITE scalers, DMA0-2, LM0/1, PP0/1, DSC0/1, INTF1 (non-zero words only)
 *   p mdp smmu [walk]   the apps SMMU's match registers that take the MDP streams (lito DT smmu_sde_unsec
 *                       <&apps_smmu 0xb40 0x402>, sec 0xb41), their S2CR, CBAR and context bank; walk: also the bank's
 *                       stage-1 tables for IOVA 0xa0000000 (reads table pages: only once SCTLR.M = 1 was seen)
 *   p mdp test [SECS]   VIG0/VIG1 on a test pattern at 0xa1400000 (splash memory above 0905's two panel buffers),
 *                       the current geometry, no scaler; put back after SECS (default 10, 0 = at p mdp restore)
 *   p mdp scale [SECS]  a 1125x2436 pattern (4608-byte rows, like CA's surfaces) through both scalers to 2 x 540x2340:
 *                       overlapping source crops (0 and 562, 563 wide), the right pipe's initial phase 0.5
 *   p mdp ca [SLOT [SECS]] 0975: the CA surface in scanout slot SLOT (default 0; boot-arg sweetscanout) scaled the
 *                       same way, as a still frame
 *   p mdp restore       every pipe register written goes back, one CTL0 flush, presents resume
 *
 * Registers only inside the MDP's 2 MB window (sweet_mdp_rd/wr); the SMMU through its own 4 KB pages. While a test
 * owns the pipes, presents are skipped (present()) and 0905's flips leave the pipes alone (sweet_gpu_mdp_own).
 */
#define MDP_CTL(n)              (0x2000u + 0x200u * (n))
#define MDP_VIG(n)              (0x5000u + 0x2000u * (n))
#define MDP_DMA(n)              (0x25000u + 0x2000u * (n))
#define MDP_LM(n)               (0x45000u + 0x1000u * (n))
#define MDP_PP(n)               (0x71000u + 0x800u * (n))
#define MDP_PP_DITHER(n)        (MDP_PP(n) + 0x30e0u) /* DSP-10: SM7250 lito-sde.dtsi PP0/1 dither (0x0ae740e0/0x0ae748e0, v1.0, len 0x20) */
#define PP_DITHER_EN            0x00u
#define PP_DITHER_BITDEPTH      0x04u
#define PP_DITHER_MATRIX0       0x08u
#define MDP_DSC(n)              (0x81000u + 0x400u * (n))
#define MDP_CTL_FLUSH           0x018u
#define MDP_FLUSH_VIG0          0x1u
#define MDP_FLUSH_VIG1          0x2u
#define MDP_FLUSH_VIG01         0x3u
#define MDP_FLUSH_DMA0          (1u << 11)      /* DSP-02: dpu_hw_ctl SSPP_DMA0 */
#define MDP_FLUSH_DMA1          (1u << 12)      /* DSP-02: dpu_hw_ctl SSPP_DMA1 */
#define MDP_FLUSH_DMA2          (1u << 24)      /* DSP-02: dpu_hw_ctl SSPP_DMA2 */
#define MDP_FLUSH_DMA012        (MDP_FLUSH_DMA0 | MDP_FLUSH_DMA1 | MDP_FLUSH_DMA2)
#define MDP_FLUSH_LM01_CTL      0x200c0u        /* DSP-01: LM0 (bit 6) | LM1 (bit 7) | CTL (bit 17) */
#define MDP_FLUSH_ALL           0x200c3u        /* DSP-01: VIG0 | VIG1 | LM0 | LM1 | CTL */
#define MDP_LM_BLEND0_OP        0x020u
#define MDP_LM_BLEND0_ALPHA     0x024u
#define MDP_LM_BLEND1_OP        0x038u
#define MDP_LM_BLEND1_ALPHA     0x03cu
#define MDP_LM_BLEND2_OP        0x050u
#define MDP_LM_BLEND2_ALPHA     0x054u
#define MDP_LM_BLEND3_OP        0x068u  /* DSP-09 A: 4th blend stage (DMA2 REC1 over 2-layer UI) */
#define MDP_LM_BLEND3_ALPHA     0x06cu
#define MDP_CTL_LAYER_EXT2(lm)  (0x070u + 4u * (lm))
#define MDP_BLEND_OPAQUE        0x00000400u     /* fg const 0xff, bg 0 */
#define MDP_BLEND_PREMUL_OVER   0x00000600u     /* fg const 0xff + bg * (1 - fgA) */
#define MDP_CTL_STAGE_VIG0      0x01000002u     /* BORDER_OUT | VIG0@STAGE_0 */
#define MDP_CTL_STAGE_VIG01     0x0100001au     /* BORDER_OUT | VIG0@STAGE_0 | VIG1@STAGE_1 */
#define MDP_CTL_STAGE_DMA0      0x01080000u     /* DSP-02: BORDER_OUT | DMA0@STAGE_0 (bits 20:18 = 2) */
#define SSPP_DANGER_LUT         0x060u
#define SSPP_SAFE_LUT           0x064u
#define SSPP_CREQ_LUT_0         0x074u
#define SSPP_CREQ_LUT_1         0x078u
#define SSPP_QOS_2              0x0f4u
enum { MDP_PIPE_VIG0 = 0, MDP_PIPE_VIG1 = 1, MDP_PIPE_DMA0 = 2, MDP_PIPE_DMA1 = 3, MDP_PIPE_DMA2 = 4, MDP_PIPE_COUNT = 5 };
static inline uint32_t sweet_mdp_pipe_base(uint32_t p) { return p < 2 ? MDP_VIG(p) : MDP_DMA(p - 2); }
static inline uint32_t sweet_mdp_pipe_flush(uint32_t p) {
	static const uint32_t fl[MDP_PIPE_COUNT] = { MDP_FLUSH_VIG0, MDP_FLUSH_VIG1, MDP_FLUSH_DMA0, MDP_FLUSH_DMA1, MDP_FLUSH_DMA2 };
	return p < MDP_PIPE_COUNT ? fl[p] : 0u;
}
static inline uint32_t sweet_mdp_ctl_stage_bits(uint32_t p, uint32_t stage) {
	static const uint8_t sh[4] = { 0, 3, 18, 21 };  /* VIG0, VIG1, DMA0, DMA1 in CTL_LAYER */
	return p < 4 ? (stage << sh[p]) : 0u;
}
static inline uint32_t sweet_mdp_ctl_ext2_bits(uint32_t p, uint32_t stage) {
	return p == MDP_PIPE_DMA2 ? (stage & 0xfu) : 0u; /* DSP-05: DMA2 REC0 in CTL_LAYER_EXT2 bits 3:0 */
}
static inline uint32_t sweet_mdp_ctl_ext2_rec1_bits(uint32_t p, uint32_t stage) {
	return p == MDP_PIPE_DMA2 ? ((stage & 0xfu) << 16) : 0u; /* DSP-09 A: DMA2 REC1 in CTL_LAYER_EXT2 bits 19:16 */
}
#define SSPP_SRC_SIZE           0x000u
#define SSPP_SRC_IMG            0x004u
#define SSPP_SRC_XY             0x008u
#define SSPP_OUT_SIZE           0x00cu
#define SSPP_OUT_XY             0x010u
#define SSPP_SRC0               0x014u
#define SSPP_SRC1               0x018u  /* DSP-05: NV12 UV plane; DSP-09 A: SmartDMA REC1 addr */
#define SSPP_SRC3               0x020u  /* DSP-09 A: SmartDMA REC1 meta addr */
#define SSPP_YSTRIDE0           0x024u
#define SSPP_OUT_SIZE_REC1      0x160u  /* DSP-09 A: SM7250 DPU 6.2 SmartDMA REC1 */
#define SSPP_OUT_XY_REC1        0x164u
#define SSPP_SRC_XY_REC1        0x168u
#define SSPP_SRC_SIZE_REC1      0x16cu
#define SSPP_MULTIRECT_OPMODE   0x170u  /* bit 0=REC0, bit 1=REC1, bit 2=TIME_MX */
#define SSPP_FORMAT_REC1        0x174u
#define SSPP_UNPACK_REC1        0x178u
#define SSPP_OP_MODE_REC1       0x17cu
#define VIG_CSC_10_BASE         0x1a00u /* DSP-05: SM7250 DPU 6.2 VIG CSC_10BIT */
#define SWEET_FB_FORMAT_420V    0x34323076u     /* '420v' video-range NV12 */
#define SWEET_FB_FORMAT_420F    0x34323066u     /* '420f' full-range NV12 */
#define SWEET_FB_FORMAT_X420    0x78343230u     /* DSP-09 B: 'x420' 10-bit P010 video-range */
#define SWEET_FB_FORMAT_XF20    0x78663230u     /* DSP-09 B: 'xf20' 10-bit P010 full-range */
#define SWEET_FB_FORMAT_W30R    0x77333072u     /* DSP-13: 'w30r' 10-bit XR10 RGB (BGR10_XR: [9:0]=B [19:10]=G [29:20]=R, 0.0=384 1.0=894) */
#define SSPP_FMT_NV12           0x0192923fu     /* CHROMA_420 | PSEUDO_PLANAR | TIGHT | YUV | 2 comp | 2 bpp | BPC8 */
#define SSPP_FMT_P010           0x0194d23fu     /* DSP-09 B: CHROMA_420 | PSEUDO_PLANAR | ALIGN_MSB | YUV | DX | 2 comp | 2 bpp | BPC8 */
#define SSPP_FMT_XRGB2101010    0x000276ffu     /* DSP-13: INTERLEAVED | TIGHT | DX (10-bit) | 4 comp | 4 bpp | alpha=0 */
#define SSPP_UNPACK_NV12        0x00000201u     /* C1_B_Cb, C2_R_Cr */
#define SSPP_UNPACK_P010        0x00000201u     /* C1_B_Cb, C2_R_Cr */
#define SSPP_UNPACK_W30R        0x03020001u     /* DSP-13: [0]=C1_B, [1]=C0_G, [2]=C2_R, [3]=C3_A */
static inline bool sweet_is_p010_fmt(uint32_t fmt) { return fmt == SWEET_FB_FORMAT_X420 || fmt == SWEET_FB_FORMAT_XF20; }
static inline bool sweet_is_w30r_fmt(uint32_t fmt) { return fmt == SWEET_FB_FORMAT_W30R; }
static inline bool sweet_is_yuv420_fmt(uint32_t fmt) {
	return fmt == SWEET_FB_FORMAT_420V || fmt == SWEET_FB_FORMAT_420F || sweet_is_p010_fmt(fmt);
}
#define SSPP_FORMAT             0x030u  /* bit 8: alpha (SRCC3_EN) */
/* 1111: UBWC fetch (upstream dpu_hw_sspp.c; MDSS offsets from 0x0ae00000 as every other here, msm_mdss.c) */
#define SSPP_SRC2               0x01cu  /* UBWC: the meta plane */
#define SSPP_YSTRIDE1           0x028u  /* UBWC: bits 15:0 the meta pitch */
#define SSPP_UNPACK             0x034u
#define SSPP_OP_MODE            0x038u  /* bit 0: BWC_EN */
#define SSPP_UBWC_STATIC        0x044u
#define SSPP_FETCH_CONFIG       0x048u
#define SSPP_UBWC_ERROR         0x138u
#define MDSS_UBWC_DEC_VERSION   0x058u
#define MDSS_UBWC_STATIC        0x144u
#define MDSS_UBWC_CTRL_2        0x150u  /* 1120: msm_mdss.c REG_MDSS_UBWC_CTRL_2 (dec 4.0: 1 for a UBWC 3.0 encoder, else 2) */
#define MDSS_UBWC_PRED_MODE     0x154u  /* 1120: REG_MDSS_UBWC_PREDICTION_MODE (dec 4.0: 0 for a 3.0 encoder, else 1) */
#define SSPP_PE(c, r)           (0x100u + 0x10u * (c) + 4u * (r))       /* pixel extension C0/C1C2/C3: LR, TB, REQ */
#define QSEED                   0xa00u  /* lito DT qcom,sde-vig-qseed-off, "qseedv3lite" */
#define QS_VERSION              (QSEED + 0x00)
#define QS_OP_MODE              (QSEED + 0x04)
#define QS_STEP_Y_H             (QSEED + 0x10)
#define QS_STEP_Y_V             (QSEED + 0x14)
#define QS_STEP_UV_H            (QSEED + 0x18)
#define QS_STEP_UV_V            (QSEED + 0x1c)
#define QS_PRELOAD              (QSEED + 0x20)
#define QS_SRC_SIZE             (QSEED + 0x40)
#define QS_SRC_SIZE_UV          (QSEED + 0x44)
#define QS_DST_SIZE             (QSEED + 0x48)
#define QS_INIT_Y_H             (QSEED + 0x90)
#define QS_INIT_Y_V             (QSEED + 0x94)
#define QS_INIT_UV_H            (QSEED + 0x98)
#define QS_INIT_UV_V            (QSEED + 0x9c)
#define MDP_DS_TOP              0x61000u
#define MDP_DS_TOP_OP_MODE      0x000u
#define MDP_DS_TOP_HW_VERSION   0x010u
#define MDP_DS(n)               (0x61800u + 0x800u * (n))
#define DS_QS(r)                ((r) - QSEED)   /* a VIG QS_* register's offset inside a DS block */
#define SWEET_SPLASH_PA         0xa0000000ULL   /* redfin cont_splash_region */
#define SWEET_SPLASH_LEN        0x2300000ULL
#define SWEET_MDP_TEST_PA       0xa1400000ULL   /* above A6_FB_SIZE (0905's buffers), below the backlight packet */
#define SWEET_MDP_TEST_LEN      0xab8000ULL     /* 4608 x 2436 in 16 KB pages: ends 0xa1eb8000 < 0xa2200000 */
#define SWEET_MDP_SURF_STRIDE   4608u
#define SWEET_SMMU_PA           0x15000000ULL
#define SWEET_MDP_SID           0xb40u
#define SWEET_MDP_SID_MASK      0x402u

static const uint16_t sweet_mdp_regs[] = {
	SSPP_SRC_SIZE, SSPP_SRC_IMG, SSPP_SRC_XY, SSPP_OUT_SIZE, SSPP_OUT_XY, SSPP_SRC0, SSPP_YSTRIDE0,
	SSPP_PE(0, 0), SSPP_PE(0, 1), SSPP_PE(0, 2), SSPP_PE(1, 0), SSPP_PE(1, 1), SSPP_PE(1, 2),
	SSPP_PE(2, 0), SSPP_PE(2, 1), SSPP_PE(2, 2),
	QS_OP_MODE, QS_STEP_Y_H, QS_STEP_Y_V, QS_STEP_UV_H, QS_STEP_UV_V, QS_PRELOAD, QS_SRC_SIZE, QS_SRC_SIZE_UV,
	QS_DST_SIZE, QS_INIT_Y_H, QS_INIT_Y_V, QS_INIT_UV_H, QS_INIT_UV_V,
};
#define SWEET_MDP_NREGS         (sizeof(sweet_mdp_regs) / sizeof(sweet_mdp_regs[0]))
enum { MR_SRC_SIZE, MR_SRC_IMG, MR_SRC_XY, MR_OUT_SIZE, MR_OUT_XY, MR_SRC0, MR_YSTRIDE0 };

static struct {
	IOLock             *lock;
	IOTimerEventSource *timer;
	bool                active;         /* the pipes are ours; old[] holds what goes back */
	bool                scan;           /* 0976: ... for the direct scanout (p scanout 0 gives them back) */
	uint32_t            old[2][SWEET_MDP_NREGS];
	bool                ufmt;           /* 1111: the pipes are set for a UBWC surface (kern.sweet_ubwc_disp) */
	bool                usaved;         /* 1111: uold holds the format registers as they were before the first */
	uint32_t            uold[2][7];     /* 1111: SRC2, YSTRIDE1, FORMAT, UNPACK, OP_MODE, UBWC_STATIC, FETCH_CONFIG */
	/* DSP-01/05/09: CTL_LAYER(0/1), CTL_LAYER_EXT2(0/1), LM0/1 BLEND0..3 saved in sweet_mdp_take; mode 0=ABL, 1..4=ssplit stages */
	uint32_t            old_ctl[2];
	uint32_t            cur_ctl[2];
	uint32_t            old_ctl_ext2[2];
	uint32_t            cur_ctl_ext2[2];
	uint32_t            old_lm[2][8];   /* BLEND0..3 OP + ALPHA */
	uint32_t            old_lm_out[2];  /* DSP-04: LM0/LM1 OUT_SIZE as ABL set them (540x2340) */
	bool                ds_on;          /* DSP-04: DS0/DS1 on, LM0/LM1 mixing the 563-wide canvas halves */
	uint32_t            ds_switches;    /* DSP-04: DS on/off transitions since boot */
	uint32_t            ssplit_mode;
	bool                pipe_ubwc[MDP_PIPE_COUNT];  /* DSP-01/02: per-pipe UBWC state (VIG0..1, DMA0..2) */
	struct {
		bool     valid, ubwc, alpha, isYuv, isP010, isW30r, yuvFull;
		uint16_t edrGain;       /* GPU-23: the w30r EDR layer's gain the pipe was set for */
		uint8_t  yuvStd;        /* 0=BT.601, 1=BT.709, 2=BT.2020 */
		uint32_t sx, sy, sw, sh, dx, dy, dw, dh, surf_w, surf_h, stride, uvStride, meta;
	}                   pipe_cfg[MDP_PIPE_COUNT];   /* DSP-02/05/09: fast steady-state SRC0/1/2-only flip cache */
	bool                dma_inited[3];  /* DSP-02: QoS LUTs copied from VIG0 on first DMA use */
	bool                dma_used;       /* DSP-02: at least one DMA pipe was staged since take */
	bool                hw_corners_staged; /* DSP-09 A: DMA2 currently programmed for SmartDMA TIME_MX corners */
	bool                panel_dma;      /* DSP-07 A.1: restored panel fallback runs on DMA0, never reclaiming VIG1 */
	vm_offset_t         smmu_va[6];
	uint64_t            smmu_pa[6];
} sweet_mdp;
static volatile bool sweet_mdp_busy;    /* present() skips frames */

/* Non-zero words of one block, eight to a line. */
static void
sweet_mdp_block(const char *name, uint32_t base, uint32_t len)
{
	char line[200];
	int n = snprintf(line, sizeof(line), "SWEET MDP: %s +%05x:", name, base), k = 0, lines = 0;
	for (uint32_t o = 0; o < len; o += 4) {
		uint32_t v = sweet_mdp_rd(base + o);
		if (v == 0) {
			continue;
		}
		n += snprintf(line + n, sizeof(line) - (size_t)n, " %x=%x", o, v);
		if (++k == 8) {
			IOLog("%s\n", line);
			lines++;
			n = snprintf(line, sizeof(line), "SWEET MDP: %s  ", name);
			k = 0;
		}
	}
	if (k != 0 || lines == 0) {
		IOLog("%s%s\n", line, k == 0 ? " (all zero)" : "");
	}
}

static void
sweet_mdp_dump(void)
{
	IOLog("SWEET MDP: dump: mdss %08x intf1 frames %u ctl0 flush %x\n", sweet_mdp_rd(0),
	    sweet_mdp_rd(SWEET_INTF1 + INTF_FRAME_COUNT), sweet_mdp_rd(MDP_CTL(0) + MDP_CTL_FLUSH));
	sweet_mdp_block("mdss", 0, 0x60);
	sweet_mdp_block("top", 0x1000, 0x494);
	for (uint32_t c = 0; c < 4; c++) {
		uint32_t b = MDP_CTL(c);
		IOLog("SWEET MDP: ctl%u: layer %x %x %x %x ext2 %x %x top %x flush %x dsc %x intf %x\n", c, sweet_mdp_rd(b),
		    sweet_mdp_rd(b + 4), sweet_mdp_rd(b + 8), sweet_mdp_rd(b + 0xc),
		    sweet_mdp_rd(b + MDP_CTL_LAYER_EXT2(0)), sweet_mdp_rd(b + MDP_CTL_LAYER_EXT2(1)),
		    sweet_mdp_rd(b + 0x14), sweet_mdp_rd(b + MDP_CTL_FLUSH), sweet_mdp_rd(b + 0xe8), sweet_mdp_rd(b + 0xf4));
	}
	sweet_mdp_block("ctl0", MDP_CTL(0), 0x1e4);
	sweet_mdp_block("vig0", MDP_VIG(0), 0x1f8);
	sweet_mdp_block("vig0.qseed", MDP_VIG(0) + QSEED, 0xa0);
	sweet_mdp_block("vig1", MDP_VIG(1), 0x1f8);
	sweet_mdp_block("vig1.qseed", MDP_VIG(1) + QSEED, 0xa0);
	for (uint32_t d = 0; d < 3; d++) {
		uint32_t b = MDP_DMA(d);
		IOLog("SWEET MDP: dma%u: size %x xy %x out %x addr %x stride %x fmt %x\n", d, sweet_mdp_rd(b + SSPP_SRC_SIZE),
		    sweet_mdp_rd(b + SSPP_SRC_XY), sweet_mdp_rd(b + SSPP_OUT_SIZE), sweet_mdp_rd(b + SSPP_SRC0),
		    sweet_mdp_rd(b + SSPP_YSTRIDE0), sweet_mdp_rd(b + SSPP_FORMAT));
	}
	sweet_mdp_block("lm0", MDP_LM(0), 0x320);
	sweet_mdp_block("lm1", MDP_LM(1), 0x320);
	sweet_mdp_block("ds_top", MDP_DS_TOP, 0x18);
	sweet_mdp_block("ds0", MDP_DS(0), 0xa0);
	sweet_mdp_block("ds1", MDP_DS(1), 0xa0);
	sweet_mdp_block("pp0", MDP_PP(0), 0xd4);
	sweet_mdp_block("pp1", MDP_PP(1), 0xd4);
	sweet_mdp_block("dsc0", MDP_DSC(0), 0x140);
	sweet_mdp_block("dsc1", MDP_DSC(1), 0x140);
	sweet_mdp_block("intf1", SWEET_INTF1, 0x2b8);
}

/* ---- the apps SMMU (read only), one 4 KB device page per register page used ---- */

static volatile uint32_t *
sweet_smmu_reg(uint64_t pa)
{
	uint64_t page = pa & ~0xfffULL;
	for (uint32_t i = 0; i < 6; i++) {
		if (sweet_mdp.smmu_va[i] == 0) {
			sweet_mdp.smmu_va[i] = ml_io_map((vm_offset_t)page, 0x1000);
			sweet_mdp.smmu_pa[i] = page;
		}
		if (sweet_mdp.smmu_va[i] != 0 && sweet_mdp.smmu_pa[i] == page) {
			return (volatile uint32_t *)(sweet_mdp.smmu_va[i] + (pa & 0xfff));
		}
	}
	return NULL;
}

static uint32_t
sweet_smmu_rd(uint64_t pa)
{
	volatile uint32_t *r = sweet_smmu_reg(pa);
	uint32_t v = r != NULL ? *r : 0xdeadbeefu;
	__asm__ volatile ("dmb oshld" ::: "memory");
	return v;
}

/* One 64-bit descriptor of a table page (mapped uncached for the read, then dropped). */
static bool
sweet_smmu_desc(uint64_t pa, uint64_t *out)
{
	IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(pa & ~0xfffULL, 0x1000, kIODirectionIn);
	IOMemoryMap *map = md != NULL ? md->map(kIOMapInhibitCache) : NULL;
	OSSafeReleaseNULL(md);
	if (map == NULL) {
		return false;
	}
	*out = *(volatile uint64_t *)(map->getVirtualAddress() + (pa & 0xff8));
	map->release();
	return true;
}

static void
sweet_smmu_walk(uint64_t cb, uint64_t iova)
{
	uint32_t tcr = sweet_smmu_rd(cb + 0x30), t0sz = tcr & 0x3f;
	uint64_t table = ((uint64_t)sweet_smmu_rd(cb + 0x24) << 32 | sweet_smmu_rd(cb + 0x20)) & 0x0000fffffffff000ULL;
	if (((tcr >> 14) & 3) != 0 || t0sz < 16 || t0sz > 39) {
		IOLog("SWEET MDP: smmu walk: TCR %#x not a 4 KB-granule stage 1 handled here\n", tcr);
		return;
	}
	for (uint32_t level = t0sz >= 34 ? 2 : t0sz >= 25 ? 1 : 0; level <= 3; level++) {
		uint32_t shift = 39 - 9 * level;
		uint64_t d = 0, at = table + 8 * ((iova >> shift) & 0x1ff);
		if (!sweet_smmu_desc(at, &d)) {
			IOLog("SWEET MDP: smmu walk: table page %#llx not mappable\n", at);
			return;
		}
		IOLog("SWEET MDP: smmu walk %#llx L%u [%#llx] = %#llx\n", iova, level, at, d);
		if (!(d & 1) || level == 3 || !(d & 2)) {
			return;         /* invalid, page or block */
		}
		table = d & 0x0000fffffffff000ULL;
	}
}

static void
sweet_mdp_smmu(bool walk)
{
	uint64_t g0 = SWEET_SMMU_PA;
	uint32_t id0 = sweet_smmu_rd(g0 + 0x20), id1 = sweet_smmu_rd(g0 + 0x24);
	uint32_t nsmr = id0 & 0xff, ncb = id1 & 0xff, psize = (id1 >> 31) ? 0x10000 : 0x1000;
	uint32_t npage = 1u << (((id1 >> 28) & 7) + 1), valid = 0, hits = 0;
	IOLog("SWEET MDP: smmu: cr0 %x idr0 %x idr1 %x: %u SMRs, %u banks, page %#x, banks at +%#x\n",
	    sweet_smmu_rd(g0), id0, id1, nsmr, ncb, psize, npage * psize);
	for (uint32_t i = 0; i < nsmr && i < 128; i++) {
		uint32_t smr = sweet_smmu_rd(g0 + 0x800 + 4 * i);
		if (!(smr >> 31)) {
			continue;
		}
		valid++;
		uint32_t id = smr & 0x7fff, mask = (smr >> 16) & 0x7fff;
		if (((id ^ SWEET_MDP_SID) & ~(mask | SWEET_MDP_SID_MASK) & 0x7ffe) != 0) {
			continue;       /* takes none of 0xb40/0xb41/0xb42/0xf40.. */
		}
		hits++;
		uint32_t s2cr = sweet_smmu_rd(g0 + 0xc00 + 4 * i), type = (s2cr >> 16) & 3, cb = s2cr & 0xff;
		IOLog("SWEET MDP: smmu: SMR%u %#x (id %#x mask %#x) S2CR %#x (%s, bank %u)\n", i, smr, id, mask, s2cr,
		    type == 0 ? "translate" : type == 1 ? "bypass" : "fault", cb);
		if (type != 0 || cb >= ncb) {
			continue;
		}
		uint64_t b = g0 + (uint64_t)(npage + cb) * psize;
		uint32_t sctlr = sweet_smmu_rd(b);
		IOLog("SWEET MDP: smmu: bank %u CBAR %#x CBA2R %#x SCTLR %#x (M %u) TCR %#x TCR2 %#x TTBR0 %08x%08x MAIR0 %#x "
		    "FSR %#x FAR %08x%08x\n", cb, sweet_smmu_rd(g0 + psize + 4 * cb), sweet_smmu_rd(g0 + psize + 0x800 + 4 * cb),
		    sctlr, sctlr & 1, sweet_smmu_rd(b + 0x30), sweet_smmu_rd(b + 0x10), sweet_smmu_rd(b + 0x24),
		    sweet_smmu_rd(b + 0x20), sweet_smmu_rd(b + 0x38), sweet_smmu_rd(b + 0x58), sweet_smmu_rd(b + 0x64),
		    sweet_smmu_rd(b + 0x60));
		if (walk && (sctlr & 1)) {
			sweet_smmu_walk(b, SWEET_SPLASH_PA);
		}
	}
	IOLog("SWEET MDP: smmu: %u valid SMRs, %u take MDP streams\n", valid, hits);
}

/* ---- steps (b) and (c): the pipes on a test pattern, everything written put back ---- */

/* A w x h pattern at SWEET_MDP_TEST_PA: white border, red block top left, colour bars above, a 64 px grid below,
 * a red 2 px line left and right of column seam (where the two pipes meet). Through a write-combined mapping. */
static bool
sweet_mdp_pattern(uint32_t w, uint32_t h, uint32_t stride, uint32_t seam, IOMemoryDescriptor *into = NULL)
{
	static const uint32_t bars[8] = {
		0xffffffff, 0xffffff00, 0xff00ffff, 0xff00ff00, 0xffff00ff, 0xffff0000, 0xff0000ff, 0xff000000,
	};
	uint64_t len = round_page((uint64_t)stride * h);
	if (w == 0 || h == 0 || stride < w * 4 || len > SWEET_MDP_TEST_LEN) {
		return false;
	}
	/* 0979: or into a scanout slot's memory (RAM: through the cached kernel mapping, cleaned after) */
	IOBufferMemoryDescriptor *ram = OSDynamicCast(IOBufferMemoryDescriptor, into);
	IOMemoryMap *map = NULL;
	if (ram == NULL) {
		IOMemoryDescriptor *md = into;
		if (md != NULL) {
			md->retain();
		} else {
			md = IOMemoryDescriptor::withPhysicalAddress(SWEET_MDP_TEST_PA, len, kIODirectionInOut);
		}
		map = md != NULL ? md->map(kIOMapWriteCombineCache) : NULL;
		OSSafeReleaseNULL(md);
		if (map == NULL) {
			return false;
		}
	} else if (ram->getLength() < len) {
		return false;
	}
	uint8_t *base = ram != NULL ? (uint8_t *)ram->getBytesNoCopy() : (uint8_t *)map->getVirtualAddress();
	for (uint32_t y = 0; y < h; y++) {
		uint32_t *row = (uint32_t *)(base + (uint64_t)y * stride);
		for (uint32_t x = 0; x < w; x++) {
			uint32_t c;
			if (x < 4 || x + 4 >= w || y < 4 || y + 4 >= h) {
				c = 0xffffffff;
			} else if (x >= 40 && x < 240 && y >= 40 && y < 240) {
				c = 0xffff0000;
			} else if (x + 1 == seam || x == seam) {
				c = 0xffff0000;
			} else if (y < h / 2) {
				c = bars[x * 8 / w];
			} else {
				c = (x % 64 == 0 || y % 64 == 0) ? 0xffffffff : 0xff303030;
			}
			row[x] = c;
		}
	}
	if (ram != NULL) {
		flush_dcache64((addr64_t)(uintptr_t)base, (unsigned)len, FALSE);
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	OSSafeReleaseNULL(map);
	return true;
}

static void
sweet_mdp_pipes(const char *what)
{
	for (uint32_t p = 0; p < 2; p++) {
		uint32_t b = MDP_VIG(p);
		IOLog("SWEET MDP: %s: vig%u size %x img %x xy %x out %x/%x addr %x stride %x fmt %x pe %x | qseed v%x op %x "
		    "step %x/%x init %x/%x src %x dst %x\n", what, p, sweet_mdp_rd(b + SSPP_SRC_SIZE),
		    sweet_mdp_rd(b + SSPP_SRC_IMG), sweet_mdp_rd(b + SSPP_SRC_XY), sweet_mdp_rd(b + SSPP_OUT_SIZE),
		    sweet_mdp_rd(b + SSPP_OUT_XY), sweet_mdp_rd(b + SSPP_SRC0), sweet_mdp_rd(b + SSPP_YSTRIDE0),
		    sweet_mdp_rd(b + SSPP_FORMAT), sweet_mdp_rd(b + SSPP_PE(0, 2)), sweet_mdp_rd(b + QS_VERSION),
		    sweet_mdp_rd(b + QS_OP_MODE), sweet_mdp_rd(b + QS_STEP_Y_H), sweet_mdp_rd(b + QS_STEP_Y_V),
		    sweet_mdp_rd(b + QS_INIT_Y_H), sweet_mdp_rd(b + QS_INIT_Y_V), sweet_mdp_rd(b + QS_SRC_SIZE),
		    sweet_mdp_rd(b + QS_DST_SIZE));
	}
}

/* CTL0 flush of both pipes; autorefresh latches them at the next frame start (the flush bits read back clear). */
static void
sweet_mdp_flush(const char *what, uint32_t mask = MDP_FLUSH_VIG01)
{
	uint32_t f0 = sweet_mdp_rd(SWEET_INTF1 + INTF_FRAME_COUNT), i;
	uint64_t t0 = mach_absolute_time(), ns;
	sweet_mdp_wr(MDP_CTL(0) + MDP_CTL_FLUSH, mask);
	for (i = 0; i < 100 && (sweet_mdp_rd(MDP_CTL(0) + MDP_CTL_FLUSH) & mask); i++) {
		IOSleep(1);
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	IOLog("SWEET MDP: %s: flush %#x %s after %llu us, intf1 frames +%u, ctl0 flush %x\n", what, mask,
	    i < 100 ? "latched" : "NOT latched", ns / 1000, sweet_mdp_rd(SWEET_INTF1 + INTF_FRAME_COUNT) - f0,
	    sweet_mdp_rd(MDP_CTL(0) + MDP_CTL_FLUSH));
}

/*
 * ---- 1111: UBWC display surfaces (kern.sweet_ubwc_disp, boot-arg sweetubwc; SweetSurface.cpp, SweetAccelerator.cpp) ----
 * A scanout surface whose GPU client draws it compressed (ubwcLive) is fetched by VIG0/VIG1 through their UBWC decoder
 * (VIG pipes have one, DMA pipes do not; the pipes and the QSEED3LITE 1125x2436 -> 1080x2340 scale stay as they are:
 * the decoder sits before the scaler). Per pipe, as upstream dpu_hw_sspp_setup_format/_sourceaddress/_rects do for
 * DRM_FORMAT_ABGR8888 + QCOM_COMPRESSED: SRC0 the colour plane, SRC2 the meta plane, YSTRIDE0 the colour pitch,
 * YSTRIDE1 the meta pitch, FORMAT fetch mode 2 (bits 31:30), UNPACK R,G,B,A (0x03010002: the GPU writes compressed
 * targets with swap WZYX, so byte 0 is red whatever the IOSurface's 'BGRA' says; the only RGB order the MDP's UBWC
 * decoder has), OP_MODE BWC_EN, FETCH_CONFIG 0x87 | hbb-13 << 18, UBWC_STATIC by the decoder version (MDSS
 * +0x58). The first switch saves these registers (uold); restore and a linear frame put them back. Nothing here runs
 * unless a surface went ubwcLive, which needs boot-arg sweetubwc and kern.sweet_ubwc_disp 1.
 *
 * kern.sweet_ubwc_sspp (0 = auto as above; else the raw SSPP UBWC_STATIC value) and kern.sweet_ubwc_mdss (0 = auto:
 * MDSS UBWC_STATIC written msm_mdss-style only if it reads 0; 1 = never written; else the raw value written): read
 * at each switch to UBWC, so a variant is tried by a backboardd restart, no rebuild.
 */
extern "C" int sweet_scan_adapt;
extern "C" int sweet_ubwc_sspp, sweet_ubwc_mdss, sweet_ubwc_mdss2, sweet_ubwc_errclr;
static struct {
	uint32_t frames, linear, switches, skipped, corners, errs[2];
	uint64_t win;
	bool     logged;
} sweet_ubwc_st;

static uint32_t
sweet_ubwc_sspp_static(uint32_t fmt, uint32_t *ver)
{
	const uint32_t swz = 6, hbb = SWEET_UBWC_HBB - 13;      /* as the GPU: level 2+3 swizzle, hbb 14 */
	uint32_t v = sweet_mdp_rd(MDSS_UBWC_DEC_VERSION) >> 28;
	*ver = v;
	if (sweet_ubwc_sspp != 0) {
		return (uint32_t)sweet_ubwc_sspp;
	}
	uint32_t fast = (fmt & (1u << 8)) ? 1u << 31 : 0;
	switch (v) {
	case 1:
		return fast | (swz & 1) | 1u << 8 | hbb << 4;
	case 2:
		return fast | swz | hbb << 4;
	case 4:
		return 1u << 30;        /* redfin reads 4 (MDSS +0x58 0x40000000): upstream VER_40, BIT(30) only */
	default:        /* 3, or an unreadable version: as 3 */
		return 1u << 30 | swz | hbb << 4;
	}
}

static void
sweet_ubwc_mdss_setup(uint32_t ver)
{
	uint32_t cur = sweet_mdp_rd(MDSS_UBWC_STATIC), want = 0;
	if (sweet_ubwc_mdss == 1) {
		want = cur;
	} else if (sweet_ubwc_mdss != 0) {
		want = (uint32_t)sweet_ubwc_mdss;
	} else if (ver == 4) {
		/* 1320: ABL leaves 0x102e (hbb 15, macrotile 1, enc3.0 0); A620 is swizzle 6, static 1, hbb 14, macrotile 0, enc 3.0 */
		want = 0x41eu;
	} else if (cur == 0) {
		/* msm_mdss_setup_ubwc_dec_{20,30,40}: swizzle 6, ubwc_static 1, hbb 14 (1), UBWC 3.0 encoder (bit 10) */
		want = ver == 4 ? (6u & 1) | 1u << 4 | 1u << 10 : ver == 2 ? (6u & 1) | 1u << 4 : 6u | 1u << 3 | 1u << 4 | 1u << 10;
	} else {
		want = cur;
	}
	if (want != cur) {
		sweet_mdp_wr(MDSS_UBWC_STATIC, want);
	}
	/* 1120/1320: kern.sweet_ubwc_mdss2 0x1XY (bit 8 set): CTRL_2 = Y, PREDICTION_MODE = X; default dec 4.0 -> CTRL_2=1, PRED=0 */
	uint32_t c2 = sweet_mdp_rd(MDSS_UBWC_CTRL_2), pm = sweet_mdp_rd(MDSS_UBWC_PRED_MODE);
	uint32_t wantC2 = (sweet_ubwc_mdss2 & 0x100) != 0 ? ((uint32_t)sweet_ubwc_mdss2 & 0xf) : 1u;
	uint32_t wantPm = (sweet_ubwc_mdss2 & 0x100) != 0 ? (((uint32_t)sweet_ubwc_mdss2 >> 4) & 0xf) : 0u;
	bool w2 = ((sweet_ubwc_mdss2 & 0x100) != 0 || ver == 4) && (c2 != wantC2 || pm != wantPm);
	if (w2) {
		sweet_mdp_wr(MDSS_UBWC_CTRL_2, wantC2);
		sweet_mdp_wr(MDSS_UBWC_PRED_MODE, wantPm);
	}
	if (!sweet_ubwc_st.logged || want != cur || w2) {
		sweet_ubwc_st.logged = true;
		IOLog("SWEET MDP: ubwc: decoder version %u (MDSS +0x58 %#x), MDSS UBWC_STATIC %#x -> %#x\n", ver,
		    sweet_mdp_rd(MDSS_UBWC_DEC_VERSION), cur, want);
		/* 1120: the fields (msm_mdss.c), against the GPU (sweet_a6xx.c a620: hbb 14, RBBM_NC_MODE_CNTL macrotile 0) */
		IOLog("SWEET MDP: ubwc: MDSS static swizzle %u static %u hbb %u macrotile %u enc3.0-bit %u | ctrl2 %u -> %u pred %u -> %u"
		    " | gpu hbb %u macrotile 0 | sspp fetch hbb %u\n", want & 7, (want >> 3) & 1, 13 + ((want >> 4) & 7),
		    (want >> 12) & 1, (want >> 10) & 1, c2, sweet_mdp_rd(MDSS_UBWC_CTRL_2), pm, sweet_mdp_rd(MDSS_UBWC_PRED_MODE),
		    SWEET_UBWC_HBB, SWEET_UBWC_HBB);
	}
}

/*
 * ---- 1120: SSPP_UBWC_ERROR_STATUS (VIG +0x138) ----
 * Upstream dpu_hw_sspp_setup_format writes BIT(31) there before a UBWC fetch ("clear previous UBWC error"); downstream
 * SDE has get_ubwc_error (a plain read) and clear_ubwc_error (write BIT(31)), read and cleared per frame-done by
 * sde_crtc. No public source names the other bits: here bit 0 "err", bits 23:16 "f16" (0xff seen), the rest raw.
 * kern.sweet_ubwc_errclr picks the clear: 0 BIT(31) as upstream (default), 1 BIT(31) then 0, 2 write back the value
 * read (write-1-to-clear). The value read right after a clear is the base: a window reports only bits set since
 * (new = now & ~base) and, when the clear did not take, the bits that changed (chg = now ^ base).
 */
static struct {
	uint32_t base[MDP_PIPE_COUNT], before[MDP_PIPE_COUNT];
	uint8_t  clr[MDP_PIPE_COUNT];   /* 0 not yet, 1 the clear took (fewer bits after), 2 sticky (same value after), 3 other */
	bool     boot, did[MDP_PIPE_COUNT];  /* did: cleared at least once (a switch to compressed) */
} sweet_ubwc_err;

static const char *const sweet_ubwc_clr_name[4] = { "-", "ok", "sticky", "odd" };

static void
sweet_ubwc_err_clear(uint32_t p)
{
	if (p >= MDP_PIPE_COUNT) {
		return;
	}
	uint32_t r = sweet_mdp_pipe_base(p) + SSPP_UBWC_ERROR, v = sweet_mdp_rd(r);
	if (sweet_ubwc_errclr == 2) {
		sweet_mdp_wr(r, v);
	} else {
		sweet_mdp_wr(r, 1u << 31);
		if (sweet_ubwc_errclr == 1) {
			sweet_mdp_wr(r, 0);
		}
	}
	uint32_t a = sweet_mdp_rd(r);
	sweet_ubwc_err.before[p] = v;
	sweet_ubwc_err.base[p] = a;
	sweet_ubwc_err.did[p] = true;
	sweet_ubwc_err.clr[p] = v == 0 ? sweet_ubwc_err.clr[p] : (a & ~v) == 0 && a != v ? 1 : a == v ? 2 : 3;
}

/* bits of v as field names, into b (at most ~40 bytes) */
static const char *
sweet_ubwc_err_dec(uint32_t v, char *b, size_t n)
{
	if (v == 0) {
		return "";
	}
	snprintf(b, n, " [%s%s f16=%#x lo=%#x hi=%#x]", (v & 1) ? "err" : "-", (v >> 31) ? " b31" : "", (v >> 16) & 0xff,
	    (v >> 1) & 0x7fff, (v >> 24) & 0x7f);
	return b;
}

/* once, the first time the pipes are taken (before any UBWC use): the raw error and the MDSS UBWC set-up */
static void
sweet_ubwc_err_boot(void)
{
	if (sweet_ubwc_err.boot) {
		return;
	}
	sweet_ubwc_err.boot = true;
	char d0[48], d1[48];
	uint32_t e0 = sweet_mdp_rd(MDP_VIG(0) + SSPP_UBWC_ERROR), e1 = sweet_mdp_rd(MDP_VIG(1) + SSPP_UBWC_ERROR);
	IOLog("SWEET MDP: ubwc boot: error vig0 %#x%s vig1 %#x%s | MDSS dec %#x static %#x ctrl2 %#x pred %#x | vig0 static %#x"
	    " fetch %#x op %#x\n", e0, sweet_ubwc_err_dec(e0, d0, sizeof(d0)), e1, sweet_ubwc_err_dec(e1, d1, sizeof(d1)),
	    sweet_mdp_rd(MDSS_UBWC_DEC_VERSION), sweet_mdp_rd(MDSS_UBWC_STATIC), sweet_mdp_rd(MDSS_UBWC_CTRL_2),
	    sweet_mdp_rd(MDSS_UBWC_PRED_MODE), sweet_mdp_rd(MDP_VIG(0) + SSPP_UBWC_STATIC),
	    sweet_mdp_rd(MDP_VIG(0) + SSPP_FETCH_CONFIG), sweet_mdp_rd(MDP_VIG(0) + SSPP_OP_MODE));
}

/* The pipes' format registers for surface s compressed (on) or back to what they were (off). */
static void
sweet_mdp_ubwc_fmt(bool on, SweetSurface *s)
{
	static const uint16_t r[7] = { SSPP_SRC2, SSPP_YSTRIDE1, SSPP_FORMAT, SSPP_UNPACK, SSPP_OP_MODE, SSPP_UBWC_STATIC,
		                       SSPP_FETCH_CONFIG };
	if (on == sweet_mdp.ufmt) {
		return;
	}
	if (on && !sweet_mdp.usaved) {
		for (uint32_t p = 0; p < 2; p++) {
			for (uint32_t i = 0; i < 7; i++) {
				sweet_mdp.uold[p][i] = sweet_mdp_rd(MDP_VIG(p) + r[i]);
			}
		}
		sweet_mdp.usaved = true;
	}
	if (!sweet_mdp.usaved) {
		return;
	}
	uint32_t ver = 0, st = on ? sweet_ubwc_sspp_static(sweet_mdp.uold[0][2], &ver) : 0;
	if (on) {
		sweet_ubwc_mdss_setup(ver);
	}
	for (uint32_t p = 0; p < 2; p++) {
		uint32_t b = MDP_VIG(p);
		if (!on) {
			for (uint32_t i = 0; i < 7; i++) {
				sweet_mdp_wr(b + r[i], sweet_mdp.uold[p][i]);
			}
			continue;
		}
		sweet_mdp_wr(b + SSPP_YSTRIDE1, (sweet_mdp.uold[p][1] & 0xffff0000u) | s->ubwcMetaPitch);
		sweet_mdp_wr(b + SSPP_FORMAT, (sweet_mdp.uold[p][2] & ~(3u << 30)) | 2u << 30);
		sweet_mdp_wr(b + SSPP_UNPACK, 0x03010002u);
		sweet_mdp_wr(b + SSPP_OP_MODE, sweet_mdp.uold[p][4] | 1u);
		sweet_mdp_wr(b + SSPP_UBWC_STATIC, st);
		sweet_mdp_wr(b + SSPP_FETCH_CONFIG, 0x87u | (uint32_t)(SWEET_UBWC_HBB - 13) << 18);
		sweet_ubwc_err_clear(p);                        /* 1120: kern.sweet_ubwc_errclr; base for the windows */
	}
	sweet_mdp.ufmt = on;
	sweet_mdp.pipe_ubwc[0] = sweet_mdp.pipe_ubwc[1] = on;
	sweet_ubwc_st.switches++;
	static uint32_t logs;
	if (logs < 16) {
		logs++;
		if (on) {
			IOLog("SWEET MDP: ubwc: error clear (mode %d) vig0 %#x -> %#x (%s) vig1 %#x -> %#x (%s)\n", sweet_ubwc_errclr,
			    sweet_ubwc_err.before[0], sweet_ubwc_err.base[0], sweet_ubwc_clr_name[sweet_ubwc_err.clr[0] & 3],
			    sweet_ubwc_err.before[1], sweet_ubwc_err.base[1], sweet_ubwc_clr_name[sweet_ubwc_err.clr[1] & 3]);
		}
		IOLog("SWEET MDP: ubwc: pipes %s (surface %u, format %#x -> %#x, unpack %#x, op %#x, static %#x, fetch %#x)\n",
		    on ? "compressed" : "linear again", s != NULL ? s->id : 0, sweet_mdp.uold[0][2], sweet_mdp_rd(MDP_VIG(0) + SSPP_FORMAT),
		    sweet_mdp_rd(MDP_VIG(0) + SSPP_UNPACK), sweet_mdp_rd(MDP_VIG(0) + SSPP_OP_MODE),
		    sweet_mdp_rd(MDP_VIG(0) + SSPP_UBWC_STATIC), sweet_mdp_rd(MDP_VIG(0) + SSPP_FETCH_CONFIG));
	}
}

/*
 * Surface s's planes into both pipes (latched at the next CTL0 flush): before 1111 only SRC0 = scanPA was written per
 * flip, and a linear surface still gets exactly that (the format registers go back first if the last one was UBWC).
 */
static void
sweet_mdp_scan_addr(SweetSurface *s)
{
	bool u = s->ubwcLive != 0;
	if (u || sweet_mdp.ufmt) {
		sweet_mdp_ubwc_fmt(u, s);
	}
	for (uint32_t p = 0; p < 2; p++) {
		uint32_t b = MDP_VIG(p);
		if (u) {
			sweet_mdp_wr(b + SSPP_YSTRIDE0, (sweet_mdp.old[p][MR_YSTRIDE0] & 0xffff0000u) | s->ubwcDataPitch);
			sweet_mdp_wr(b + SSPP_SRC2, (uint32_t)(s->scanPA + s->ubwcMeta));
			sweet_mdp_wr(b + SSPP_SRC0, (uint32_t)(s->scanPA + s->ubwcData));
		} else {
			sweet_mdp_wr(b + SSPP_SRC0, (uint32_t)s->scanPA);
		}
	}
	if (u) {
		sweet_ubwc_st.frames++;
	} else if (sweet_ubwc_st.switches != 0) {
		sweet_ubwc_st.linear++;
	}
}

/* restore: the format registers as they were (with sweet_mdp.lock; before the flush) */
static void
sweet_mdp_ubwc_restore(void)
{
	if (sweet_mdp.ufmt) {
		sweet_mdp_ubwc_fmt(false, NULL);
	}
	sweet_mdp.usaved = false;
}

/* 1111: one line per 5 s while UBWC frames are scanned (the scanout statistics' window; fLock) */
static void
sweet_ubwc_stats_locked(void)
{
	if (sweet_ubwc_st.frames == 0 && sweet_ubwc_st.skipped == 0) {
		return;
	}
	/*
	 * 1120: per pipe the raw value, the bits new since the last clear (decoded) and, if that clear did not take, the
	 * bits changed; then cleared again for the next window. Before the first switch to compressed: raw only (new = chg = 0).
	 */
	uint32_t e[2], nw[2], ch[2];
	char d[2][48];
	for (uint32_t p = 0; p < 2; p++) {
		e[p] = sweet_mdp_rd(MDP_VIG(p) + SSPP_UBWC_ERROR);
		bool had = sweet_ubwc_err.did[p];
		nw[p] = had ? e[p] & ~sweet_ubwc_err.base[p] : 0;
		ch[p] = had && sweet_ubwc_err.clr[p] >= 2 ? e[p] ^ sweet_ubwc_err.base[p] : 0;
		(void)sweet_ubwc_err_dec(nw[p], d[p], sizeof(d[p]));
		if (nw[p] == 0) {
			d[p][0] = 0;
		}
	}
	IOLog("SWEET SCANOUT: 5s ubwc: frames %u linear %u switches %u not-presented %u corners-skipped %u | error vig0 %#x vig1 %#x\n",
	    sweet_ubwc_st.frames, sweet_ubwc_st.linear, sweet_ubwc_st.switches, sweet_ubwc_st.skipped, sweet_ubwc_st.corners, e[0], e[1]);
	IOLog("SWEET SCANOUT: 5s ubwc err: vig0 raw %#x new %#x%s chg %#x clr %s | vig1 raw %#x new %#x%s chg %#x clr %s\n",
	    e[0], nw[0], d[0], ch[0], sweet_ubwc_clr_name[sweet_ubwc_err.clr[0] & 3], e[1], nw[1], d[1], ch[1],
	    sweet_ubwc_clr_name[sweet_ubwc_err.clr[1] & 3]);
	if (sweet_mdp.dma_used) {
		uint32_t ed0 = sweet_mdp_rd(MDP_DMA(0) + SSPP_UBWC_ERROR);
		uint32_t ed1 = sweet_mdp_rd(MDP_DMA(1) + SSPP_UBWC_ERROR);
		uint32_t ed2 = sweet_mdp_rd(MDP_DMA(2) + SSPP_UBWC_ERROR);
		if (ed0 != 0 || ed1 != 0 || ed2 != 0 || (sweet_mdp_layers & 4u)) {
			IOLog("SWEET SCANOUT: 5s ubwc dma err: dma0 %#x dma1 %#x dma2 %#x\n", ed0, ed1, ed2);
		}
		sweet_ubwc_err_clear(MDP_PIPE_DMA0);
		sweet_ubwc_err_clear(MDP_PIPE_DMA1);
		sweet_ubwc_err_clear(MDP_PIPE_DMA2);
	}
	if (sweet_mdp.usaved) {
		sweet_ubwc_err_clear(0);
		sweet_ubwc_err_clear(1);
	}
	sweet_ubwc_st.frames = sweet_ubwc_st.linear = sweet_ubwc_st.switches = sweet_ubwc_st.skipped = sweet_ubwc_st.corners = 0;
}

/* With sweet_mdp.lock: stop the presents, wait out a flip in flight, save the pipes. */
/*
 * DSP-04: the LM-output destination scalers (lito DT qcom,sde-has-dest-scaler: DS_TOP 0x61000, DS0 0x61800,
 * DS1 0x62000; each a QSEED3LITE v0x3000 block laid out as VIG+0xa00). With them on, LM0/LM1 mix the 1125x2436
 * canvas as two 563-wide halves (column 1125 is border: 1 pad column) and DS0/DS1 shrink each half to 540x2340.
 * Latched by the LM0|LM1|CTL flush bits (live poke test, 2026-12-05). DS1's input starts at canvas column 563,
 * half a column right of the exact split (562.5); QSEED's init phase is a positive fraction, so it stays 0.
 */
#define MDP_LM_OUT_SIZE         0x004u

/* The hardware as measured: DS v1.0 with QSEED3LITE blocks, both LMs at the panel halves, LM0 left of LM1. */
static bool
sweet_mdp_ds_check(AppleCLCD *fb)
{
	uint32_t ver = sweet_mdp_rd(MDP_DS_TOP + MDP_DS_TOP_HW_VERSION);
	uint32_t q0 = sweet_mdp_rd(MDP_DS(0) + DS_QS(QS_VERSION)), q1 = sweet_mdp_rd(MDP_DS(1) + DS_QS(QS_VERSION));
	uint32_t o0 = sweet_mdp_rd(MDP_LM(0) + MDP_LM_OUT_SIZE), o1 = sweet_mdp_rd(MDP_LM(1) + MDP_LM_OUT_SIZE);
	uint32_t half = fb->fWidth / 2, want = fb->fHeight << 16 | half;
	bool ok = ver == 0x10000000u && q0 == 0x3000u && q1 == 0x3000u && o0 == want && o1 == want &&
	    (sweet_mdp_rd(MDP_DS_TOP + MDP_DS_TOP_OP_MODE) & 3u) == 0 && sweet_mdp_lm_half <= 2048u;
	if (!ok) {
		IOLog("SWEET MDP: dest scalers refused (DSP-04): ds ver %#x qs %#x/%#x lm out %#x/%#x (want %#x): VIG scaling\n",
		    ver, q0, q1, o0, o1, want);
		return false;
	}
	sweet_mdp.old_lm_out[0] = o0;
	sweet_mdp.old_lm_out[1] = o1;
	return true;
}

/* DSP-04: DS0/DS1 + LM sizes on (the canvas mixed as two sweet_mdp_lm_half halves) or back to ABL's. Caller flushes LM0|LM1|CTL. */
static void
sweet_mdp_ds_set(bool on)
{
	if (on == sweet_mdp.ds_on || sweet_mdp_ds_mode == 0) {
		return;
	}
	if (on) {
		AppleCLCD *fb = sweet_fb_instance;
		uint32_t dw = sweet_mdp.old_lm_out[0] & 0xffffu, dh = sweet_mdp.old_lm_out[0] >> 16;
		uint32_t lw = (fb != NULL && fb->fLogicalW != 0) ? fb->fLogicalW : SWEET_FB_LOGICAL_W;
		uint32_t lh = (fb != NULL && fb->fLogicalH != 0) ? fb->fLogicalH : SWEET_FB_LOGICAL_H;
		uint32_t step_x = (uint32_t)(((1ULL << 21) * lw + dw) / (2u * dw));     /* 2^21 x lw / (2*dw) */
		uint32_t step_y = (uint32_t)(((1ULL << 21) * lh + dh / 2) / dh);        /* 2^21 x lh / dh */
		uint32_t dst = dh << 16 | dw;
		for (uint32_t n = 0; n < 2; n++) {
			uint32_t b = MDP_DS(n);
			uint32_t lmw = (sweet_mdp_ds_phase != 0 && (lw & 1u)) ? (n == 0 ? (lw >> 1) : ((lw + 1u) >> 1)) : sweet_mdp_lm_half;
			uint32_t init_x = (sweet_mdp_ds_phase != 0 && (lw & 1u) && n == 1) ? (1u << 20) : 0u; /* +0.5 px in 21-bit frac */
			uint32_t src = (lh << 16) | lmw;
			sweet_mdp_wr(b + DS_QS(QS_STEP_Y_H), step_x & 0xffffff);
			sweet_mdp_wr(b + DS_QS(QS_STEP_UV_H), step_x & 0xffffff);
			sweet_mdp_wr(b + DS_QS(QS_STEP_Y_V), step_y & 0xffffff);
			sweet_mdp_wr(b + DS_QS(QS_STEP_UV_V), step_y & 0xffffff);
			sweet_mdp_wr(b + DS_QS(QS_INIT_Y_H), init_x);
			sweet_mdp_wr(b + DS_QS(QS_INIT_UV_H), init_x);
			sweet_mdp_wr(b + DS_QS(QS_INIT_Y_V), 0);
			sweet_mdp_wr(b + DS_QS(QS_INIT_UV_V), 0);
			sweet_mdp_wr(b + DS_QS(QS_PRELOAD), 0x03040304u);       /* as the VIG bilinear set-up */
			sweet_mdp_wr(b + DS_QS(QS_SRC_SIZE), src);
			sweet_mdp_wr(b + DS_QS(QS_SRC_SIZE_UV), src);
			sweet_mdp_wr(b + DS_QS(QS_DST_SIZE), dst);
			/* on, Y/RGB bilinear; no 8-bit flag (the mixer output is 10-bit); bits 24-30 keep their reset values */
			sweet_mdp_wr(b + DS_QS(QS_OP_MODE), (sweet_mdp_rd(b + DS_QS(QS_OP_MODE)) & 0xff000000u) | 3u << 16 | 1u);
			sweet_mdp_wr(MDP_LM(n) + MDP_LM_OUT_SIZE, src);
		}
		sweet_mdp_wr(MDP_DS_TOP + MDP_DS_TOP_OP_MODE, 3u);      /* DS0 | DS1 */
	} else {
		sweet_mdp_wr(MDP_DS_TOP + MDP_DS_TOP_OP_MODE, 0);
		for (uint32_t n = 0; n < 2; n++) {
			uint32_t b = MDP_DS(n);
			sweet_mdp_wr(b + DS_QS(QS_OP_MODE), sweet_mdp_rd(b + DS_QS(QS_OP_MODE)) & 0xff000000u);
			sweet_mdp_wr(MDP_LM(n) + MDP_LM_OUT_SIZE, sweet_mdp.old_lm_out[n]);
		}
	}
	sweet_mdp.ds_on = on;
	sweet_mdp.ds_switches++;
}

static bool
sweet_mdp_take(AppleCLCD *fb, const char *what)
{
	if (sweet_mdp.active) {
		IOLog("SWEET MDP: %s: a test still owns the pipes (p mdp restore)\n", what);
		return false;
	}
	if (fb->fPhys != SWEET_SPLASH_PA) {
		IOLog("SWEET MDP: %s: panel memory %#llx is not redfin's splash region\n", what, fb->fPhys);
		return false;
	}
	if (sweet_mdp.panel_dma) {
		/* DSP-07 A.1: panel fallback is already on DMA0 Source Split; never touch VIG0/VIG1 */
		uint32_t a = sweet_mdp_rd(MDP_DMA(0) + SSPP_SRC0), out = sweet_mdp_rd(MDP_DMA(0) + SSPP_OUT_SIZE);
		if (((a < SWEET_SPLASH_PA || a >= SWEET_SPLASH_PA + SWEET_SPLASH_LEN) && !sweet_gpu_is_fb_pa(a)) ||
		    (out & 0xffff) == 0 || (out >> 16) == 0 || sweet_mdp_rd(MDP_DMA(0) + SSPP_SRC_SIZE) == 0) {
			IOLog("SWEET MDP: %s: dma0 (addr %x out %x) unexpected: left alone\n", what, a, out);
			return false;
		}
		sweet_gpu_mdp_own(1);
		sweet_mdp_busy = true;
		for (uint32_t i = 0; i < 50 && (sweet_mdp_rd(MDP_CTL(0) + MDP_CTL_FLUSH) & MDP_FLUSH_DMA0); i++) {
			IOSleep(1);
		}
		sweet_mdp.cur_ctl[0] = sweet_mdp_rd(MDP_CTL(0) + 0x00);
		sweet_mdp.cur_ctl[1] = sweet_mdp_rd(MDP_CTL(0) + 0x04);
		sweet_mdp.cur_ctl_ext2[0] = sweet_mdp_rd(MDP_CTL(0) + MDP_CTL_LAYER_EXT2(0));
		sweet_mdp.cur_ctl_ext2[1] = sweet_mdp_rd(MDP_CTL(0) + MDP_CTL_LAYER_EXT2(1));
	} else {
		for (uint32_t p = 0; p < 2; p++) {
			uint32_t a = sweet_mdp_rd(MDP_VIG(p) + SSPP_SRC0), out = sweet_mdp_rd(MDP_VIG(p) + SSPP_OUT_SIZE);
			if (((a < SWEET_SPLASH_PA || a >= SWEET_SPLASH_PA + SWEET_SPLASH_LEN) && !sweet_gpu_is_fb_pa(a)) || (out & 0xffff) == 0 || (out >> 16) == 0 ||
			    sweet_mdp_rd(MDP_VIG(p) + SSPP_SRC_SIZE) == 0) {
				IOLog("SWEET MDP: %s: vig%u (addr %x out %x) is not ABL's set-up: left alone\n", what, p, a, out);
				return false;
			}
		}
		sweet_ubwc_err_boot();          /* 1120: once, before any UBWC use */
		sweet_gpu_mdp_own(1);
		sweet_mdp_busy = true;
		for (uint32_t i = 0; i < 50 && (sweet_mdp_rd(MDP_CTL(0) + MDP_CTL_FLUSH) & MDP_FLUSH_VIG01); i++) {
			IOSleep(1);     /* a flip flushed just before: let it latch */
		}
		for (uint32_t p = 0; p < 2; p++) {
			for (uint32_t i = 0; i < SWEET_MDP_NREGS; i++) {
				sweet_mdp.old[p][i] = sweet_mdp_rd(MDP_VIG(p) + sweet_mdp_regs[i]);
			}
		}
		/* DSP-01: save CTL0 staging, LM0/1 blend stages 0/1, and format regs unconditionally */
		static const uint16_t uregs[7] = { SSPP_SRC2, SSPP_YSTRIDE1, SSPP_FORMAT, SSPP_UNPACK, SSPP_OP_MODE,
			                           SSPP_UBWC_STATIC, SSPP_FETCH_CONFIG };
		if (!sweet_mdp.usaved) {
			for (uint32_t p = 0; p < 2; p++) {
				for (uint32_t i = 0; i < 7; i++) {
					sweet_mdp.uold[p][i] = sweet_mdp_rd(MDP_VIG(p) + uregs[i]);
				}
			}
			sweet_mdp.usaved = true;
		}
		sweet_mdp.old_ctl[0] = sweet_mdp_rd(MDP_CTL(0) + 0x00);
		sweet_mdp.old_ctl[1] = sweet_mdp_rd(MDP_CTL(0) + 0x04);
		sweet_mdp.cur_ctl[0] = sweet_mdp.old_ctl[0];
		sweet_mdp.cur_ctl[1] = sweet_mdp.old_ctl[1];
		sweet_mdp.old_ctl_ext2[0] = sweet_mdp_rd(MDP_CTL(0) + MDP_CTL_LAYER_EXT2(0));
		sweet_mdp.old_ctl_ext2[1] = sweet_mdp_rd(MDP_CTL(0) + MDP_CTL_LAYER_EXT2(1));
		sweet_mdp.cur_ctl_ext2[0] = sweet_mdp.old_ctl_ext2[0];
		sweet_mdp.cur_ctl_ext2[1] = sweet_mdp.old_ctl_ext2[1];
		for (uint32_t m = 0; m < 2; m++) {
			uint32_t lm = MDP_LM(m);
			sweet_mdp.old_lm[m][0] = sweet_mdp_rd(lm + MDP_LM_BLEND0_OP);
			sweet_mdp.old_lm[m][1] = sweet_mdp_rd(lm + MDP_LM_BLEND0_ALPHA);
			sweet_mdp.old_lm[m][2] = sweet_mdp_rd(lm + MDP_LM_BLEND1_OP);
			sweet_mdp.old_lm[m][3] = sweet_mdp_rd(lm + MDP_LM_BLEND1_ALPHA);
			sweet_mdp.old_lm[m][4] = sweet_mdp_rd(lm + MDP_LM_BLEND2_OP);
			sweet_mdp.old_lm[m][5] = sweet_mdp_rd(lm + MDP_LM_BLEND2_ALPHA);
			sweet_mdp.old_lm[m][6] = sweet_mdp_rd(lm + MDP_LM_BLEND3_OP);
			sweet_mdp.old_lm[m][7] = sweet_mdp_rd(lm + MDP_LM_BLEND3_ALPHA);
		}
	}
	sweet_mdp.ssplit_mode = 0;
	for (uint32_t i = 0; i < MDP_PIPE_COUNT; i++) {
		sweet_mdp.pipe_ubwc[i] = false;
		sweet_mdp.pipe_cfg[i].valid = false;
	}
	sweet_mdp.dma_used = false;
	sweet_mdp.hw_corners_staged = false;
	sweet_mdp_dither_applied = -1;
	sweet_mdp.ds_on = false;
	if (sweet_mdp_ds_mode != 0 && !sweet_mdp_ds_check(fb)) {
		/* DSP-04 + DSP-07 B.6: not the hardware measured on rdsp02d: VIG scaling from now on */
		sweet_mdp_ds_mode = 0;
		sweet_mdp_layers &= ~8u;
		sweet_mdp_lm_half = 540;
		sweet_gpu_mdp_own(0);
		sweet_mdp_busy = false;
		return false;
	}
	sweet_mdp.active = true;
	sweet_mdp_pipes("saved");
	return true;
}

static void sweet_mdp_dma_init(uint32_t d);

/* With sweet_mdp.lock. */
static void
sweet_mdp_restore_locked(AppleCLCD *fb, const char *why)
{
	if (!sweet_mdp.active) {
		IOLog("SWEET MDP: restore (%s): nothing to put back\n", why);
		return;
	}
	if (sweet_mdp.timer != NULL) {
		sweet_mdp.timer->cancelTimeout();
	}
	/* DSP-07 A.1: when DMA Source Split is active, keep the 1080x2340 panel buffer on DMA0
	 * across sleep/wake/fallback so CTL0 NEVER reclaims VIG1 from AppleM2ScalerCSCDriver. */
	uint32_t dw = (sweet_mdp.old[0][MR_OUT_SIZE] & 0xffffu) + (sweet_mdp.old[1][MR_OUT_SIZE] & 0xffffu);
	uint32_t dh = sweet_mdp.old[0][MR_OUT_SIZE] >> 16;
	if ((sweet_mdp_layers & 8u) && sweet_mdp.ssplit_mode != 0 && dw != 0 && dh != 0) {
		sweet_mdp_ds_set(false);        /* LM0/LM1 back to 540x2340 each = 1080x2340 1:1 panel */
		sweet_mdp_dma_init(0);
		uint32_t db = MDP_DMA(0);
		uint32_t src_sz = (dh << 16) | dw;
		uint32_t stride = sweet_mdp.old[0][MR_YSTRIDE0] & 0xffffu;
		uint32_t addr = sweet_gpu_scan_pa();
		if (addr == 0) {
			addr = sweet_mdp.old[0][MR_SRC0];
		}
		sweet_mdp_wr(db + SSPP_YSTRIDE0, stride);
		sweet_mdp_wr(db + SSPP_YSTRIDE1, sweet_mdp.uold[0][1]);
		sweet_mdp_wr(db + SSPP_SRC0, addr);
		sweet_mdp_wr(db + SSPP_SRC2, 0);
		sweet_mdp_wr(db + SSPP_FORMAT, sweet_mdp.uold[0][2] & ~(3u << 30));
		sweet_mdp_wr(db + SSPP_UNPACK, sweet_mdp.uold[0][3]);
		sweet_mdp_wr(db + SSPP_OP_MODE, sweet_mdp.uold[0][4] & ~1u);
		sweet_mdp_wr(db + SSPP_UBWC_STATIC, sweet_mdp.uold[0][5]);
		sweet_mdp_wr(db + SSPP_FETCH_CONFIG, sweet_mdp.uold[0][6]);
		sweet_mdp_wr(db + SSPP_SRC_IMG, src_sz);
		sweet_mdp_wr(db + SSPP_SRC_XY, 0);
		sweet_mdp_wr(db + SSPP_SRC_SIZE, src_sz);
		sweet_mdp_wr(db + SSPP_OUT_XY, 0);
		sweet_mdp_wr(db + SSPP_OUT_SIZE, src_sz);
		for (uint32_t c = 0; c < 3; c++) {
			sweet_mdp_wr(db + SSPP_PE(c, 0), 0);
			sweet_mdp_wr(db + SSPP_PE(c, 1), 0);
			sweet_mdp_wr(db + SSPP_PE(c, 2), src_sz);
		}
		for (uint32_t d = 1; d < 3; d++) {
			uint32_t dbx = MDP_DMA(d);
			sweet_mdp_wr(dbx + SSPP_MULTIRECT_OPMODE, 0);
			sweet_mdp_wr(dbx + SSPP_SRC_SIZE, 0);
			sweet_mdp_wr(dbx + SSPP_OUT_SIZE, 0);
			sweet_mdp_wr(dbx + SSPP_SRC0, 0);
			sweet_mdp_wr(dbx + SSPP_SRC1, 0);
		}
		sweet_mdp.hw_corners_staged = false;
		sweet_mdp_dither_applied = -1;
		sweet_mdp_wr(MDP_CTL(0) + 0x00, MDP_CTL_STAGE_DMA0);
		sweet_mdp_wr(MDP_CTL(0) + 0x04, MDP_CTL_STAGE_DMA0);
		sweet_mdp_wr(MDP_CTL(0) + MDP_CTL_LAYER_EXT2(0), 0);
		sweet_mdp_wr(MDP_CTL(0) + MDP_CTL_LAYER_EXT2(1), 0);
		for (uint32_t m = 0; m < 2; m++) {
			uint32_t lm = MDP_LM(m);
			sweet_mdp_wr(lm + MDP_LM_BLEND0_OP, sweet_mdp.old_lm[m][0]);
			sweet_mdp_wr(lm + MDP_LM_BLEND0_ALPHA, sweet_mdp.old_lm[m][1]);
			sweet_mdp_wr(lm + MDP_LM_BLEND1_OP, sweet_mdp.old_lm[m][2]);
			sweet_mdp_wr(lm + MDP_LM_BLEND1_ALPHA, sweet_mdp.old_lm[m][3]);
			sweet_mdp_wr(lm + MDP_LM_BLEND2_OP, sweet_mdp.old_lm[m][4]);
			sweet_mdp_wr(lm + MDP_LM_BLEND2_ALPHA, sweet_mdp.old_lm[m][5]);
			sweet_mdp_wr(lm + MDP_LM_BLEND3_OP, sweet_mdp.old_lm[m][6]);
			sweet_mdp_wr(lm + MDP_LM_BLEND3_ALPHA, sweet_mdp.old_lm[m][7]);
		}
		sweet_mdp.ufmt = false;
		sweet_mdp.ssplit_mode = 0;
		sweet_mdp.dma_used = true;
		sweet_mdp.panel_dma = true;
		for (uint32_t i = 0; i < MDP_PIPE_COUNT; i++) {
			sweet_mdp.pipe_ubwc[i] = false;
			sweet_mdp.pipe_cfg[i].valid = false;
		}
		sweet_mdp.cur_ctl[0] = MDP_CTL_STAGE_DMA0;
		sweet_mdp.cur_ctl[1] = MDP_CTL_STAGE_DMA0;
		sweet_mdp.cur_ctl_ext2[0] = 0;
		sweet_mdp.cur_ctl_ext2[1] = 0;
		sweet_mdp_flush("restore-dma0", MDP_FLUSH_DMA012 | MDP_FLUSH_LM01_CTL);
		sweet_gpu_panel_dma(1);
	} else {
		sweet_m2scaler_hw_lock();       /* DSP-07 A.1: serialize VIG1 reclaim with AppleM2ScalerCSCDriver */
		for (uint32_t p = 0; p < 2; p++) {
			for (uint32_t i = 0; i < SWEET_MDP_NREGS; i++) {
				sweet_mdp_wr(MDP_VIG(p) + sweet_mdp_regs[i], sweet_mdp.old[p][i]);
			}
		}
		/* DSP-01: restore both pipes' format regs and CTL/LM staging if Source Split was used */
		uint32_t fmask = MDP_FLUSH_VIG01;
		if (sweet_mdp.ssplit_mode != 0) {
			static const uint16_t uregs[7] = { SSPP_SRC2, SSPP_YSTRIDE1, SSPP_FORMAT, SSPP_UNPACK, SSPP_OP_MODE,
				                           SSPP_UBWC_STATIC, SSPP_FETCH_CONFIG };
			for (uint32_t p = 0; p < 2; p++) {
				for (uint32_t i = 0; i < 7; i++) {
					sweet_mdp_wr(MDP_VIG(p) + uregs[i], sweet_mdp.uold[p][i]);
				}
				sweet_mdp_wr(MDP_VIG(p) + SSPP_SRC1, 0);
				sweet_mdp_wr(MDP_VIG(p) + VIG_CSC_10_BASE, 0);
			}
			sweet_mdp.ufmt = false;
			sweet_mdp_ds_set(false);        /* DSP-04: LM sizes back to ABL's (flushed below with MDP_FLUSH_ALL) */
			sweet_mdp_wr(MDP_CTL(0) + 0x00, sweet_mdp.old_ctl[0]);
			sweet_mdp_wr(MDP_CTL(0) + 0x04, sweet_mdp.old_ctl[1]);
			sweet_mdp_wr(MDP_CTL(0) + MDP_CTL_LAYER_EXT2(0), sweet_mdp.old_ctl_ext2[0]);
			sweet_mdp_wr(MDP_CTL(0) + MDP_CTL_LAYER_EXT2(1), sweet_mdp.old_ctl_ext2[1]);
			for (uint32_t m = 0; m < 2; m++) {
				uint32_t lm = MDP_LM(m);
				sweet_mdp_wr(lm + MDP_LM_BLEND0_OP, sweet_mdp.old_lm[m][0]);
				sweet_mdp_wr(lm + MDP_LM_BLEND0_ALPHA, sweet_mdp.old_lm[m][1]);
				sweet_mdp_wr(lm + MDP_LM_BLEND1_OP, sweet_mdp.old_lm[m][2]);
				sweet_mdp_wr(lm + MDP_LM_BLEND1_ALPHA, sweet_mdp.old_lm[m][3]);
				sweet_mdp_wr(lm + MDP_LM_BLEND2_OP, sweet_mdp.old_lm[m][4]);
				sweet_mdp_wr(lm + MDP_LM_BLEND2_ALPHA, sweet_mdp.old_lm[m][5]);
				sweet_mdp_wr(lm + MDP_LM_BLEND3_OP, sweet_mdp.old_lm[m][6]);
				sweet_mdp_wr(lm + MDP_LM_BLEND3_ALPHA, sweet_mdp.old_lm[m][7]);
			}
			sweet_mdp.ssplit_mode = 0;
			sweet_mdp.hw_corners_staged = false;
			for (uint32_t i = 0; i < MDP_PIPE_COUNT; i++) {
				sweet_mdp.pipe_ubwc[i] = false;
				sweet_mdp.pipe_cfg[i].valid = false;
			}
			sweet_mdp.cur_ctl[0] = sweet_mdp.old_ctl[0];
			sweet_mdp.cur_ctl[1] = sweet_mdp.old_ctl[1];
			sweet_mdp.cur_ctl_ext2[0] = sweet_mdp.old_ctl_ext2[0];
			sweet_mdp.cur_ctl_ext2[1] = sweet_mdp.old_ctl_ext2[1];
			fmask = MDP_FLUSH_ALL;
			if (sweet_mdp.dma_used) {
				for (uint32_t d = 0; d < 3; d++) {
					uint32_t db = MDP_DMA(d);
					sweet_mdp_wr(db + SSPP_MULTIRECT_OPMODE, 0);
					sweet_mdp_wr(db + SSPP_SRC_SIZE, 0);
					sweet_mdp_wr(db + SSPP_OUT_SIZE, 0);
					sweet_mdp_wr(db + SSPP_SRC0, 0);
					sweet_mdp_wr(db + SSPP_SRC1, 0);
				}
				sweet_mdp.dma_used = false;
				fmask |= MDP_FLUSH_DMA012;
			}
		}
		sweet_mdp_ubwc_restore();       /* 1111: nothing unless a UBWC surface was scanned */
		sweet_mdp.panel_dma = false;
		sweet_gpu_panel_dma(0);
		sweet_mdp_flush("restore", fmask);
		sweet_m2scaler_hw_unlock();
	}
	sweet_mdp_pipes("restored");
	sweet_mdp.active = false;
	sweet_mdp.scan = false;
	sweet_mdp_busy = false;
	sweet_gpu_mdp_own(0);
	IOLockLock(fb->fLock);
	fb->fDirty = true;      /* the latest frame again at the next tick */
	IOLockUnlock(fb->fLock);
	fb->vidleKick();        /* 1310 */
	IOLog("SWEET MDP: restored (%s), presents resume\n", why);
}

static void
sweet_mdp_timer_fired(OSObject *owner, IOTimerEventSource *sender __unused)
{
	AppleCLCD *fb = OSDynamicCast(AppleCLCD, owner);
	if (fb == NULL || sweet_mdp.lock == NULL) {
		return;
	}
	IOLockLock(sweet_mdp.lock);
	if (sweet_mdp.active) {
		sweet_mdp_restore_locked(fb, "timer");
	}
	IOLockUnlock(sweet_mdp.lock);
}

/* Step (b): the pattern in the current geometry (no scaler), both pipes moved by the same offset. */
static bool
sweet_mdp_test(void)
{
	uint32_t w = (sweet_mdp.old[0][MR_OUT_SIZE] & 0xffff) + (sweet_mdp.old[1][MR_OUT_SIZE] & 0xffff);
	uint32_t h = sweet_mdp.old[0][MR_OUT_SIZE] >> 16, stride = sweet_mdp.old[0][MR_YSTRIDE0] & 0xffff;
	if (!sweet_mdp_pattern(w, h, stride, w / 2)) {
		IOLog("SWEET MDP: test: no pattern (%ux%u, stride %u)\n", w, h, stride);
		return false;
	}
	uint32_t base = sweet_mdp.old[0][MR_SRC0];
	for (uint32_t p = 0; p < 2; p++) {
		sweet_mdp_wr(MDP_VIG(p) + SSPP_SRC0, (uint32_t)SWEET_MDP_TEST_PA + (sweet_mdp.old[p][MR_SRC0] - base));
	}
	sweet_mdp_flush("test");
	sweet_mdp_pipes("test");
	return true;
}

/*
 * Step (c): 1125x2436 -> the two 540-wide halves (OUT_SIZE as ABL set it). One phase step for the whole width
 * (2^21 x 1125 / 1080), so the halves meet: panel column X samples source X x step; the right pipe starts at source
 * column 562 with phase 0.5 and both fetch 563 columns (bilinear needs the next column). QSEED3LITE in bilinear
 * mode needs no coefficient tables (as upstream DPU: _dpu_plane_setup_scaler3, dpu_hw_setup_scaler3).
 */
static bool
sweet_mdp_scale_regs(uint32_t pa, uint32_t stride, bool quiet, uint32_t sw = SWEET_FB_LOGICAL_W, uint32_t sh = SWEET_FB_LOGICAL_H)
{
	uint32_t ver = sweet_mdp_rd(MDP_VIG(0) + QS_VERSION), ver1 = sweet_mdp_rd(MDP_VIG(1) + QS_VERSION);
	uint32_t dw0 = sweet_mdp.old[0][MR_OUT_SIZE] & 0xffff, dw1 = sweet_mdp.old[1][MR_OUT_SIZE] & 0xffff;
	uint32_t dh = sweet_mdp.old[0][MR_OUT_SIZE] >> 16, W = dw0 + dw1;
	if (ver < 0x2000 || ver != ver1 || dh == 0 || W == 0 || dh != sweet_mdp.old[1][MR_OUT_SIZE] >> 16 ||
	    stride < sw * 4 || stride > 0xffff) {
		IOLog("SWEET MDP: scale: scaler version %x/%x, outputs %x/%x or stride %u not handled\n", ver, ver1,
		    sweet_mdp.old[0][MR_OUT_SIZE], sweet_mdp.old[1][MR_OUT_SIZE], stride);
		return false;
	}
	bool one_to_one = (sw == W && sh == dh);
	uint64_t step_x = ((1ULL << 21) * sw + W / 2) / W, step_y = ((1ULL << 21) * sh + dh / 2) / dh;
	for (uint32_t p = 0; p < 2; p++) {
		uint32_t b = MDP_VIG(p), dw = p ? dw1 : dw0;
		uint32_t sx, phase = 0, cw;
		if (one_to_one) {
			sx = p ? dw0 : 0;
			cw = dw;
		} else {
			uint64_t pos = (uint64_t)(p ? dw0 : 0) * step_x;
			sx = (uint32_t)(pos >> 21);
			phase = (uint32_t)(pos & 0x1fffff);
			cw = (uint32_t)((pos + (uint64_t)(dw - 1) * step_x) >> 21) - sx + 2;
			if (sx + cw > sw) {
				cw = sw - sx;
			}
		}
		uint32_t src = sh << 16 | cw;
		sweet_mdp_wr(b + SSPP_SRC0, pa);
		sweet_mdp_wr(b + SSPP_YSTRIDE0, (sweet_mdp.old[p][MR_YSTRIDE0] & 0xffff0000u) | stride);
		sweet_mdp_wr(b + SSPP_SRC_IMG, sh << 16 | sw);
		sweet_mdp_wr(b + SSPP_SRC_XY, sx);
		sweet_mdp_wr(b + SSPP_SRC_SIZE, src);
		for (uint32_t c = 0; c < 3; c++) {
			sweet_mdp_wr(b + SSPP_PE(c, 0), 0);
			sweet_mdp_wr(b + SSPP_PE(c, 1), 0);
			sweet_mdp_wr(b + SSPP_PE(c, 2), src);   /* requested pixels = the crop */
		}
		uint32_t op = 0;
		if (one_to_one) {
			sweet_mdp_wr(b + QS_OP_MODE, 0);
		} else {
			op = 1u | 3u << 16 | 1u << 14 | 1u << 31;      /* on, Y/RGB bilinear, 8-bit format, blend cfg */
			if (sweet_mdp_rd(b + SSPP_FORMAT) & (1u << 8)) {
				op |= 1u << 10 | 1u << 29;                      /* alpha through the scaler, bilinear */
			}
			sweet_mdp_wr(b + QS_STEP_Y_H, (uint32_t)step_x & 0xffffff);
			sweet_mdp_wr(b + QS_STEP_UV_H, (uint32_t)step_x & 0xffffff);
			sweet_mdp_wr(b + QS_STEP_Y_V, (uint32_t)step_y & 0xffffff);
			sweet_mdp_wr(b + QS_STEP_UV_V, (uint32_t)step_y & 0xffffff);
			sweet_mdp_wr(b + QS_INIT_Y_H, phase);
			sweet_mdp_wr(b + QS_INIT_UV_H, phase);
			sweet_mdp_wr(b + QS_INIT_Y_V, 0);
			sweet_mdp_wr(b + QS_INIT_UV_V, 0);
			sweet_mdp_wr(b + QS_PRELOAD, 0x03040304u);       /* DPU_QSEED3_DEFAULT_PRELOAD_H 4, _V 3 */
			sweet_mdp_wr(b + QS_SRC_SIZE, src);
			sweet_mdp_wr(b + QS_SRC_SIZE_UV, src);
			sweet_mdp_wr(b + QS_DST_SIZE, dh << 16 | dw);
			sweet_mdp_wr(b + QS_OP_MODE, op);
		}
		if (!quiet) {
			IOLog("SWEET MDP: scale: vig%u source x %u w %u phase %#x -> %ux%u, step %#llx/%#llx op %#x\n", p, sx, cw,
			    phase, dw, dh, step_x, step_y, op);
		}
	}
	return true;
}

static bool
sweet_mdp_scale(void)
{
	if (!sweet_mdp_pattern(SWEET_FB_LOGICAL_W, SWEET_FB_LOGICAL_H, SWEET_MDP_SURF_STRIDE, SWEET_FB_LOGICAL_W / 2 + 1)) {
		IOLog("SWEET MDP: scale: no pattern\n");
		return false;
	}
	if (!sweet_mdp_scale_regs((uint32_t)SWEET_MDP_TEST_PA, SWEET_MDP_SURF_STRIDE, false)) {
		return false;
	}
	sweet_mdp_flush("scale");
	sweet_mdp_pipes("scale");
	return true;
}

/*
 * ---- DSP-01: Source Split (one VIG pipe spanning LM0 + LM1, freeing VIG1 for layer 1) ----
 * LM1 already has LM_OP_MODE BIT(31) (SPLIT_LEFT_RIGHT) set by ABL, so LM0 (0..539) and LM1 (540..1079)
 * share full-panel coordinates. Staging VIG0 (or VIG0 + VIG1) on both LM0 and LM1 in CTL0 splits each
 * pipe's scaled output seamlessly across both DSC halves with zero DSC/PP/panel timing changes.
 */
struct sweet_scan_ly {
	SweetSurface *s;                /* retained, displayUse held (for l0 in 2-layer; primary holds top layer) */
	int           mmuSlot;          /* >= 0 if mapped via sweet_mdpmmu, -1 if identity scanPA */
	uint32_t      iova;             /* 32-bit MDP address (SMMU slot or scanPA) */
	uint32_t      sx, sy, sw, sh;   /* source rect in surface pixels */
	uint32_t      dx, dy, dw, dh;   /* dest rect in panel pixels (0..1080 x 0..2340) */
	uint32_t      yOff, uvOff;      /* DSP-05: plane 0 / plane 1 byte offsets for NV12 */
	uint32_t      yStride, uvStride;/* DSP-05: plane 0 / plane 1 strides for NV12 */
	bool          isYuv, isP010, isW30r, yuvFull; /* DSP-05/07/09/13: NV12, 10-bit P010, and 'w30r' XR10 */
	uint8_t       yuvStd;           /* 0=BT.601, 1=BT.709, 2=BT.2020 */
	bool          needClean;        /* CPU-written cached non-slot surface: clean dcache before flip */
};

/* DSP-07 B.1 / DSP-09 B: select BT.601 (0) / BT.709 (1) / BT.2020 (2) and limited/full range from IOSurface metadata */
static inline void
sweet_yuv_pick_csc(const SweetSurface *s, bool *full_out, uint8_t *std_out)
{
	bool full = (s->pixelFormat == SWEET_FB_FORMAT_420F || s->pixelFormat == SWEET_FB_FORMAT_XF20);
	uint8_t m = __atomic_load_n(&s->ycbcrMatrix, __ATOMIC_ACQUIRE);
	uint8_t std;
	if (m == 9) {
		std = 2u;       /* explicit ITU-R BT.2020 */
	} else if (m == 6 || m == 5) {
		std = 0u;       /* explicit ITU-R BT.601 */
	} else if (m == 1 || m == 7) {
		std = 1u;       /* explicit ITU-R BT.709 (or SMPTE 240M) */
	} else {
		uint8_t cp = __atomic_load_n(&s->colorPrimaries, __ATOMIC_ACQUIRE);
		uint8_t tf = __atomic_load_n(&s->transferFunction, __ATOMIC_ACQUIRE);
		if (sweet_is_p010_fmt(s->pixelFormat) && (cp == 9 || tf == 16 || tf == 18)) {
			std = 2u;       /* HDR P010 with BT.2020/PQ/HLG metadata -> BT.2020 */
		} else {
			/* Unset: match CoreVideo/HakiosMetal/M2Scaler (420f=601 full, HD 420v=709 lim, SD 420v=601 lim) */
			std = (!full && (s->width >= 1280u || s->height >= 720u)) ? 1u : 0u;
		}
	}
	*full_out = full;
	*std_out = std;
}

#define SWEET_SCAN_MAX_LAYERS   3

struct sweet_scan_aux {
	uint32_t      nl;                           /* 0 = legacy dual-VIG 1-layer, 1..3 = ssplit 1..3 layers */
	uint8_t       pipe[SWEET_SCAN_MAX_LAYERS];  /* DSP-02/05: assigned MDP_PIPE_* for ly[0..nl-1] */
	sweet_scan_ly ly[SWEET_SCAN_MAX_LAYERS];    /* ly[0..nl-2].s held; ly[nl-1].s == NULL (primary holds top) */
};

/* Set CTL0 staging + LM0/1 blend ops for mode (0 = ABL dual-VIG, 1..3 = ssplit 1..3 layers). Returns extra flush bits. */
static uint32_t
sweet_mdp_ssplit_stage(uint32_t mode, uint32_t ctl0 = 0, uint32_t ctl1 = 0, uint32_t ext2_0 = 0, uint32_t ext2_1 = 0,
    bool use_ds = true)
{
	if (mode == 1) {
		if (ctl0 == 0 && ctl1 == 0 && ext2_0 == 0 && ext2_1 == 0) {
			ctl0 = MDP_CTL_STAGE_VIG0;
			ctl1 = MDP_CTL_STAGE_VIG0;
		}
	} else if (mode == 2) {
		if (ctl0 == 0 && ctl1 == 0 && ext2_0 == 0 && ext2_1 == 0) {
			ctl0 = MDP_CTL_STAGE_VIG01;
			ctl1 = MDP_CTL_STAGE_VIG01;
		}
	} else if (mode == 0) {
		ctl0 = sweet_mdp.old_ctl[0];
		ctl1 = sweet_mdp.old_ctl[1];
		ext2_0 = sweet_mdp.old_ctl_ext2[0];
		ext2_1 = sweet_mdp.old_ctl_ext2[1];
	}
	bool want_ds = (mode != 0 && use_ds && sweet_mdp_ds_mode != 0);
	if (sweet_mdp.ssplit_mode == mode && sweet_mdp.ds_on == want_ds &&
	    sweet_mdp.cur_ctl[0] == ctl0 && sweet_mdp.cur_ctl[1] == ctl1 &&
	    sweet_mdp.cur_ctl_ext2[0] == ext2_0 && sweet_mdp.cur_ctl_ext2[1] == ext2_1) {
		return 0;
	}
	sweet_mdp_wr(MDP_CTL(0) + 0x00, ctl0);
	sweet_mdp_wr(MDP_CTL(0) + 0x04, ctl1);
	sweet_mdp_wr(MDP_CTL(0) + MDP_CTL_LAYER_EXT2(0), ext2_0);
	sweet_mdp_wr(MDP_CTL(0) + MDP_CTL_LAYER_EXT2(1), ext2_1);
	if (sweet_mdp.ds_on != want_ds) {
		sweet_mdp_ds_set(want_ds);      /* DSP-04/07: canvas halves + DS0/DS1 when staging canvas layers */
	}
	if (sweet_mdp.ssplit_mode != mode) {
		if (mode >= 1 && mode <= 4) {
			for (uint32_t m = 0; m < 2; m++) {
				uint32_t lm = MDP_LM(m);
				sweet_mdp_wr(lm + MDP_LM_BLEND0_OP, MDP_BLEND_OPAQUE);
				sweet_mdp_wr(lm + MDP_LM_BLEND0_ALPHA, 0x00ff0000u);
				sweet_mdp_wr(lm + MDP_LM_BLEND1_OP, mode >= 2 ? MDP_BLEND_PREMUL_OVER : MDP_BLEND_OPAQUE);
				sweet_mdp_wr(lm + MDP_LM_BLEND1_ALPHA, 0x00ff0000u);
				sweet_mdp_wr(lm + MDP_LM_BLEND2_OP, mode >= 3 ? MDP_BLEND_PREMUL_OVER : MDP_BLEND_OPAQUE);
				sweet_mdp_wr(lm + MDP_LM_BLEND2_ALPHA, 0x00ff0000u);
				sweet_mdp_wr(lm + MDP_LM_BLEND3_OP, mode >= 4 ? MDP_BLEND_PREMUL_OVER : sweet_mdp.old_lm[m][6]);
				sweet_mdp_wr(lm + MDP_LM_BLEND3_ALPHA, mode >= 4 ? 0x00ff0000u : sweet_mdp.old_lm[m][7]);
			}
		} else {
			for (uint32_t m = 0; m < 2; m++) {
				uint32_t lm = MDP_LM(m);
				sweet_mdp_wr(lm + MDP_LM_BLEND0_OP, sweet_mdp.old_lm[m][0]);
				sweet_mdp_wr(lm + MDP_LM_BLEND0_ALPHA, sweet_mdp.old_lm[m][1]);
				sweet_mdp_wr(lm + MDP_LM_BLEND1_OP, sweet_mdp.old_lm[m][2]);
				sweet_mdp_wr(lm + MDP_LM_BLEND1_ALPHA, sweet_mdp.old_lm[m][3]);
				sweet_mdp_wr(lm + MDP_LM_BLEND2_OP, sweet_mdp.old_lm[m][4]);
				sweet_mdp_wr(lm + MDP_LM_BLEND2_ALPHA, sweet_mdp.old_lm[m][5]);
				sweet_mdp_wr(lm + MDP_LM_BLEND3_OP, sweet_mdp.old_lm[m][6]);
				sweet_mdp_wr(lm + MDP_LM_BLEND3_ALPHA, sweet_mdp.old_lm[m][7]);
			}
		}
	}
	sweet_mdp.ssplit_mode = mode;
	sweet_mdp.cur_ctl[0] = ctl0;
	sweet_mdp.cur_ctl[1] = ctl1;
	sweet_mdp.cur_ctl_ext2[0] = ext2_0;
	sweet_mdp.cur_ctl_ext2[1] = ext2_1;
	return MDP_FLUSH_LM01_CTL;
}

/* Transition cleanly from Source Split back to ABL's dual-VIG 1-layer geometry for slot surface s. */
static uint32_t
sweet_mdp_ssplit_exit_to_dual(SweetSurface *s)
{
	static const uint16_t uregs[7] = { SSPP_SRC2, SSPP_YSTRIDE1, SSPP_FORMAT, SSPP_UNPACK, SSPP_OP_MODE,
		                           SSPP_UBWC_STATIC, SSPP_FETCH_CONFIG };
	for (uint32_t p = 0; p < 2; p++) {
		uint32_t b = MDP_VIG(p);
		sweet_mdp_wr(b + SSPP_OUT_SIZE, sweet_mdp.old[p][MR_OUT_SIZE]);
		sweet_mdp_wr(b + SSPP_OUT_XY, sweet_mdp.old[p][MR_OUT_XY]);
		for (uint32_t i = 0; i < 7; i++) {
			sweet_mdp_wr(b + uregs[i], sweet_mdp.uold[p][i]);
		}
		sweet_mdp_wr(b + SSPP_SRC1, 0);
		sweet_mdp_wr(b + VIG_CSC_10_BASE, 0);
	}
	sweet_mdp.ufmt = false;
	for (uint32_t i = 0; i < MDP_PIPE_COUNT; i++) {
		sweet_mdp.pipe_ubwc[i] = false;
		sweet_mdp.pipe_cfg[i].valid = false;
	}
	(void)sweet_mdp_scale_regs((uint32_t)s->scanPA, s->bytesPerRow, true, s->width, s->height);
	if (s->ubwcLive) {
		sweet_mdp_scan_addr(s);
	}
	(void)sweet_mdp_ssplit_stage(0);
	uint32_t fl = MDP_FLUSH_ALL;
	if (sweet_mdp.dma_used) {
		for (uint32_t d = 0; d < 3; d++) {
			uint32_t db = MDP_DMA(d);
			sweet_mdp_wr(db + SSPP_MULTIRECT_OPMODE, 0);
			sweet_mdp_wr(db + SSPP_SRC_SIZE, 0);
			sweet_mdp_wr(db + SSPP_OUT_SIZE, 0);
			sweet_mdp_wr(db + SSPP_SRC0, 0);
			sweet_mdp_wr(db + SSPP_SRC1, 0);
		}
		sweet_mdp.dma_used = false;
		sweet_mdp.hw_corners_staged = false;
		fl |= MDP_FLUSH_DMA012;
	}
	return fl;
}

/* DSP-02: copy ABL's active VIG0 QoS LUTs to an uninitialized DMA pipe (d = 0..2) before first use. */
static void
sweet_mdp_dma_init(uint32_t d)
{
	if (d >= 3 || sweet_mdp.dma_inited[d]) {
		return;
	}
	static const uint16_t qregs[5] = { SSPP_DANGER_LUT, SSPP_SAFE_LUT, SSPP_CREQ_LUT_0, SSPP_CREQ_LUT_1, SSPP_QOS_2 };
	uint32_t v0 = MDP_VIG(0), db = MDP_DMA(d);
	for (uint32_t i = 0; i < 5; i++) {
		sweet_mdp_wr(db + qregs[i], sweet_mdp_rd(v0 + qregs[i]));
	}
	sweet_mdp.dma_inited[d] = true;
	IOLog("SWEET MDP: dma%u QoS init from vig0 (danger %#x safe %#x creq %#x/%#x qos2 %#x)\n", d,
	    sweet_mdp_rd(db + SSPP_DANGER_LUT), sweet_mdp_rd(db + SSPP_SAFE_LUT),
	    sweet_mdp_rd(db + SSPP_CREQ_LUT_0), sweet_mdp_rd(db + SSPP_CREQ_LUT_1), sweet_mdp_rd(db + SSPP_QOS_2));
}

/* DSP-05/07/09 B: program VIG CSC_10BIT (+0x1a00) for NV12/P010 YUV->RGB (0=BT.601, 1=BT.709, 2=BT.2020; lim/full). */
static void
sweet_mdp_vig_csc10(uint32_t b, bool enable, bool full_range, uint8_t csc_std)
{
	uint32_t c = b + VIG_CSC_10_BASE;
	if (!enable) {
		sweet_mdp_wr(c, 0u);
		return;
	}
	/* S4.9 packed pairs (dpu_hw_csc_setup csc10=true): (R, G, B) = M * (Y, Cb, Cr) */
	static const uint32_t m_601l[5] = {
		0x0254u | (0x0000u << 16), 0x0331u | (0x0254u << 16),
		0x1f37u | (0x1e60u << 16), 0x0254u | (0x0409u << 16), 0x0000u,
	};
	static const uint32_t m_601f[5] = {
		0x0200u | (0x0000u << 16), 0x02ceu | (0x0200u << 16),
		0x1f50u | (0x1e92u << 16), 0x0200u | (0x038bu << 16), 0x0000u,
	};
	static const uint32_t m_709l[5] = {
		0x0254u | (0x0000u << 16), 0x0395u | (0x0254u << 16),
		0x1f92u | (0x1eefu << 16), 0x0254u | (0x0439u << 16), 0x0000u,
	};
	static const uint32_t m_709f[5] = {
		0x0200u | (0x0000u << 16), 0x0326u | (0x0200u << 16),
		0x1fa0u | (0x1f10u << 16), 0x0200u | (0x03b6u << 16), 0x0000u,
	};
	static const uint32_t m_2020l[5] = {
		0x0254u | (0x0000u << 16), 0x035bu | (0x0254u << 16),
		0x1fa0u | (0x1eb3u << 16), 0x0254u | (0x0449u << 16), 0x0000u,
	};
	static const uint32_t m_2020f[5] = {
		0x0200u | (0x0000u << 16), 0x02f3u | (0x0200u << 16),
		0x1facu | (0x1edbu << 16), 0x0200u | (0x03c3u << 16), 0x0000u,
	};
	const uint32_t *m = csc_std == 2u ? (full_range ? m_2020f : m_2020l) :
	    (csc_std == 1u ? (full_range ? m_709f : m_709l) : (full_range ? m_601f : m_601l));
	for (uint32_t i = 0; i < 5; i++) {
		sweet_mdp_wr(c + 0x04u + 4u * i, m[i]);
	}
	/* Pre-clamp [lo<<16 | hi] for Y, Cb, Cr (10-bit) */
	if (full_range) {
		sweet_mdp_wr(c + 0x18u, 0x000003ffu);
		sweet_mdp_wr(c + 0x1cu, 0x000003ffu);
		sweet_mdp_wr(c + 0x20u, 0x000003ffu);
	} else {
		sweet_mdp_wr(c + 0x18u, (0x040u << 16) | 0x3acu);
		sweet_mdp_wr(c + 0x1cu, (0x040u << 16) | 0x3c0u);
		sweet_mdp_wr(c + 0x20u, (0x040u << 16) | 0x3c0u);
	}
	/* Post-clamp [0..0x3ff] for R, G, B */
	sweet_mdp_wr(c + 0x24u, 0x000003ffu);
	sweet_mdp_wr(c + 0x28u, 0x000003ffu);
	sweet_mdp_wr(c + 0x2cu, 0x000003ffu);
	/* Pre-bias: Y (-64 limited / 0 full), Cb (-512), Cr (-512) */
	sweet_mdp_wr(c + 0x30u, full_range ? 0x0000u : 0xffc0u);
	sweet_mdp_wr(c + 0x34u, 0xfe00u);
	sweet_mdp_wr(c + 0x38u, 0xfe00u);
	/* Post-bias: 0 */
	sweet_mdp_wr(c + 0x3cu, 0u);
	sweet_mdp_wr(c + 0x40u, 0u);
	sweet_mdp_wr(c + 0x44u, 0u);
	/* VIG_CSC_10_EN (bit 0) | VIG_CSC_10_SRC_DATAFMT=YUV (bit 1) */
	sweet_mdp_wr(c, 3u);
}

/* DSP-13: program VIG CSC_10BIT (+0x1a00) in RGB->RGB mode for Apple 'w30r' (BGR10_XR: 0.0=384, 1.0=894 -> [0..1023]). */
static void
sweet_mdp_vig_csc10_w30r(uint32_t b, uint16_t gainQ9)
{
	uint32_t c = b + VIG_CSC_10_BASE;
	/* Diagonal S4.9 matrix: 1027 / 512 = 2.005859 vs exact 1023 / 510 = 2.005882 (<0.01 LSB error); GPU-23: times the
	 * EDR layer's gamma-domain gain (512 = 1, at most 1805 = 3.5: 7.07 in S4.9), the post-clamp clips above 1.0 */
	uint32_t k = (1027u * gainQ9 + 256u) / 512u;
	const uint32_t m_xr10[5] = {
		k, 0x0000u, k, 0x0000u, k,
	};
	for (uint32_t i = 0; i < 5; i++) {
		sweet_mdp_wr(c + 0x04u + 4u * i, m_xr10[i]);
	}
	/* Pre-clamp [384..894] so negative wide-gamut values clamp cleanly to 0 and >1.0 clamps to 1023 */
	sweet_mdp_wr(c + 0x18u, (0x180u << 16) | 0x37eu);
	sweet_mdp_wr(c + 0x1cu, (0x180u << 16) | 0x37eu);
	sweet_mdp_wr(c + 0x20u, (0x180u << 16) | 0x37eu);
	/* Post-clamp [0..1023] */
	sweet_mdp_wr(c + 0x24u, 0x000003ffu);
	sweet_mdp_wr(c + 0x28u, 0x000003ffu);
	sweet_mdp_wr(c + 0x2cu, 0x000003ffu);
	/* Pre-bias: -384 (0xfe80) on all 3 channels */
	sweet_mdp_wr(c + 0x30u, 0xfe80u);
	sweet_mdp_wr(c + 0x34u, 0xfe80u);
	sweet_mdp_wr(c + 0x38u, 0xfe80u);
	/* Post-bias: 0 */
	sweet_mdp_wr(c + 0x3cu, 0u);
	sweet_mdp_wr(c + 0x40u, 0u);
	sweet_mdp_wr(c + 0x44u, 0u);
	/* VIG_CSC_10_EN (bit 0) | SRC_DATAFMT=RGB (0) | DST_DATAFMT=RGB (0) */
	sweet_mdp_wr(c, 1u);
}

/* Program one SSPP pipe (VIG0..1 or DMA0..2) in full-panel Source Split coordinates, RGB (linear/UBWC), XR10, or NV12/P010 YUV. */
static void
sweet_mdp_pipe_cfg(uint32_t p, const sweet_scan_ly *ly, bool alpha)
{
	SweetSurface *s = ly->s;
	bool is_dma = p >= MDP_PIPE_DMA0;
	uint32_t ref = is_dma ? 0u : p;
	uint32_t b = sweet_mdp_pipe_base(p);
	if (is_dma) {
		sweet_mdp_dma_init(p - MDP_PIPE_DMA0);
		sweet_mdp.dma_used = true;
		if (p == MDP_PIPE_DMA2 && sweet_mdp.hw_corners_staged) {
			sweet_mdp_wr(b + SSPP_MULTIRECT_OPMODE, 0);
			sweet_mdp.hw_corners_staged = false;
		}
	}
	bool yuv = ly->isYuv && !is_dma;
	bool p010 = yuv && ly->isP010;
	bool w30r = !yuv && ly->isW30r && !is_dma;
	bool ubwc = !yuv && !w30r && (s->ubwcLive != 0);
	uint32_t stride = yuv ? ly->yStride : (ubwc ? s->ubwcDataPitch : s->bytesPerRow);
	uint32_t uvStride = yuv ? ly->uvStride : 0u;
	uint32_t meta = ubwc ? s->ubwcMetaPitch : 0u;
	auto &pc = sweet_mdp.pipe_cfg[p];
	uint16_t edrGain = w30r ? sweet_edr_layer_gain(s) : 512u;      /* GPU-23 */
	if (pc.valid && pc.ubwc == ubwc && pc.alpha == alpha && pc.isYuv == yuv && pc.isP010 == p010 &&
	    pc.isW30r == w30r && pc.edrGain == edrGain && pc.yuvFull == ly->yuvFull && pc.yuvStd == ly->yuvStd &&
	    pc.sx == ly->sx && pc.sy == ly->sy && pc.sw == ly->sw && pc.sh == ly->sh &&
	    pc.dx == ly->dx && pc.dy == ly->dy && pc.dw == ly->dw && pc.dh == ly->dh &&
	    pc.surf_w == s->width && pc.surf_h == s->height && pc.stride == stride &&
	    pc.uvStride == uvStride && pc.meta == meta) {
		if (yuv) {
			sweet_mdp_wr(b + SSPP_SRC0, ly->iova + ly->yOff);
			sweet_mdp_wr(b + SSPP_SRC1, ly->iova + ly->uvOff);
		} else if (ubwc) {
			sweet_mdp_wr(b + SSPP_SRC0, ly->iova + s->ubwcData);
			sweet_mdp_wr(b + SSPP_SRC2, ly->iova + s->ubwcMeta);
			sweet_ubwc_st.frames++;
		} else {
			sweet_mdp_wr(b + SSPP_SRC0, ly->iova + s->offset);
		}
		return;
	}
	pc.valid = true;
	pc.ubwc = ubwc;
	pc.alpha = alpha;
	pc.isYuv = yuv;
	pc.isP010 = p010;
	pc.isW30r = w30r;
	pc.edrGain = edrGain;
	pc.yuvFull = ly->yuvFull;
	pc.yuvStd = ly->yuvStd;
	pc.sx = ly->sx; pc.sy = ly->sy; pc.sw = ly->sw; pc.sh = ly->sh;
	pc.dx = ly->dx; pc.dy = ly->dy; pc.dw = ly->dw; pc.dh = ly->dh;
	pc.surf_w = s->width; pc.surf_h = s->height; pc.stride = stride; pc.uvStride = uvStride; pc.meta = meta;
	uint32_t base_fmt = (sweet_mdp.uold[ref][2] & ~(3u << 30)) | (alpha ? (1u << 8) : 0u);
	if (yuv) {
		sweet_mdp_wr(b + SSPP_YSTRIDE0, (uvStride << 16) | stride);
		sweet_mdp_wr(b + SSPP_YSTRIDE1, 0);
		sweet_mdp_wr(b + SSPP_SRC0, ly->iova + ly->yOff);
		sweet_mdp_wr(b + SSPP_SRC1, ly->iova + ly->uvOff);
		sweet_mdp_wr(b + SSPP_SRC2, 0);
		sweet_mdp_wr(b + SSPP_FORMAT, p010 ? SSPP_FMT_P010 : SSPP_FMT_NV12);
		sweet_mdp_wr(b + SSPP_UNPACK, p010 ? SSPP_UNPACK_P010 : SSPP_UNPACK_NV12);
		sweet_mdp_wr(b + SSPP_OP_MODE, sweet_mdp.uold[ref][4] & ~1u); /* DSP-07 B.1: CSC_10BIT is at +0x1a00, bit 16 is IGC_EN */
		sweet_mdp_wr(b + SSPP_UBWC_STATIC, sweet_mdp.uold[ref][5]);
		sweet_mdp_wr(b + SSPP_FETCH_CONFIG, sweet_mdp.uold[ref][6]);
		sweet_mdp.pipe_ubwc[p] = false;
		sweet_mdp_vig_csc10(b, true, ly->yuvFull, ly->yuvStd);
	} else if (w30r) {
		sweet_mdp_wr(b + SSPP_YSTRIDE0, (sweet_mdp.old[ref][MR_YSTRIDE0] & 0xffff0000u) | s->bytesPerRow);
		sweet_mdp_wr(b + SSPP_YSTRIDE1, 0);
		sweet_mdp_wr(b + SSPP_SRC0, ly->iova + s->offset);
		sweet_mdp_wr(b + SSPP_SRC1, 0);
		sweet_mdp_wr(b + SSPP_SRC2, 0);
		sweet_mdp_wr(b + SSPP_FORMAT, SSPP_FMT_XRGB2101010);
		sweet_mdp_wr(b + SSPP_UNPACK, SSPP_UNPACK_W30R);
		sweet_mdp_wr(b + SSPP_OP_MODE, sweet_mdp.uold[ref][4] & ~1u);
		sweet_mdp_wr(b + SSPP_UBWC_STATIC, sweet_mdp.uold[ref][5]);
		sweet_mdp_wr(b + SSPP_FETCH_CONFIG, sweet_mdp.uold[ref][6]);
		sweet_mdp.pipe_ubwc[p] = false;
		sweet_mdp_vig_csc10_w30r(b, edrGain);
	} else if (ubwc) {
		uint32_t ver = 0, st = sweet_ubwc_sspp_static(base_fmt, &ver);
		if (!sweet_mdp.pipe_ubwc[p]) {
			sweet_ubwc_mdss_setup(ver);
			sweet_ubwc_err_clear(p);
			sweet_ubwc_st.switches++;
		}
		sweet_mdp_wr(b + SSPP_YSTRIDE0, (sweet_mdp.old[ref][MR_YSTRIDE0] & 0xffff0000u) | s->ubwcDataPitch);
		sweet_mdp_wr(b + SSPP_YSTRIDE1, (sweet_mdp.uold[ref][1] & 0xffff0000u) | s->ubwcMetaPitch);
		sweet_mdp_wr(b + SSPP_SRC0, ly->iova + s->ubwcData);
		sweet_mdp_wr(b + SSPP_SRC1, 0);
		sweet_mdp_wr(b + SSPP_SRC2, ly->iova + s->ubwcMeta);
		sweet_mdp_wr(b + SSPP_FORMAT, base_fmt | (2u << 30));
		sweet_mdp_wr(b + SSPP_UNPACK, 0x03010002u);
		sweet_mdp_wr(b + SSPP_OP_MODE, sweet_mdp.uold[ref][4] | 1u);
		sweet_mdp_wr(b + SSPP_UBWC_STATIC, st);
		sweet_mdp_wr(b + SSPP_FETCH_CONFIG, 0x87u | ((uint32_t)(SWEET_UBWC_HBB - 13) << 18));
		sweet_mdp.pipe_ubwc[p] = true;
		sweet_ubwc_st.frames++;
		if (!is_dma) {
			sweet_mdp_vig_csc10(b, false, false, 0u);
		}
	} else {
		sweet_mdp_wr(b + SSPP_YSTRIDE0, (sweet_mdp.old[ref][MR_YSTRIDE0] & 0xffff0000u) | s->bytesPerRow);
		sweet_mdp_wr(b + SSPP_YSTRIDE1, sweet_mdp.uold[ref][1]);
		sweet_mdp_wr(b + SSPP_SRC0, ly->iova + s->offset);
		sweet_mdp_wr(b + SSPP_SRC1, 0);
		sweet_mdp_wr(b + SSPP_SRC2, 0);
		sweet_mdp_wr(b + SSPP_FORMAT, base_fmt);
		sweet_mdp_wr(b + SSPP_UNPACK, sweet_mdp.uold[ref][3]);
		sweet_mdp_wr(b + SSPP_OP_MODE, sweet_mdp.uold[ref][4] & ~1u);
		sweet_mdp_wr(b + SSPP_UBWC_STATIC, sweet_mdp.uold[ref][5]);
		sweet_mdp_wr(b + SSPP_FETCH_CONFIG, sweet_mdp.uold[ref][6]);
		sweet_mdp.pipe_ubwc[p] = false;
		if (!is_dma) {
			sweet_mdp_vig_csc10(b, false, false, 0u);
		}
	}
	uint32_t src_sz = (ly->sh << 16) | ly->sw;
	uint32_t uv_sz = ((ly->sh >> 1) << 16) | (ly->sw >> 1);
	uint32_t dst_sz = (ly->dh << 16) | ly->dw;
	sweet_mdp_wr(b + SSPP_SRC_IMG, (s->height << 16) | s->width);
	sweet_mdp_wr(b + SSPP_SRC_XY, (ly->sy << 16) | ly->sx);
	sweet_mdp_wr(b + SSPP_SRC_SIZE, src_sz);
	sweet_mdp_wr(b + SSPP_OUT_XY, (ly->dy << 16) | ly->dx);
	sweet_mdp_wr(b + SSPP_OUT_SIZE, dst_sz);
	for (uint32_t c = 0; c < 3; c++) {
		sweet_mdp_wr(b + SSPP_PE(c, 0), 0);
		sweet_mdp_wr(b + SSPP_PE(c, 1), 0);
		sweet_mdp_wr(b + SSPP_PE(c, 2), (yuv && c == 1) ? uv_sz : src_sz);
	}
	if (is_dma) {
		return; /* DMA pipes have no QSEED3LITE block */
	}
	if (!yuv && ly->sw == ly->dw && ly->sh == ly->dh) {
		sweet_mdp_wr(b + QS_OP_MODE, 0);
	} else {
		uint64_t step_x = ((1ULL << 21) * ly->sw + ly->dw / 2) / ly->dw;
		uint64_t step_y = ((1ULL << 21) * ly->sh + ly->dh / 2) / ly->dh;
		uint32_t op = 1u | (3u << 16) | (1u << 31);
		if (yuv) {
			op |= (1u << 12) | (3u << 24);  /* YUV mode + UV bilinear upsample */
		} else {
			op |= (1u << 14);
			if (!w30r && (alpha || (base_fmt & (1u << 8)))) {
				op |= (1u << 10) | (1u << 29);
			}
		}
		sweet_mdp_wr(b + QS_STEP_Y_H, (uint32_t)step_x & 0xffffffu);
		sweet_mdp_wr(b + QS_STEP_UV_H, (uint32_t)(yuv ? (step_x >> 1) : step_x) & 0xffffffu);
		sweet_mdp_wr(b + QS_STEP_Y_V, (uint32_t)step_y & 0xffffffu);
		sweet_mdp_wr(b + QS_STEP_UV_V, (uint32_t)(yuv ? (step_y >> 1) : step_y) & 0xffffffu);
		sweet_mdp_wr(b + QS_INIT_Y_H, 0);
		sweet_mdp_wr(b + QS_INIT_UV_H, 0);
		sweet_mdp_wr(b + QS_INIT_Y_V, 0);
		sweet_mdp_wr(b + QS_INIT_UV_V, 0);
		sweet_mdp_wr(b + QS_PRELOAD, 0x03040304u);
		sweet_mdp_wr(b + QS_SRC_SIZE, src_sz);
		sweet_mdp_wr(b + QS_SRC_SIZE_UV, yuv ? uv_sz : src_sz);
		sweet_mdp_wr(b + QS_DST_SIZE, dst_sz);
		sweet_mdp_wr(b + QS_OP_MODE, op);
	}
}

/* DSP-01/07 B.7 test poke: p mdp ssplit [SECS] — single VIG0 pipe across LM0+LM1 (canvas 1:1 with DS, else panel-scaled) */
static bool
sweet_mdp_ssplit_test(void)
{
	uint32_t pw = (sweet_mdp.old[0][MR_OUT_SIZE] & 0xffffu) + (sweet_mdp.old[1][MR_OUT_SIZE] & 0xffffu);
	uint32_t ph = sweet_mdp.old[0][MR_OUT_SIZE] >> 16;
	if (pw == 0 || ph == 0) {
		return false;
	}
	uint32_t dw = sweet_mdp_ds_mode ? SWEET_FB_LOGICAL_W : pw;
	uint32_t dh = sweet_mdp_ds_mode ? SWEET_FB_LOGICAL_H : ph;
	uint64_t pa = 0;
	SweetSurface *held = sweet_surface_scan_copy(0, &pa);
	if (held != NULL) {
		sweet_scan_ly ly;
		bzero(&ly, sizeof(ly));
		ly.s = held;
		ly.mmuSlot = -1;
		ly.iova = (uint32_t)pa;
		ly.sw = held->width;
		ly.sh = held->height;
		ly.dw = dw;
		ly.dh = dh;
		if (!held->ubwcLive && OSDynamicCast(IOBufferMemoryDescriptor, held->memory) != NULL) {
			uintptr_t va = held->kernelAddress();
			if (va != 0) {
				flush_dcache64((addr64_t)va, (unsigned)((uint64_t)held->bytesPerRow * held->height), FALSE);
			}
		}
		sweet_mdp_pipe_cfg(0, &ly, false);
		uint32_t f = MDP_FLUSH_VIG0 | sweet_mdp_ssplit_stage(1);
		sweet_mdp_flush("ssplit", f);
		sweet_mdp_pipes("ssplit");
		IOLog("SWEET MDP: ssplit: VIG0 alone on slot0 surf %u (%s) %ux%u -> %ux%u across LM0+LM1 (ds %u, CTL0 %#x/%#x)\n",
		    held->id, held->ubwcLive ? "UBWC" : "linear", held->width, held->height, dw, dh,
		    sweet_mdp.ds_on ? 1u : 0u, sweet_mdp_rd(MDP_CTL(0)), sweet_mdp_rd(MDP_CTL(0) + 4));
		held->release();
		return true;
	}
	if (!sweet_mdp_pattern(SWEET_FB_LOGICAL_W, SWEET_FB_LOGICAL_H, SWEET_MDP_SURF_STRIDE, SWEET_FB_LOGICAL_W / 2 + 1)) {
		IOLog("SWEET MDP: ssplit: no pattern\n");
		return false;
	}
	uint32_t sw = SWEET_FB_LOGICAL_W, sh = SWEET_FB_LOGICAL_H;
	uint32_t b = MDP_VIG(0);
	uint32_t src = (sh << 16) | sw, dst = (dh << 16) | dw;
	sweet_mdp_wr(b + SSPP_SRC0, (uint32_t)SWEET_MDP_TEST_PA);
	sweet_mdp_wr(b + SSPP_YSTRIDE0, (sweet_mdp.old[0][MR_YSTRIDE0] & 0xffff0000u) | SWEET_MDP_SURF_STRIDE);
	sweet_mdp_wr(b + SSPP_SRC_IMG, src);
	sweet_mdp_wr(b + SSPP_SRC_XY, 0);
	sweet_mdp_wr(b + SSPP_SRC_SIZE, src);
	sweet_mdp_wr(b + SSPP_OUT_XY, 0);
	sweet_mdp_wr(b + SSPP_OUT_SIZE, dst);
	for (uint32_t c = 0; c < 3; c++) {
		sweet_mdp_wr(b + SSPP_PE(c, 0), 0);
		sweet_mdp_wr(b + SSPP_PE(c, 1), 0);
		sweet_mdp_wr(b + SSPP_PE(c, 2), src);
	}
	if (sw == dw && sh == dh) {
		sweet_mdp_wr(b + QS_OP_MODE, 0);
	} else {
		uint64_t step_x = ((1ULL << 21) * sw + dw / 2) / dw;
		uint64_t step_y = ((1ULL << 21) * sh + dh / 2) / dh;
		sweet_mdp_wr(b + QS_STEP_Y_H, (uint32_t)step_x & 0xffffffu);
		sweet_mdp_wr(b + QS_STEP_UV_H, (uint32_t)step_x & 0xffffffu);
		sweet_mdp_wr(b + QS_STEP_Y_V, (uint32_t)step_y & 0xffffffu);
		sweet_mdp_wr(b + QS_STEP_UV_V, (uint32_t)step_y & 0xffffffu);
		sweet_mdp_wr(b + QS_INIT_Y_H, 0);
		sweet_mdp_wr(b + QS_INIT_UV_H, 0);
		sweet_mdp_wr(b + QS_INIT_Y_V, 0);
		sweet_mdp_wr(b + QS_INIT_UV_V, 0);
		sweet_mdp_wr(b + QS_PRELOAD, 0x03040304u);
		sweet_mdp_wr(b + QS_SRC_SIZE, src);
		sweet_mdp_wr(b + QS_SRC_SIZE_UV, src);
		sweet_mdp_wr(b + QS_DST_SIZE, dst);
		sweet_mdp_wr(b + QS_OP_MODE, 1u | (3u << 16) | (1u << 14) | (1u << 31));
	}
	uint32_t f = MDP_FLUSH_VIG0 | sweet_mdp_ssplit_stage(1);
	sweet_mdp_flush("ssplit", f);
	sweet_mdp_pipes("ssplit");
	IOLog("SWEET MDP: ssplit: VIG0 alone %ux%u -> %ux%u across LM0+LM1 (ds %u, CTL0 %#x/%#x)\n",
	    sw, sh, dw, dh, sweet_mdp.ds_on ? 1u : 0u, sweet_mdp_rd(MDP_CTL(0)), sweet_mdp_rd(MDP_CTL(0) + 4));
	return true;
}

/* DSP-02/07 B.7 test poke: p mdp dma/dmalin [SECS] — single DMA0 pipe 1:1 across LM0+LM1 without double-downscaling */
static bool
sweet_mdp_dma_test(bool force_linear)
{
	uint32_t pw = (sweet_mdp.old[0][MR_OUT_SIZE] & 0xffffu) + (sweet_mdp.old[1][MR_OUT_SIZE] & 0xffffu);
	uint32_t ph = sweet_mdp.old[0][MR_OUT_SIZE] >> 16;
	if (pw == 0 || ph == 0) {
		return false;
	}
	uint32_t dw = sweet_mdp_ds_mode ? SWEET_FB_LOGICAL_W : pw;
	uint32_t dh = sweet_mdp_ds_mode ? SWEET_FB_LOGICAL_H : ph;
	uint64_t pa = 0;
	SweetSurface *held = force_linear ? NULL : sweet_surface_scan_copy(0, &pa);
	if (held != NULL && held->width == dw && held->height == dh) {
		sweet_scan_ly ly;
		bzero(&ly, sizeof(ly));
		ly.s = held;
		ly.mmuSlot = -1;
		ly.iova = (uint32_t)pa;
		ly.sw = dw;
		ly.sh = dh;
		ly.dw = dw;
		ly.dh = dh;
		if (!held->ubwcLive && OSDynamicCast(IOBufferMemoryDescriptor, held->memory) != NULL) {
			uintptr_t va = held->kernelAddress();
			if (va != 0) {
				flush_dcache64((addr64_t)va, (unsigned)((uint64_t)held->bytesPerRow * held->height), FALSE);
			}
		}
		sweet_mdp_pipe_cfg(MDP_PIPE_DMA0, &ly, false);
		uint32_t f = MDP_FLUSH_DMA0 | sweet_mdp_ssplit_stage(1, MDP_CTL_STAGE_DMA0, MDP_CTL_STAGE_DMA0);
		sweet_mdp_flush("dma", f);
		uint32_t db = MDP_DMA(0);
		IOLog("SWEET MDP: dma0 on slot0 surf %u (%s) %ux%u 1:1 across LM0+LM1 (ds %u, CTL0 %#x/%#x, dma0 addr %#x fmt %#x err %#x)\n",
		    held->id, held->ubwcLive ? "UBWC" : "linear", dw, dh, sweet_mdp.ds_on ? 1u : 0u,
		    sweet_mdp_rd(MDP_CTL(0)), sweet_mdp_rd(MDP_CTL(0) + 4),
		    sweet_mdp_rd(db + SSPP_SRC0), sweet_mdp_rd(db + SSPP_FORMAT), sweet_mdp_rd(db + SSPP_UBWC_ERROR));
		held->release();
		return true;
	}
	OSSafeReleaseNULL(held);
	/* Linear fallback: scan the live 1080x2340 panel buffer (old VIG0 SRC0 & stride) on DMA0 with DS0/DS1 OFF */
	sweet_mdp_dma_init(0);
	sweet_mdp.dma_used = true;
	uint32_t db = MDP_DMA(0);
	uint32_t src_sz = (ph << 16) | pw;
	uint32_t stride = sweet_mdp.old[0][MR_YSTRIDE0] & 0xffffu;
	uint32_t addr = sweet_mdp.old[0][MR_SRC0];
	sweet_mdp_wr(db + SSPP_YSTRIDE0, stride);
	sweet_mdp_wr(db + SSPP_YSTRIDE1, sweet_mdp.uold[0][1]);
	sweet_mdp_wr(db + SSPP_SRC0, addr);
	sweet_mdp_wr(db + SSPP_SRC2, 0);
	sweet_mdp_wr(db + SSPP_FORMAT, sweet_mdp.uold[0][2] & ~(3u << 30));
	sweet_mdp_wr(db + SSPP_UNPACK, sweet_mdp.uold[0][3]);
	sweet_mdp_wr(db + SSPP_OP_MODE, sweet_mdp.uold[0][4] & ~1u);
	sweet_mdp_wr(db + SSPP_UBWC_STATIC, sweet_mdp.uold[0][5]);
	sweet_mdp_wr(db + SSPP_FETCH_CONFIG, sweet_mdp.uold[0][6]);
	sweet_mdp_wr(db + SSPP_SRC_IMG, src_sz);
	sweet_mdp_wr(db + SSPP_SRC_XY, 0);
	sweet_mdp_wr(db + SSPP_SRC_SIZE, src_sz);
	sweet_mdp_wr(db + SSPP_OUT_XY, 0);
	sweet_mdp_wr(db + SSPP_OUT_SIZE, src_sz);
	for (uint32_t c = 0; c < 3; c++) {
		sweet_mdp_wr(db + SSPP_PE(c, 0), 0);
		sweet_mdp_wr(db + SSPP_PE(c, 1), 0);
		sweet_mdp_wr(db + SSPP_PE(c, 2), src_sz);
	}
	uint32_t f = MDP_FLUSH_DMA0 | sweet_mdp_ssplit_stage(1, MDP_CTL_STAGE_DMA0, MDP_CTL_STAGE_DMA0, 0, 0, false);
	sweet_mdp_flush("dma-lin", f);
	IOLog("SWEET MDP: dma0 linear on %#x stride %u %ux%u 1:1 across LM0+LM1 (ds %u, CTL0 %#x/%#x, dma0 fmt %#x err %#x)\n",
	    addr, stride, pw, ph, sweet_mdp.ds_on ? 1u : 0u, sweet_mdp_rd(MDP_CTL(0)), sweet_mdp_rd(MDP_CTL(0) + 4),
	    sweet_mdp_rd(db + SSPP_FORMAT), sweet_mdp_rd(db + SSPP_UBWC_ERROR));
	return true;
}

/* 0975 (step d): one of CA's surfaces in a scanout slot, scaled, as it is now (a still frame). */
static bool
sweet_mdp_ca(uint32_t slot)
{
	uint64_t pa = 0;
	SweetSurface *s = sweet_surface_scan_copy(slot, &pa);
	if (s == NULL) {
		/* 0979: an empty slot shows the test pattern from its own memory (does the MDP read this RAM?) */
		IOMemoryDescriptor *md = sweet_surface_scan_md(slot, &pa);
		bool ok = md != NULL && sweet_mdp_pattern(SWEET_FB_LOGICAL_W, SWEET_FB_LOGICAL_H, SWEET_MDP_SURF_STRIDE,
		    SWEET_FB_LOGICAL_W / 2 + 1, md) && sweet_mdp_scale_regs((uint32_t)pa, SWEET_MDP_SURF_STRIDE, false);
		OSSafeReleaseNULL(md);
		if (!ok) {
			IOLog("SWEET MDP: ca: no surface and no memory in scanout slot %u (PA %#llx; boot-arg sweetscanout=1|2)\n",
			    slot, pa);
			return false;
		}
		sweet_mdp_flush("ca");
		sweet_mdp_pipes("ca");
		IOLog("SWEET MDP: ca: slot %u is empty: the test pattern from its memory (PA %#llx) on screen\n", slot, pa);
		return true;
	}
	if (s->ubwcLive) {
		IOLog("SWEET MDP: ca: slot %u = surface %u is UBWC-compressed: not shown as linear rows (1111)\n", slot, s->id);
		s->release();
		return false;
	}
	uint32_t id = s->id, bpr = s->bytesPerRow, seed = s->state != NULL ?
	    *(volatile uint32_t *)((uint8_t *)s->state->getBytesNoCopy() + 0xc) : 0;
	if (OSDynamicCast(IOBufferMemoryDescriptor, s->memory) != NULL) {
		uintptr_t va = s->kernelAddress();
		if (va != 0) {
			flush_dcache64((addr64_t)va, (unsigned)((uint64_t)bpr * s->height), FALSE);
		}
	}
	s->release();
	bool ok = sweet_mdp_scale_regs((uint32_t)pa, bpr, false);
	if (ok) {
		sweet_mdp_flush("ca");
		sweet_mdp_pipes("ca");
		IOLog("SWEET MDP: ca: slot %u = surface %u (PA %#llx, %u-byte rows, seed %u) on screen\n", slot, id, pa, bpr, seed);
	}
	return ok;
}


/*
 * DSP-05 Item 5: M2Scaler hardware proof (VIG1 -> LM2 -> PP2 -> CTL1 -> WB2, plus CDM0 for RGB->NV12).
 * Runs completely on CTL1 + LM2 + PP2 + WB2 + VIG1 so CTL0 (live panel) is never touched.
 * Allocates two 64 KiB 32-bit physically contiguous buffers inside MDP SMMU's RW identity map (0x80000000..0xffffffff),
 * executes 3 one-shot writeback tests:
 *   1) BGRA 64x64 -> 32x32 scaled via VIG1 QSEED3LITE -> WB2
 *   2) NV12 ('420v' BT.709 limited) 64x64 -> 32x32 BGRA via VIG1 CSC_10BIT + QSEED3LITE -> WB2
 *   3) BGRA 64x64 -> 32x32 NV12 via VIG1 QSEED3LITE -> CDM0 (CSC_10BIT + CDWN2 4:2:0) -> WB2
 * Saves and restores all touched VIG1 / LM2 / WB2 / CDM0 / CTL1 registers on exit.
 */
#define MDP_INTR_EN             0x01010u
#define MDP_INTR_STATUS         0x01014u
#define MDP_INTR_CLEAR          0x01018u
#define MDP_INTR_WB2_DONE       (1u << 4)
#define MDP_WB2                 0x66000u
#define MDP_CDM0                0x7a200u
#define WB_DST_FORMAT           0x000u
#define WB_DST_OP_MODE          0x004u
#define WB_DST_PACK_PATTERN     0x008u
#define WB_DST0_ADDR            0x00cu
#define WB_DST1_ADDR            0x010u
#define WB_DST2_ADDR            0x014u
#define WB_DST3_ADDR            0x018u
#define WB_DST_YSTRIDE0         0x01cu
#define WB_DST_YSTRIDE1         0x020u
#define WB_DST_WRITE_CONFIG     0x048u
#define WB_OUT_SIZE             0x074u
#define WB_ALPHA_X_VALUE        0x078u
#define WB_MUX                  0x150u
#define WB_CLK_CTRL             0x178u
#define WB_DST_ADDR_SW_STATUS   0x2b0u
#define WB_OUT_IMAGE_SIZE       0x2c0u
#define WB_OUT_XY               0x2c4u
#define CTL_TOP                 0x014u
#define CTL_START               0x01cu
#define CTL_WB_ACTIVE           0x0ecu
#define CTL_CDM_ACTIVE          0x0f8u
#define CTL_WB_FLUSH            0x108u
#define CTL_CDM_FLUSH           0x114u
#define CDM_CSC_10_OPMODE       0x000u
#define CDM_CDWN2_OP_MODE       0x100u
#define CDM_CDWN2_CLAMP_OUT     0x104u
#define CDM_CDWN2_OUT_SIZE      0x130u
#define CDM_HDMI_PACK_OP_MODE   0x200u
#define CDM_MUX                 0x224u

static uint32_t
sweet_wb_run_once(uint32_t srcPa, uint32_t srcUvPa, uint32_t srcStride, uint32_t srcUvStride,
    bool srcYuv, uint32_t dstPa, uint32_t dstUvPa, uint32_t dstStride, uint32_t dstUvStride,
    bool dstYuv, uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh, uint32_t *usOut)
{
	uint32_t v = MDP_VIG(1), lm = MDP_LM(2), c = MDP_CTL(1), wb = MDP_WB2, cdm = MDP_CDM0;
	uint32_t src_sz = (sh << 16) | sw, uv_sz = ((sh >> 1) << 16) | (sw >> 1), dst_sz = (dh << 16) | dw;

	/* Program VIG1 */
	sweet_mdp_wr(v + SSPP_SRC_IMG, src_sz);
	sweet_mdp_wr(v + SSPP_SRC_SIZE, src_sz);
	sweet_mdp_wr(v + SSPP_SRC_XY, 0);
	sweet_mdp_wr(v + SSPP_OUT_SIZE, dst_sz);
	sweet_mdp_wr(v + SSPP_OUT_XY, 0);
	sweet_mdp_wr(v + SSPP_SRC0, srcPa);
	sweet_mdp_wr(v + SSPP_SRC1, srcYuv ? srcUvPa : 0u);
	sweet_mdp_wr(v + SSPP_SRC2, 0);
	sweet_mdp_wr(v + SSPP_YSTRIDE0, srcYuv ? ((srcUvStride << 16) | srcStride) : srcStride);
	sweet_mdp_wr(v + SSPP_YSTRIDE1, 0);
	sweet_mdp_wr(v + SSPP_FORMAT, srcYuv ? SSPP_FMT_NV12 : 0x000237ffu);
	sweet_mdp_wr(v + SSPP_UNPACK, srcYuv ? SSPP_UNPACK_NV12 : 0x03020001u);
	sweet_mdp_wr(v + SSPP_OP_MODE, 0);
	for (uint32_t k = 0; k < 3; k++) {
		sweet_mdp_wr(v + SSPP_PE(k, 0), 0);
		sweet_mdp_wr(v + SSPP_PE(k, 1), 0);
		sweet_mdp_wr(v + SSPP_PE(k, 2), (srcYuv && k == 1) ? uv_sz : src_sz);
	}
	sweet_mdp_vig_csc10(v, srcYuv, false, 1u);

	/* QSEED3LITE on VIG1 */
	uint64_t step_x = ((1ULL << 21) * sw + dw / 2) / dw;
	uint64_t step_y = ((1ULL << 21) * sh + dh / 2) / dh;
	uint32_t qop = 1u | (3u << 16) | (1u << 31);
	if (srcYuv) {
		qop |= (1u << 12) | (3u << 24);
	} else {
		qop |= (1u << 14) | (1u << 10) | (1u << 29);
	}
	sweet_mdp_wr(v + QS_STEP_Y_H, (uint32_t)step_x & 0xffffffu);
	sweet_mdp_wr(v + QS_STEP_UV_H, (uint32_t)(srcYuv ? (step_x >> 1) : step_x) & 0xffffffu);
	sweet_mdp_wr(v + QS_STEP_Y_V, (uint32_t)step_y & 0xffffffu);
	sweet_mdp_wr(v + QS_STEP_UV_V, (uint32_t)(srcYuv ? (step_y >> 1) : step_y) & 0xffffffu);
	sweet_mdp_wr(v + QS_INIT_Y_H, 0);
	sweet_mdp_wr(v + QS_INIT_UV_H, 0);
	sweet_mdp_wr(v + QS_INIT_Y_V, 0);
	sweet_mdp_wr(v + QS_INIT_UV_V, 0);
	sweet_mdp_wr(v + QS_PRELOAD, 0x03040304u);
	sweet_mdp_wr(v + QS_SRC_SIZE, src_sz);
	sweet_mdp_wr(v + QS_SRC_SIZE_UV, srcYuv ? uv_sz : src_sz);
	sweet_mdp_wr(v + QS_DST_SIZE, dst_sz);
	sweet_mdp_wr(v + QS_OP_MODE, qop);

	/* LM2: single stage VIG1 opaque */
	sweet_mdp_wr(lm + 0x00u, 0);
	sweet_mdp_wr(lm + MDP_LM_OUT_SIZE, dst_sz);
	sweet_mdp_wr(lm + MDP_LM_BLEND0_OP, MDP_BLEND_OPAQUE);
	sweet_mdp_wr(lm + MDP_LM_BLEND0_ALPHA, 0x00ff0000u);

	/* CDM0 (optional RGB -> NV12 4:2:0) */
	if (dstYuv) {
		/* Keep hardware reset BT.601 limited CSC_10BIT matrix (0x01020083..) or enable EN|DST_YUV */
		sweet_mdp_wr(cdm + CDM_CDWN2_OUT_SIZE, dst_sz);
		sweet_mdp_wr(cdm + CDM_CDWN2_CLAMP_OUT, 0x03ff0000u);
		/* EN(0) | H(1) | V(2) | H_AVG(1<<3) | V_AVG(1<<5) | 8BIT(7) = 0xaf */
		sweet_mdp_wr(cdm + CDM_CDWN2_OP_MODE, 0xafu);
		sweet_mdp_wr(cdm + CDM_HDMI_PACK_OP_MODE, 0u);
		sweet_mdp_wr(cdm + CDM_MUX, (sweet_mdp_rd(cdm + CDM_MUX) & ~0xfu) | 2u); /* PP2 */
		sweet_mdp_wr(cdm + CDM_CSC_10_OPMODE, 0x5u); /* EN | DST_FMT_YUV */
	} else {
		sweet_mdp_wr(cdm + CDM_CSC_10_OPMODE, 0u);
		sweet_mdp_wr(cdm + CDM_CDWN2_OP_MODE, 0u);
		sweet_mdp_wr(cdm + CDM_MUX, (sweet_mdp_rd(cdm + CDM_MUX) & ~0xfu) | 0xfu);
	}

	/* WB2 bound to PP2 */
	sweet_mdp_wr(wb + WB_CLK_CTRL, 1u);
	sweet_mdp_wr(wb + WB_MUX, (sweet_mdp_rd(wb + WB_MUX) & ~0xfu) | 2u); /* PP2 */
	sweet_mdp_wr(wb + WB_ALPHA_X_VALUE, 0xffu);
	sweet_mdp_wr(wb + WB_DST_FORMAT, dstYuv ? SSPP_FMT_NV12 : (0x000237ffu | (1u << 14)));
	sweet_mdp_wr(wb + WB_DST_OP_MODE, 0u);
	sweet_mdp_wr(wb + WB_DST_PACK_PATTERN, dstYuv ? SSPP_UNPACK_NV12 : 0x03020001u);
	sweet_mdp_wr(wb + WB_DST0_ADDR, dstPa);
	sweet_mdp_wr(wb + WB_DST1_ADDR, dstYuv ? dstUvPa : 0u);
	sweet_mdp_wr(wb + WB_DST2_ADDR, 0u);
	sweet_mdp_wr(wb + WB_DST3_ADDR, 0u);
	sweet_mdp_wr(wb + WB_DST_YSTRIDE0, dstYuv ? ((dstUvStride << 16) | dstStride) : dstStride);
	sweet_mdp_wr(wb + WB_DST_YSTRIDE1, 0u);
	sweet_mdp_wr(wb + WB_DST_WRITE_CONFIG, 0u);
	sweet_mdp_wr(wb + WB_DST_ADDR_SW_STATUS, 0u);
	sweet_mdp_wr(wb + WB_OUT_IMAGE_SIZE, dst_sz);
	sweet_mdp_wr(wb + WB_OUT_XY, 0u);
	sweet_mdp_wr(wb + WB_OUT_SIZE, dst_sz);

	/* CTL1: stage VIG1@STAGE_0 on LM2, active WB2 (+ CDM0 if dstYuv), CMD mode, flush & start */
	sweet_mdp_wr(c + 0x00u, 0u);
	sweet_mdp_wr(c + 0x04u, 0u);
	sweet_mdp_wr(c + 0x08u, 0x01000010u); /* BORDER_OUT | VIG1(bits 5:3 = 2 = STAGE_0) */
	sweet_mdp_wr(c + 0x48u, 0u);
	sweet_mdp_wr(c + 0x78u, 0u);
	sweet_mdp_wr(c + CTL_TOP, (1u << 17)); /* CMD mode for one-shot WB */
	sweet_mdp_wr(c + CTL_WB_ACTIVE, (1u << 2)); /* WB2 */
	sweet_mdp_wr(c + CTL_CDM_ACTIVE, dstYuv ? 1u : 0u);
	sweet_mdp_wr(c + CTL_WB_FLUSH, (1u << 2));
	if (dstYuv) {
		sweet_mdp_wr(c + CTL_CDM_FLUSH, 1u);
	}
	uint32_t flush = (1u << 1) | (1u << 8) | (1u << 16) | (1u << 17) | (dstYuv ? (1u << 26) : 0u);
	sweet_mdp_wr(MDP_INTR_CLEAR, MDP_INTR_WB2_DONE);
	uint64_t t0 = mach_absolute_time();
	sweet_mdp_wr(c + MDP_CTL_FLUSH, flush);
	sweet_mdp_wr(c + CTL_START, 1u);

	/* DSP-06: Wait for real WB2_DONE (MDP_SSPP_TOP0_INTR bit 4) + CTL1_FLUSH clear (up to 50 ms) */
	uint32_t rem = flush;
	bool wb_done = false;
	for (uint32_t i = 0; i < 5000; i++) {
		uint32_t ist = sweet_mdp_rd(MDP_INTR_STATUS);
		rem = sweet_mdp_rd(c + MDP_CTL_FLUSH);
		if ((ist & MDP_INTR_WB2_DONE) != 0 && rem == 0) {
			wb_done = true;
			break;
		}
		IODelay(10);
	}
	if (wb_done) {
		sweet_mdp_wr(MDP_INTR_CLEAR, MDP_INTR_WB2_DONE);
	} else {
		rem |= 0x80000000u; /* mark WB2_DONE timeout */
	}
	uint64_t t1 = mach_absolute_time();
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(t1 - t0, &ns);
	*usOut = (uint32_t)(ns / 1000ULL);
	return rem;
}

static void
sweet_mdp_wb_proof(void)
{
	if ((sweet_mdp_rd(MDP_CTL(0) + 0x00u) & (0x7u << 3)) ||
	    (sweet_mdp_rd(MDP_CTL(0) + 0x04u) & (0x7u << 3))) {
		IOLog("SWEET MDP WB: VIG1 is staged on CTL0, aborting\n");
		return;
	}
	const size_t bufsz = 65536;
	const size_t totalsz = bufsz * 2;
	uint64_t poolPa = 0;
	if (sweet_gpu_pool_alloc(totalsz, &poolPa) != 0 || poolPa < 0x80000000ULL || poolPa + totalsz > 0x100000000ULL) {
		IOLog("SWEET MDP WB: gpu pool alloc failed (pa=%#llx)\n", poolPa);
		if (poolPa != 0) {
			sweet_gpu_pool_free(poolPa, totalsz);
		}
		return;
	}
	IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(poolPa, totalsz, kIODirectionInOut);
	IOMemoryMap *map = md != NULL ? md->map(kIOMapWriteCombineCache) : NULL;
	if (map == NULL) {
		IOLog("SWEET MDP WB: map failed (pa=%#llx)\n", poolPa);
		OSSafeReleaseNULL(md);
		sweet_gpu_pool_free(poolPa, totalsz);
		return;
	}
	uint32_t srcPa = (uint32_t)poolPa, dstPa = (uint32_t)(poolPa + bufsz);
	uint8_t *srcVa = (uint8_t *)map->getVirtualAddress();
	uint8_t *dstVa = srcVa + bufsz;
	sweet_m2scaler_hw_lock();
	if ((sweet_mdp_rd(MDP_CTL(0) + 0x00u) & (0x7u << 3)) ||
	    (sweet_mdp_rd(MDP_CTL(0) + 0x04u) & (0x7u << 3))) {
		sweet_m2scaler_hw_unlock();
		map->release();
		md->release();
		sweet_gpu_pool_free(poolPa, totalsz);
		IOLog("SWEET MDP WB: VIG1 is staged on CTL0, aborting\n");
		return;
	}
	IOLog("SWEET MDP WB: starting M2Scaler proof (VIG1->LM2->PP2->CTL1->WB2) srcPA=%#x dstPA=%#x\n", srcPa, dstPa);

	/* Save touched VIG1 / LM2 / WB2 / CDM0 / CTL1 state */
	uint32_t v = MDP_VIG(1), lm = MDP_LM(2), c = MDP_CTL(1), wb = MDP_WB2, cdm = MDP_CDM0;
	uint32_t sv_src_sz = sweet_mdp_rd(v + SSPP_SRC_SIZE), sv_src_img = sweet_mdp_rd(v + SSPP_SRC_IMG);
	uint32_t sv_src_xy = sweet_mdp_rd(v + SSPP_SRC_XY), sv_out_sz = sweet_mdp_rd(v + SSPP_OUT_SIZE);
	uint32_t sv_out_xy = sweet_mdp_rd(v + SSPP_OUT_XY), sv_src0 = sweet_mdp_rd(v + SSPP_SRC0);
	uint32_t sv_src1 = sweet_mdp_rd(v + SSPP_SRC1), sv_ystr0 = sweet_mdp_rd(v + SSPP_YSTRIDE0);
	uint32_t sv_fmt = sweet_mdp_rd(v + SSPP_FORMAT), sv_unp = sweet_mdp_rd(v + SSPP_UNPACK);
	uint32_t sv_op = sweet_mdp_rd(v + SSPP_OP_MODE), sv_qsop = sweet_mdp_rd(v + QS_OP_MODE);
	uint32_t sv_csc = sweet_mdp_rd(v + VIG_CSC_10_BASE);
	uint32_t sv_lm_op = sweet_mdp_rd(lm + 0x00u), sv_lm_sz = sweet_mdp_rd(lm + MDP_LM_OUT_SIZE);
	uint32_t sv_lm_b0 = sweet_mdp_rd(lm + MDP_LM_BLEND0_OP), sv_lm_a0 = sweet_mdp_rd(lm + MDP_LM_BLEND0_ALPHA);
	uint32_t sv_wb_mux = sweet_mdp_rd(wb + WB_MUX), sv_wb_clk = sweet_mdp_rd(wb + WB_CLK_CTRL);
	uint32_t sv_cdm_op = sweet_mdp_rd(cdm + CDM_CSC_10_OPMODE), sv_cdm_cdwn = sweet_mdp_rd(cdm + CDM_CDWN2_OP_MODE);
	uint32_t sv_cdm_mux = sweet_mdp_rd(cdm + CDM_MUX);
	uint32_t sv_c_top = sweet_mdp_rd(c + CTL_TOP), sv_c_l2 = sweet_mdp_rd(c + 0x08u);
	uint32_t sv_c_wb = sweet_mdp_rd(c + CTL_WB_ACTIVE), sv_c_cdm = sweet_mdp_rd(c + CTL_CDM_ACTIVE);

	/* Test 1: BGRA 64x64 -> 32x32 (4 quadrants: TL=Red, TR=Green, BL=Blue, BR=White in BGRA) */
	memset(srcVa, 0, bufsz);
	memset(dstVa, 0x5a, bufsz);
	uint32_t *sp32 = (uint32_t *)srcVa;
	for (uint32_t y = 0; y < 64; y++) {
		for (uint32_t x = 0; x < 64; x++) {
			uint32_t px = (y < 32) ? (x < 32 ? 0xffff0000u : 0xff00ff00u)
			                       : (x < 32 ? 0xff0000ffu : 0xffffffffu);
			sp32[y * 64 + x] = px; /* BGRA in memory: B=low byte, R=byte 2, A=byte 3 -> 0xAARRGGBB */
		}
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	uint32_t us1 = 0;
	uint32_t rem1 = sweet_wb_run_once(srcPa, 0, 64 * 4, 0, false,
	    dstPa, 0, 32 * 4, 0, false, 64, 64, 32, 32, &us1);
	__asm__ volatile ("dsb sy" ::: "memory");
	uint32_t *dp32 = (uint32_t *)dstVa;
	IOLog("SWEET MDP WB T1 (BGRA 64->32): flush_rem=%#x us=%u | TL=%#010x TR=%#010x BL=%#010x BR=%#010x (exp ff0000,00ff00,0000ff,ffffff)\n",
	    rem1, us1, dp32[4 * 32 + 4], dp32[4 * 32 + 28], dp32[28 * 32 + 4], dp32[28 * 32 + 28]);

	/* Test 2: NV12 '420v' (BT.709 limited) 64x64 -> 32x32 BGRA via VIG1 CSC_10BIT + QSEED3LITE */
	/* BT.709 limited: Red=(Y=63,Cb=102,Cr=240), Green=(Y=173,Cb=42,Cr=26), Blue=(Y=32,Cb=240,Cr=118), White=(Y=235,Cb=128,Cr=128) */
	memset(srcVa, 0, bufsz);
	memset(dstVa, 0x5a, bufsz);
	uint8_t *ypl = srcVa, *uvpl = srcVa + 4096;
	for (uint32_t y = 0; y < 64; y++) {
		for (uint32_t x = 0; x < 64; x++) {
			ypl[y * 64 + x] = (y < 32) ? (x < 32 ? 63u : 173u) : (x < 32 ? 32u : 235u);
		}
	}
	for (uint32_t y = 0; y < 32; y++) {
		for (uint32_t x = 0; x < 32; x++) {
			uint8_t cb = (y < 16) ? (x < 16 ? 102u : 42u) : (x < 16 ? 240u : 128u);
			uint8_t cr = (y < 16) ? (x < 16 ? 240u : 26u) : (x < 16 ? 118u : 128u);
			uvpl[y * 64 + x * 2 + 0] = cb;
			uvpl[y * 64 + x * 2 + 1] = cr;
		}
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	uint32_t us2 = 0;
	uint32_t rem2 = sweet_wb_run_once(srcPa, srcPa + 4096, 64, 64, true,
	    dstPa, 0, 32 * 4, 0, false, 64, 64, 32, 32, &us2);
	__asm__ volatile ("dsb sy" ::: "memory");
	IOLog("SWEET MDP WB T2 (NV12 64->32 BGRA): flush_rem=%#x us=%u | TL=%#010x TR=%#010x BL=%#010x BR=%#010x (exp ~ff0000,~00ff00,~0000ff,~ffffff)\n",
	    rem2, us2, dp32[4 * 32 + 4], dp32[4 * 32 + 28], dp32[28 * 32 + 4], dp32[28 * 32 + 28]);

	/* Test 3: BGRA 64x64 -> 32x32 NV12 via VIG1 + CDM0 (CSC_10BIT + CDWN2) -> WB2 */
	memset(srcVa, 0, bufsz);
	memset(dstVa, 0x5a, bufsz);
	for (uint32_t y = 0; y < 64; y++) {
		for (uint32_t x = 0; x < 64; x++) {
			sp32[y * 64 + x] = (y < 32) ? (x < 32 ? 0xffff0000u : 0xff00ff00u)
			                            : (x < 32 ? 0xff0000ffu : 0xffffffffu);
		}
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	uint32_t us3 = 0;
	uint32_t rem3 = sweet_wb_run_once(srcPa, 0, 64 * 4, 0, false,
	    dstPa, dstPa + 4096, 64, 64, true, 64, 64, 32, 32, &us3);
	__asm__ volatile ("dsb sy" ::: "memory");
	uint8_t *dy = dstVa, *duv = dstVa + 4096;
	IOLog("SWEET MDP WB T3 (BGRA 64->32 NV12 CDM): flush_rem=%#x us=%u | TL=(Y=%u,Cb=%u,Cr=%u) TR=(Y=%u,Cb=%u,Cr=%u) BL=(Y=%u,Cb=%u,Cr=%u) BR=(Y=%u,Cb=%u,Cr=%u)\n",
	    rem3, us3,
	    dy[4 * 64 + 4], duv[2 * 64 + 4], duv[2 * 64 + 5],
	    dy[4 * 64 + 28], duv[2 * 64 + 28], duv[2 * 64 + 29],
	    dy[28 * 64 + 4], duv[14 * 64 + 4], duv[14 * 64 + 5],
	    dy[28 * 64 + 28], duv[14 * 64 + 28], duv[14 * 64 + 29]);

	/* Restore all touched registers cleanly */
	sweet_mdp_wr(c + CTL_WB_ACTIVE, sv_c_wb);
	sweet_mdp_wr(c + CTL_CDM_ACTIVE, sv_c_cdm);
	sweet_mdp_wr(c + 0x08u, sv_c_l2);
	sweet_mdp_wr(c + CTL_TOP, sv_c_top);
	sweet_mdp_wr(wb + WB_MUX, sv_wb_mux);
	sweet_mdp_wr(wb + WB_CLK_CTRL, sv_wb_clk);
	sweet_mdp_wr(cdm + CDM_CSC_10_OPMODE, sv_cdm_op);
	sweet_mdp_wr(cdm + CDM_CDWN2_OP_MODE, sv_cdm_cdwn);
	sweet_mdp_wr(cdm + CDM_MUX, sv_cdm_mux);
	sweet_mdp_wr(lm + 0x00u, sv_lm_op);
	sweet_mdp_wr(lm + MDP_LM_OUT_SIZE, sv_lm_sz);
	sweet_mdp_wr(lm + MDP_LM_BLEND0_OP, sv_lm_b0);
	sweet_mdp_wr(lm + MDP_LM_BLEND0_ALPHA, sv_lm_a0);
	sweet_mdp_wr(v + SSPP_SRC_SIZE, sv_src_sz);
	sweet_mdp_wr(v + SSPP_SRC_IMG, sv_src_img);
	sweet_mdp_wr(v + SSPP_SRC_XY, sv_src_xy);
	sweet_mdp_wr(v + SSPP_OUT_SIZE, sv_out_sz);
	sweet_mdp_wr(v + SSPP_OUT_XY, sv_out_xy);
	sweet_mdp_wr(v + SSPP_SRC0, sv_src0);
	sweet_mdp_wr(v + SSPP_SRC1, sv_src1);
	sweet_mdp_wr(v + SSPP_YSTRIDE0, sv_ystr0);
	sweet_mdp_wr(v + SSPP_FORMAT, sv_fmt);
	sweet_mdp_wr(v + SSPP_UNPACK, sv_unp);
	sweet_mdp_wr(v + SSPP_OP_MODE, sv_op);
	sweet_mdp_wr(v + QS_OP_MODE, sv_qsop);
	sweet_mdp_wr(v + VIG_CSC_10_BASE, sv_csc);
	sweet_mdp.pipe_cfg[MDP_PIPE_VIG1].valid = false;
	sweet_m2scaler_hw_unlock();

	map->release();
	md->release();
	sweet_gpu_pool_free(poolPa, totalsz);
}

void
AppleCLCD::mdpCmd(const char *s, const char *end)
{
	const char *q = s;
	while (q < end && *q == ' ') {
		q++;
	}
	const char *w = q;
	while (q < end && *q >= 'a' && *q <= 'z') {
		q++;
	}
	size_t wl = (size_t)(q - w);
	while (q < end && *q == ' ') {
		q++;
	}
	uint32_t num[2] = { 0, 0 }, nums = 0;
	while (nums < 2 && q < end && *q >= '0' && *q <= '9') {
		while (q < end && *q >= '0' && *q <= '9') {
			num[nums] = num[nums] * 10 + (uint32_t)(*q++ - '0');
		}
		nums++;
		while (q < end && *q == ' ') {
			q++;
		}
	}
	bool ca = wl == 2 && !strncmp(w, "ca", 2);
	uint32_t slot = ca && nums >= 1 ? num[0] : 0;           /* 0975: p mdp ca [SLOT [SECS]] */
	uint32_t secs = ca ? (nums >= 2 ? num[1] : 10) : (nums >= 1 ? num[0] : 10);
	if (secs > 600) {
		secs = 600;
	}
	if (sweet_mdp.lock == NULL) {
		IOLock *l = IOLockAlloc();
		if (l != NULL && !OSCompareAndSwapPtr(NULL, l, (void * volatile *)&sweet_mdp.lock)) {
			IOLockFree(l);
		}
		if (sweet_mdp.lock == NULL) {
			return;
		}
	}
	IOLockLock(sweet_mdp.lock);
	if (wl == 4 && !strncmp(w, "dump", 4)) {
		sweet_mdp_dump();
	} else if (wl == 4 && !strncmp(w, "smmu", 4)) {
		sweet_mdp_smmu(end - q >= 4 && !strncmp(q, "walk", 4));
	} else if (wl == 3 && !strncmp(w, "mmu", 3)) {
		IOLockUnlock(sweet_mdp.lock);
		if (nums >= 1 && num[0] == 1) {
			(void)sweet_mdpmmu_enable();
		} else if (nums >= 1 && num[0] == 0) {
			(void)sweet_mdpmmu_disable();
		}
		sweet_mdpmmu_status();
		return;
	} else if ((wl == 4 && !strncmp(w, "test", 4)) || (wl == 5 && !strncmp(w, "scale", 5)) ||
	    (wl == 6 && !strncmp(w, "ssplit", 6)) || (wl == 3 && !strncmp(w, "dma", 3)) ||
	    (wl == 6 && !strncmp(w, "dmalin", 6)) || ca) {
		bool scale = wl == 5;
		bool ssplit = wl == 6 && !strncmp(w, "ssplit", 6);
		bool dma = (wl == 3 && !strncmp(w, "dma", 3)) || (wl == 6 && !strncmp(w, "dmalin", 6));
		bool dmalin = wl == 6 && !strncmp(w, "dmalin", 6);
		const char *what = ca ? "ca" : dma ? (dmalin ? "dmalin" : "dma") : ssplit ? "ssplit" : scale ? "scale" : "test";
		uint64_t slot0 = 0;
		SweetSurface *held = (ca || ssplit || dma) ? NULL : sweet_surface_scan_copy(0, &slot0);
		if (held != NULL) {
			/* 0975: the test pattern would draw over CA's surface in scanout slot 0 (same memory) */
			IOLog("SWEET MDP: %s: scanout slot 0 (%#llx) holds surface %u: use p mdp ca\n", what, slot0, held->id);
			held->release();
			IOLockUnlock(sweet_mdp.lock);
			return;
		}
		if (sweet_mdp.timer == NULL) {
			sweet_mdp.timer = IOTimerEventSource::timerEventSource(this, sweet_mdp_timer_fired);
			if (sweet_mdp.timer != NULL && fWorkLoop->addEventSource(sweet_mdp.timer) != kIOReturnSuccess) {
				OSSafeReleaseNULL(sweet_mdp.timer);
			}
		}
		if (sweet_mdp_take(this, what)) {
			if (!(ca ? sweet_mdp_ca(slot) : dma ? sweet_mdp_dma_test(dmalin) : ssplit ? sweet_mdp_ssplit_test() : scale ? sweet_mdp_scale() : sweet_mdp_test())) {
				sweet_mdp_restore_locked(this, "failed");
			} else if (secs != 0 && sweet_mdp.timer != NULL) {
				sweet_mdp.timer->setTimeoutMS(secs * 1000);
				IOLog("SWEET MDP: %s on screen for %u s (p mdp restore puts it back sooner)\n", what, secs);
			} else {
				IOLog("SWEET MDP: %s on screen until p mdp restore\n", what);
			}
		}
	} else if (wl == 2 && !strncmp(w, "wb", 2)) {
		sweet_mdp_wb_proof();
	} else if (wl == 6 && !strncmp(w, "dither", 6)) {
		bool awake = !(this->fSlpHave || this->fPowerOff);
		if (nums >= 1 && num[0] <= 2) {
			sweet_mdp_dither_mode = num[0];
			sweet_mdp_dither_applied = -1;
			if (sweet_mdp_dither_mode <= 1 && awake) {
				sweet_mdp_pp_dither_apply(sweet_mdp_dither_mode == 1);
			}
		}
		if (awake) {
			uint32_t b0 = MDP_PP_DITHER(0), b1 = MDP_PP_DITHER(1);
			IOLog("SWEET MDP: pp_dither mode=%u applied=%d | PP0 en=%x depth=%x mat=%x/%x/%x/%x | PP1 en=%x depth=%x\n",
			    sweet_mdp_dither_mode, sweet_mdp_dither_applied,
			    sweet_mdp_rd(b0 + PP_DITHER_EN), sweet_mdp_rd(b0 + PP_DITHER_BITDEPTH),
			    sweet_mdp_rd(b0 + PP_DITHER_MATRIX0), sweet_mdp_rd(b0 + PP_DITHER_MATRIX0 + 4),
			    sweet_mdp_rd(b0 + PP_DITHER_MATRIX0 + 8), sweet_mdp_rd(b0 + PP_DITHER_MATRIX0 + 12),
			    sweet_mdp_rd(b1 + PP_DITHER_EN), sweet_mdp_rd(b1 + PP_DITHER_BITDEPTH));
		} else {
			IOLog("SWEET MDP: pp_dither mode=%u applied=%d (display blanked)\n",
			    sweet_mdp_dither_mode, sweet_mdp_dither_applied);
		}
	} else if (wl == 7 && !strncmp(w, "dsphase", 7)) {
		if (nums >= 1 && num[0] != 0) {
			/* DSP-07 B.4: verified on rtr-0006 (30D21C14): asymmetric LM0=562|LM1=563 wedges CTL0/INTF1 on SM7250 DPU 6.2 */
			IOLog("SWEET MDP: dsphase=1 refused (SM7250 DPU 6.2 requires symmetric LM0==LM1=563; asymmetric 562|563 hangs CTL0/INTF1)\n");
		}
		IOLog("SWEET MDP: dsphase=%u lm_half=%u (ds_on=%u)\n", sweet_mdp_ds_phase, sweet_mdp_lm_half, sweet_mdp.ds_on ? 1u : 0u);
	} else if (wl == 7 && !strncmp(w, "restore", 7)) {
		if (sweet_mdp.scan) {
			IOLog("SWEET MDP: restore: the direct scanout owns the pipes (p scanout 0)\n");
		} else {
			sweet_mdp_restore_locked(this, "poke");
		}
	} else {
		IOLog("SWEET MDP: p mdp dump | smmu [walk] | mmu [0|1] | wb | dither [0|1|2] | dsphase [0|1] | test [SECS] | scale [SECS] | ssplit [SECS] | dma [SECS] | dmalin [SECS] | ca [SLOT [SECS]] | restore\n");
	}
	IOLockUnlock(sweet_mdp.lock);
}

/*
 * ---- 0976: direct scanout (step e of docs/redfin/scanout-plan.md): boot-arg sweetscanout=1 (on) or 2 (slots
 * only, off until p scanout 1); p scanout 0|1 switches live. Inert with sweetscanout=0. 1046: 2 is the default and
 * turns direct on at the first slot swap (sweet_scan_auto); 3 = slots only (the old 2). ----
 *
 * A SwapEnd whose single layer is a CA surface in a scanout slot (0975) is not copied: it waits for the GPU fence
 * submitted at its SwapEnd (0949: SwapEnd comes when CA has queued the rendering, not when the GPU has drawn it),
 * then VIG0/VIG1 are pointed at it (SRC0_ADDR, CTL0 flush) and the next frame start latches both. The first such
 * frame switches the pipes to the scaled geometry of p mdp scale (registers saved as by p mdp test); a frame on any
 * other surface switches them back to the panel buffer (saved registers, flush) and goes the normal way.
 *
 * Never shown before its fence has landed, never written while the GPU may draw: the scanout thread (1 ms polls)
 * flips a frame only after a6 fence >= its SwapEnd fence, and one flip at a time (the next waits for the latch:
 * CTL0's VIG flush bits clear, or INTF1 frame counter +2). Back pressure: SwapEnd K returns once frame K-1 (or a
 * later one) is on screen (at most 50 ms), so with CA's surfaces used in turn CA never draws into the one shown.
 * SwapWait(id) waits (50 ms at most) until swap id or a later one is on screen. Each held frame counts in the
 * surface's displayUse; IOSurfaceIncrementUseCount/Decrement go to clientUse (logged: who uses them).
 */
static struct {
	volatile bool on;               /* frames go direct (p scanout / boot-arg) */
	uint32_t      gate;             /* 0985: 1 = the swapper's GPU submits wait on the CPU; 0 = SwapEnd back pressure
	                                 * (0979/0983); 0989: 2 = the CP waits (CP_WAIT_REG_MEM on the latched-frame word) */
	uint32_t      word;             /* 0989: the latched-frame word as last written (monotonic) */
	uint32_t      armedRef;         /* 0989: the highest reference a gated submit was given */
	uint64_t      armedAbs;         /* ... when that was armed */
	uint32_t      stGpuWait, stGpuRelease;
	bool          corners;          /* 0986: p scanout corners 1: the corner mattes drawn into each frame */
	bool          tribuf;
	bool          adaptActive;      /* 1321: 3rd buffer armed after a missed frame */
	uint32_t      adaptOnTime;      /* 1321: consecutive on-time latches since last miss */           /* 0996: p scanout tribuf 1 / sweetfbx 0x40: honest SwapWait polls, gate by depth */
	uint32_t      gateDepth;        /* 0996: the chain depth the pending gate was set for (2 = K on screen) */
	uint32_t      stTbBusy, stTbDone, stTbStale, stTbShort, stTbGate3;
	/* 1109: tribuf 2 = SwapWait polls answer "complete" only once the swap is off screen (a later one latched) */
	bool          pollRel;
	bool          queue;            /* 1110: kern.sweet_scangate_queue: a newer swap queues behind a pending one (any gate) */
	uint32_t      stRelShown, stHeldSwap, stRepeatSwap, lastSurf;
	uint64_t      stCornerAbs;
	uint32_t      stCorners;
	uint32_t      stHwCorners;      /* DSP-09 A: frames with zero-CPU DMA2 SmartDMA corners */
	int           gatePid;          /* 0985: who swapped (backboardd): its GPU submits wait for gateSeq on screen */
	volatile uint64_t gateSeq;
	uint64_t      stGateAbs;
	uint32_t      stGate, stGateWait, stGateTimeout, stAuxGateWait, stAuxGateTimeout;
	uint32_t      stFlagDisp, stFlagBare, stUnflagged;      /* 1104: the swapper's submits flagged display / bare (not gated) / from a process that never flagged */
	/* 1105: gate 3 (per surface): display submits with a surface id, without one (gated as 1), held for the surface on
	 * screen / pending a latch, wait time, 50 ms timeouts, frames whose successor's display submit passed while they
	 * were still pending (overlap), surfaces not held at all */
	uint32_t      st3Id, st3NoId, st3Shown, st3Pending, st3Timeout, st3Overlap, st3Free;
	uint64_t      st3Abs, st3OvSeq;
	bool          geom;             /* the pipes are in the scaled direct geometry (fLock) */
	bool          entering;
	bool          thread;
	uint32_t      stride;           /* rows of the surfaces the geometry was set for */
	SweetSurface *next, *flipping, *shown;  /* retained, displayUse held (fLock) */
	sweet_scan_aux nextAux, flipAux, shownAux;      /* DSP-01: 2-layer / Source Split metadata */
	struct { SweetSurface *s; sweet_scan_aux aux; uint32_t fence, swap; uint64_t seq, abs; } later[3];  /* 0991: gate 2 queue after next */
	uint32_t      laterN, stQueued, stOverflow;
	uint32_t      nextFence, nextSwap, flipSwap, flipFrame, flipFlushMask, shownSwap;
	uint64_t      nextSeq, flipSeq, shownSeq, seq;
	uint64_t      nextAbs, flipSwapAbs, flipAbs;
	uint32_t      seed[SWEET_SCAN_SLOTS];
	uint32_t      slotRun;          /* 0979: slot frames in a row (direct only from 3: no switching every frame) */
	uint32_t      chain[8], chainNext;      /* 0979: the last slot frames' surfaces: CA's chain depth */
	uint64_t      chainSeq[8];              /* 0983: ... and their frame numbers */
	uint32_t      depth;                    /* 0983: frames since this frame's surface was last shown */
	uint32_t      stDepthMax, stDepthMin;
	/* 5 s statistics (fLock) */
	uint64_t      stWin, stFenceAbs, stLatchAbs, stLatchMax;
	uint32_t      stFrames, stFlips, stLatched, stDropped, stNonslot, stLate, stBp, stBpTimeout, stWait, stWaitTimeout;
	uint32_t      stEnter, stLeave, stClean, stLatchN, stLatchFc, stHold;
	uint32_t      stLayers2, stLayers3, stLayersFail, stSsplit1;    /* DSP-01/05: 2/3-layer MDP flips, fallbacks, 1-layer ssplit */
	uint32_t      stDma1, stDma2, stDma3, stDmaMix;                 /* DSP-02/05: 1/2/3-layer DMA, mixed VIG+DMA */
	uint32_t      stVigScale, stVigYuv, stVigP010;                  /* DSP-05/09: VIG0 scaled RGB, NV12, & 10-bit P010 */
	bool          wantReap;                                 /* DSP-01: periodic idle SMMU slot reap outside fLock */
	uint32_t      lastSwap, stWaitNewest;   /* 0983: the newest slot swap's id; SwapWaits on it (not waited) */
} sweet_scan;

/*
 * ---- 1116: colour management (Night Shift / True Tone) on the DSPP PCC (logs/research/nightshift-truetone-plan-2026-11-15.md
 * P0 + P1) ----
 *
 * CoreBrightness picks a white point, QuartzCore (backboardd) turns it into a 3x3 matrix and calls
 * IOMobileFramebufferSetMatrix(fb, 9, int64 S31.32[3][3], row-major) = IOMFB selector 55, then
 * SetBrightnessCorrection (50, 16.16). Before 1116 the user client dropped 17/27/50/54/55 (default: case), and its
 * GetMatrix (54) / GetGammaTable (27) answered zeros. The SM7250 DPU has a DSPP behind each layer mixer we scan out
 * through (LM0 -> DSPP0, LM1 -> DSPP1; lito-sde.dtsi qcom,sde-dspp-off <0x55000 0x57000>) with a 3x3 PCC at +0x1700.
 *
 * kern.sweet_cm_trace (default 0; no register write):
 *   bit 0  "SWEET CM:" lines for selectors 17/27 (gamma: size, checksum, a few entries), 19, 50, 51, 54, 55 (location and
 *          the nine S31.32 values as decimals; each new matrix only), 57, 68, 69, 84, and every PCC commit; at most 20
 *          lines a second (the number dropped goes with the next line)
 *   bit 1  writing a value with it dumps DSPP0/1 (PCC enable/constants/coefficients, GC, IGC/PA/gamut op modes, DSPP
 *          top) and CTL0 once, from the sysctl caller (also: p cm dump)
 * kern.sweet_cm (default 1 since KMV-08; was set late by sweet-early.sh):
 *   bit 0  the last accepted sel 55 matrix (location 9) goes to DSPP0 + DSPP1 PCC (1.0 = 0x8000, enable bit 0) at the
 *          next direct-scanout flip, its DSPP flush bits (13, 14) ORed into that flip's CTL0 flush write. With no flip
 *          (static screen) the scanout thread writes them itself once nothing is in flight (or after 50 ms), under
 *          fLock, the lock every flip is written under (no scanout thread: the caller, under fLock). GetMatrix (54)
 *          then answers the stored matrix (identity before the first one, or for another location) and GetGammaTable
 *          (27) the table last set by 17 (zeros before one). With 0 both answer zeros as before 1116. Writing 0
 *          disables PCC (bypass = identity) at the next frame.
 *   bit 1  (GPU-23, default on) gamma-domain matrix: QuartzCore's matrix is for linear light (Apple's display pipe
 *          degammas, multiplies, regammas), but the DSPP PCC here works on the gamma-encoded pixels (no IGC/GC is
 *          programmed), so a True Tone diag(0.88, 0.79, 0.63) warmed about twice as much as on an iPhone (blue 0.63
 *          is 0.36 in linear light). Each row r is scaled by g_r / s_r, where s_r is the row sum (its gain on a grey)
 *          and g_r = s_r^(1/2.2): greys and white come out exactly as Apple's linear path, the cross terms keep their
 *          proportions. 0: the matrix as received (before GPU-23).
 * The matrix is stored (and guarded) with kern.sweet_cm 0 too, so turning it on applies CoreBrightness's current state.
 * Guard (always): a matrix with a coefficient outside [-2, 2], every row sum < 0.15 (nearly black), or a row sum > 1.6 /
 * a row's positive terms > 2 (clipping) is refused and logged, the previous one stays; identity is always taken.
 * Gamma (GC/IGC) is never written: sel 17 is stored and traced only. The brightness correction (50) is stored only.
 *
 * Unverified on the phone (plan 2.1), hence the pokes: the register orientation (downstream sde_hw_color_proc_v4:
 * plane = output at +4 * plane, coefficient of input R/G/B at +0x10/+0x1c/+0x28; upstream dpu_hw_dspp.c names them the
 * other way round) and the negative encoding (until known, negatives are written as 0).
 *   p cm                       state line
 *   p cm dump                  the DSPP/CTL0 dump (as kern.sweet_cm_trace bit 1)
 *   p cm test r|g|b|warm|id|rg|neg   a fixed matrix on PCC whatever kern.sweet_cm says (until p cm test off):
 *                              r/g/b one channel only (whole screen red / green / blue: the channel order); warm =
 *                              diag(1, 0.78, 0.55); id = identity with PCC enabled (no visible change: the write path);
 *                              rg = R_out <- G_in (right orientation: red turns black, green turns yellow; transposed:
 *                              red turns green, green stays green); neg = R_out = R - 0.5 G (negatives taken: white
 *                              turns cyan-ish; written as 0: no change; read as a large positive: green turns yellow)
 *   p cm test off              back to kern.sweet_cm
 *   p cm swap [0|1]            1: write the transpose (input-major registers); no argument: toggle
 *   p cm neg 0|1|2             negatives: 0 written as 0 (default), 1 two's complement (32 bits), 2 sign-magnitude
 *                              (bit 17 sign, S2.15)
 */
#define MDP_DSPP(n)             (0x55000u + 0x2000u * (n))
#define DSPP_PCC                0x1700u         /* lito-sde.dtsi qcom,sde-dspp-pcc <0x1700 0x00040000> */
#define DSPP_GC                 0x17c0u         /* qcom,sde-dspp-gc <0x17c0 0x00010008> */
#define MDP_DSPP_TOP            0x1300u         /* qcom,sde-dspp-top-off */
#define MDP_FLUSH_DSPP01        0x6000u         /* CTL_FLUSH bits 13/14, DPU < 7 (dpu_hw_ctl.c) */
#define SWEET_CM_ONE            0x8000          /* 1.0 in PCC units (S.15) */
#define SWEET_CM_GAMMA_BYTES    3084u           /* 3 x 257 x u32 */

extern "C" {
uint32_t sweet_cm_trace = 0;    /* kern.sweet_cm_trace (bsd/dev/sweet_gpu.c) */
uint32_t sweet_cm = 3;          /* kern.sweet_cm (KMV-08: default 1; GPU-23: + 2 gamma-domain matrix) */
void sweet_cm_ctl(uint32_t what);
}

static struct {
	int64_t     m[9];           /* the last accepted sel 55 matrix, location 9 (S31.32, row = output) */
	bool        have;
	int64_t     seen[9];        /* the last one received (trace: new matrices only) */
	uint32_t    seenLoc;
	bool        seenAny;
	uint32_t    gamma[SWEET_CM_GAMMA_BYTES / 4];
	uint32_t    gammaSize;      /* bytes stored from the last sel 17, 0 = none */
	uint32_t    bc;             /* sel 50 (16.16), stored only */
	int32_t     test[9];        /* p cm test (PCC units, row = output) */
	const char *testName;       /* NULL = no test */
	bool        swap;
	uint32_t    neg;
	bool        dirty;          /* PCC differs from what it should be: commit at the next flip / idle look */
	uint64_t    dirtyAbs;
	bool        on;             /* PCC enabled by the last commit */
	bool        touched;        /* PCC written at least once this boot (before that, bypass needs no write) */
	int32_t     hw[9];          /* the last commit's coefficients */
	uint32_t    nAccepted, nRefused, nCommits, nMerged, nLone, nNegClamped;
	uint64_t    checkAbs;       /* a lone commit's flush, read back at the scanout thread's next look */
	/* trace rate limit (racy by design: log lines only) */
	uint64_t    trWin;
	uint32_t    trN, trDropped;
} sweet_cm_st;

static const int32_t sweet_cm_ident[9] = { SWEET_CM_ONE, 0, 0, 0, SWEET_CM_ONE, 0, 0, 0, SWEET_CM_ONE };

/* fixed point with SHIFT fraction bits as [-]d.dddd */
static void
sweet_cm_dec(char *b, size_t n, int64_t v, uint32_t shift)
{
	uint64_t a = v < 0 ? (uint64_t)(-(v + 1)) + 1 : (uint64_t)v;
	uint64_t fr = ((a & ((1ULL << shift) - 1)) * 10000ULL) >> shift;
	snprintf(b, n, "%s%llu.%04llu", v < 0 ? "-" : "", a >> shift, fr);
}

static bool
sweet_cm_tr_take(void)
{
	uint64_t now = mach_absolute_time(), ns;
	absolutetime_to_nanoseconds(now - sweet_cm_st.trWin, &ns);
	if (sweet_cm_st.trWin == 0 || ns >= NSEC_PER_SEC) {
		sweet_cm_st.trWin = now;
		sweet_cm_st.trN = 0;
		if (sweet_cm_st.trDropped != 0) {
			IOLog("SWEET CM: (%u lines dropped by the rate limit)\n", sweet_cm_st.trDropped);
			sweet_cm_st.trDropped = 0;
		}
	}
	if (sweet_cm_st.trN >= 20) {
		sweet_cm_st.trDropped++;
		return false;
	}
	sweet_cm_st.trN++;
	return true;
}

/* nine values as "a b c | d e f | g h i" */
static void
sweet_cm_fmt9(char *b, size_t n, const int64_t *v, uint32_t shift)
{
	size_t o = 0;
	for (uint32_t i = 0; i < 9 && o + 1 < n; i++) {
		char d[24];
		sweet_cm_dec(d, sizeof(d), v[i], shift);
		int k = snprintf(b + o, n - o, "%s%s", i == 0 ? "" : (i % 3 == 0 ? " | " : " "), d);
		if (k < 0) {
			break;
		}
		o += (size_t)k;
	}
}

static void
sweet_cm_fmt9p(char *b, size_t n, const int32_t *c)
{
	int64_t v[9];
	for (uint32_t i = 0; i < 9; i++) {
		v[i] = c[i];
	}
	sweet_cm_fmt9(b, n, v, 15);
}

/* S31.32 -> PCC units (1.0 = 0x8000), rounded, clamped to [-4, 4) */
static int32_t
sweet_cm_to_pcc(int64_t v)
{
	if (v > (4LL << 32)) {
		return 0x1ffff;
	}
	if (v < -(4LL << 32)) {
		return -0x20000;
	}
	int64_t c = (v + (1LL << 16)) >> 17;
	return (int32_t)(c > 0x1ffff ? 0x1ffff : (c < -0x20000 ? -0x20000 : c));
}

static bool
sweet_cm_is_ident(const int32_t c[9])
{
	return memcmp(c, sweet_cm_ident, sizeof(sweet_cm_ident)) == 0;
}

/* Always on. NULL: taken; else why not. PCC units, row = output. */
static const char *
sweet_cm_guard(const int32_t c[9])
{
	if (sweet_cm_is_ident(c)) {
		return NULL;
	}
	bool lit = false;
	for (uint32_t i = 0; i < 9; i++) {
		if (c[i] > 2 * SWEET_CM_ONE || c[i] < -2 * SWEET_CM_ONE) {
			return "a coefficient outside [-2, 2]";
		}
	}
	for (uint32_t r = 0; r < 3; r++) {
		int32_t sum = 0, pos = 0;
		for (uint32_t k = 0; k < 3; k++) {
			sum += c[3 * r + k];
			pos += c[3 * r + k] > 0 ? c[3 * r + k] : 0;
		}
		if (sum >= SWEET_CM_ONE * 15 / 100) {
			lit = true;
		}
		if (sum > SWEET_CM_ONE * 16 / 10 || pos > 2 * SWEET_CM_ONE) {
			return "a row would clip (sum > 1.6 or positive terms > 2)";
		}
	}
	return lit ? NULL : "every row sum < 0.15 (nearly black)";
}

static uint32_t
sweet_cm_enc(int32_t c, uint32_t *clamped)
{
	if (c >= 0) {
		return (uint32_t)c;
	}
	switch (sweet_cm_st.neg) {
	case 1:
		return (uint32_t)c;                                     /* two's complement, sign-extended */
	case 2:
		return (1u << 17) | ((uint32_t)(-c) & 0x1ffffu);        /* sign-magnitude S2.15 */
	default:
		(*clamped)++;
		return 0;
	}
}

/* GPU-23: x^(1/2.2) for x = i / 128 (i = 0..208, x up to 1.625), in PCC units (1.0 = 0x8000) */
static const uint16_t sweet_cm_root22[209] = {
	0, 3611, 4948, 5950, 6781, 7505, 8153, 8745, 9292, 9803, 10284, 10740, 11173, 11587, 11984, 12366, 12734,
	13089, 13434, 13768, 14093, 14409, 14717, 15017, 15311, 15597, 15878, 16153, 16422, 16686, 16945, 17200,
	17450, 17695, 17937, 18175, 18409, 18640, 18867, 19091, 19312, 19530, 19745, 19958, 20167, 20375, 20579,
	20781, 20981, 21179, 21374, 21567, 21758, 21948, 22135, 22320, 22504, 22686, 22866, 23044, 23221, 23396,
	23570, 23742, 23912, 24081, 24249, 24415, 24580, 24744, 24906, 25067, 25227, 25386, 25543, 25700, 25855,
	26009, 26162, 26314, 26465, 26615, 26763, 26911, 27058, 27204, 27349, 27493, 27636, 27779, 27920, 28061,
	28201, 28340, 28478, 28615, 28751, 28887, 29022, 29156, 29290, 29423, 29555, 29686, 29817, 29947, 30076,
	30205, 30333, 30460, 30587, 30713, 30838, 30963, 31087, 31211, 31334, 31457, 31579, 31700, 31821, 31941,
	32061, 32180, 32299, 32417, 32534, 32651, 32768, 32884, 33000, 33115, 33230, 33344, 33457, 33571, 33684,
	33796, 33908, 34019, 34130, 34241, 34351, 34461, 34570, 34679, 34788, 34896, 35003, 35111, 35218, 35324,
	35430, 35536, 35641, 35746, 35851, 35955, 36059, 36163, 36266, 36369, 36471, 36574, 36675, 36777, 36878,
	36979, 37079, 37179, 37279, 37379, 37478, 37577, 37675, 37774, 37872, 37969, 38067, 38164, 38261, 38357,
	38453, 38549, 38645, 38740, 38835, 38930, 39024, 39119, 39212, 39306, 39400, 39493, 39586, 39678, 39771,
	39863, 39955, 40046, 40137, 40229, 40319, 40410, 40500, 40591, 40680, 40770, 40859,
};

/* GPU-23 (kern.sweet_cm & 2): a linear-light matrix -> its gamma-domain equivalent for greys (see the block above) */
static void
sweet_cm_gamma_domain(int32_t c[9])
{
	for (uint32_t r = 0; r < 3; r++) {
		int32_t s = c[3 * r] + c[3 * r + 1] + c[3 * r + 2];
		if (s <= SWEET_CM_ONE / 64 || s >= 208 * 256) {
			continue;       /* nearly black or past the table: as received (the guard judges the result) */
		}
		uint32_t i = (uint32_t)s >> 8, f = (uint32_t)s & 0xffu;
		int64_t g = sweet_cm_root22[i] + (((int64_t)(sweet_cm_root22[i + 1] - sweet_cm_root22[i]) * f) >> 8);
		for (uint32_t k = 0; k < 3; k++) {
			c[3 * r + k] = (int32_t)(((int64_t)c[3 * r + k] * g + s / 2) / s);
		}
	}
}

/* What PCC should hold now (fLock). False: bypass. */
static bool
sweet_cm_want_locked(int32_t c[9], const char **src)
{
	if (sweet_cm_st.testName != NULL) {
		memcpy(c, sweet_cm_st.test, sizeof(sweet_cm_st.test));
		*src = sweet_cm_st.testName;
		return true;
	}
	if ((sweet_cm & 1) && sweet_cm_st.have) {
		for (uint32_t i = 0; i < 9; i++) {
			c[i] = sweet_cm_to_pcc(sweet_cm_st.m[i]);
		}
		if (sweet_cm & 2) {
			sweet_cm_gamma_domain(c);
		}
		if (!sweet_cm_is_ident(c)) {
			*src = "SetMatrix";
			return true;
		}
	}
	memcpy(c, sweet_cm_ident, sizeof(sweet_cm_ident));
	*src = "bypass";
	return false;
}

/* Write DSPP0/1 PCC as it should be (fLock). False: nothing written (bypass and PCC never touched this boot). */
static bool
sweet_cm_write_locked(const char *how)
{
	int32_t c[9];
	const char *src;
	bool en = sweet_cm_want_locked(c, &src);
	sweet_cm_st.dirty = false;
	if (!en && !sweet_cm_st.touched) {
		return false;   /* never written: leave ABL's state alone */
	}
	uint32_t enc[9], clamped = 0;
	for (uint32_t i = 0; i < 9; i++) {
		enc[i] = sweet_cm_enc(c[i], &clamped);
	}
	for (uint32_t n = 0; n < 2; n++) {
		uint32_t b = MDP_DSPP(n) + DSPP_PCC;
		if (!en) {
			sweet_mdp_wr(b, 0);     /* PCC_EN off: bypass */
			continue;
		}
		for (uint32_t p = 0; p < 3; p++) {
			sweet_mdp_wr(b + 0x4 + 4 * p, 0);                      /* constant */
			for (uint32_t k = 0; k < 7; k++) {
				sweet_mdp_wr(b + 0x34 + 0xc * k + 4 * p, 0);   /* RG RB GB RGB RR GG BB */
			}
		}
		for (uint32_t o = 0; o < 3; o++) {
			for (uint32_t i = 0; i < 3; i++) {
				uint32_t off = sweet_cm_st.swap ? 0x10 + 4 * i + 0xc * o : 0x10 + 4 * o + 0xc * i;
				sweet_mdp_wr(b + off, enc[3 * o + i]);
			}
		}
		sweet_mdp_wr(b, 1);     /* PCC_EN */
	}
	sweet_cm_st.touched = true;
	sweet_cm_st.on = en;
	memcpy(sweet_cm_st.hw, c, sizeof(c));
	sweet_cm_st.nCommits++;
	sweet_cm_st.nNegClamped += clamped;
	if (((sweet_cm_trace & 1) || sweet_cm_st.testName != NULL || sweet_cm_st.nCommits <= 3) && sweet_cm_tr_take()) {
		char t[200];
		sweet_cm_fmt9p(t, sizeof(t), c);
		IOLog("SWEET CM: PCC %s (%s, %s): [%s] swap %u neg %u%s\n", en ? "applied" : "off", src, how, t,
		    sweet_cm_st.swap, sweet_cm_st.neg, clamped ? " (negatives written as 0)" : "");
	}
	return true;
}

/* From the direct-scanout flip (fLock), just before its CTL0 flush: the DSPP bits to OR into that write. */
static uint32_t
sweet_cm_flip_locked(void)
{
	if (__probable(!sweet_cm_st.dirty)) {
		return 0;
	}
	if (!sweet_cm_write_locked("flip")) {
		return 0;
	}
	sweet_cm_st.nMerged++;
	return MDP_FLUSH_DSPP01;
}

/* A commit with its own flush (fLock): only where no flip is in flight. Pending bits are written back with it. */
static void
sweet_cm_lone_locked(uint64_t now)
{
	if (!sweet_cm_write_locked("idle")) {
		return;
	}
	sweet_mdp_wr(MDP_CTL(0) + MDP_CTL_FLUSH, sweet_mdp_rd(MDP_CTL(0) + MDP_CTL_FLUSH) | MDP_FLUSH_DSPP01);
	sweet_cm_st.nLone++;
	sweet_cm_st.checkAbs = now;
}

/* The scanout thread's look (fLock): a change with no flip to carry it, and the read-back of a lone flush. */
static void
sweet_cm_idle_locked(uint64_t now)
{
	uint64_t ns;
	if (sweet_cm_st.dirty && sweet_scan.flipping == NULL) {
		absolutetime_to_nanoseconds(now - sweet_cm_st.dirtyAbs, &ns);
		if (sweet_scan.next == NULL || !sweet_scan.on || ns > 50 * NSEC_PER_MSEC) {
			sweet_cm_lone_locked(now);
		}
	}
	if (sweet_cm_st.checkAbs != 0) {
		absolutetime_to_nanoseconds(now - sweet_cm_st.checkAbs, &ns);
		if (ns > 40 * NSEC_PER_MSEC) {
			sweet_cm_st.checkAbs = 0;
			if (((sweet_cm_trace & 1) || sweet_cm_st.testName != NULL || sweet_cm_st.nLone <= 3) && sweet_cm_tr_take()) {
				uint32_t f = sweet_mdp_rd(MDP_CTL(0) + MDP_CTL_FLUSH);
				IOLog("SWEET CM: lone flush %u: ctl0 flush %x (DSPP bits %s after %llu ms), PCC en %x/%x\n",
				    sweet_cm_st.nLone, f, (f & MDP_FLUSH_DSPP01) ? "STILL PENDING" : "latched", ns / NSEC_PER_MSEC,
				    sweet_mdp_rd(MDP_DSPP(0) + DSPP_PCC), sweet_mdp_rd(MDP_DSPP(1) + DSPP_PCC));
			}
		}
	}
}

/* Something changed what PCC should hold (fLock). */
static void
sweet_cm_kick_locked(AppleCLCD *fb)
{
	sweet_cm_st.dirty = true;
	sweet_cm_st.dirtyAbs = mach_absolute_time();
	if (sweet_scan.thread) {
		IOLockWakeup(fb->fLock, &sweet_scan, false);
	} else {
		sweet_cm_lone_locked(sweet_cm_st.dirtyAbs);
	}
}

/* Read only: DSPP0/1 and CTL0 (no fLock needed; data ports are not read, they may auto-increment). */
static void
sweet_cm_dump(const char *why)
{
	for (uint32_t n = 0; n < 2; n++) {
		uint32_t b = MDP_DSPP(n), p = b + DSPP_PCC, g = b + DSPP_GC, nz = 0;
		for (uint32_t o = 0x34; o < 0x88; o += 4) {
			nz += sweet_mdp_rd(p + o) != 0;
		}
		IOLog("SWEET CM: dump (%s) DSPP%u @%#x: PCC en %x const %x %x %x | coef +10.. %x %x %x %x %x %x %x %x %x | "
		    "2nd-order non-zero %u | GC en %x idx %x %x %x swap %x | IGC op %x dither %x | PA op %x | gamut op %x\n",
		    why, n, b, sweet_mdp_rd(p), sweet_mdp_rd(p + 0x4), sweet_mdp_rd(p + 0x8), sweet_mdp_rd(p + 0xc),
		    sweet_mdp_rd(p + 0x10), sweet_mdp_rd(p + 0x14), sweet_mdp_rd(p + 0x18), sweet_mdp_rd(p + 0x1c),
		    sweet_mdp_rd(p + 0x20), sweet_mdp_rd(p + 0x24), sweet_mdp_rd(p + 0x28), sweet_mdp_rd(p + 0x2c),
		    sweet_mdp_rd(p + 0x30), nz, sweet_mdp_rd(g), sweet_mdp_rd(g + 0x8), sweet_mdp_rd(g + 0x10),
		    sweet_mdp_rd(g + 0x18), sweet_mdp_rd(g + 0x1c), sweet_mdp_rd(b), sweet_mdp_rd(b + 0x82c),
		    sweet_mdp_rd(b + 0x800), sweet_mdp_rd(b + 0x1000));
	}
	char t[160];
	size_t o = 0;
	for (uint32_t r = MDP_DSPP_TOP; r < MDP_DSPP_TOP + 0x80 && o + 16 < sizeof(t); r += 4) {
		uint32_t v = sweet_mdp_rd(r);
		if (v != 0) {
			o += (size_t)snprintf(t + o, sizeof(t) - o, " +%x=%x", r - MDP_DSPP_TOP, v);
		}
	}
	IOLog("SWEET CM: dump (%s) CTL0 layer0 %x layer1 %x top %x flush %x | DSPP top:%s\n", why,
	    sweet_mdp_rd(MDP_CTL(0) + 0x0), sweet_mdp_rd(MDP_CTL(0) + 0x4), sweet_mdp_rd(MDP_CTL(0) + 0x14),
	    sweet_mdp_rd(MDP_CTL(0) + MDP_CTL_FLUSH), o ? t : " (all zero)");
}

static void
sweet_cm_state(const char *why)
{
	char t[200];
	sweet_cm_fmt9p(t, sizeof(t), sweet_cm_st.hw);
	IOLog("SWEET CM: %s: kern.sweet_cm %u trace %u | PCC %s [%s] | swap %u neg %u | test %s | SetMatrix taken %u refused "
	    "%u%s | commits %u (at a flip %u, idle %u), negatives written as 0 %u | brightness corr %#x | gamma %u bytes\n",
	    why, sweet_cm, sweet_cm_trace, sweet_cm_st.on ? "on" : (sweet_cm_st.touched ? "off" : "untouched"), t,
	    sweet_cm_st.swap, sweet_cm_st.neg, sweet_cm_st.testName ? sweet_cm_st.testName : "off", sweet_cm_st.nAccepted,
	    sweet_cm_st.nRefused, sweet_cm_st.have ? "" : " (none yet)", sweet_cm_st.nCommits, sweet_cm_st.nMerged,
	    sweet_cm_st.nLone, sweet_cm_st.nNegClamped, sweet_cm_st.bc, sweet_cm_st.gammaSize);
}

/* sel 55 (externalMethod, no lock held): guard, store, apply. The status for the trace line. */
static const char *
sweet_cm_set_matrix(AppleCLCD *fb, uint32_t loc, const int64_t m[9])
{
	if (loc != 9) {
		return "ignored (location is not 9)";
	}
	int32_t c[9];
	for (uint32_t i = 0; i < 9; i++) {
		c[i] = sweet_cm_to_pcc(m[i]);
	}
	const char *why = sweet_cm_guard(c);
	IOLockLock(fb->fLock);
	if (why != NULL) {
		sweet_cm_st.nRefused++;
		IOLockUnlock(fb->fLock);
		if ((sweet_cm || sweet_cm_trace) && sweet_cm_tr_take()) {
			char t[240];
			sweet_cm_fmt9(t, sizeof(t), m, 32);
			IOLog("SWEET CM: SetMatrix refused (%s), the previous one stays: [%s]\n", why, t);
		}
		return why;
	}
	bool change = !sweet_cm_st.have || memcmp(sweet_cm_st.m, m, sizeof(sweet_cm_st.m)) != 0;
	memcpy(sweet_cm_st.m, m, sizeof(sweet_cm_st.m));
	sweet_cm_st.have = true;
	sweet_cm_st.nAccepted++;
	if (change && (sweet_cm & 1) && sweet_cm_st.testName == NULL) {
		sweet_cm_kick_locked(fb);
	}
	IOLockUnlock(fb->fLock);
	return (sweet_cm & 1) ? "taken" : "stored (kern.sweet_cm 0)";
}

/* sel 54 with kern.sweet_cm & 1: the stored matrix, identity before one / for another location */
static void
sweet_cm_get_matrix(AppleCLCD *fb, uint32_t loc, int64_t m[9], const char **what)
{
	IOLockLock(fb->fLock);
	if (loc == 9 && sweet_cm_st.have) {
		memcpy(m, sweet_cm_st.m, sizeof(sweet_cm_st.m));
		*what = "the stored matrix";
	} else {
		for (uint32_t i = 0; i < 9; i++) {
			m[i] = (i % 4 == 0) ? (1LL << 32) : 0;
		}
		*what = "identity";
	}
	IOLockUnlock(fb->fLock);
}

/* kern.sweet_cm_trace & 1, after the selector ran (outputs filled in) */
static void
sweet_cm_trace_sel(uint32_t selector, IOExternalMethodArguments *args, IOReturn ret, const char *note)
{
	char name[32];
	switch (selector) {
	case 17: case 19: case 27: case 50: case 51: case 54: case 55: case 57: case 68: case 69: case 84:
		break;
	default:
		return;
	}
	const uint8_t *in = args->structureInputDescriptor == NULL ? (const uint8_t *)args->structureInput : NULL;
	uint32_t inSize = args->structureInputSize;
	if (selector == 55 && in != NULL && inSize >= 72) {
		int64_t m[9];
		uint32_t loc = args->scalarInputCount ? (uint32_t)args->scalarInput[0] : 0xffffffffu;
		memcpy(m, in, sizeof(m));
		if (sweet_cm_st.seenAny && loc == sweet_cm_st.seenLoc && memcmp(m, sweet_cm_st.seen, sizeof(m)) == 0) {
			return;         /* each new matrix only */
		}
		memcpy(sweet_cm_st.seen, m, sizeof(m));
		sweet_cm_st.seenLoc = loc;
		sweet_cm_st.seenAny = true;
		if (!sweet_cm_tr_take()) {
			return;
		}
		char t[240];
		sweet_cm_fmt9(t, sizeof(t), m, 32);
		proc_selfname(name, sizeof(name));
		IOLog("SWEET CM: %s SetMatrix loc %u [%s] -> 0x%x %s\n", name, loc, t, ret, note ? note : "");
		return;
	}
	if (!sweet_cm_tr_take()) {
		return;
	}
	proc_selfname(name, sizeof(name));
	if ((selector == 17 && in != NULL) || selector == 27) {
		const uint8_t *tb = selector == 17 ? in : (args->structureOutputDescriptor == NULL ?
		    (const uint8_t *)args->structureOutput : NULL);
		uint32_t sz = selector == 17 ? inSize : args->structureOutputSize, sum = 0, e[9] = { 0 };
		if (tb != NULL) {
			for (uint32_t i = 0; i + 4 <= sz; i += 4) {
				uint32_t w;
				memcpy(&w, tb + i, 4);
				sum = (sum << 1 | sum >> 31) ^ w;
			}
			for (uint32_t ch = 0; ch < 3; ch++) {
				static const uint32_t at[3] = { 0, 128, 256 };
				for (uint32_t k = 0; k < 3; k++) {
					uint32_t off = (ch * 257 + at[k]) * 4;
					if (off + 4 <= sz) {
						memcpy(&e[ch * 3 + k], tb + off, 4);
					}
				}
			}
		}
		IOLog("SWEET CM: %s %s %u bytes, checksum %08x, r[0,128,256] %x %x %x g %x %x %x b %x %x %x -> 0x%x %s\n", name,
		    selector == 17 ? "SetGammaTable" : "GetGammaTable out", sz, sum, e[0], e[1], e[2], e[3], e[4], e[5], e[6],
		    e[7], e[8], ret, note ? note : "");
		return;
	}
	if (selector == 50 && args->scalarInputCount >= 1) {
		char d[24];
		sweet_cm_dec(d, sizeof(d), (int64_t)(uint32_t)args->scalarInput[0], 16);
		IOLog("SWEET CM: %s SetBrightnessCorrection %#llx (%s) -> 0x%x (stored only)\n", name, args->scalarInput[0], d, ret);
		return;
	}
	if (selector == 54) {
		char t[240] = "";
		if (args->structureOutputDescriptor == NULL && args->structureOutput != NULL && args->structureOutputSize >= 72) {
			int64_t m[9];
			memcpy(m, args->structureOutput, sizeof(m));
			sweet_cm_fmt9(t, sizeof(t), m, 32);
		}
		IOLog("SWEET CM: %s GetMatrix loc %llu out %u: [%s] -> 0x%x %s\n", name,
		    args->scalarInputCount ? args->scalarInput[0] : 0ULL, args->structureOutputSize, t, ret, note ? note : "");
		return;
	}
	uint64_t w = 0;
	if (in != NULL && inSize > 0) {
		memcpy(&w, in, inSize < 8 ? inSize : 8);
	}
	IOLog("SWEET CM: %s sel %u in %u [%#llx %#llx] struct %u [%#llx] out %u/%u [%#llx] -> 0x%x\n", name, selector,
	    args->scalarInputCount, args->scalarInputCount ? args->scalarInput[0] : 0ULL,
	    args->scalarInputCount > 1 ? args->scalarInput[1] : 0ULL, inSize, w, args->scalarOutputCount,
	    args->structureOutputSize, args->scalarOutputCount ? args->scalarOutput[0] : 0ULL, ret);
}

/* From the sysctl handlers (bsd/dev/sweet_gpu.c, no lock held): 1 kern.sweet_cm changed, 2 dump. */
void
sweet_cm_ctl(uint32_t what)
{
	AppleCLCD *fb = sweet_fb_instance;
	if (what == 2) {
		sweet_cm_dump("kern.sweet_cm_trace");
		return;
	}
	if (fb == NULL) {
		return;
	}
	IOLockLock(fb->fLock);
	sweet_cm_kick_locked(fb);
	IOLockUnlock(fb->fLock);
	sweet_cm_state("kern.sweet_cm");
}

/* p cm ... (fbCmd, no lock held) */
static void
sweet_cm_cmd(AppleCLCD *fb, const char *q, const char *end)
{
	static const struct { const char *name; int32_t c[9]; } tests[] = {
		{ "r",    { SWEET_CM_ONE, 0, 0, 0, 0, 0, 0, 0, 0 } },
		{ "g",    { 0, 0, 0, 0, SWEET_CM_ONE, 0, 0, 0, 0 } },
		{ "b",    { 0, 0, 0, 0, 0, 0, 0, 0, SWEET_CM_ONE } },
		{ "warm", { SWEET_CM_ONE, 0, 0, 0, 0x63d7, 0, 0, 0, 0x4666 } },        /* 1, 0.78, 0.55 */
		{ "id",   { SWEET_CM_ONE, 0, 0, 0, SWEET_CM_ONE, 0, 0, 0, SWEET_CM_ONE } },
		{ "rg",   { 0, SWEET_CM_ONE, 0, 0, SWEET_CM_ONE, 0, 0, 0, SWEET_CM_ONE } },
		{ "neg",  { SWEET_CM_ONE, -0x4000, 0, 0, SWEET_CM_ONE, 0, 0, 0, SWEET_CM_ONE } },
	};
	while (q < end && *q == ' ') {
		q++;
	}
	const char *w = q;
	while (q < end && *q != ' ') {
		q++;
	}
	size_t wl = (size_t)(q - w);
	while (q < end && *q == ' ') {
		q++;
	}
	const char *a = q;
	while (q < end && *q != ' ') {
		q++;
	}
	size_t al = (size_t)(q - a);
	if (wl == 4 && !strncmp(w, "dump", 4)) {
		sweet_cm_dump("p cm dump");
		return;
	}
	if (wl == 0) {
		sweet_cm_state("p cm");
		return;
	}
	IOLockLock(fb->fLock);
	if (wl == 4 && !strncmp(w, "test", 4)) {
		if (al == 3 && !strncmp(a, "off", 3)) {
			sweet_cm_st.testName = NULL;
		} else {
			uint32_t i;
			for (i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
				if (strlen(tests[i].name) == al && !strncmp(tests[i].name, a, al)) {
					break;
				}
			}
			if (i == sizeof(tests) / sizeof(tests[0])) {
				IOLockUnlock(fb->fLock);
				IOLog("SWEET CM: p cm test r|g|b|warm|id|rg|neg|off\n");
				return;
			}
			const char *why = sweet_cm_guard(tests[i].c);
			if (why != NULL) {
				IOLockUnlock(fb->fLock);
				IOLog("SWEET CM: test %s refused by the guard (%s)\n", tests[i].name, why);
				return;
			}
			memcpy(sweet_cm_st.test, tests[i].c, sizeof(sweet_cm_st.test));
			sweet_cm_st.testName = tests[i].name;
		}
	} else if (wl == 4 && !strncmp(w, "swap", 4)) {
		sweet_cm_st.swap = al ? *a == '1' : !sweet_cm_st.swap;
	} else if (wl == 3 && !strncmp(w, "neg", 3)) {
		sweet_cm_st.neg = (al && *a >= '0' && *a <= '2') ? (uint32_t)(*a - '0') : 0;
	} else {
		IOLockUnlock(fb->fLock);
		IOLog("SWEET CM: p cm [dump | test r|g|b|warm|id|rg|neg|off | swap [0|1] | neg 0|1|2]\n");
		return;
	}
	sweet_cm_kick_locked(fb);
	IOLockUnlock(fb->fLock);
	sweet_cm_state("p cm");
}

/*
 * 0989: the latched-frame word (gate 2). Only goes up: the frame on screen, or, to release every wait armed so far
 * (gate change, scanout off, leaving the direct geometry, a wait past 50 ms), the newest reference given out.
 */
static void
sweet_scan_word_locked(uint32_t v)
{
	if ((int32_t)(v - sweet_scan.word) > 0) {
		sweet_scan.word = v;
		sweet_gpu_scan_word(v);
	}
}

static void
sweet_scan_release_locked(void)
{
	if ((int32_t)(sweet_scan.armedRef - sweet_scan.word) > 0) {
		sweet_scan.stGpuRelease++;
	}
	sweet_scan_word_locked(sweet_scan.armedRef);
	sweet_scan_word_locked((uint32_t)sweet_scan.shownSeq);
}

static bool
sweet_scan_live(void)
{
	return sweet_scan.on;
}

static bool
sweet_mdp_lock_ready(void)
{
	if (sweet_mdp.lock == NULL) {
		IOLock *l = IOLockAlloc();
		if (l != NULL && !OSCompareAndSwapPtr(NULL, l, (void * volatile *)&sweet_mdp.lock)) {
			IOLockFree(l);
		}
	}
	return sweet_mdp.lock != NULL;
}

static void
sweet_scan_hold(SweetSurface *s)
{
	s->retain();
	OSIncrementAtomic(&s->displayUse);
	sweet_surface_publish_use(s);   /* 0983: in use for CA's swap chain */
}

static void
sweet_scan_drop(SweetSurface **sp)
{
	if (*sp != NULL) {
		OSDecrementAtomic(&(*sp)->displayUse);
		sweet_surface_publish_use(*sp);
		(*sp)->release();
		*sp = NULL;
	}
}

static void
sweet_scan_aux_clear(sweet_scan_aux *aux)
{
	bzero(aux, sizeof(*aux));
	for (uint32_t i = 0; i < SWEET_SCAN_MAX_LAYERS; i++) {
		aux->ly[i].mmuSlot = -1;
	}
}

static void
sweet_scan_drop_frame(SweetSurface **sp, sweet_scan_aux *aux)
{
	sweet_scan_drop(sp);
	if (aux != NULL && aux->nl != 0) {
		for (uint32_t i = 0; i < SWEET_SCAN_MAX_LAYERS; i++) {
			if (aux->ly[i].s != NULL) {
				sweet_scan_drop(&aux->ly[i].s);
			}
			if (aux->ly[i].mmuSlot >= 0) {
				sweet_mdpmmu_release(aux->ly[i].mmuSlot);
			}
		}
		sweet_scan_aux_clear(aux);
	}
}

/* With fLock: everything the display holds goes back. */
static void
sweet_scan_drop_all_locked(void)
{
	sweet_scan_drop_frame(&sweet_scan.next, &sweet_scan.nextAux);
	sweet_scan_drop_frame(&sweet_scan.flipping, &sweet_scan.flipAux);
	sweet_scan_drop_frame(&sweet_scan.shown, &sweet_scan.shownAux);
	while (sweet_scan.laterN > 0) {
		uint32_t i = --sweet_scan.laterN;
		sweet_scan_drop_frame(&sweet_scan.later[i].s, &sweet_scan.later[i].aux);
	}
}

/*
 * 0991: with gate 2 no frame may be dropped: the GPU work of frame K+1 sits in the ring behind a CP wait for frame K
 * on screen, so a K replaced by K+1 before its flip was never shown and K+1 never drew (r40a: 221 of 1302 CP waits
 * ran to the 50 ms release). Frames that come while one is waiting go into a queue of 3 and are flipped in order.
 */
static void
sweet_scan_pop_locked(void)
{
	if (sweet_scan.next != NULL || sweet_scan.laterN == 0) {
		return;
	}
	sweet_scan.next = sweet_scan.later[0].s;
	sweet_scan.nextAux = sweet_scan.later[0].aux;
	sweet_scan.nextFence = sweet_scan.later[0].fence;
	sweet_scan.nextSwap = sweet_scan.later[0].swap;
	sweet_scan.nextSeq = sweet_scan.later[0].seq;
	sweet_scan.nextAbs = sweet_scan.later[0].abs;
	sweet_scan.laterN--;
	for (uint32_t i = 0; i < sweet_scan.laterN; i++) {
		sweet_scan.later[i] = sweet_scan.later[i + 1];
	}
	sweet_scan.later[sweet_scan.laterN].s = NULL;
	sweet_scan_aux_clear(&sweet_scan.later[sweet_scan.laterN].aux);
}

extern "C" int sweet_gpu_pool_alloc(uint64_t bytes, uint64_t *pa);

#define SWEET_HW_CORNERS_CAP    (2u * 1024u * 1024u)    /* reusable 2 MB WC block below 4 GB for 2x(W x ext) strips */
static struct {
	IOMemoryMap *map;
	uint32_t     pa;
	uint32_t     w, h, ext, radius, stride, bot_off;
	bool         ready, failed;
} sweet_hw_corners;

/*
 * DSP-09 A: build premultiplied-alpha black corner matte strips (top + bottom, each fw x ext BGRA8888)
 * in a reusable GPU-pool WC buffer below 4 GB (identity-mapped in MDP SMMU CB2). Must be called without fLock.
 */
static bool
sweet_hw_corners_build(AppleCLCD *fb, uint32_t fw, uint32_t fh)
{
	if (fb == NULL || fb->fCornerRadius == 0 || fb->fWidth == 0 || fw < 64 || fh < 128) {
		sweet_hw_corners.ready = false;
		return false;
	}
	uint32_t r_mix = (uint32_t)(((uint64_t)fb->fCornerRadius * fw + fb->fWidth / 2u) / fb->fWidth);
	if (r_mix > SWEET_DISPLAY_CORNER_MAX) {
		r_mix = SWEET_DISPLAY_CORNER_MAX;
	}
	uint32_t ext = sweet_display_corner_extent(r_mix);
	uint32_t stride = (fw * 4u + 63u) & ~63u;
	uint64_t need = (uint64_t)stride * ext * 2u;
	if (ext == 0 || 2u * ext >= fw || 2u * ext + 32u >= fh || need > SWEET_HW_CORNERS_CAP) {
		sweet_hw_corners.ready = false;
		IOLog("SWEET SCANOUT: hw-corners geometry refused (%ux%u r=%u ext=%u need=%llu)\n", fw, fh, r_mix, ext, need);
		return false;
	}
	if (sweet_hw_corners.ready && sweet_hw_corners.w == fw && sweet_hw_corners.h == fh &&
	    sweet_hw_corners.radius == r_mix && sweet_hw_corners.ext == ext) {
		return true;
	}
	if (sweet_hw_corners.map == NULL) {
		if (sweet_hw_corners.failed) {
			return false;
		}
		uint64_t pa = 0;
		if (sweet_gpu_pool_alloc(SWEET_HW_CORNERS_CAP, &pa) != 0 || pa < 0x80000000ULL ||
		    pa + SWEET_HW_CORNERS_CAP > 0x100000000ULL) {
			sweet_hw_corners.failed = true;
			IOLog("SWEET SCANOUT: hw-corners pool alloc failed (pa %#llx)\n", pa);
			return false;
		}
		IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(pa, SWEET_HW_CORNERS_CAP, kIODirectionInOut);
		IOMemoryMap *map = md != NULL ? md->map(kIOMapWriteCombineCache) : NULL;
		OSSafeReleaseNULL(md);
		if (map == NULL) {
			sweet_hw_corners.failed = true;
			IOLog("SWEET SCANOUT: hw-corners map failed (pa %#llx)\n", pa);
			return false;
		}
		sweet_hw_corners.map = map;
		sweet_hw_corners.pa = (uint32_t)pa;
	}
	uint8_t *cov = (uint8_t *)IOMalloc((vm_size_t)ext);
	if (cov == NULL) {
		return false;
	}
	uint8_t *base = (uint8_t *)sweet_hw_corners.map->getVirtualAddress();
	uint32_t bot_off = stride * ext;
	sweet_hw_corners.ready = false;
	__asm__ volatile ("dsb sy" ::: "memory");
	bzero(base, (size_t)need);
	uint32_t seg = 0;
	for (uint32_t cy = 0; cy < ext; cy++) {
		sweet_display_corner_row(r_mix, ext, cy, &seg, cov);
		volatile uint32_t *trow = (volatile uint32_t *)(base + (size_t)cy * stride);
		volatile uint32_t *brow = (volatile uint32_t *)(base + bot_off + (size_t)(ext - 1u - cy) * stride);
		for (uint32_t cx = 0; cx < ext; cx++) {
			uint32_t c = cov[cx];
			if (c == 255u) {
				break;
			}
			uint32_t px = (255u - c) << 24; /* premultiplied black: R=G=B=0, A=1-cov */
			trow[cx] = px;
			trow[fw - 1u - cx] = px;
			brow[cx] = px;
			brow[fw - 1u - cx] = px;
		}
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	IOFree(cov, (vm_size_t)ext);
	sweet_hw_corners.w = fw;
	sweet_hw_corners.h = fh;
	sweet_hw_corners.ext = ext;
	sweet_hw_corners.radius = r_mix;
	sweet_hw_corners.stride = stride;
	sweet_hw_corners.bot_off = bot_off;
	sweet_mdp.hw_corners_staged = false;
	__asm__ volatile ("dsb sy" ::: "memory");
	sweet_hw_corners.ready = true;
	IOLog("SWEET SCANOUT: hw-corners ready (%ux%u r=%u ext=%u stride=%u pa=%#x %llu KB)\n",
	    fw, fh, r_mix, ext, stride, sweet_hw_corners.pa, need >> 10);
	return true;
}

static inline bool
sweet_hw_corners_can_stage(AppleCLCD *fb, const sweet_scan_aux *aux)
{
	if (!sweet_scan.corners || aux == NULL || aux->nl < 1 || aux->nl > 2 || !sweet_hw_corners.ready) {
		return false;
	}
	uint32_t fw = sweet_mdp_ds_mode ? (fb->fLogicalW ? fb->fLogicalW : SWEET_FB_LOGICAL_W) : fb->fWidth;
	uint32_t fh = sweet_mdp_ds_mode ? (fb->fLogicalH ? fb->fLogicalH : SWEET_FB_LOGICAL_H) : fb->fHeight;
	if (sweet_hw_corners.w != fw || sweet_hw_corners.h != fh) {
		return false;
	}
	for (uint32_t i = 0; i < aux->nl; i++) {
		if (aux->pipe[i] == MDP_PIPE_DMA2) {
			return false;
		}
	}
	return true;
}

/*
 * DSP-10: SM7250 DPU 6.2 PP0/PP1 10-bit -> 8-bit ordered Bayer spatial dither before 8-bpc DSC0/DSC1.
 * Pixel 5 S6E3HC2 panel DT (dsi-panel-s6e3hc2-dsc-1080p-cmd.dtsi) is 8-bpc / 8-bpp DSC 1.1 only;
 * PP_DITHER (sde_hw_pingpong.c v1.0, dither_depth_map[8] = 3 -> 0xff) dithers 10-bit P010/LM/DSPP/DS
 * output into 8-bpc DSC without banding. Only called while MDP clocks are on.
 */
static void
sweet_mdp_pp_dither_apply(bool enable)
{
	int32_t want = enable ? 1 : 0;
	if (sweet_mdp_dither_applied == want) {
		return;
	}
	static const uint32_t bayer4x4[4] = { 0x5d7fu, 0x91b3u, 0x6e4cu, 0xa280u };
	for (uint32_t n = 0; n < 2; n++) {
		uint32_t b = MDP_PP_DITHER(n);
		if (enable) {
			sweet_mdp_wr(b + PP_DITHER_BITDEPTH, 0xffu); /* 8-bit c0..c3 (dither_depth_map[8]=3), spatial */
			for (uint32_t i = 0; i < 4; i++) {
				sweet_mdp_wr(b + PP_DITHER_MATRIX0 + 4u * i, bayer4x4[i]);
			}
			sweet_mdp_wr(b + PP_DITHER_EN, 1u);
		} else {
			sweet_mdp_wr(b + PP_DITHER_EN, 0u);
		}
	}
	sweet_mdp_dither_applied = want;
}

/* Program 1..3 Source Split layers onto their assigned pipes (+ optional DMA2 SmartDMA corners) and return the CTL0 flush mask. */
static uint32_t
sweet_mdp_stage_layers(AppleCLCD *fb, SweetSurface *s, const sweet_scan_aux *aux, uint32_t *dma_cnt, uint32_t *vig_cnt)
{
	uint32_t nl = aux->nl;
	uint32_t ctl0 = 0x01000000u, ctl1 = 0x01000000u;
	uint32_t ext2_0 = 0u, ext2_1 = 0u, fmask = 0u;
	uint32_t ndma = 0u, nvig = 0u;
	for (uint32_t i = 0; i < nl; i++) {
		sweet_scan_ly li = aux->ly[i];
		if (i + 1 == nl) {
			li.s = s;
		}
		uint32_t pi = aux->pipe[i];
		sweet_mdp_pipe_cfg(pi, &li, i > 0);
		uint32_t st = 2u + i;   /* STAGE_0 = 2, STAGE_1 = 3, STAGE_2 = 4 */
		if (li.dx < sweet_mdp_lm_half) {
			ctl0 |= sweet_mdp_ctl_stage_bits(pi, st);
			ext2_0 |= sweet_mdp_ctl_ext2_bits(pi, st);
		}
		if (li.dx + li.dw > sweet_mdp_lm_half) {
			ctl1 |= sweet_mdp_ctl_stage_bits(pi, st);
			ext2_1 |= sweet_mdp_ctl_ext2_bits(pi, st);
		}
		fmask |= sweet_mdp_pipe_flush(pi);
		if (pi >= MDP_PIPE_DMA0) {
			ndma++;
		} else {
			nvig++;
		}
	}
	uint32_t stage_mode = nl;
	bool hw_c = sweet_hw_corners_can_stage(fb, aux);
	if (hw_c) {
		uint32_t b = MDP_DMA(2);
		if (!sweet_mdp.hw_corners_staged) {
			sweet_mdp_dma_init(2);
			sweet_mdp.dma_used = true;
			uint32_t cw = sweet_hw_corners.w, ch = sweet_hw_corners.h, ce = sweet_hw_corners.ext;
			uint32_t csz = (ce << 16) | cw;
			uint32_t fmt = (sweet_mdp.uold[0][2] & ~(3u << 30)) | (1u << 8); /* linear BGRA + SRCC3_EN */
			uint32_t unp = sweet_mdp.uold[0][3];
			uint32_t op = sweet_mdp.uold[0][4] & ~1u;
			sweet_mdp_wr(b + SSPP_YSTRIDE0, (sweet_hw_corners.stride << 16) | sweet_hw_corners.stride);
			sweet_mdp_wr(b + SSPP_YSTRIDE1, 0);
			sweet_mdp_wr(b + SSPP_SRC0, sweet_hw_corners.pa);
			sweet_mdp_wr(b + SSPP_SRC1, sweet_hw_corners.pa + sweet_hw_corners.bot_off);
			sweet_mdp_wr(b + SSPP_SRC2, 0);
			sweet_mdp_wr(b + SSPP_SRC3, 0);
			sweet_mdp_wr(b + SSPP_SRC_IMG, csz);
			sweet_mdp_wr(b + SSPP_SRC_XY, 0);
			sweet_mdp_wr(b + SSPP_SRC_SIZE, csz);
			sweet_mdp_wr(b + SSPP_OUT_XY, 0);
			sweet_mdp_wr(b + SSPP_OUT_SIZE, csz);
			sweet_mdp_wr(b + SSPP_FORMAT, fmt);
			sweet_mdp_wr(b + SSPP_UNPACK, unp);
			sweet_mdp_wr(b + SSPP_OP_MODE, op);
			sweet_mdp_wr(b + SSPP_UBWC_STATIC, sweet_mdp.uold[0][5]);
			sweet_mdp_wr(b + SSPP_FETCH_CONFIG, sweet_mdp.uold[0][6]);
			for (uint32_t c = 0; c < 3; c++) {
				sweet_mdp_wr(b + SSPP_PE(c, 0), 0);
				sweet_mdp_wr(b + SSPP_PE(c, 1), 0);
				sweet_mdp_wr(b + SSPP_PE(c, 2), csz);
			}
			sweet_mdp_wr(b + SSPP_SRC_XY_REC1, 0);
			sweet_mdp_wr(b + SSPP_SRC_SIZE_REC1, csz);
			sweet_mdp_wr(b + SSPP_OUT_XY_REC1, (ch - ce) << 16);
			sweet_mdp_wr(b + SSPP_OUT_SIZE_REC1, csz);
			sweet_mdp_wr(b + SSPP_FORMAT_REC1, fmt);
			sweet_mdp_wr(b + SSPP_UNPACK_REC1, unp);
			sweet_mdp_wr(b + SSPP_OP_MODE_REC1, op);
			sweet_mdp_wr(b + SSPP_MULTIRECT_OPMODE, 0x7u); /* RECT_0 | RECT_1 | TIME_MX */
			sweet_mdp.pipe_ubwc[MDP_PIPE_DMA2] = false;
			sweet_mdp.pipe_cfg[MDP_PIPE_DMA2].valid = false;
			sweet_mdp.hw_corners_staged = true;
			fmask |= MDP_FLUSH_DMA2;
		}
		uint32_t st0 = 2u + nl;
		uint32_t st1 = 3u + nl;
		uint32_t cbits = sweet_mdp_ctl_ext2_bits(MDP_PIPE_DMA2, st0) |
		    sweet_mdp_ctl_ext2_rec1_bits(MDP_PIPE_DMA2, st1);
		ext2_0 |= cbits;
		ext2_1 |= cbits;
		stage_mode = nl + 2u; /* 3 for 1-layer, 4 for 2-layer */
		sweet_scan.stHwCorners++;
	} else if (sweet_mdp.hw_corners_staged) {
		sweet_mdp_wr(MDP_DMA(2) + SSPP_MULTIRECT_OPMODE, 0);
		sweet_mdp.hw_corners_staged = false;
		fmask |= MDP_FLUSH_DMA2;
	}
	fmask |= sweet_mdp_ssplit_stage(stage_mode, ctl0, ctl1, ext2_0, ext2_1);
	bool has_p010 = false;
	for (uint32_t i = 0; i < nl; i++) {
		if (aux->pipe[i] < MDP_PIPE_DMA0) {
			if (aux->ly[i].isYuv) {
				sweet_scan.stVigYuv++;
				if (aux->ly[i].isP010) {
					sweet_scan.stVigP010++;
					has_p010 = true;
				}
			} else if (aux->ly[i].isW30r) {
				sweet_scan.stVigP010++;
				has_p010 = true;
				if (aux->ly[i].s != NULL && __atomic_load_n(&aux->ly[i].s->edrLayer, __ATOMIC_ACQUIRE) == 1) {
					sweet_edr_seen(mach_absolute_time());   /* GPU-23: CoreAnimation's HDR output on a VIG pipe */
				}
				if (aux->ly[i].sw != aux->ly[i].dw || aux->ly[i].sh != aux->ly[i].dh) {
					sweet_scan.stVigScale++;
				}
			} else if (aux->ly[i].sw != aux->ly[i].dw || aux->ly[i].sh != aux->ly[i].dh) {
				sweet_scan.stVigScale++;
			}
		}
	}
	if (sweet_mdp_dither_mode == 1) {
		sweet_mdp_pp_dither_apply(true);
	} else if (sweet_mdp_dither_mode == 2) {
		sweet_mdp_pp_dither_apply(has_p010);
	} else {
		sweet_mdp_pp_dither_apply(false);
	}
	if (dma_cnt != NULL) {
		*dma_cnt = ndma;
	}
	if (vig_cnt != NULL) {
		*vig_cnt = nvig;
	}
	return fmask;
}

static inline void
sweet_scan_count_ssplit_locked(uint32_t nl, uint32_t ndma, uint32_t nvig)
{
	if (nl == 3) {
		sweet_scan.stLayers3++;
		if (ndma == 3) {
			sweet_scan.stDma3++;
		} else if (ndma > 0 && nvig > 0) {
			sweet_scan.stDmaMix++;
		}
	} else if (nl == 2) {
		sweet_scan.stLayers2++;
		if (ndma == 2) {
			sweet_scan.stDma2++;
		} else if (ndma > 0 && nvig > 0) {
			sweet_scan.stDmaMix++;
		}
	} else if (nl == 1) {
		sweet_scan.stSsplit1++;
		if (ndma == 1) {
			sweet_scan.stDma1++;
		}
	}
}

/* The pipes into the direct geometry, showing surface s (and aux if Source Split / 1..3 layers; fence has landed). Without fLock. */
static bool
sweet_scan_enter(AppleCLCD *fb, SweetSurface *s, const sweet_scan_aux *aux)
{
	if (!sweet_mdp_lock_ready()) {
		return false;
	}
	IOLockLock(sweet_mdp.lock);
	bool ok = sweet_mdp_take(fb, "scanout");
	if (ok) {
		sweet_mdp.scan = true;
		uint32_t mode = (aux != NULL && aux->nl >= 1 && aux->nl <= SWEET_SCAN_MAX_LAYERS) ? aux->nl : 0u;
		if (mode >= 1) {
			uint32_t ndma = 0, nvig = 0;
			uint32_t f = sweet_mdp_stage_layers(fb, s, aux, &ndma, &nvig);
			sweet_mdp_flush(mode == 3 ? "scanout ssplit3" : mode == 2 ? "scanout ssplit2" : "scanout ssplit1", f);
			IOLockLock(fb->fLock);
			sweet_scan.geom = true;
			sweet_scan.stride = s->bytesPerRow;
			sweet_scan.stEnter++;
			sweet_scan_count_ssplit_locked(mode, ndma, nvig);
			IOLockUnlock(fb->fLock);
		} else if (!sweet_mdp_scale_regs((uint32_t)s->scanPA, s->bytesPerRow, true, s->width, s->height)) {
			sweet_mdp_restore_locked(fb, "scanout geometry refused");
			ok = false;
		} else {
			if (s->ubwcLive) {
				sweet_mdp_scan_addr(s);         /* 1111: the compressed planes and format */
			}
			sweet_mdp_flush("scanout on");
			IOLockLock(fb->fLock);
			sweet_scan.geom = true;
			sweet_scan.stride = s->bytesPerRow;
			sweet_scan.stEnter++;
			IOLockUnlock(fb->fLock);
		}
	}
	IOLockUnlock(sweet_mdp.lock);
	return ok;
}

/* The pipes back to the panel buffer (presents resume). Without fLock. */
static void
sweet_scan_leave(AppleCLCD *fb, const char *why)
{
	if (!sweet_mdp_lock_ready()) {
		return;
	}
	IOLockLock(sweet_mdp.lock);
	IOLockLock(fb->fLock);
	bool was = sweet_scan.geom;
	sweet_scan.geom = false;
	sweet_scan_drop_all_locked();
	sweet_scan_release_locked();    /* 0989: no CP wait outlives the direct geometry */
	if (was) {
		sweet_scan.stLeave++;
	}
	IOLockWakeup(fb->fLock, &sweet_scan.shownSeq, false);
	IOLockUnlock(fb->fLock);
	if (was && sweet_mdp.active && sweet_mdp.scan) {
		sweet_mdp_restore_locked(fb, why);      /* fDirty: the latest frame the normal way */
	}
	IOLockUnlock(sweet_mdp.lock);
	if (sweet_mdpmmu_active()) {
		sweet_mdpmmu_reap(true);                /* DSP-01: unpin idle SMMU slots when leaving direct scanout */
	}
}

static bool
sweet_hw_corners_enable_boot(AppleCLCD *fb)
{
	uint32_t fw = sweet_mdp_ds_mode ? fb->fLogicalW : fb->fWidth;
	uint32_t fh = sweet_mdp_ds_mode ? fb->fLogicalH : fb->fHeight;
	if (!sweet_hw_corners_build(fb, fw, fh)) {
		return false;
	}
	sweet_scan.corners = true;
	return true;
}

/*
 * DSP-09 C: dynamically change the logical canvas size (320pt 960x2080, 360pt 1080x2340 1:1 bypass,
 * 375pt 1125x2436 standard, 390pt 1170x2532 more-space, or custom WxH within DS0/DS1 QSEED3LITE limits).
 * Updates /arm-io/disp0 canvas-width/height, DS0/DS1 mode & symmetric lm_half, IOMFB properties, and
 * DMA2 hardware corners. Caller/userland restarts backboardd (as iOS Display Zoom does) to adopt new bounds.
 */
bool
AppleCLCD::applyCanvasSize(uint32_t w, uint32_t h, const char *who)
{
	if (fWidth == 0 || fHeight == 0 || w < 720u || w > 1440u || h < 1560u || h > 3120u) {
		IOLog("SWEET FB: canvas %ux%u refused via %s (bounds 720..1440 x 1560..3120)\n", w, h, who);
		return false;
	}
	if (w == fLogicalW && h == fLogicalH) {
		IOLog("SWEET FB: canvas already %ux%u (%u ppi, ds=%u lm_half=%u) via %s\n",
		    fLogicalW, fLogicalH, fDotPitch, sweet_mdp_ds_mode, sweet_mdp_lm_half, who);
		return true;
	}
	/* Exit direct scanout cleanly so DS0/DS1 and LM0/LM1 reset to ABL/DMA0 before changing geometry */
	if (sweet_scan_live()) {
		sweet_scan_leave(this, who);
	}
	IOLockLock(fLock);
	fLogicalW = w;
	fLogicalH = h;
	fDotPitch = (w == 1080u && h == 2340u) ? 476u :
	    (w == SWEET_FB_LOGICAL_W && h == SWEET_FB_LOGICAL_H) ? SWEET_FB_DOT_PITCH :
	    (uint32_t)((476ULL * fWidth + w / 2u) / w);
	fOffX = (int32_t)(fLogicalW - fWidth) / 2;
	fOffY = (int32_t)(fLogicalH - fHeight) / 2;
	if (w == fWidth && h == fHeight) {
		sweet_mdp_ds_mode = 0;
		sweet_mdp_lm_half = fWidth / 2u;
		sweet_mdp_layers |= 8u;
	} else if (fWidth == 1080u && fHeight == 2340u) {
		sweet_mdp_ds_phase = 0;
		sweet_mdp_ds_mode = 1;
		sweet_mdp_lm_half = (w + 1u) >> 1;
		sweet_mdp_layers |= 8u;
	}
	fDirty = true;
	IOLockUnlock(fLock);
	if (fProvider != NULL) {
		OSData *cw = OSData::withBytes(&fLogicalW, sizeof(fLogicalW));
		OSData *ch = OSData::withBytes(&fLogicalH, sizeof(fLogicalH));
		if (cw != NULL) {
			fProvider->setProperty("canvas-width", cw);
			cw->release();
		}
		if (ch != NULL) {
			fProvider->setProperty("canvas-height", ch);
			ch->release();
		}
	}
	publishScalingLimits(true);
	if (sweet_fbx & SWEET_FBX_MODES) {
		publishModes();
	}
	if (sweet_scan.corners) {
		uint32_t fw = sweet_mdp_ds_mode ? fLogicalW : fWidth;
		uint32_t fh = sweet_mdp_ds_mode ? fLogicalH : fHeight;
		(void)sweet_hw_corners_build(this, fw, fh);
	}
	IOLog("SWEET FB: canvas %ux%u (%u ppi, ds=%u lm_half=%u) via %s\n",
	    fLogicalW, fLogicalH, fDotPitch, sweet_mdp_ds_mode, sweet_mdp_lm_half, who);
	return true;
}

static uint32_t sweet_scan_surf_busy_locked(uint32_t id);      /* 1105 */

/* DSP-01: validate one SwapEnd layer and resolve its 32-bit MDP IOVA (scanSlot identity or sweet_mdpmmu). Without fLock. */
static bool
sweet_scan_prep_layer(AppleCLCD *fb, const uint8_t *rec, uint32_t l, SweetSurface *s, sweet_scan_ly *out, const char **why)
{
	bzero(out, sizeof(*out));
	out->mmuSlot = -1;
	if (s == NULL || s == fb->fSurface || s->memory == NULL) {
		*why = "no surface/memory";
		return false;
	}
	bool isYuv = false, isP010 = false, isW30r = false, yuvFull = false;
	uint8_t yuvStd = 1u;
	uint32_t yOff = 0, uvOff = 0, yStride = 0, uvStride = 0;
	if ((sweet_mdp_layers & 32u) && sweet_is_yuv420_fmt(s->pixelFormat)) {
		if (s->planeCount < 2 || s->ubwcLive != 0 || s->width < 2 || s->height < 2) {
			*why = "yuv layout";
			return false;
		}
		isP010 = sweet_is_p010_fmt(s->pixelFormat);
		uint32_t minY = isP010 ? s->width * 2u : s->width;
		uint32_t minUv = isP010 ? ((s->width + 1u) & ~1u) * 2u : (s->width & ~1u);
		yOff = s->planes[0].offset;
		yStride = s->planes[0].bytesPerRow;
		uvOff = s->planes[1].offset;
		uvStride = s->planes[1].bytesPerRow;
		uint64_t memLen = s->memory->getLength();
		if (yStride < minY || yStride > 0xffffu || (yStride & 15) ||
		    uvStride < minUv || uvStride > 0xffffu || (uvStride & 15) ||
		    (uint64_t)yOff + (uint64_t)yStride * s->planes[0].height > memLen ||
		    (uint64_t)uvOff + (uint64_t)uvStride * s->planes[1].height > memLen) {
			*why = "yuv pitch/bounds";
			return false;
		}
		isYuv = true;
		sweet_yuv_pick_csc(s, &yuvFull, &yuvStd);
	} else if ((sweet_mdp_layers & 32u) && sweet_is_w30r_fmt(s->pixelFormat)) {
		if (s->ubwcLive != 0 || s->elementWidth != 1 || s->elementHeight != 1 ||
		    (s->bytesPerRow & 15) || s->bytesPerRow < s->width * 4u || s->bytesPerRow > 0xffffu ||
		    s->width == 0 || s->height == 0 ||
		    (uint64_t)s->offset + (uint64_t)s->bytesPerRow * s->height > s->memory->getLength()) {
			*why = "w30r layout/pitch";
			return false;
		}
		isW30r = true;
	} else if (s->pixelFormat != SWEET_FB_FORMAT_BGRA || s->elementWidth != 1 || s->elementHeight != 1 ||
	    (s->bytesPerRow & 63) || s->bytesPerRow > 0xffffu || s->width == 0 || s->height == 0 ||
	    (uint64_t)s->offset + (uint64_t)s->bytesPerRow * s->height > s->memory->getLength()) {
		*why = "format/size/pitch";
		return false;
	}
	uint32_t lw = fb->fLogicalW ? fb->fLogicalW : SWEET_FB_LOGICAL_W;
	uint32_t lh = fb->fLogicalH ? fb->fLogicalH : SWEET_FB_LOGICAL_H;
	/* DSP-04: with the dest scalers the mixers work in canvas pixels (lw x lh); else in panel pixels */
	uint32_t fw = sweet_mdp_ds_mode ? lw : (fb->fWidth ? fb->fWidth : 1080u);
	uint32_t fh = sweet_mdp_ds_mode ? lh : (fb->fHeight ? fb->fHeight : 2340u);
	const uint8_t *a = rec + 0x64 + 16 * l, *b = rec + 0xc4 + 16 * l;
	uint32_t sx = get32(a, 0), sy = get32(a, 4), sw = get32(a, 8), sh = get32(a, 12);
	int32_t dx = (int32_t)get32(b, 0), dy = (int32_t)get32(b, 4);
	uint32_t dw = get32(b, 8), dh = get32(b, 12);
	if (sw == 0 || sh == 0) {
		sx = sy = 0;
		sw = s->width;
		sh = s->height;
	}
	if (dw == 0 || dh == 0) {
		dx = dy = 0;
		dw = lw;
		dh = lh;
	}
	if (isYuv) {
		sx &= ~1u;
		sy &= ~1u;
		sw &= ~1u;
		sh &= ~1u;
		if (sw < 2 || sh < 2) {
			*why = "yuv rect";
			return false;
		}
	}
	if ((uint64_t)sx + sw > s->width || (uint64_t)sy + sh > s->height || dx < 0 || dy < 0 ||
	    (uint64_t)dx + dw > lw || (uint64_t)dy + dh > lh) {
		*why = "rect bounds";
		return false;
	}
	uint32_t pdx = (uint32_t)((uint64_t)dx * fw / lw);
	uint32_t pdy = (uint32_t)((uint64_t)dy * fh / lh);
	uint32_t pdw = (uint32_t)(((uint64_t)dx + dw) * fw / lw) - pdx;
	uint32_t pdh = (uint32_t)(((uint64_t)dy + dh) * fh / lh) - pdy;
	if (fw != lw || fh != lh) {     /* DSP-07 B.5: only compensate VIG panel-scale rounding, not 1:1 DS canvas */
		if (pdx <= 3) {
			pdw += pdx;
			pdx = 0;
		}
		if (pdy <= 3) {
			pdh += pdy;
			pdy = 0;
		}
		if (pdx + pdw < fw && fw - (pdx + pdw) <= 3) {
			pdw = fw - pdx;
		}
		if (pdy + pdh < fh && fh - (pdy + pdh) <= 3) {
			pdh = fh - pdy;
		}
	}
	if (pdw == 0 || pdh == 0 || sw > 2560u || pdw > fw || pdh > fh ||
	    sw > pdw * 4u || sh > pdh * 4u || pdw > sw * 20u || pdh > sh * 20u) {
		*why = "scale/linewidth";
		return false;
	}
	if (s->ubwcLive) {
		if (sx != 0 || sy != 0 || s->ubwcDataPitch == 0 || (s->ubwcDataPitch & 63) || s->ubwcDataPitch > 0xffffu ||
		    s->ubwcMetaPitch == 0 || (s->ubwcMetaPitch & 63) || s->ubwcMetaPitch > 0xffffu ||
		    (uint64_t)s->ubwcData + (uint64_t)s->ubwcDataPitch * ((s->height + 15) & ~15u) > s->memory->getLength()) {
			*why = "ubwc geometry";
			return false;
		}
	}
	out->sx = sx;
	out->sy = sy;
	out->sw = sw;
	out->sh = sh;
	out->dx = pdx;
	out->dy = pdy;
	out->dw = pdw;
	out->dh = pdh;
	out->isYuv = isYuv;
	out->isP010 = isP010;
	out->isW30r = isW30r;
	out->yuvFull = yuvFull;
	out->yuvStd = yuvStd;
	out->yOff = yOff;
	out->uvOff = uvOff;
	out->yStride = yStride;
	out->uvStride = uvStride;
	if (s->scanSlot != 0 && s->scanPA != 0 && s->scanPA < 0x100000000ULL) {
		out->iova = (uint32_t)s->scanPA;
		out->mmuSlot = -1;
	} else {
		uint32_t iova = 0;
		int slot = -1;
		int err = sweet_mdpmmu_acquire(s->id, (uint64_t)(uintptr_t)s->memory, &iova, &slot);
		if (err != 0) {
			*why = "mdpmmu_acquire";
			return false;
		}
		out->iova = iova;
		out->mmuSlot = slot;
	}
	return true;
}

/* SwapEnd (without fLock): true if the frame went direct, false for the normal path. */
static bool
sweet_scan_swap(AppleCLCD *fb, const uint8_t *rec, uint64_t now, uint32_t fence)
{
	uint32_t mask = sweet_swap_mask(rec);
	if (mask == 0) {
		return sweet_scan.geom;         /* changes no layer: the frame on screen stays */
	}
	SweetSurface *s = NULL;
	sweet_scan_aux aux;
	sweet_scan_aux_clear(&aux);
	uint32_t nbits = (uint32_t)__builtin_popcount(mask);
	bool ok = false;
	if (nbits == 1) {
		uint32_t l = (uint32_t)__builtin_ctz(mask);
		uint32_t id = l < SWEET_FB_LAYERS ? get32(rec, 0x54 + 4 * l) : 0;
		s = id != 0 ? sweet_surface_copy(id) : NULL;
		uint32_t lw = fb->fLogicalW ? fb->fLogicalW : SWEET_FB_LOGICAL_W;
		uint32_t lh = fb->fLogicalH ? fb->fLogicalH : SWEET_FB_LOGICAL_H;
		if (s != NULL && s->scanSlot != 0 && s->width == lw && s->height == lh &&
		    (!sweet_scan.geom || sweet_mdp.ssplit_mode != 0 || s->bytesPerRow == sweet_scan.stride)) {
			ok = true;
			if (sweet_mdp_layers & (2u | 8u)) {
				const char *why = NULL;
				if (sweet_scan_prep_layer(fb, rec, l, s, &aux.ly[0], &why)) {
					bool is1to1 = !aux.ly[0].isYuv && !aux.ly[0].isW30r && aux.ly[0].sw == aux.ly[0].dw && aux.ly[0].sh == aux.ly[0].dh;
					if ((sweet_mdp_layers & 8u) && is1to1) {
						aux.nl = 1;
						aux.pipe[0] = MDP_PIPE_DMA0;
					} else if (sweet_mdp_layers & (2u | 32u)) {
						aux.nl = 1;
						aux.pipe[0] = MDP_PIPE_VIG0;
					}
				}
			}
		} else if (s != NULL && (sweet_mdp_layers & 32u)) {
			const char *why = NULL;
			if (sweet_scan_prep_layer(fb, rec, l, s, &aux.ly[0], &why)) {
				bool is1to1 = !aux.ly[0].isYuv && !aux.ly[0].isW30r && aux.ly[0].sw == aux.ly[0].dw && aux.ly[0].sh == aux.ly[0].dh;
				aux.nl = 1;
				aux.pipe[0] = ((sweet_mdp_layers & 8u) && is1to1) ? MDP_PIPE_DMA0 : MDP_PIPE_VIG0;
				ok = true;
			}
		}
	} else if ((nbits == 2 && (sweet_mdp_layers & 1u)) || (nbits == 3 && (sweet_mdp_layers & 16u))) {
		uint32_t lid[SWEET_SCAN_MAX_LAYERS] = { 0, 0, 0 };
		uint32_t sid[SWEET_SCAN_MAX_LAYERS] = { 0, 0, 0 };
		SweetSurface *sv[SWEET_SCAN_MAX_LAYERS] = { NULL, NULL, NULL };
		uint32_t rem = mask;
		for (uint32_t i = 0; i < nbits; i++) {
			lid[i] = (uint32_t)__builtin_ctz(rem);
			rem &= ~(1u << lid[i]);
			sid[i] = lid[i] < SWEET_FB_LAYERS ? get32(rec, 0x54 + 4 * lid[i]) : 0;
			sv[i] = sid[i] != 0 ? sweet_surface_copy(sid[i]) : NULL;
		}
		const char *why = NULL;
		bool all_ok = true;
		for (uint32_t i = 0; i < nbits; i++) {
			if (sv[i] == NULL || !sweet_scan_prep_layer(fb, rec, lid[i], sv[i], &aux.ly[i], &why)) {
				all_ok = false;
				break;
			}
		}
		if (all_ok) {
			if (sweet_mdp_layers & 8u) {
				uint8_t nextDma = MDP_PIPE_DMA0, nextVig = MDP_PIPE_VIG0;
				uint8_t maxVig = MDP_PIPE_VIG0; /* keep VIG1 free for M2Scaler */
				for (uint32_t i = 0; i < nbits; i++) {
					bool is1to1 = !aux.ly[i].isYuv && !aux.ly[i].isW30r && aux.ly[i].sw == aux.ly[i].dw && aux.ly[i].sh == aux.ly[i].dh;
					if (is1to1 && nextDma <= MDP_PIPE_DMA2) {
						aux.pipe[i] = nextDma++;
					} else if (nextVig <= maxVig) {
						aux.pipe[i] = nextVig++;
					} else {
						why = "no pipe";
						all_ok = false;
						break;
					}
				}
			} else if (nbits == 2) {
				aux.pipe[0] = MDP_PIPE_VIG0;
				aux.pipe[1] = MDP_PIPE_VIG1;
			} else {
				why = "3-layer needs dma";
				all_ok = false;
			}
		}
		if (all_ok) {
			aux.nl = nbits;
			for (uint32_t i = 0; i + 1 < nbits; i++) {
				aux.ly[i].s = sv[i];
			}
			s = sv[nbits - 1];
			ok = true;
		} else {
			for (uint32_t i = 0; i < nbits; i++) {
				if (aux.ly[i].mmuSlot >= 0) {
					sweet_mdpmmu_release(aux.ly[i].mmuSlot);
				}
				OSSafeReleaseNULL(sv[i]);
			}
			sweet_scan_aux_clear(&aux);
			IOLockLock(fb->fLock);
			sweet_scan.stLayersFail++;
			IOLockUnlock(fb->fLock);
			static uint32_t flogs;
			if ((sweet_mdp_layers & 4u) && flogs < 16) {
				flogs++;
				IOLog("SWEET SCANOUT: %u-layer fallback (%s) mask %#x ids=%u,%u,%u\n",
				    nbits, why ? why : "null", mask, sid[0], sid[1], sid[2]);
			}
		}
	}
	if (!ok) {
		static uint32_t logs;
		if (logs < 8) {
			logs++;
			IOLog("SWEET SCANOUT: swap %u (layers %#x, surface %u, slot %u): not a scanout surface: the normal path\n",
			    get32(rec, 0x50), mask, s != NULL ? s->id : 0, s != NULL ? s->scanSlot : 0);
		}
		OSSafeReleaseNULL(s);
		SWEET_TRACE(SWT_SCAN_SWAP, get32(rec, 0x50), 0, 4, 0);  /* 0994 */
		IOLockLock(fb->fLock);
		sweet_scan.stNonslot++;
		sweet_scan.slotRun = 0;
		bool geom = sweet_scan.geom;
		IOLockUnlock(fb->fLock);
		if (geom) {
			sweet_scan_leave(fb, "non-slot frame");
		}
		return false;
	}
	IOLockLock(fb->fLock);
	if (!sweet_scan.on) {
		IOLockUnlock(fb->fLock);
		for (uint32_t i = 0; i < SWEET_SCAN_MAX_LAYERS; i++) {
			if (aux.ly[i].mmuSlot >= 0) {
				sweet_mdpmmu_release(aux.ly[i].mmuSlot);
			}
			OSSafeReleaseNULL(aux.ly[i].s);
		}
		s->release();
		return false;
	}
	for (uint32_t i = 0; i < aux.nl; i++) {
		SweetSurface *ls = (i + 1 == aux.nl) ? s : aux.ly[i].s;
		if (aux.ly[i].mmuSlot >= 0 && ls != NULL && !ls->ubwcLive) {
			aux.ly[i].needClean = !((sweet_fbx & SWEET_FBX_NOCLEAN) && !fb->cpuWrote(ls));
		}
	}
	/*
	 * 0979: r36a's chain had one surface in a slot and one not: the pipes switched geometry on every frame (enter 70,
	 * leave 69 in 5 s). Direct only after 3 slot frames in a row; until then the normal path.
	 */
	sweet_scan.slotRun++;
	/*
	 * 0983: CA's chain depth = how many frames ago this frame's surface was last swapped (round robin). 0979 counted
	 * distinct surfaces in the last 8 frames, which after a backboardd restart (new ids next to old ones) overcounts.
	 * Unknown (first use of a surface): 2, the safe value.
	 */
	uint32_t d = 0;
	for (uint32_t i = 1; i <= 8 && d == 0; i++) {
		uint32_t k = (sweet_scan.chainNext + 8 - i) % 8;
		if (sweet_scan.chain[k] == s->id && sweet_scan.chainSeq[k] != 0) {
			d = (uint32_t)(sweet_scan.seq + 1 - sweet_scan.chainSeq[k]);
		}
	}
	sweet_scan.depth = d >= 2 ? d : 2;
	/*
	 * 1109: the surface of this swap still held by the display (on screen, flipping or queued) means CA drew into a held
	 * surface (a tear, unless the gate held its GPU work); the same surface as the last swap (a re-swap of an unchanged
	 * buffer) is counted apart. Line SCANOUT 5s tribuf: held / repeat.
	 */
	if (s->id == sweet_scan.lastSurf) {
		sweet_scan.stRepeatSwap++;
	} else if (sweet_scan_surf_busy_locked(s->id) != 0) {
		sweet_scan.stHeldSwap++;
	}
	sweet_scan.lastSurf = s->id;
	if (sweet_scan.tribuf && !sweet_scan.pollRel && sweet_scan.gateDepth > sweet_scan.depth) {
		/* 0996: drawn into a surface the relaxed gate did not wait for. 1110: not with tribuf 2, where CA reuses a
		 * surface only after its swap is off screen (a prediction miss, no hazard; "swapped held" counts real ones) */
		sweet_scan.stTbShort++;
	}
	sweet_scan.chain[sweet_scan.chainNext] = s->id;
	sweet_scan.chainSeq[sweet_scan.chainNext] = sweet_scan.seq + 1;
	sweet_scan.chainNext = (sweet_scan.chainNext + 1) % 8;
	if (sweet_scan.depth > sweet_scan.stDepthMax) {
		sweet_scan.stDepthMax = sweet_scan.depth;
	}
	if (sweet_scan.stDepthMin == 0 || sweet_scan.depth < sweet_scan.stDepthMin) {
		sweet_scan.stDepthMin = sweet_scan.depth;
	}
	if (!sweet_scan.geom && (sweet_scan.slotRun < 3 || sweet_scan.entering)) {
		sweet_scan.stHold++;
		SWEET_TRACE(SWT_SCAN_SWAP, get32(rec, 0x50), sweet_scan.seq, 3, sweet_scan.depth);       /* 0994 */
		IOLockUnlock(fb->fLock);
		for (uint32_t i = 0; i < SWEET_SCAN_MAX_LAYERS; i++) {
			if (aux.ly[i].mmuSlot >= 0) {
				sweet_mdpmmu_release(aux.ly[i].mmuSlot);
			}
			OSSafeReleaseNULL(aux.ly[i].s);
		}
		s->release();
		return false;
	}
	sweet_scan_pop_locked();
	if (sweet_scan.next != NULL && (sweet_scan.gate == 2 || sweet_scan.queue) && sweet_scan.laterN < 3) {
		/* 0991: queued behind the waiting one, not dropped; 1110: also with kern.sweet_scangate_queue 1 (any gate) */
		sweet_scan_hold(s);
		s->release();
		for (uint32_t hi = 0; hi + 1 < aux.nl; hi++) {
			if (aux.ly[hi].s != NULL) {
				sweet_scan_hold(aux.ly[hi].s);
				aux.ly[hi].s->release();
			}
		}
		uint32_t i = sweet_scan.laterN++;
		sweet_scan.later[i].s = s;
		sweet_scan.later[i].aux = aux;
		sweet_scan.later[i].fence = fence;
		sweet_scan.later[i].swap = get32(rec, 0x50);
		sweet_scan.later[i].seq = ++sweet_scan.seq;
		sweet_scan.later[i].abs = now;
		sweet_scan.lastSwap = sweet_scan.later[i].swap;
		sweet_scan.gatePid = proc_selfpid();
		sweet_scan.gateSeq = sweet_scan.later[i].seq;
		sweet_scan.gateDepth = 2;
		if ((sweet_scan.tribuf || (sweet_scan_adapt && sweet_scan.adaptActive)) && sweet_scan.depth >= 3) {
			sweet_scan.gateSeq = sweet_scan.later[i].seq - 1;      /* 0996: as below */
			sweet_scan.gateDepth = 3;
			sweet_scan.stTbGate3++;
		}
		sweet_scan.stQueued++;
		sweet_scan.stFrames++;
		SWEET_TRACE(SWT_SCAN_SWAP, sweet_scan.later[i].swap, sweet_scan.later[i].seq, 1, sweet_scan.depth);    /* 0994 */
		sweet_tt_swap(sweet_scan.later[i].swap, now);   /* 1107 */
		if (__improbable(sweet_pace_trace)) {
			sweet_pt_swap(sweet_scan.later[i].swap, now, fence, (sweet_scan.flipping != NULL) + 1 + i);   /* 1113 */
		}
		fb->fPendingValid = false;
		fb->fDirty = false;
		IOLockWakeup(fb->fLock, &sweet_scan, false);
		IOLockUnlock(fb->fLock);
		return true;
	}
	if (sweet_scan.next != NULL) {
		sweet_scan.stDropped++;         /* a newer frame before the last one was flipped */
		SWEET_TRACE(SWT_SCAN_SWAP, sweet_scan.nextSwap, sweet_scan.nextSeq, 2, 0);    /* 0994: this one is replaced */
		if (sweet_scan.gate == 2 || sweet_scan.queue) {
			sweet_scan.stOverflow++;        /* 0991: never shown: its CP waiters go on; 1110: queue full */
			sweet_scan_word_locked((uint32_t)sweet_scan.nextSeq);
		}
		sweet_scan_drop_frame(&sweet_scan.next, &sweet_scan.nextAux);
		sweet_scan_pop_locked();
		IOLockWakeup(fb->fLock, &sweet_scan.shownSeq, false);  /* 1105: a gate 3 wait on the dropped surface goes on */
		if (sweet_scan.next != NULL) {
			/* (the queue was full: the oldest went; this frame goes to the end) */
			sweet_scan_word_locked((uint32_t)sweet_scan.nextSeq);
			sweet_scan_drop_frame(&sweet_scan.next, &sweet_scan.nextAux);
			sweet_scan_pop_locked();
		}
	}
	sweet_scan_hold(s);
	s->release();
	for (uint32_t hi = 0; hi + 1 < aux.nl; hi++) {
		if (aux.ly[hi].s != NULL) {
			sweet_scan_hold(aux.ly[hi].s);
			aux.ly[hi].s->release();
		}
	}
	uint64_t seq = ++sweet_scan.seq;
	sweet_scan.next = s;
	sweet_scan.nextAux = aux;
	sweet_scan.nextFence = fence;
	sweet_scan.nextSwap = get32(rec, 0x50);
	sweet_scan.lastSwap = sweet_scan.nextSwap;
	sweet_scan.nextSeq = seq;
	sweet_scan.nextAbs = now;
	sweet_scan.stFrames++;
	SWEET_TRACE(SWT_SCAN_SWAP, sweet_scan.nextSwap, seq, 0, sweet_scan.depth);    /* 0994 */
	sweet_tt_swap(sweet_scan.nextSwap, now);        /* 1107 */
	if (__improbable(sweet_pace_trace)) {
		sweet_pt_swap(sweet_scan.nextSwap, now, fence, sweet_scan.flipping != NULL);  /* 1113 */
	}
	fb->fPendingValid = false;
	fb->fDirty = false;
	IOLockWakeup(fb->fLock, &sweet_scan, false);
	/*
	 * Back pressure (0979: by CA's chain depth N, the different surfaces of the last 8 slot frames). CA draws frame
	 * seq + 1 into the surface of frame seq + 1 - N, which must be off screen: return once frame seq + 2 - N (or a
	 * later one) is on screen. N = 2 (r36a): this frame itself; N = 3: the one before.
	 */
	uint32_t depth = sweet_scan.depth;
	uint64_t need = seq + 2 > depth ? seq + 2 - depth : 0;
	if (!(sweet_scan.gate == 0)) {
		/*
		 * 0985: double buffering without holding CA. SwapEnd K always came before K was on screen (its fence lands
		 * ~5-12 ms later, the latch at the next frame start), so 0983's "SwapEnd K returns once K is on screen" waited
		 * on every frame (bp = frames) and CA could not even start building K+1 meanwhile. CA's frame K+1 can only
		 * write the other surface (K-1's) from the GPU, and its GPU work enters the ring through sweet_gpu_submit_v2:
		 * there the swapper's submits wait (sweet_scan_submit_gate) until frame K is on screen, i.e. until K-1's
		 * surface is no longer scanned. CA's CPU work for K+1 overlaps K's fence and latch.
		 */
		sweet_scan.gatePid = proc_selfpid();
		sweet_scan.gateSeq = seq;
		sweet_scan.gateDepth = 2;
		if ((sweet_scan.tribuf || (sweet_scan_adapt && sweet_scan.adaptActive)) && depth >= 3) {
			/*
			 * 0996: CA rotates 3 surfaces: K+1 writes the one of K-2 (if it keeps the rotation), which is free once
			 * K-1 is on screen. CA itself only reuses a surface after SwapWait said the swap after it is on screen
			 * (honest polls, sweet_scan_poll), so this gate is a second line; a frame that comes back with a shorter
			 * depth than this is counted (short).
			 */
			sweet_scan.gateSeq = seq - 1;
			sweet_scan.gateDepth = 3;
			sweet_scan.stTbGate3++;
		}
		IOLockUnlock(fb->fLock);
		return true;
	}
	if (sweet_scan.shownSeq < need && sweet_scan.geom) {
		uint64_t dl;
		clock_interval_to_deadline(50, kMillisecondScale, &dl);
		sweet_scan.stBp++;
		SWEET_TRACE_START(SWT_SCAN_BP, need, sweet_scan.shownSeq, 0, 0);       /* 0994 */
		while (sweet_scan.on && sweet_scan.geom && sweet_scan.shownSeq < need) {
			if (IOLockSleepDeadline(fb->fLock, &sweet_scan.shownSeq, dl, THREAD_UNINT) == THREAD_TIMED_OUT) {
				sweet_scan.stBpTimeout++;
				break;
			}
		}
		SWEET_TRACE_END(SWT_SCAN_BP, need, sweet_scan.shownSeq, 0, 0);
	}
	IOLockUnlock(fb->fLock);
	return true;
}

/*
 * 0985: from sweet_gpu_submit_v2, before the IBs go into the ring (without the GPU lock): the swapper's GPU work after
 * SwapEnd K waits until frame K is on screen (30 ms at most). K's own work is in the ring before its SwapEnd (0949),
 * so this cannot hold up K's fence.
 */
/*
 * 1105: with fLock. Is surface id held by the display: 1 on screen (shown), 2 flipping or queued for a latch (next,
 * later[]), 0 not held (CA may draw into it: the scanout reads it no more and will not before its next SwapEnd).
 */
static inline bool
sweet_scan_aux_has_id(const sweet_scan_aux *aux, uint32_t id)
{
	for (uint32_t i = 0; i + 1 < aux->nl; i++) {
		if (aux->ly[i].s != NULL && aux->ly[i].s->id == id) {
			return true;
		}
	}
	return false;
}

static uint32_t
sweet_scan_surf_busy_locked(uint32_t id)
{
	if ((sweet_scan.shown != NULL && sweet_scan.shown->id == id) ||
	    sweet_scan_aux_has_id(&sweet_scan.shownAux, id)) {
		return 1;
	}
	if ((sweet_scan.flipping != NULL && sweet_scan.flipping->id == id) ||
	    sweet_scan_aux_has_id(&sweet_scan.flipAux, id) ||
	    (sweet_scan.next != NULL && sweet_scan.next->id == id) ||
	    sweet_scan_aux_has_id(&sweet_scan.nextAux, id)) {
		return 2;
	}
	for (uint32_t i = 0; i < sweet_scan.laterN; i++) {
		if ((sweet_scan.later[i].s != NULL && sweet_scan.later[i].s->id == id) ||
		    sweet_scan_aux_has_id(&sweet_scan.later[i].aux, id)) {
			return 2;
		}
	}
	return 0;
}

/*
 * 1104: gf (sweet_gpu.c, kern.sweet_scangate_flag): bit 0 the submission writes the display surface, bit 1 its process
 * flags its display submissions. A bare submission (bit 1 without bit 0) of the swapper is not gated: offscreen passes,
 * compute, pre-buffers. Counted in the 5 s gate line (flag display / bare / unflagged).
 */
extern "C" bool sweet_scan_geom_active(void);
bool
sweet_scan_geom_active(void)
{
	return sweet_scan.on && sweet_scan.geom;
}

/*
 * Gate non-backboardd GPU submits (e.g. MobileSlideShow Metal swapchain on DMA0) that write an
 * IOSurface currently held on-screen, flipping, or queued in multi-layer direct scanout.
 * Prevents GPU draws from overwriting a live detached scanout layer mid-frame (Photos flicker).
 */
extern "C" void sweet_scan_wait_surfaces(const uint32_t *ids, const uint8_t *writes, uint32_t n);
void
sweet_scan_wait_surfaces(const uint32_t *ids, const uint8_t *writes, uint32_t n)
{
	AppleCLCD *fb = sweet_fb_instance;
	if (n == 0 || !sweet_scan.on || !sweet_scan.geom || sweet_scan.gate == 0 || sweet_scan.gate == 4 ||
	    fb == NULL || proc_selfpid() == sweet_scan.gatePid) {
		return;
	}
	if (sweet_scan.shownAux.nl <= 1 && sweet_scan.flipAux.nl <= 1 && sweet_scan.nextAux.nl <= 1) {
		return;
	}
	IOLockLock(fb->fLock);
	uint32_t hit = 0;
	for (uint32_t i = 0; i < n; i++) {
		if (writes[i] && ids[i] != 0 && sweet_scan_surf_busy_locked(ids[i]) != 0) {
			hit = ids[i];
			break;
		}
	}
	if (hit != 0 && (sweet_scan.flipping != NULL || sweet_scan.next != NULL || sweet_scan.laterN != 0)) {
		uint64_t dl;
		clock_interval_to_deadline(50, kMillisecondScale, &dl);
		sweet_scan.stAuxGateWait++;
		while (sweet_scan.on && sweet_scan.geom && sweet_scan_surf_busy_locked(hit) != 0 &&
		    (sweet_scan.flipping != NULL || sweet_scan.next != NULL || sweet_scan.laterN != 0)) {
			if (IOLockSleepDeadline(fb->fLock, &sweet_scan.shownSeq, dl, THREAD_UNINT) == THREAD_TIMED_OUT) {
				sweet_scan.stAuxGateTimeout++;
				break;
			}
		}
	}
	IOLockUnlock(fb->fLock);
}

extern "C" uint32_t sweet_scan_submit_gate(uint32_t gf);
uint32_t
sweet_scan_submit_gate(uint32_t gf)
{
	AppleCLCD *fb = sweet_fb_instance;
	if (!sweet_scan.on || !sweet_scan.geom || sweet_scan.gate == 0 || sweet_scan.gate == 4 || fb == NULL ||
	    proc_selfpid() != sweet_scan.gatePid) {        /* 1109: gate 4 = none (CA's own ring keeps it off held surfaces) */
		return 0;
	}
	if ((gf & 3u) == 2u) {
		OSIncrementAtomic((volatile SInt32 *)&sweet_scan.stFlagBare);     /* 1104: not the display: never gated */
		return 0;
	}
	OSIncrementAtomic((volatile SInt32 *)((gf & 1u) ? &sweet_scan.stFlagDisp : &sweet_scan.stUnflagged));
	IOLockLock(fb->fLock);
	sweet_scan.stGate++;
	SWEET_TRACE(SWT_GPU_GATE, sweet_scan.gate, sweet_scan.gateSeq, sweet_scan.shownSeq, sweet_scan.word);      /* 0994 */
	uint32_t sid = (gf & 1u) ? gf >> 8 : 0;
	if (sweet_scan.gate == 3 && sid != 0) {
		/*
		 * 1105: gate 3, a display submit that names its surface: held only while that surface is on screen or queued
		 * for a latch (50 ms at most), not until the last swap is on screen. With CA's 2-surface chain the surface of
		 * frame K+1 is K-1's, on screen until K latches: the same wait as gate 1. With 3 surfaces (tribuf 1) it is
		 * K-2's, free once K-1 latched: K+1 renders while K waits for its latch.
		 */
		sweet_scan.st3Id++;
		uint32_t b = sweet_scan_surf_busy_locked(sid);
		if (b != 0) {
			uint64_t dl, t0 = mach_absolute_time();
			clock_interval_to_deadline(50, kMillisecondScale, &dl);
			if (b == 1) {
				sweet_scan.st3Shown++;
			} else {
				sweet_scan.st3Pending++;
			}
			SWEET_TRACE_START(SWT_GPU_GATE, proc_selfpid(), sid, sweet_scan.shownSeq, 3);
			while (sweet_scan.on && sweet_scan.geom && sweet_scan.gate == 3 && sweet_scan_surf_busy_locked(sid) != 0) {
				if (IOLockSleepDeadline(fb->fLock, &sweet_scan.shownSeq, dl, THREAD_UNINT) == THREAD_TIMED_OUT) {
					sweet_scan.st3Timeout++;
					break;
				}
			}
			sweet_scan.st3Abs += mach_absolute_time() - t0;
			SWEET_TRACE_END(SWT_GPU_GATE, proc_selfpid(), sid, sweet_scan.shownSeq, 3);
		} else {
			sweet_scan.st3Free++;
		}
		if ((sweet_scan.next != NULL || sweet_scan.flipping != NULL) && sweet_scan.seq != sweet_scan.st3OvSeq) {
			sweet_scan.st3OvSeq = sweet_scan.seq;   /* the newest swap is not latched yet and its successor draws */
			sweet_scan.st3Overlap++;
		}
		IOLockUnlock(fb->fLock);
		return 0;
	}
	if (sweet_scan.gate == 3) {
		sweet_scan.st3NoId++;   /* 1105: no surface id: gated as 1 below */
	}
	if (sweet_scan.gate == 2 && sweet_scan.geom) {
		/* 0989: the CP waits instead of this thread: until the word reaches gateSeq (released after 50 ms) */
		uint32_t ref = (uint32_t)sweet_scan.gateSeq;
		if ((int32_t)(ref - sweet_scan.word) > 0) {
			if ((int32_t)(ref - sweet_scan.armedRef) > 0 || sweet_scan.armedAbs == 0) {
				sweet_scan.armedAbs = mach_absolute_time();
			}
			if ((int32_t)(ref - sweet_scan.armedRef) > 0) {
				sweet_scan.armedRef = ref;
			}
			sweet_scan.stGpuWait++;
			IOLockWakeup(fb->fLock, &sweet_scan, false);    /* the scanout thread watches the armed wait */
			IOLockUnlock(fb->fLock);
			return ref != 0 ? ref : 1;
		}
		IOLockUnlock(fb->fLock);
		return 0;
	}
	if (sweet_scan.shownSeq < sweet_scan.gateSeq && sweet_scan.geom) {
		uint64_t dl, t0 = mach_absolute_time();
		clock_interval_to_deadline(50, kMillisecondScale, &dl);    /* 0989: 30 -> 50 ms */
		sweet_scan.stGateWait++;
		SWEET_TRACE_START(SWT_GPU_GATE, proc_selfpid(), sweet_scan.gateSeq, sweet_scan.shownSeq, 0);   /* 0994 */
		while (sweet_scan.on && sweet_scan.geom && (sweet_scan.gate == 1 || sweet_scan.gate == 3) &&
		    sweet_scan.shownSeq < sweet_scan.gateSeq) {     /* 1105: 3 without a surface id waits as 1 */
			if (IOLockSleepDeadline(fb->fLock, &sweet_scan.shownSeq, dl, THREAD_UNINT) == THREAD_TIMED_OUT) {
				sweet_scan.stGateTimeout++;
				break;
			}
		}
		sweet_scan.stGateAbs += mach_absolute_time() - t0;
		SWEET_TRACE_END(SWT_GPU_GATE, proc_selfpid(), sweet_scan.gateSeq, sweet_scan.shownSeq, 0);
	}
	IOLockUnlock(fb->fLock);
	return 0;
}

/* SwapWait(id): until swap id (or a later one) is on screen, 50 ms at most. */
static void
sweet_scan_wait(AppleCLCD *fb, uint32_t id)
{
	if (!sweet_scan.on) {
		return;
	}
	/*
	 * 0983: r37a: CA calls SwapWait twice per frame, for the previous swap and for the one it just ended (scalars
	 * id, 0x80000000, ...). 0979 waited until a swap was *retired* (a later one on screen): for the newest swap that
	 * needs the next frame, which CA only makes after this returns: 50 ms timeout on every frame (10 fps). Now:
	 * until the swap is on screen (latched), and the newest one never waits (as upstream HakiOS: "a swap is on the
	 * screen as soon as it is made"). Reuse of a surface on screen is kept away by SwapEnd's back pressure and the
	 * use counts, not here.
	 */
	uint64_t dl;
	clock_interval_to_deadline(20, kMillisecondScale, &dl);
	IOLockLock(fb->fLock);
	sweet_scan.stWait++;
	if (id == sweet_scan.nextSwap || id == sweet_scan.flipSwap || (int32_t)(id - sweet_scan.lastSwap) >= 0) {
		sweet_scan.stWaitNewest++;
		IOLockUnlock(fb->fLock);
		return;
	}
	while (sweet_scan.on && sweet_scan.geom && (int32_t)(sweet_scan.shownSwap - id) < 0) {
		if (IOLockSleepDeadline(fb->fLock, &sweet_scan.shownSeq, dl, THREAD_UNINT) == THREAD_TIMED_OUT) {
			sweet_scan.stWaitTimeout++;
			break;
		}
	}
	IOLockUnlock(fb->fLock);
}

/*
 * 0996: SwapWait as a poll (p scanout tribuf 1). QuartzCore's IOMFBDisplay::can_update_ (iOS 18.2 decompile, the same
 * call r37a logged on 16.7: scalars id, 0x80000000 | (a later swap exists)) frees a swap ring entry, and the
 * framebuffer surface it holds, only when SwapWait answers 0 for the swap after it; kIOReturnBusy (0xe00002d5) means
 * "still pending" and it tries again on its next update. 0983 answered 0 for the newest swap at once, so the entry of
 * K-1 and its surface were free as soon as K was ended: CA drew K+1 into K-1's surface (a 2-surface chain) and the
 * GPU had to wait for K on screen (the 0985/0989 gate). Here a poll answers 0 only once that swap (or a later one) is
 * latched, or it is no longer pending (dropped, late, a normal-path frame); pending past 100 ms: 0 (never stuck).
 * With CA's ring of 3 that keeps K-1's surface in use until K is on screen and CA takes a third one for K+1.
 */
static IOReturn
sweet_scan_poll(AppleCLCD *fb, uint32_t id)
{
	if (!sweet_scan.on) {
		return kIOReturnSuccess;
	}
	IOLockLock(fb->fLock);
	sweet_scan.stWait++;
	uint64_t since = 0;
	bool pending = false;
	if (sweet_scan.pollRel && sweet_scan.geom && sweet_scan.shown != NULL && sweet_scan.shownSwap == id) {
		/*
		 * 1109 (tribuf 2): swap id is the one on screen: its surface is still scanned, so it is not complete. CA's
		 * can_update_ frees the ring page (and its buffer) of a swap only when this answers 0, and allocate_buffer takes a
		 * new buffer when every buffer belongs to an unfreed page: with K on its way and K-1 on screen CA draws K+1 into
		 * a third surface. Answered 0 once a later swap has latched (no time cap: the next latch or a leave ends it).
		 */
		sweet_scan.stRelShown++;
		sweet_scan.stTbBusy++;
		IOLockUnlock(fb->fLock);
		return kIOReturnBusy;
	}
	if (sweet_scan.geom && (int32_t)(sweet_scan.shownSwap - id) < 0) {
		if (sweet_scan.flipping != NULL && sweet_scan.flipSwap == id) {
			pending = true;
			since = sweet_scan.flipSwapAbs;
		} else if (sweet_scan.next != NULL && sweet_scan.nextSwap == id) {
			pending = true;
			since = sweet_scan.nextAbs;
		} else {
			for (uint32_t i = 0; i < sweet_scan.laterN; i++) {
				if (sweet_scan.later[i].s != NULL && sweet_scan.later[i].swap == id) {
					pending = true;
					since = sweet_scan.later[i].abs;
				}
			}
		}
	}
	if (pending) {
		uint64_t ns;
		absolutetime_to_nanoseconds(mach_absolute_time() - since, &ns);
		if (ns > 100 * NSEC_PER_MSEC) {
			sweet_scan.stTbStale++;
			pending = false;
		}
	}
	if (pending) {
		sweet_scan.stTbBusy++;
	} else {
		sweet_scan.stTbDone++;
	}
	IOLockUnlock(fb->fLock);
	return pending ? kIOReturnBusy : kIOReturnSuccess;
}

/*
 * 0986: corner mattes in direct mode (p scanout corners 1). The CPU present darkens the panel's rounded corners with
 * fCornerCov (copyRow); the display engine has no matte, so the drawn frame gets one itself: after its fence (the GPU
 * is done with it) and before the flip, in the surface's own corners (fCornerExt rows and columns, coverage in panel
 * pixels: the radius shows 4 % smaller after the 1125 -> 1080 scale). Pixels with no coverage are written black
 * without a read (the surface is write-combined), partly covered ones are read and dimmed, the rest is not touched:
 * about 4 x 0.21 x ext^2 writes and 4 x 2 x ext reads. CA does not draw into a frame it has swapped.
 */
static void
sweet_scan_corners(AppleCLCD *fb, SweetSurface *s)
{
	uint32_t e = fb->fCornerExt, W = s->width, H = s->height, bpr = s->bytesPerRow;
	uintptr_t va = s->kernelAddress();
	if (e == 0 || fb->fCornerCov == NULL || va == 0 || 2 * e >= W || 2 * e >= H) {
		return;
	}
	uint64_t t0 = mach_absolute_time();
	for (uint32_t i = 0; i < 2 * e; i++) {
		uint32_t y = i < e ? i : H - 1 - (i - e);
		const uint8_t *cov = fb->fCornerCov + (size_t)(i < e ? i : i - e) * e;
		volatile uint32_t *row = (volatile uint32_t *)(va + (uint64_t)y * bpr);
		for (uint32_t x = 0; x < e; x++) {
			uint32_t c = cov[x];
			if (c == 255) {
				break;  /* the rest of this corner row is inside */
			}
			row[x] = c == 0 ? 0xff000000u : sweet_display_dim(row[x], c);
			row[W - 1 - x] = c == 0 ? 0xff000000u : sweet_display_dim(row[W - 1 - x], c);
		}
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	sweet_scan.stCornerAbs += mach_absolute_time() - t0;
	sweet_scan.stCorners++;
}

/*
 * 1044: direct-scanout smoothness (always on, a few counters per latch; fLock): latch-to-latch intervals in panel
 * periods (1/2/3/4+), p50/p95/max ms, jitter = mean |interval - previous interval|, repeats = intervals of >= 3
 * periods (one frame held >= 3 vsyncs); gaps over 100 ms are pauses (counted, not in the statistics). Touch -> latch:
 * the newest touch HID event (SweetHID, IRQ time) before the swap's SwapEnd -> that swap's latch, when < 200 ms.
 * Second line of the 5 s report: SWEET SCANOUT: 5s frames: ...
 */
extern "C" volatile uint64_t sweet_hid_touch_abs[2];   /* iokit/Kernel/arm/hid/SweetHID.cpp: newest, previous */

/*
 * 1107: kern.sweet_touch_trace (default 1; bsd/dev/sweet_gpu.c): touch -> latch in stages. One touch event at a time is
 * followed (the next is taken once it has latched, or after 200 ms: abandoned): its time (the sample's IRQ time, SweetHID)
 * -> its HID event dispatched (SweetHID::touch, dispatchEvent returned: queued for backboardd) -> the swapper's first GPU
 * submit after that (sweet_gpu_submit_v2 entry, before the scanout gate) -> the first direct SwapEnd after that submit ->
 * that swap's (or a later one's) latch. Also per vsync notification: -> the swapper's first submit, -> its first SwapEnd
 * (CA's tick-to-work timing). 0.2 ms bins to 200 ms (50 ms for the vsync pair); p50/p95 in the 5 s line SWEET TOUCH.
 * No locks taken: a try-lock word; a busy one drops the sample. Cost: a few loads and stores per event/submit/swap/latch.
 */
extern "C" uint32_t sweet_touch_trace;
uint32_t sweet_touch_trace = 1;
#define SWEET_TT_BINS   1000            /* 0.2 ms */
static struct {
	volatile SInt32 busy;
	uint32_t state;                 /* 0 free, 1 dispatched, 2 submitted, 3 swapped */
	uint64_t irq, hid, sub, swap;
	uint32_t swapId, n, abandoned;
	uint16_t h[5][SWEET_TT_BINS];   /* irq->hid, hid->submit, submit->swapend, swapend->latch, total */
	volatile uint64_t tick;
	volatile bool tickSub, tickSwap;
	uint16_t tv[2][250];            /* vsync -> submit, vsync -> SwapEnd */
	uint32_t tvn[2];
} sweet_tt;

static bool
sweet_tt_take(void)
{
	return sweet_touch_trace != 0 && OSCompareAndSwap(0, 1, (volatile UInt32 *)&sweet_tt.busy);
}

static void
sweet_tt_give(void)
{
	OSCompareAndSwap(1, 0, (volatile UInt32 *)&sweet_tt.busy);
}

static void
sweet_tt_bin(uint16_t *h, uint32_t bins, uint64_t abs)
{
	uint64_t ns;
	absolutetime_to_nanoseconds(abs, &ns);
	uint64_t b = ns / 200000;
	if (b < bins && h[b] != 0xffff) {
		h[b]++;
	}
}

static void
sweet_tt_tick(uint64_t now)
{
	sweet_tt.tick = now;
	sweet_tt.tickSub = false;
	sweet_tt.tickSwap = false;
}

extern "C" void sweet_touch_trace_event(uint64_t irq, uint64_t hid);
void
sweet_touch_trace_event(uint64_t irq, uint64_t hid)
{
	if (!sweet_tt_take()) {
		return;
	}
	if (sweet_tt.state != 0) {
		uint64_t lim;
		nanoseconds_to_absolutetime(200 * NSEC_PER_MSEC, &lim);
		if (hid > sweet_tt.hid && hid - sweet_tt.hid > lim) {
			sweet_tt.abandoned++;
			sweet_tt.state = 0;
		}
	}
	if (sweet_tt.state == 0 && irq != 0 && hid >= irq) {
		sweet_tt.irq = irq;
		sweet_tt.hid = hid;
		sweet_tt.state = 1;
	}
	sweet_tt_give();
}

extern "C" void sweet_touch_trace_submit(int pid, uint64_t now);
void
sweet_touch_trace_submit(int pid, uint64_t now)
{
	if (pid != sweet_scan.gatePid || pid == 0 || sweet_touch_trace == 0) {
		return;
	}
	if (!sweet_tt.tickSub && sweet_tt.tick != 0 && now > sweet_tt.tick) {
		sweet_tt.tickSub = true;
		if (sweet_tt_take()) {
			sweet_tt_bin(sweet_tt.tv[0], 250, now - sweet_tt.tick);
			sweet_tt.tvn[0]++;
			sweet_tt_give();
		}
	}
	if (sweet_tt.state == 1 && sweet_tt_take()) {
		if (sweet_tt.state == 1 && now >= sweet_tt.hid) {
			sweet_tt.sub = now;
			sweet_tt.state = 2;
		}
		sweet_tt_give();
	}
}

static void
sweet_tt_swap(uint32_t id, uint64_t now)
{
	if (sweet_touch_trace == 0) {
		return;
	}
	if (!sweet_tt.tickSwap && sweet_tt.tick != 0 && now > sweet_tt.tick) {
		sweet_tt.tickSwap = true;
		if (sweet_tt_take()) {
			sweet_tt_bin(sweet_tt.tv[1], 250, now - sweet_tt.tick);
			sweet_tt.tvn[1]++;
			sweet_tt_give();
		}
	}
	if (sweet_tt.state == 2 && sweet_tt_take()) {
		if (sweet_tt.state == 2 && now >= sweet_tt.sub) {
			sweet_tt.swap = now;
			sweet_tt.swapId = id;
			sweet_tt.state = 3;
		}
		sweet_tt_give();
	}
}

static void
sweet_tt_latch(uint32_t swapId, uint64_t now)
{
	if (sweet_tt.state != 3 || (int32_t)(swapId - sweet_tt.swapId) < 0 || !sweet_tt_take()) {
		return;
	}
	if (sweet_tt.state == 3 && (int32_t)(swapId - sweet_tt.swapId) >= 0 && now >= sweet_tt.swap) {
		sweet_tt_bin(sweet_tt.h[0], SWEET_TT_BINS, sweet_tt.hid - sweet_tt.irq);
		sweet_tt_bin(sweet_tt.h[1], SWEET_TT_BINS, sweet_tt.sub - sweet_tt.hid);
		sweet_tt_bin(sweet_tt.h[2], SWEET_TT_BINS, sweet_tt.swap - sweet_tt.sub);
		sweet_tt_bin(sweet_tt.h[3], SWEET_TT_BINS, now - sweet_tt.swap);
		sweet_tt_bin(sweet_tt.h[4], SWEET_TT_BINS, now - sweet_tt.irq);
		sweet_tt.n++;
		sweet_tt.state = 0;
	}
	sweet_tt_give();
}

static uint32_t
sweet_tt_pct(const uint16_t *h, uint32_t bins, uint32_t pct)
{
	uint32_t n = 0, acc = 0;
	for (uint32_t i = 0; i < bins; i++) {
		n += h[i];
	}
	uint32_t want = (n * pct + 99) / 100;
	for (uint32_t i = 0; n != 0 && i < bins; i++) {
		acc += h[i];
		if (acc >= want) {
			return 2 * i;   /* in 0.1 ms */
		}
	}
	return 0;
}

static void
sweet_tt_line(void)
{
	if (sweet_touch_trace == 0 || !sweet_tt_take()) {
		return;
	}
	uint32_t p[5][2], v[2][2];
	for (int k = 0; k < 5; k++) {
		p[k][0] = sweet_tt_pct(sweet_tt.h[k], SWEET_TT_BINS, 50);
		p[k][1] = sweet_tt_pct(sweet_tt.h[k], SWEET_TT_BINS, 95);
	}
	for (int k = 0; k < 2; k++) {
		v[k][0] = sweet_tt_pct(sweet_tt.tv[k], 250, 50);
		v[k][1] = sweet_tt_pct(sweet_tt.tv[k], 250, 95);
	}
	uint32_t n = sweet_tt.n, ab = sweet_tt.abandoned, tn0 = sweet_tt.tvn[0], tn1 = sweet_tt.tvn[1];
	bzero(sweet_tt.h, sizeof(sweet_tt.h));
	bzero(sweet_tt.tv, sizeof(sweet_tt.tv));
	sweet_tt.n = sweet_tt.abandoned = sweet_tt.tvn[0] = sweet_tt.tvn[1] = 0;
	sweet_tt_give();
	if (n == 0 && ab == 0 && tn0 == 0) {
		return;
	}
#define TT2(a) (a)[0] / 10, (a)[0] % 10, (a)[1] / 10, (a)[1] % 10
	IOLog("SWEET TOUCH: 5s stages n %u abandoned %u | p50/p95 ms: irq->hid %u.%u/%u.%u | hid->submit %u.%u/%u.%u | "
	    "submit->swapend %u.%u/%u.%u | swapend->latch %u.%u/%u.%u | total %u.%u/%u.%u | vsync->submit n %u %u.%u/%u.%u | "
	    "vsync->swapend n %u %u.%u/%u.%u\n", n, ab, TT2(p[0]), TT2(p[1]), TT2(p[2]), TT2(p[3]), TT2(p[4]), tn0, TT2(v[0]),
	    tn1, TT2(v[1]));
#undef TT2
}
/*
 * 1113: kern.sweet_pace_trace (default 0; bsd/dev/sweet_gpu.c): where a presented frame loses its time. Per CA swap id
 * (ring of 8): SwapBegin (IOMFB user client entry), the vsync tick before it, the swapper's first GPU submit and its last
 * display submit since the previous SwapEnd (entry, and return from the scanout gate = release), SwapEnd (+ its fence and
 * the frames still ahead of it: flipping / next / queued), GPU done (first time the kernel saw the fence landed: the
 * scanout thread's 1 ms looks / GPU interrupt, or SwapEnd if it had landed by then), flip (programmed into the pipes:
 * after the queue/previous latch released it), latch. Vsyncs per frame from latch to latch (as SCANOUT 5s frames).
 * Line every 5 s: SWEET PACE: 5s ... with mean/p95 of each stage for 3+ vsync frames and the mean for all frames, plus
 * counts of what the slow frames coincide with. 2 = also one SWEET PACE: slow line per 3+ vsync frame (16 per 5 s,
 * kept in a buffer and printed with the 5 s line, never from the latch path). No locks: a try-lock word as 1107; the
 * vsync tick is 1107's sweet_tt.tick (stored on every tick already). 0 = one load per hook.
 */
extern "C" uint32_t sweet_pace_trace;
uint32_t sweet_pace_trace = 0;
#define SWEET_PT_BINS   256             /* 0.5 ms bins to 128 ms */
#define SWEET_PT_ST     8               /* idle, swap->sub, gate, sub->gpudone, gpudone->latch, wait (done->flip), flip->latch, swap->swapend */
#define SWEET_PT_SLOW   16
/*
 * 1114: kern.sweet_pace_trace & 4 (with 1 or 2; default 0): k4-1115 found a third to a half of the "slow" (3+ vsync)
 * frames of the home-screen phases to be single frames of ~40 ms CA bursts every ~89 ms outside any touch (GPU < 1 ms,
 * 8 vsyncs: the idle cadence, all of the idle phase), and the in-motion slow frames to start 1-3 ticks after the
 * previous latch with nothing ahead. Per frame, kept in a ring (SWEET_PT_RING, 3+ vsync frames; & 8 every frame) and
 * printed only on demand (kern.sweet_pace_dump=1, from the sysctl's thread, never from the latch or tick path), each
 * line with its latch time:
 *   ticks between this frame's SwapBegin and the previous one, each classed at the next tick: swap (a SwapBegin came),
 *   busy (CA polled SwapWait / can_update_ and every answer was Busy), none (no poll, no swap: nothing to draw or the
 *   thread did not run), ok (polled, got done, no swap); pend: ticks that found the newest ended swap not latched yet
 *   (its completion could not have reached CA); off: ticks while CA had the notifications off
 *   tick -> SwapBegin; tick -> the swapping thread's run start (on-core; "pre" = running since before the tick), that
 *   run's runnable wait, its CPU and class (1 CA display thread, 2 CA render-server thread)
 *   cumulative per class (CA display, CA render-server, SpringBoard's main thread) since the previous SwapBegin: on-CPU
 *   and runnable-waiting ms on big (CPU6/7) / little cores (osfmk/kern/sched_prim.c, counted when a run ends)
 *   touch: down at SwapBegin, ms since the last lift and the last event, events since the previous SwapBegin
 * 5 s line "SWEET PACE: 5s ticks ...": the tick classes, display-thread wake (tick -> on core) p50/p95, touch events
 * and the move interval p5/p50/p95/max (synthetic finger 9 and real), ring fill / lost.
 * No new locks: the 1113 try-lock word; a hook that finds it taken drops its update (counted: "missed").
 */
#define SWEET_PT_RING   2048
#define SWEET_PT_MIN(a, b)      ((a) < (b) ? (a) : (b))
struct sweet_pt_x {
	uint32_t tickBegin, onCore, curWait;            /* us; onCore 0xffffffff = running since before the tick */
	uint32_t gap[3][4];                             /* us: [display, rs, sb][run big, run little, wait big, wait little] */
	uint16_t ticks, tBusy, tNone, tOk, tPend, tOff, polls, pollsBusy, events, upAgo, evAgo;
	uint8_t cpu, cls, down, pendAtTick;
};
struct sweet_pt_rec {
	uint64_t latch;
	uint32_t id, st[SWEET_PT_ST];
	uint8_t k, ahead, nsub, pad;
	struct sweet_pt_x x;
};
extern "C" {
extern volatile uint64_t sweet_pace_tick_abs;  /* osfmk/kern/sched_prim.c (1114) */
void sweet_pace_cur_thread(uint64_t *epoch, uint64_t *made, uint32_t *cpu, uint32_t *cls);
void sweet_pace_acc_read(uint64_t out[15]);
void sweet_pace_wake_read(uint64_t *tick, uint64_t *on, uint32_t *cpu);
}
static struct {
	volatile SInt32 busy;
	/* 1114: the tick being classed, gap counters since the last SwapBegin, 5 s counters, touch state, ring */
	uint64_t tAbs;
	uint32_t tPolls, tDone;
	bool tBegan, tPend, tOn;
	uint32_t gTicks, gBusy, gNone, gOk, gPend, gOff, gPolls, gPollsBusy, gEvents;
	uint64_t accPrev[15];
	bool accInit;
	uint32_t xTicks, xSwap, xBusy, xNone, xOk, xPend, xOff, xWakeN, xWakeLittle, xMissed;
	uint16_t xWake[250];                            /* 0.1 ms bins */
	uint32_t tDownMask, tEvents, tSynth, tMoves, tGaps;
	uint64_t tUpAbs, tEvAbs, tPrevAbs;
	uint16_t tDt[256];                              /* 0.25 ms bins */
	uint64_t ringW, ringR, ringLost;
	struct sweet_pt_rec ring[SWEET_PT_RING];
	struct {
		uint32_t id, fence, ahead;
		uint64_t begin, tick, sub0, subD, rel, end, done, flip;
		struct sweet_pt_x x;    /* 1114 (kern.sweet_pace_trace & 4) */
	} f[8];
	uint64_t pSub0, pSubD, pRel;    /* the swapper's submits since its last SwapEnd */
	uint32_t pSubN;
	uint64_t lastLatch, lastLatchTick, prevGpu;
	/* window */
	uint32_t n, per[4], pauses, unmatched, doneAtEnd, subBeforeBegin, noBegin;
	uint64_t sumAll[SWEET_PT_ST], sumSlow[SWEET_PT_ST];
	uint32_t nAll, nSlow;
	uint16_t h[SWEET_PT_ST][SWEET_PT_BINS];
	uint32_t cIdle, cGpu, cPrevGpu, cAhead, cWait, cGate;   /* slow frames: idle > 1 vsync, GPU > 1 vsync, ... */
	uint32_t subsAll;
	struct { uint32_t id, k, ahead, phase, prevGpu, nsub; uint32_t st[SWEET_PT_ST]; } slow[SWEET_PT_SLOW];
	uint32_t slowN, slowLost;
} sweet_pt;

static bool
sweet_pt_take(void)
{
	return OSCompareAndSwap(0, 1, (volatile UInt32 *)&sweet_pt.busy);
}

static void
sweet_pt_give(void)
{
	OSCompareAndSwap(1, 0, (volatile UInt32 *)&sweet_pt.busy);
}

static uint32_t
sweet_pt_us(uint64_t a, uint64_t b)    /* b - a in us, 0 if either is unset or b < a */
{
	if (a == 0 || b == 0 || b <= a) {
		return 0;
	}
	uint64_t ns;
	absolutetime_to_nanoseconds(b - a, &ns);
	return ns / 1000 > 0xffffffffULL ? 0xffffffffu : (uint32_t)(ns / 1000);
}

/* SwapBegin (any process: only the swapper swaps) */
static void
sweet_pt_begin(uint32_t id, uint64_t now)
{
	if (!sweet_pt_take()) {
		return;
	}
	bzero(&sweet_pt.f[id & 7], sizeof(sweet_pt.f[0]));
	sweet_pt.f[id & 7].id = id;
	sweet_pt.f[id & 7].begin = now;
	sweet_pt.f[id & 7].tick = sweet_tt.tick;
	if (sweet_pace_trace & 4) {
		/* 1114 */
		auto *x = &sweet_pt.f[id & 7].x;
		uint64_t t = sweet_pt.tAbs, ep = 0, mr = 0, a[15];
		uint32_t cpu = 0, cls = 0;
		sweet_pace_cur_thread(&ep, &mr, &cpu, &cls);
		x->tickBegin = sweet_pt_us(t, now);
		x->onCore = t != 0 && ep >= t ? sweet_pt_us(t, ep) : 0xffffffffu;
		x->curWait = mr != ~0ULL ? sweet_pt_us(mr, ep) : 0;
		x->cpu = (uint8_t)cpu;
		x->cls = (uint8_t)cls;
		x->pendAtTick = sweet_pt.tPend;
		x->ticks = (uint16_t)SWEET_PT_MIN(sweet_pt.gTicks, 0xffff);
		x->tBusy = (uint16_t)SWEET_PT_MIN(sweet_pt.gBusy, 0xffff);
		x->tNone = (uint16_t)SWEET_PT_MIN(sweet_pt.gNone, 0xffff);
		x->tOk = (uint16_t)SWEET_PT_MIN(sweet_pt.gOk, 0xffff);
		x->tPend = (uint16_t)SWEET_PT_MIN(sweet_pt.gPend, 0xffff);
		x->tOff = (uint16_t)SWEET_PT_MIN(sweet_pt.gOff, 0xffff);
		x->polls = (uint16_t)SWEET_PT_MIN(sweet_pt.gPolls, 0xffff);
		x->pollsBusy = (uint16_t)SWEET_PT_MIN(sweet_pt.gPollsBusy, 0xffff);
		x->events = (uint16_t)SWEET_PT_MIN(sweet_pt.gEvents, 0xffff);
		sweet_pt.gTicks = sweet_pt.gBusy = sweet_pt.gNone = sweet_pt.gOk = sweet_pt.gPend = sweet_pt.gOff = 0;
		sweet_pt.gPolls = sweet_pt.gPollsBusy = sweet_pt.gEvents = 0;
		sweet_pt.tBegan = true;
		sweet_pace_acc_read(a);
		if (sweet_pt.accInit) {
			for (int c = 0; c < 3; c++) {
				for (int j = 0; j < 4; j++) {
					uint64_t d = a[c * 5 + j] - sweet_pt.accPrev[c * 5 + j];
					x->gap[c][j] = sweet_pt_us(1, 1 + d);
				}
			}
		}
		memcpy(sweet_pt.accPrev, a, sizeof(a));
		sweet_pt.accInit = true;
		uint32_t ms;
		x->down = sweet_pt.tDownMask != 0;
		ms = sweet_pt_us(sweet_pt.tUpAbs, now) / 1000;
		x->upAgo = sweet_pt.tUpAbs == 0 ? 0xffff : (uint16_t)SWEET_PT_MIN(ms, 0xfffe);
		ms = sweet_pt_us(sweet_pt.tEvAbs, now) / 1000;
		x->evAgo = sweet_pt.tEvAbs == 0 ? 0xffff : (uint16_t)SWEET_PT_MIN(ms, 0xfffe);
	}
	sweet_pt_give();
}

/*
 * 1114: a vsync notification round (sendVsync, fLock held; on = CA has them on): class the previous tick by what CA did
 * after it, and note whether the newest ended swap is still pending (not latched: a SwapWait poll on its predecessor
 * would answer Busy with tribuf 2, i.e. its completion cannot reach CA at this tick).
 */
static void
sweet_pt_tick(uint64_t now, bool on)
{
	sweet_pace_tick_abs = now;      /* osfmk: the first CA display-thread run after it */
	if (!sweet_pt_take()) {
		OSIncrementAtomic((volatile SInt32 *)&sweet_pt.xMissed);
		return;
	}
	if (sweet_pt.tAbs != 0) {
		if (!sweet_pt.tOn) {
			sweet_pt.xOff++;
		} else if (sweet_pt.tBegan) {
			sweet_pt.xSwap++;
		} else if (sweet_pt.tPolls == 0) {
			sweet_pt.gNone++;
			sweet_pt.xNone++;
		} else if (sweet_pt.tDone == 0) {
			sweet_pt.gBusy++;
			sweet_pt.xBusy++;
		} else {
			sweet_pt.gOk++;
			sweet_pt.xOk++;
		}
		uint64_t wt = 0, won = 0;
		uint32_t wc = 0;
		sweet_pace_wake_read(&wt, &won, &wc);
		if (sweet_pt.tOn && wt == sweet_pt.tAbs && won >= wt) {
			uint32_t b = sweet_pt_us(wt, won + 1) / 100;
			b = b < 250 ? b : 249;
			if (sweet_pt.xWake[b] != 0xffff) {
				sweet_pt.xWake[b]++;
			}
			sweet_pt.xWakeN++;
			sweet_pt.xWakeLittle += wc < 6;
		}
	}
	sweet_pt.tAbs = now;
	sweet_pt.tPolls = sweet_pt.tDone = 0;
	sweet_pt.tBegan = false;
	sweet_pt.tOn = on;
	sweet_pt.tPend = sweet_scan.on && sweet_scan.lastSwap != 0 && sweet_scan.shownSwap != sweet_scan.lastSwap;
	if (on) {
		sweet_pt.gTicks++;
		sweet_pt.gPend += sweet_pt.tPend;
		sweet_pt.xTicks++;
		sweet_pt.xPend += sweet_pt.tPend;
	} else {
		sweet_pt.gOff++;
	}
	sweet_pt_give();
}

/* 1114: SwapWait (CA's can_update_ poll, or a wait): its answer */
static void
sweet_pt_wait(IOReturn ret)
{
	if (!sweet_pt_take()) {
		OSIncrementAtomic((volatile SInt32 *)&sweet_pt.xMissed);
		return;
	}
	sweet_pt.tPolls++;
	sweet_pt.gPolls++;
	if (ret == kIOReturnSuccess) {
		sweet_pt.tDone++;
	} else {
		sweet_pt.gPollsBusy++;
	}
	sweet_pt_give();
}

/* 1114: iokit/Kernel/arm/hid/SweetHID.cpp, every touch event that goes out (finger 9 = the command server's swipes) */
extern "C" void sweet_pace_trace_touch(int finger, bool down, bool was, uint64_t now);
void
sweet_pace_trace_touch(int finger, bool down, bool was, uint64_t now)
{
	if (!(sweet_pace_trace & 4) || !sweet_pt_take()) {
		return;
	}
	uint32_t bit = 1u << (finger & 31);
	sweet_pt.tEvents++;
	sweet_pt.gEvents++;
	sweet_pt.tSynth += finger == 9;
	sweet_pt.tEvAbs = now;
	if (down && was && sweet_pt.tPrevAbs != 0 && now > sweet_pt.tPrevAbs) {
		uint32_t us = sweet_pt_us(sweet_pt.tPrevAbs, now), b = us / 250;
		b = b < 256 ? b : 255;
		if (sweet_pt.tDt[b] != 0xffff) {
			sweet_pt.tDt[b]++;
		}
		sweet_pt.tMoves++;
		sweet_pt.tGaps += us > 20000;
	}
	if (down) {
		sweet_pt.tDownMask |= bit;
		sweet_pt.tPrevAbs = now;
	} else {
		sweet_pt.tDownMask &= ~bit;
		sweet_pt.tUpAbs = now;
		sweet_pt.tPrevAbs = 0;
	}
	sweet_pt_give();
}

/* sweet_gpu_submit_v2: entry t0, after the scanout gate t1 */
extern "C" void sweet_pace_trace_submit(int pid, uint32_t gf, uint64_t t0, uint64_t t1);
void
sweet_pace_trace_submit(int pid, uint32_t gf, uint64_t t0, uint64_t t1)
{
	if (pid != sweet_scan.gatePid || pid == 0 || !sweet_pt_take()) {
		return;
	}
	if (sweet_pt.pSub0 == 0) {
		sweet_pt.pSub0 = t0;
	}
	sweet_pt.pSubN++;
	if ((gf & 3u) != 2u) {          /* a display submit (or unflagged): the frame's own, its fence is the SwapEnd's */
		sweet_pt.pSubD = t0;
		sweet_pt.pRel = t1;
	}
	sweet_pt_give();
}

/* SwapEnd taken by the direct scanout (with fLock): ahead = frames not latched yet in front of it */
static void
sweet_pt_swap(uint32_t id, uint64_t now, uint32_t fence, uint32_t ahead)
{
	if (sweet_pace_trace == 0 || !sweet_pt_take()) {
		return;
	}
	auto *f = &sweet_pt.f[id & 7];
	if (f->id != id || f->end != 0) {
		bzero(f, sizeof(*f));   /* no SwapBegin seen for it (trace just turned on) */
		f->id = id;
	}
	f->sub0 = sweet_pt.pSub0;
	f->subD = sweet_pt.pSubD;
	f->rel = sweet_pt.pRel;
	f->end = now;
	f->fence = fence;
	f->ahead = ahead | (sweet_pt.pSubN << 8);
	if (fence == 0 || sweet_gpu_fence_done(fence)) {
		f->done = now;
		sweet_pt.doneAtEnd++;
	}
	sweet_pt.pSub0 = sweet_pt.pSubD = sweet_pt.pRel = 0;
	sweet_pt.pSubN = 0;
	sweet_pt_give();
}

/* scanout thread, with fLock: fences of frames swapped and not yet seen done */
static void
sweet_pt_poll(uint64_t now)
{
	if (!sweet_pt_take()) {
		return;
	}
	for (int i = 0; i < 8; i++) {
		auto *f = &sweet_pt.f[i];
		if (f->end != 0 && f->done == 0 && sweet_gpu_fence_done(f->fence)) {
			f->done = now;
		}
	}
	sweet_pt_give();
}

static void
sweet_pt_flip(uint32_t id, uint64_t now)
{
	if (sweet_pace_trace == 0 || !sweet_pt_take()) {
		return;
	}
	auto *f = &sweet_pt.f[id & 7];
	if (f->id == id && f->end != 0) {
		if (f->done == 0) {
			f->done = now;  /* the flip saw it landed this same look */
		}
		f->flip = now;
	}
	sweet_pt_give();
}

static void
sweet_pt_latch(uint32_t id, uint64_t now, uint64_t per)
{
	if (sweet_pace_trace == 0 || !sweet_pt_take()) {
		return;
	}
	auto *f = &sweet_pt.f[id & 7];
	uint64_t prev = sweet_pt.lastLatch;
	sweet_pt.lastLatch = now;
	uint32_t k = 0;
	if (prev != 0 && now > prev) {
		uint32_t us = sweet_pt_us(prev, now);
		if (us >= 100000) {
			sweet_pt.pauses++;
		} else {
			k = (uint32_t)((now - prev + per / 2) / per);
			k = k < 1 ? 1 : k;
			sweet_pt.per[k >= 4 ? 3 : k - 1]++;
			sweet_pt.n++;
		}
	}
	if (k == 0) {
		bzero(f, sizeof(*f));
		sweet_pt_give();
		return;
	}
	if (f->id != id || f->end == 0 || f->flip == 0) {
		sweet_pt.unmatched++;
		bzero(f, sizeof(*f));
		sweet_pt_give();
		return;
	}
	uint64_t start = f->begin != 0 ? f->begin : f->sub0;
	if (f->begin == 0) {
		sweet_pt.noBegin++;
	}
	if (f->begin != 0 && f->subD != 0 && f->subD < f->begin) {
		sweet_pt.subBeforeBegin++;
	}
	uint64_t done = f->done != 0 ? f->done : f->flip;
	uint32_t st[SWEET_PT_ST];
	st[0] = sweet_pt_us(prev, start);                       /* idle: previous latch -> this frame's SwapBegin */
	st[1] = sweet_pt_us(f->begin, f->subD);                 /* SwapBegin -> display submit (CA's CPU work) */
	st[2] = sweet_pt_us(f->subD, f->rel);                   /* scanout gate */
	st[3] = sweet_pt_us(f->rel != 0 ? f->rel : f->subD, done);     /* submit (released) -> GPU done seen */
	st[4] = sweet_pt_us(done, now);                         /* GPU done -> latch */
	st[5] = sweet_pt_us(done > f->end ? done : f->end, f->flip);  /* done and swapped -> flipped (queue / prev latch) */
	st[6] = sweet_pt_us(f->flip, now);                      /* flip -> latch (the panel edge) */
	st[7] = sweet_pt_us(f->begin, f->end);                  /* SwapBegin -> SwapEnd */
	sweet_pt.nAll++;
	for (int i = 0; i < SWEET_PT_ST; i++) {
		sweet_pt.sumAll[i] += st[i];
	}
	uint32_t perUs = sweet_pt_us(1, 1 + per);
	if (k >= 3) {
		sweet_pt.nSlow++;
		for (int i = 0; i < SWEET_PT_ST; i++) {
			sweet_pt.sumSlow[i] += st[i];
			uint32_t b = st[i] / 500;
			b = b < SWEET_PT_BINS ? b : SWEET_PT_BINS - 1;
			if (sweet_pt.h[i][b] != 0xffff) {
				sweet_pt.h[i][b]++;
			}
		}
		sweet_pt.cIdle += st[0] > perUs;
		sweet_pt.cGpu += st[3] > perUs;
		sweet_pt.cPrevGpu += sweet_pt.prevGpu > perUs;
		sweet_pt.cAhead += (f->ahead & 0xff) >= 2;
		sweet_pt.cWait += st[5] > perUs;
		sweet_pt.cGate += st[2] > 1000;
		if ((sweet_pace_trace & 2) && !(sweet_pace_trace & 4)) {       /* 1114: with 4 the ring has them, uncapped */
			if (sweet_pt.slowN < SWEET_PT_SLOW) {
				auto *r = &sweet_pt.slow[sweet_pt.slowN++];
				r->id = id;
				r->k = k;
				r->ahead = f->ahead & 0xff;
				r->nsub = f->ahead >> 8;
				r->phase = f->begin != 0 && f->tick != 0 ? sweet_pt_us(f->tick, f->begin) : 0;
				r->prevGpu = (uint32_t)sweet_pt.prevGpu;
				memcpy(r->st, st, sizeof(st));
			} else {
				sweet_pt.slowLost++;
			}
		}
	}
	if ((sweet_pace_trace & 4) && (k >= 3 || (sweet_pace_trace & 8))) {
		/* 1114: into the ring (overwrites the oldest; the dump counts what it never printed) */
		auto *r = &sweet_pt.ring[sweet_pt.ringW % SWEET_PT_RING];
		r->latch = now;
		r->id = id;
		memcpy(r->st, st, sizeof(st));
		r->k = (uint8_t)SWEET_PT_MIN(k, 255u);
		r->ahead = (uint8_t)(f->ahead & 0xff);
		r->nsub = (uint8_t)SWEET_PT_MIN(f->ahead >> 8, 255u);
		r->x = f->x;
		sweet_pt.ringW++;
	}
	sweet_pt.prevGpu = st[3];
	bzero(f, sizeof(*f));
	sweet_pt_give();
}

/* 1114: p-th percentile of a histogram (bin index; n = total) */
static uint32_t
sweet_pt_pct(const uint16_t *h, uint32_t bins, uint32_t n, uint32_t pct)
{
	uint32_t want = (n * pct + 99) / 100, acc = 0;
	for (uint32_t i = 0; n != 0 && i < bins; i++) {
		acc += h[i];
		if (acc >= want) {
			return i;
		}
	}
	return 0;
}

/*
 * 1114: kern.sweet_pace_dump=1 (bsd/dev/sweet_gpu.c, the sysctl caller's thread): print the ring since the last dump,
 * one "SWEET PACE: f" line per frame with its latch time. The records are copied out under the try-lock (hooks that
 * find it taken meanwhile drop their update), printed after. Returns the number printed.
 * 1118: the kernel log cuts a message at 255 bytes (the 1114 line lost everything after "| disp ru" and its
 * newline), so each record is printed as four lines f1..f4, each starting "SWEET PACE: fN <latch s.ms> id <id>",
 * in that order (realistic lengths 100-170 bytes; even with every field at its type's maximum each stays under
 * 255): f1 v + stages, f2 tick classes + swapper, f3 disp/rs/sb run/wait, f4 touch + ahead/subs.
 * tools-claude/pace-k5.py joins them by (latch, id). The header line is split the same way (dump / dump-key).
 */
extern "C" uint32_t sweet_pace_dump(void);
uint32_t
sweet_pace_dump(void)
{
	struct sweet_pt_rec *b = (struct sweet_pt_rec *)IOMallocData(sizeof(struct sweet_pt_rec) * SWEET_PT_RING);
	if (b == NULL) {
		return 0;
	}
	int tries = 0;
	while (!sweet_pt_take()) {
		if (++tries > 200) {
			IOFreeData(b, sizeof(struct sweet_pt_rec) * SWEET_PT_RING);
			IOLog("SWEET PACE: dump: trace word busy\n");
			return 0;
		}
		IOSleep(1);
	}
	uint64_t w = sweet_pt.ringW, r = sweet_pt.ringR, lost = 0;
	if (w - r > SWEET_PT_RING) {
		lost = w - r - SWEET_PT_RING;
		r = w - SWEET_PT_RING;
	}
	uint32_t n = (uint32_t)(w - r);
	for (uint32_t i = 0; i < n; i++) {
		b[i] = sweet_pt.ring[(r + i) % SWEET_PT_RING];
	}
	sweet_pt.ringR = w;
	sweet_pt.ringLost += lost;
	uint32_t missed = sweet_pt.xMissed;
	sweet_pt_give();
	IOLog("SWEET PACE: dump n %u lost %llu (trace %#x; ms; 1118: 4 lines f1..f4 per frame; missed updates %u)\n", n,
	    lost, sweet_pace_trace, missed);
	IOLog("SWEET PACE: dump-key tick classes: swap/busy = CA polled SwapWait, all Busy/none = no poll, no swap/ok = "
	    "polled done, no swap; pend = newest swap not latched at the tick; run/wait = big/little ms\n");
#define PX(a) (a) / 1000, (a) % 1000 / 100
	for (uint32_t i = 0; i < n; i++) {
		auto *e = &b[i];
		auto *x = &e->x;
		uint64_t ns;
		absolutetime_to_nanoseconds(e->latch, &ns);
		char oc[16];
		if (x->onCore == 0xffffffffu) {
			strlcpy(oc, "pre", sizeof(oc));
		} else {
			snprintf(oc, sizeof(oc), "%u.%u", PX(x->onCore));
		}
		/* 1118: four messages (each under the kernel log's 255-byte cut), same latch + id, in this order */
		unsigned long long sec = ns / 1000000000ULL, msec = ns / 1000000ULL % 1000;
		IOLog("SWEET PACE: f1 %llu.%03llu id %u v %u | idle %u.%u sub %u.%u gate %u.%u gpu %u.%u done->latch %u.%u "
		    "(wait %u.%u flip->latch %u.%u)\n",
		    sec, msec, e->id, e->k, PX(e->st[0]), PX(e->st[1]), PX(e->st[2]),
		    PX(e->st[3]), PX(e->st[4]), PX(e->st[5]), PX(e->st[6]));
		IOLog("SWEET PACE: f2 %llu.%03llu id %u | ticks %u swap-gap busy %u none %u ok %u pend %u off %u polls %u/%u "
		    "busy | tick->begin %u.%u on-core %s wait %u.%u cpu %u cls %u pend-at-tick %u\n",
		    sec, msec, e->id, x->ticks, x->tBusy, x->tNone, x->tOk, x->tPend,
		    x->tOff, x->polls, x->pollsBusy, PX(x->tickBegin), oc, PX(x->curWait), x->cpu, x->cls, x->pendAtTick);
		IOLog("SWEET PACE: f3 %llu.%03llu id %u | disp run %u.%u/%u.%u wait %u.%u/%u.%u | rs run %u.%u/%u.%u wait "
		    "%u.%u/%u.%u | sb run %u.%u/%u.%u wait %u.%u/%u.%u\n",
		    sec, msec, e->id,
		    PX(x->gap[0][0]), PX(x->gap[0][1]), PX(x->gap[0][2]), PX(x->gap[0][3]),
		    PX(x->gap[1][0]), PX(x->gap[1][1]), PX(x->gap[1][2]), PX(x->gap[1][3]),
		    PX(x->gap[2][0]), PX(x->gap[2][1]), PX(x->gap[2][2]), PX(x->gap[2][3]));
		IOLog("SWEET PACE: f4 %llu.%03llu id %u | touch down %u up %u ev %u n %u | ahead %u subs %u\n",
		    sec, msec, e->id, x->down, x->upAgo, x->evAgo, x->events, e->ahead, e->nsub);
		if ((i & 7) == 7) {
			IOSleep(2);     /* (1118: every 8 records = 32 lines, as 1114's every 32 lines) */
		}
	}
#undef PX
	IOFreeData(b, sizeof(struct sweet_pt_rec) * SWEET_PT_RING);
	return n;
}

static uint32_t
sweet_pt_p95(const uint16_t *h, uint32_t n)
{
	uint32_t want = (n * 95 + 99) / 100, acc = 0;
	for (uint32_t i = 0; n != 0 && i < SWEET_PT_BINS; i++) {
		acc += h[i];
		if (acc >= want) {
			return i * 5 + 5;       /* upper edge, 0.1 ms */
		}
	}
	return 0;
}

/* with fLock, from the 5 s stats */
static void
sweet_pt_line(void)
{
	if (sweet_pace_trace == 0 || !sweet_pt_take()) {
		return;
	}
	if (sweet_pt.n == 0 && sweet_pt.unmatched == 0 && (!(sweet_pace_trace & 4) || sweet_pt.xTicks == 0)) {
		sweet_pt_give();
		return;
	}
	uint32_t ma[SWEET_PT_ST], ms[SWEET_PT_ST], p[SWEET_PT_ST];
	for (int i = 0; i < SWEET_PT_ST; i++) {
		ma[i] = sweet_pt.nAll ? (uint32_t)(sweet_pt.sumAll[i] / sweet_pt.nAll / 100) : 0;     /* 0.1 ms */
		ms[i] = sweet_pt.nSlow ? (uint32_t)(sweet_pt.sumSlow[i] / sweet_pt.nSlow / 100) : 0;
		p[i] = sweet_pt_p95(sweet_pt.h[i], sweet_pt.nSlow);
	}
#define PT1(a) (a) / 10, (a) % 10
#define PT2(i) PT1(ms[i]), PT1(p[i])
	IOLog("SWEET PACE: 5s frames %u | vsyncs 1:%u 2:%u 3:%u 4+:%u | pauses %u unmatched %u | slow(3+) n %u mean/p95 ms: "
	    "idle %u.%u/%u.%u | swap->sub %u.%u/%u.%u | gate %u.%u/%u.%u | sub->gpudone %u.%u/%u.%u | gpudone->latch %u.%u/%u.%u "
	    "(wait %u.%u/%u.%u flip->latch %u.%u/%u.%u) | swap->swapend %u.%u/%u.%u | slow with: idle>1v %u gpu>1v %u "
	    "prevgpu>1v %u ahead>=2 %u wait>1v %u gate>1ms %u\n",
	    sweet_pt.n, sweet_pt.per[0], sweet_pt.per[1], sweet_pt.per[2], sweet_pt.per[3], sweet_pt.pauses, sweet_pt.unmatched,
	    sweet_pt.nSlow, PT2(0), PT2(1), PT2(2), PT2(3), PT2(4), PT2(5), PT2(6), PT2(7), sweet_pt.cIdle, sweet_pt.cGpu,
	    sweet_pt.cPrevGpu, sweet_pt.cAhead, sweet_pt.cWait, sweet_pt.cGate);
	IOLog("SWEET PACE: 5s all n %u mean ms: idle %u.%u | swap->sub %u.%u | gate %u.%u | sub->gpudone %u.%u | "
	    "gpudone->latch %u.%u (wait %u.%u flip->latch %u.%u) | swap->swapend %u.%u | done at SwapEnd %u | sub before "
	    "SwapBegin %u | no SwapBegin %u | slow lines %u lost %u\n", sweet_pt.nAll, PT1(ma[0]), PT1(ma[1]), PT1(ma[2]),
	    PT1(ma[3]), PT1(ma[4]), PT1(ma[5]), PT1(ma[6]), PT1(ma[7]), sweet_pt.doneAtEnd, sweet_pt.subBeforeBegin,
	    sweet_pt.noBegin, sweet_pt.slowN, sweet_pt.slowLost);
	for (uint32_t j = 0; j < sweet_pt.slowN; j++) {
		auto *r = &sweet_pt.slow[j];
		uint32_t s[SWEET_PT_ST];
		for (int i = 0; i < SWEET_PT_ST; i++) {
			s[i] = r->st[i] / 100;
		}
		IOLog("SWEET PACE: slow swap %u vsyncs %u | idle %u.%u | swap->sub %u.%u | gate %u.%u | sub->gpudone %u.%u | "
		    "gpudone->latch %u.%u (wait %u.%u flip->latch %u.%u) | swap->swapend %u.%u | ahead %u | submits %u | "
		    "prev gpu %u.%u | SwapBegin %u.%u ms after tick\n", r->id, r->k, PT1(s[0]), PT1(s[1]), PT1(s[2]), PT1(s[3]),
		    PT1(s[4]), PT1(s[5]), PT1(s[6]), PT1(s[7]), r->ahead, r->nsub, PT1(r->prevGpu / 100), PT1(r->phase / 100));
	}
#undef PT2
#undef PT1
	if (sweet_pace_trace & 4) {
		/* 1114 */
		uint32_t wn = sweet_pt.xWakeN, mv = sweet_pt.tMoves;
		uint32_t w50 = sweet_pt_pct(sweet_pt.xWake, 250, wn, 50), w95 = sweet_pt_pct(sweet_pt.xWake, 250, wn, 95);
		uint32_t d[4] = { sweet_pt_pct(sweet_pt.tDt, 256, mv, 5), sweet_pt_pct(sweet_pt.tDt, 256, mv, 50),
			          sweet_pt_pct(sweet_pt.tDt, 256, mv, 95), 0 };
		for (int i = 255; mv != 0 && i >= 0; i--) {
			if (sweet_pt.tDt[i] != 0) {
				d[3] = (uint32_t)i;
				break;
			}
		}
		IOLog("SWEET PACE: 5s ticks %u (CA on) swap %u busy %u none %u ok %u off %u | newest swap pending at tick %u | "
		    "tick->CA display thread on core n %u p50/p95 %u.%u/%u.%u ms (on little %u) | touch events %u (synthetic %u) "
		    "moves %u dt p5/p50/p95/max %u.%02u/%u.%02u/%u.%02u/%u.%02u ms gaps>20ms %u | ring %llu unread, lost %llu | "
		    "missed %u\n", sweet_pt.xTicks, sweet_pt.xSwap, sweet_pt.xBusy, sweet_pt.xNone, sweet_pt.xOk, sweet_pt.xOff,
		    sweet_pt.xPend, wn, w50 / 10, w50 % 10, w95 / 10, w95 % 10, sweet_pt.xWakeLittle, sweet_pt.tEvents,
		    sweet_pt.tSynth, mv, d[0] / 4, d[0] % 4 * 25, d[1] / 4, d[1] % 4 * 25, d[2] / 4, d[2] % 4 * 25,
		    d[3] / 4, d[3] % 4 * 25, sweet_pt.tGaps, sweet_pt.ringW - sweet_pt.ringR, sweet_pt.ringLost, sweet_pt.xMissed);
		sweet_pt.xTicks = sweet_pt.xSwap = sweet_pt.xBusy = sweet_pt.xNone = sweet_pt.xOk = sweet_pt.xPend = 0;
		sweet_pt.xOff = sweet_pt.xWakeN = sweet_pt.xWakeLittle = 0;
		bzero(sweet_pt.xWake, sizeof(sweet_pt.xWake));
		sweet_pt.tEvents = sweet_pt.tSynth = sweet_pt.tMoves = sweet_pt.tGaps = 0;
		bzero(sweet_pt.tDt, sizeof(sweet_pt.tDt));
	}
	uint64_t ll = sweet_pt.lastLatch, pg = sweet_pt.prevGpu;
	sweet_pt.n = sweet_pt.pauses = sweet_pt.unmatched = sweet_pt.doneAtEnd = sweet_pt.subBeforeBegin = sweet_pt.noBegin = 0;
	bzero(sweet_pt.per, sizeof(sweet_pt.per));
	bzero(sweet_pt.sumAll, sizeof(sweet_pt.sumAll));
	bzero(sweet_pt.sumSlow, sizeof(sweet_pt.sumSlow));
	bzero(sweet_pt.h, sizeof(sweet_pt.h));
	sweet_pt.nAll = sweet_pt.nSlow = 0;
	sweet_pt.cIdle = sweet_pt.cGpu = sweet_pt.cPrevGpu = sweet_pt.cAhead = sweet_pt.cWait = sweet_pt.cGate = 0;
	sweet_pt.slowN = sweet_pt.slowLost = 0;
	sweet_pt.lastLatch = ll;
	sweet_pt.prevGpu = pg;
	sweet_pt_give();
}

#define SWEET_SF_BINS   1000                            /* 0.1 ms bins to 100 ms */
static struct {
	uint64_t lastLatch, prevIntv;
	uint32_t per[4], pauses, repeats, n, tn;
	uint64_t jitAbs, maxAbs;
	uint16_t hist[SWEET_SF_BINS];
	uint16_t thist[200];                            /* touch -> latch, 1 ms bins */
} sweet_sf;

static void
sweet_scan_frame_latched(AppleCLCD *fb, uint64_t now, uint64_t swapAbs)
{
	uint64_t per = fb->fFcPeriod, ns;
	if (per == 0) {
		nanoseconds_to_absolutetime(fb->fHz == 90 ? 11111111ULL : 16666667ULL, &per);
	}
	uint64_t t0 = sweet_hid_touch_abs[0], t1 = sweet_hid_touch_abs[1];
	uint64_t t = t0 != 0 && t0 <= swapAbs ? t0 : (t1 != 0 && t1 <= swapAbs ? t1 : 0);
	if (t != 0 && now > t) {
		absolutetime_to_nanoseconds(now - t, &ns);
		if (ns < 200 * NSEC_PER_MSEC) {
			sweet_sf.thist[ns / NSEC_PER_MSEC]++;
			sweet_sf.tn++;
		}
	}
	if (sweet_sf.lastLatch != 0 && now > sweet_sf.lastLatch) {
		uint64_t iv = now - sweet_sf.lastLatch;
		absolutetime_to_nanoseconds(iv, &ns);
		if (ns >= 100 * NSEC_PER_MSEC) {
			sweet_sf.pauses++;
			sweet_sf.prevIntv = 0;
		} else {
			uint64_t k = (iv + per / 2) / per;
			sweet_sf.per[k <= 1 ? 0 : (k >= 4 ? 3 : k - 1)]++;
			sweet_sf.repeats += k >= 3;
			sweet_sf.hist[ns / 100000]++;
			sweet_sf.n++;
			if (iv > sweet_sf.maxAbs) {
				sweet_sf.maxAbs = iv;
			}
			if (sweet_sf.prevIntv != 0) {
				sweet_sf.jitAbs += iv > sweet_sf.prevIntv ? iv - sweet_sf.prevIntv : sweet_sf.prevIntv - iv;
			}
			sweet_sf.prevIntv = iv;
		}
	}
	sweet_sf.lastLatch = now;
}

static uint32_t
sweet_sf_pct(const uint16_t *h, uint32_t bins, uint32_t n, uint32_t pct)
{
	uint32_t want = (n * pct + 99) / 100, acc = 0;
	for (uint32_t i = 0; n != 0 && i < bins; i++) {
		acc += h[i];
		if (acc >= want) {
			return i;
		}
	}
	return 0;
}

static void
sweet_sf_line_locked(void)
{
	uint32_t n = sweet_sf.n;
	uint32_t p50 = sweet_sf_pct(sweet_sf.hist, SWEET_SF_BINS, n, 50), p95 = sweet_sf_pct(sweet_sf.hist, SWEET_SF_BINS, n, 95);
	uint32_t t50 = sweet_sf_pct(sweet_sf.thist, 200, sweet_sf.tn, 50), t95 = sweet_sf_pct(sweet_sf.thist, 200, sweet_sf.tn, 95);
	uint64_t mx = 0, jit = 0;
	absolutetime_to_nanoseconds(sweet_sf.maxAbs, &mx);
	absolutetime_to_nanoseconds(sweet_sf.jitAbs, &jit);
	jit = n > 1 ? jit / 1000 / (n - 1) : 0;
	IOLog("SWEET SCANOUT: 5s frames: latches %u | vsyncs 1:%u 2:%u 3:%u 4+:%u | p50 %u.%u p95 %u.%u max %llu.%llu ms | "
	    "jitter %llu us | repeats>=3 %u | pauses %u | touch->latch n %u p50 %u p95 %u ms\n", n, sweet_sf.per[0],
	    sweet_sf.per[1], sweet_sf.per[2], sweet_sf.per[3], p50 / 10, p50 % 10, p95 / 10, p95 % 10, mx / 1000000,
	    mx / 100000 % 10, jit, sweet_sf.repeats, sweet_sf.pauses, sweet_sf.tn, t50, t95);
	uint64_t last = sweet_sf.lastLatch, prev = sweet_sf.prevIntv;
	bzero(&sweet_sf, sizeof(sweet_sf));
	sweet_sf.lastLatch = last;
	sweet_sf.prevIntv = prev;
}

static void
sweet_scan_wake_locked(AppleCLCD *fb)
{
	if (sweet_scan.on && sweet_scan.flipping != NULL) {
		IOLockWakeup(fb->fLock, &sweet_scan, false);
	}
}

/* With fLock, from the scanout thread: latch, then the next flip. False: nothing in flight. */
static bool
sweet_scan_step_locked(AppleCLCD *fb, uint64_t now)
{
	if (__improbable(sweet_pace_trace)) {
		sweet_pt_poll(now);     /* 1113: GPU done of the frames swapped and not flipped yet */
	}
	if (sweet_scan.flipping != NULL) {
		/*
		 * 0979: on screen once INTF1's frame counter (0x6b8ac, the one that works; the tear-check TE counter reads 0)
		 * has moved past the flush and the VIG flush bits are clear; or after 2 frames whatever the bits say.
		 */
		uint32_t frames = sweet_mdp_rd(SWEET_INTF1 + INTF_FRAME_COUNT) - sweet_scan.flipFrame;
		uint32_t chkMask = sweet_scan.flipFlushMask ? sweet_scan.flipFlushMask : MDP_FLUSH_VIG01;
		bool bits = (sweet_mdp_rd(MDP_CTL(0) + MDP_CTL_FLUSH) & chkMask) == 0;
		if (!(frames >= 2 || (frames >= 1 && bits))) {
			return true;
		}
		sweet_scan.stLatchFc += !bits;
		SWEET_TRACE(SWT_SCAN_LATCH, sweet_scan.flipSwap, sweet_scan.flipSeq, now - sweet_scan.flipSwapAbs, frames);  /* 0994 */
		fb->swapDone(now, 3);   /* 0987: the flipped frame is on screen */
		sweet_scan_drop_frame(&sweet_scan.shown, &sweet_scan.shownAux);
		sweet_scan.shown = sweet_scan.flipping;
		sweet_scan.shownAux = sweet_scan.flipAux;
		sweet_scan.flipping = NULL;
		sweet_scan_aux_clear(&sweet_scan.flipAux);
		sweet_scan.shownSeq = sweet_scan.flipSeq;
		sweet_scan_word_locked((uint32_t)sweet_scan.shownSeq);     /* 0989: the CP's wait goes on */
		sweet_scan.shownSwap = sweet_scan.flipSwap;
		uint64_t l = now - sweet_scan.flipSwapAbs;
		sweet_scan_frame_latched(fb, now, sweet_scan.flipSwapAbs);    /* 1044 */
		sweet_tt_latch(sweet_scan.flipSwap, now);       /* 1107 */
		if (__improbable(sweet_pace_trace)) {
			uint64_t per = fb->fFcPeriod;   /* 1113: as sweet_scan_frame_latched */
			if (per == 0) {
				nanoseconds_to_absolutetime(fb->fHz == 90 ? 11111111ULL : 16666667ULL, &per);
			}
			sweet_pt_latch(sweet_scan.flipSwap, now, per);
		}
		OSAddAtomic64(1, &sweet_fb_frames);    /* 1060 */
		fb->wakeFrameLatched();               /* DSP-17 */
		sweet_scan.stLatched++;
		sweet_scan.stLatchN++;
		sweet_scan.stLatchAbs += l;
		if (l > sweet_scan.stLatchMax) {
			sweet_scan.stLatchMax = l;
		}
		if (sweet_scan_adapt && !sweet_scan.tribuf) {
			uint64_t per = fb->fFcPeriod;
			if (per == 0) nanoseconds_to_absolutetime(fb->fHz == 90 ? 11111111ULL : 16666667ULL, &per);
			bool miss = frames >= 2 || sweet_scan.laterN > 0 || (per != 0 && l > per + (per >> 2));
			if (miss) {
				sweet_scan.adaptActive = true;
				sweet_scan.adaptOnTime = 0;
			} else if (sweet_scan.adaptActive && ++sweet_scan.adaptOnTime >= 10) {
				sweet_scan.adaptActive = false;
				sweet_scan.adaptOnTime = 0;
			}
		}
		IOLockWakeup(fb->fLock, &sweet_scan.shownSeq, false);
	}
	SweetSurface *s = sweet_scan.next;
	if (s == NULL) {
		return false;
	}
	if (sweet_gpu_fence_wait_soft(sweet_scan.nextFence, 0) != 0) {
		uint64_t ns;
		absolutetime_to_nanoseconds(now - sweet_scan.nextAbs, &ns);
		if (ns > 200 * NSEC_PER_MSEC) {
			sweet_scan.stLate++;            /* the GPU never got there: not shown */
			if (sweet_scan_adapt && !sweet_scan.tribuf) {
				sweet_scan.adaptActive = true;
				sweet_scan.adaptOnTime = 0;
			}
			sweet_scan_word_locked((uint32_t)sweet_scan.nextSeq);     /* 0991: its CP waiters go on */
			sweet_scan_drop_frame(&sweet_scan.next, &sweet_scan.nextAux);
			sweet_scan_pop_locked();
			IOLockWakeup(fb->fLock, &sweet_scan.shownSeq, false);
			return false;
		}
		return true;
	}
	sweet_scan.stFenceAbs += now - sweet_scan.nextAbs;
	sweet_scan_aux sAux = sweet_scan.nextAux;
	/* drawn: a frame the CPU wrote (seed bumped) is cleaned first, for a RAM slot or cached SMMU surface */
	if (s->scanSlot != 0) {
		uint32_t n = s->scanSlot - 1;
		uint32_t seed = s->state != NULL ? *(volatile uint32_t *)((uint8_t *)s->state->getBytesNoCopy() + 0xc) : 0;
		if (n < SWEET_SCAN_SLOTS && sweet_scan.seed[n] != seed) {
			sweet_scan.seed[n] = seed;
			if (!s->ubwcLive && OSDynamicCast(IOBufferMemoryDescriptor, s->memory) != NULL &&
			    (sweet_surf_coh_get() == 0 || !__atomic_load_n(&s->cohClean, __ATOMIC_ACQUIRE))) {
				uintptr_t va = s->kernelAddress();
				if (va != 0) {
					flush_dcache64((addr64_t)va, (unsigned)((uint64_t)s->bytesPerRow * s->height), FALSE);
					sweet_scan.stClean++;
				}
			}
		}
	} else if (sAux.nl >= 1 && sAux.nl <= SWEET_SCAN_MAX_LAYERS && sAux.ly[sAux.nl - 1].needClean &&
	    !s->ubwcLive && OSDynamicCast(IOBufferMemoryDescriptor, s->memory) != NULL) {
		uintptr_t va = s->kernelAddress();
		if (va != 0) {
			uint64_t clen = s->planeCount >= 2 ? s->allocSize : (uint64_t)s->bytesPerRow * s->height;
			flush_dcache64((addr64_t)va, (unsigned)clen, FALSE);
			sweet_scan.stClean++;
		}
	}
	for (uint32_t ci = 0; ci + 1 < sAux.nl; ci++) {
		SweetSurface *s0 = sAux.ly[ci].s;
		if (s0 == NULL) {
			continue;
		}
		if (s0->scanSlot != 0) {
			uint32_t n0 = s0->scanSlot - 1;
			uint32_t seed0 = s0->state != NULL ? *(volatile uint32_t *)((uint8_t *)s0->state->getBytesNoCopy() + 0xc) : 0;
			if (n0 < SWEET_SCAN_SLOTS && sweet_scan.seed[n0] != seed0) {
				sweet_scan.seed[n0] = seed0;
				if (!s0->ubwcLive && OSDynamicCast(IOBufferMemoryDescriptor, s0->memory) != NULL &&
				    (sweet_surf_coh_get() == 0 || !__atomic_load_n(&s0->cohClean, __ATOMIC_ACQUIRE))) {
					uintptr_t va = s0->kernelAddress();
					if (va != 0) {
						flush_dcache64((addr64_t)va, (unsigned)((uint64_t)s0->bytesPerRow * s0->height), FALSE);
						sweet_scan.stClean++;
					}
				}
			}
		} else if (sAux.ly[ci].needClean && !s0->ubwcLive && OSDynamicCast(IOBufferMemoryDescriptor, s0->memory) != NULL) {
			uintptr_t va = s0->kernelAddress();
			if (va != 0) {
				uint64_t clen = s0->planeCount >= 2 ? s0->allocSize : (uint64_t)s0->bytesPerRow * s0->height;
				flush_dcache64((addr64_t)va, (unsigned)clen, FALSE);
				sweet_scan.stClean++;
			}
		}
	}
	if (sweet_scan.corners && !sweet_hw_corners_can_stage(fb, &sAux) &&
	    sAux.nl <= 1 && !sAux.ly[0].isYuv && s->pixelFormat == 0x42475241u) {
		if (s->ubwcLive) {
			sweet_ubwc_st.corners++;        /* 1111: CPU writes into compressed planes would show as garbage */
		} else {
			sweet_scan_corners(fb, s);      /* 0986 */
		}
	}
	sweet_scan.next = NULL;
	sweet_scan_aux_clear(&sweet_scan.nextAux);
	uint64_t sSeq = sweet_scan.nextSeq, sAbs = sweet_scan.nextAbs;    /* 0979: a newer frame may come while entering */
	uint32_t sSwap = sweet_scan.nextSwap;
	sweet_scan_pop_locked();        /* 0991: the next queued frame (gate 2) waits for this one's latch */
	if (!sweet_scan.geom) {
		/* the first direct frame: switch the pipes (they show s once it returns) */
		sweet_scan.entering = true;
		IOLockUnlock(fb->fLock);
		bool ok = sweet_scan_enter(fb, s, &sAux);
		IOLockLock(fb->fLock);
		sweet_scan.entering = false;
		if (!ok || !sweet_scan.on) {
			sweet_scan_drop_frame(&s, &sAux);
			if (ok) {
				IOLockUnlock(fb->fLock);
				sweet_scan_leave(fb, "scanout off");
				IOLockLock(fb->fLock);
			} else {
				sweet_scan.on = false;
				IOLog("SWEET SCANOUT: the pipes could not be switched: off\n");
			}
			IOLockWakeup(fb->fLock, &sweet_scan.shownSeq, false);
			return false;
		}
		if (!sweet_scan.geom) {
			sweet_scan_drop_frame(&s, &sAux);       /* switched back meanwhile (a non-slot frame) */
			return false;
		}
		sweet_scan_drop_frame(&sweet_scan.shown, &sweet_scan.shownAux);
		sweet_scan.shown = s;
		sweet_scan.shownAux = sAux;
		sweet_scan.shownSeq = sSeq;
		sweet_scan_word_locked((uint32_t)sweet_scan.shownSeq);
		sweet_scan.shownSwap = sSwap;
		sweet_scan.stFlips++;
		sweet_scan.stLatched++;
		sweet_scan.stLatchN++;
		sweet_scan.stLatchAbs += mach_absolute_time() - sAbs;
		sweet_sf.lastLatch = 0;         /* 1044: the pipes switched: a new run of latches */
		SWEET_TRACE(SWT_SCAN_LATCH, sSwap, sSeq, mach_absolute_time() - sAbs, 0);    /* 0994: pipes switched to it */
		fb->wakeFrameLatched();               /* DSP-17: first direct-scanout wake frame latched */
		IOLockWakeup(fb->fLock, &sweet_scan.shownSeq, false);
		return sweet_scan.next != NULL;
	}
	uint32_t fmask = MDP_FLUSH_VIG01;
	if (sAux.nl >= 1 && sAux.nl <= SWEET_SCAN_MAX_LAYERS) {
		uint32_t ndma = 0, nvig = 0;
		fmask = sweet_mdp_stage_layers(fb, s, &sAux, &ndma, &nvig);
		sweet_scan_count_ssplit_locked(sAux.nl, ndma, nvig);
	} else if (sweet_mdp.ssplit_mode != 0) {
		fmask = sweet_mdp_ssplit_exit_to_dual(s);
		sweet_scan.stride = s->bytesPerRow;
	} else if (s->ubwcLive || sweet_mdp.ufmt) {
		sweet_mdp_scan_addr(s);         /* 1111: a UBWC surface, or the first linear one after it */
	} else {
		sweet_mdp_wr(MDP_VIG(0) + SSPP_SRC0, (uint32_t)s->scanPA);
		sweet_mdp_wr(MDP_VIG(1) + SSPP_SRC0, (uint32_t)s->scanPA);
	}
	sweet_scan.flipFrame = sweet_mdp_rd(SWEET_INTF1 + INTF_FRAME_COUNT);
	sweet_scan.flipFlushMask = fmask;
	sweet_mdp_wr(MDP_CTL(0) + MDP_CTL_FLUSH, fmask | sweet_cm_flip_locked());    /* 1116: + DSPP0/1 PCC */
	SWEET_TRACE(SWT_SCAN_FLIP, sSwap, sSeq, now - sAbs, sweet_scan.flipFrame);    /* 0994 */
	sweet_scan.flipping = s;
	sweet_scan.flipAux = sAux;
	sweet_scan.flipSeq = sSeq;
	sweet_scan.flipSwap = sSwap;
	if (__improbable(sweet_pace_trace)) {
		sweet_pt_flip(sSwap, now);      /* 1113 */
	}
	sweet_scan.flipSwapAbs = sAbs;
	sweet_scan.flipAbs = now;
	sweet_scan.stFlips++;
	return true;
}

/* With fLock: one line every 5 s while frames come. */
static void
sweet_scan_stats_locked(uint64_t now)
{
	uint64_t ns;
	if (sweet_scan.stWin == 0) {
		sweet_scan.stWin = now;
		return;
	}
	absolutetime_to_nanoseconds(now - sweet_scan.stWin, &ns);
	if (ns < 5 * NSEC_PER_SEC) {
		return;
	}
	sweet_scan.stWin = now;
	if (sweet_surface_ubwc_boot() != 0) {
		sweet_ubwc_stats_locked();      /* 1111 */
	}
	if (sweet_mdpmmu_active()) {
		sweet_scan.wantReap = true;     /* DSP-01: reap stale idle SMMU slots outside fLock */
	}
	if (sweet_scan.stLayers2 != 0 || sweet_scan.stLayers3 != 0 || sweet_scan.stLayersFail != 0 || sweet_scan.stSsplit1 != 0) {
		IOLog("SWEET SCANOUT: 5s ssplit (DSP-01/02/05/09): 3-layer %u 2-layer %u fail %u 1-layer %u | dma1 %u dma2 %u dma3 %u mix %u vig_sc %u vig_yuv %u vig_p010 %u | mode %u mdp_layers %#x ds %u/%u sw %u\n",
		    sweet_scan.stLayers3, sweet_scan.stLayers2, sweet_scan.stLayersFail, sweet_scan.stSsplit1,
		    sweet_scan.stDma1, sweet_scan.stDma2, sweet_scan.stDma3, sweet_scan.stDmaMix,
		    sweet_scan.stVigScale, sweet_scan.stVigYuv, sweet_scan.stVigP010, sweet_mdp.ssplit_mode, sweet_mdp_layers,
		    sweet_mdp_ds_mode, sweet_mdp.ds_on, sweet_mdp.ds_switches);
		sweet_scan.stLayers3 = sweet_scan.stLayers2 = sweet_scan.stLayersFail = sweet_scan.stSsplit1 = 0;
		sweet_scan.stDma1 = sweet_scan.stDma2 = sweet_scan.stDma3 = sweet_scan.stDmaMix = 0;
		sweet_scan.stVigScale = sweet_scan.stVigYuv = sweet_scan.stVigP010 = 0;
	}
	if (sweet_scan.stFrames == 0 && sweet_scan.stNonslot == 0) {
		return;
	}
	uint64_t fw = 0, lat = 0, lmax = 0;
	absolutetime_to_nanoseconds(sweet_scan.stFenceAbs, &fw);
	absolutetime_to_nanoseconds(sweet_scan.stLatchAbs, &lat);
	absolutetime_to_nanoseconds(sweet_scan.stLatchMax, &lmax);
	IOLog("SWEET SCANOUT: 5s: frames %u flips %u latched %u dropped %u nonslot %u late %u | fence %llu us swap->latch %llu "
	    "us max %llu us | bp %u timeout %u | swapwait %u timeout %u newest %u | chain %u-%u | clean %u enter %u leave %u held %u "
	    "latch-fc %u | %s\n",
	    sweet_scan.stFrames, sweet_scan.stFlips, sweet_scan.stLatched, sweet_scan.stDropped, sweet_scan.stNonslot,
	    sweet_scan.stLate, sweet_scan.stFlips ? fw / 1000 / sweet_scan.stFlips : 0,
	    sweet_scan.stLatchN ? lat / 1000 / sweet_scan.stLatchN : 0, lmax / 1000, sweet_scan.stBp, sweet_scan.stBpTimeout,
	    sweet_scan.stWait, sweet_scan.stWaitTimeout, sweet_scan.stWaitNewest, sweet_scan.stDepthMin, sweet_scan.stDepthMax,
	    sweet_scan.stClean, sweet_scan.stEnter, sweet_scan.stLeave,
	    sweet_scan.stHold, sweet_scan.stLatchFc, sweet_scan.geom ? "direct" : "panel buffer");
	sweet_sf_line_locked();         /* 1044 */
	sweet_tt_line();                /* 1107 */
	sweet_pt_line();                /* 1113 */
	{
		uint64_t gw = 0;    /* 0985 */
		absolutetime_to_nanoseconds(sweet_scan.stGateAbs, &gw);
		uint64_t cw = 0;    /* 0986 */
		absolutetime_to_nanoseconds(sweet_scan.stCornerAbs, &cw);
		IOLog("SWEET SCANOUT: 5s gate %u: submits %u waited %u (avg %llu us) timeout %u | aux %u (to %u) | cp waits %u released %u queued %u "
		    "overflow %u | corners %u (avg %llu us) hw %u | flag display %u bare %u unflagged %u\n", sweet_scan.gate, sweet_scan.stGate,
		    sweet_scan.stGateWait, sweet_scan.stGateWait ? gw / 1000 / sweet_scan.stGateWait : 0, sweet_scan.stGateTimeout,
		    sweet_scan.stAuxGateWait, sweet_scan.stAuxGateTimeout,
		    sweet_scan.stGpuWait, sweet_scan.stGpuRelease, sweet_scan.stQueued, sweet_scan.stOverflow, sweet_scan.stCorners,
		    sweet_scan.stCorners ? cw / 1000 / sweet_scan.stCorners : 0, sweet_scan.stHwCorners, sweet_scan.stFlagDisp, sweet_scan.stFlagBare,
		    sweet_scan.stUnflagged);
		sweet_scan.stFlagDisp = sweet_scan.stFlagBare = sweet_scan.stUnflagged = 0;     /* 1104 */
		sweet_scan.stGpuWait = sweet_scan.stGpuRelease = 0;    /* 1110: queued / overflow reset below (tribuf line) */
		sweet_scan.stCornerAbs = 0;
		sweet_scan.stCorners = 0;
		sweet_scan.stHwCorners = 0;
		sweet_scan.stGateAbs = 0;
		sweet_scan.stGate = sweet_scan.stGateWait = sweet_scan.stGateTimeout = 0;
		sweet_scan.stAuxGateWait = sweet_scan.stAuxGateTimeout = 0;
	}
	if (sweet_scan.gate == 3 || sweet_scan.st3Id != 0 || sweet_scan.st3NoId != 0) {
		/* 1105: gate 3; surfaces = distinct surfaces among the last 8 slot frames (CA's chain) */
		uint32_t nd = 0;
		for (uint32_t i = 0; i < 8; i++) {
			bool dup = sweet_scan.chain[i] == 0;
			for (uint32_t j = 0; j < i && !dup; j++) {
				dup = sweet_scan.chain[j] == sweet_scan.chain[i];
			}
			nd += !dup;
		}
		uint64_t w3 = 0;
		absolutetime_to_nanoseconds(sweet_scan.st3Abs, &w3);
		uint32_t nw = sweet_scan.st3Shown + sweet_scan.st3Pending;
		IOLog("SWEET SCANOUT: 5s gate3: display submits %u (no id %u, gated as 1) | free %u waited %u (on screen %u, pending "
		    "%u) avg %llu us timeout %u | overlapped frames %u of %u | surfaces %u chain %u-%u tribuf %u\n", sweet_scan.st3Id,
		    sweet_scan.st3NoId, sweet_scan.st3Free, nw, sweet_scan.st3Shown, sweet_scan.st3Pending, nw ? w3 / 1000 / nw : 0,
		    sweet_scan.st3Timeout, sweet_scan.st3Overlap, sweet_scan.stFrames, nd, sweet_scan.stDepthMin, sweet_scan.stDepthMax,
		    sweet_scan.tribuf ? 1 : 0);
		sweet_scan.st3Id = sweet_scan.st3NoId = sweet_scan.st3Shown = sweet_scan.st3Pending = 0;
		sweet_scan.st3Timeout = sweet_scan.st3Overlap = sweet_scan.st3Free = 0;
		sweet_scan.st3Abs = 0;
	}
	if (sweet_scan.tribuf) {
		/* 0996 */
		IOLog("SWEET SCANOUT: 5s tribuf %u: polls busy %u done %u stale %u | gate at K-1 %u | short %u | chain %u-%u | "
		    "on-screen busy %u | swapped held %u repeat %u | queue %u: queued %u replaced %u overflow %u late %u\n",
		    sweet_scan.pollRel ? 2 : 1,
		    sweet_scan.stTbBusy, sweet_scan.stTbDone, sweet_scan.stTbStale, sweet_scan.stTbGate3, sweet_scan.stTbShort,
		    sweet_scan.stDepthMin, sweet_scan.stDepthMax, sweet_scan.stRelShown, sweet_scan.stHeldSwap, sweet_scan.stRepeatSwap,
		    sweet_scan.queue ? 1 : 0, sweet_scan.stQueued, sweet_scan.stDropped, sweet_scan.stOverflow, sweet_scan.stLate);
		sweet_scan.stTbBusy = sweet_scan.stTbDone = sweet_scan.stTbStale = sweet_scan.stTbGate3 = sweet_scan.stTbShort = 0;
		sweet_scan.stRelShown = 0;
	}
	sweet_scan.stHeldSwap = sweet_scan.stRepeatSwap = 0;    /* 1109 */
	sweet_scan.stQueued = sweet_scan.stOverflow = 0;        /* 1110 */
	sweet_scan.stFenceAbs = sweet_scan.stLatchAbs = sweet_scan.stLatchMax = 0;
	sweet_scan.stFrames = sweet_scan.stFlips = sweet_scan.stLatched = sweet_scan.stDropped = sweet_scan.stNonslot = 0;
	sweet_scan.stLate = sweet_scan.stBp = sweet_scan.stBpTimeout = sweet_scan.stWait = sweet_scan.stWaitTimeout = 0;
	sweet_scan.stClean = sweet_scan.stEnter = sweet_scan.stLeave = sweet_scan.stLatchN = 0;
	sweet_scan.stHold = sweet_scan.stLatchFc = 0;
	sweet_scan.stWaitNewest = sweet_scan.stDepthMin = sweet_scan.stDepthMax = 0;
}

static void
sweet_scan_thread(void *arg)
{
	AppleCLCD *fb = (AppleCLCD *)arg;
	IOLockLock(fb->fLock);
	for (;;) {
		uint64_t now = mach_absolute_time();
		sweet_stall_beat(SWEET_STALL_SCAN, "scan:step"); /* 1311 */
		bool busy = sweet_scan.on && sweet_scan_step_locked(fb, now);
		if (__improbable(sweet_cm_st.dirty || sweet_cm_st.checkAbs != 0)) {
			SWEET_WHERE(SWEET_STALL_SCAN, "scan:cm_idle");
			sweet_cm_idle_locked(now);      /* 1116: a PCC change with no flip to carry it */
		}
		if (sweet_scan.on) {
			SWEET_WHERE(SWEET_STALL_SCAN, "scan:stats");
			sweet_scan_stats_locked(now);
		}
		if (__improbable(sweet_scan.wantReap)) {
			sweet_scan.wantReap = false;
			IOLockUnlock(fb->fLock);
			sweet_mdpmmu_reap(false);
			IOLockLock(fb->fLock);
		}
		SWEET_WHERE(SWEET_STALL_SCAN, "scan:release");
		bool armed = (int32_t)(sweet_scan.armedRef - sweet_scan.word) > 0;
		if (armed) {
			/* 0989: a CP wait not released by a latch within 50 ms is released here (the ring must not stall) */
			uint64_t ns;
			absolutetime_to_nanoseconds(now - sweet_scan.armedAbs, &ns);
			if (ns > 50 * NSEC_PER_MSEC || !sweet_scan.on || !sweet_scan.geom || sweet_scan.gate != 2) {
				sweet_scan.stGateTimeout++;
				sweet_scan_release_locked();
				armed = false;
			}
		}
		SWEET_WHERE(SWEET_STALL_SCAN, "scan:sleep (or fLock)");  /* 1311 */
		if (busy || sweet_scan.flipping != NULL || armed) {
			uint64_t dl;
			clock_interval_to_deadline(sweet_scan.flipping != NULL ? 250 : 1000, kMicrosecondScale, &dl);
			IOLockSleepDeadline(fb->fLock, &sweet_scan, dl, THREAD_UNINT);
		} else {
			uint64_t dl;
			uint32_t ms = (fb->fPowerOff && (sweet_pm_idle_flags & 1)) ? 1000u : 100u;
			clock_interval_to_deadline(ms, kMillisecondScale, &dl);
			IOLockSleepDeadline(fb->fLock, &sweet_scan, dl, THREAD_UNINT);
		}
	}
}

/*
 * 0999: from the GPU interrupt (sweet_gpu.c, sweetgpuirq=1 / p gpuirq 1): a fence landed; the scanout thread, asleep
 * for 1 ms between looks at its next frame's fence, looks now (GPU done -> flip ~0.6 ms on average without it).
 * Interrupt context: only the wakeup (IOLockWakeup does not take the lock).
 */
extern "C" void sweet_scan_gpu_kick(void);
void
sweet_scan_gpu_kick(void)
{
	AppleCLCD *fb = sweet_fb_instance;
	if (fb != NULL && sweet_scan.thread && sweet_scan.on && sweet_scan.next != NULL) {
		IOLockWakeup(fb->fLock, &sweet_scan, false);
	}
}

/*
 * 1046: sweetscanout=2 (the default): direct scanout turns itself on, once, at the first SwapEnd whose single layer is
 * a scanout-slot surface of the panel's logical size, with the display on: the same sweet_scan_set as p scanout 1,
 * from backboardd's SwapEnd thread (AppleCLCD::start has made the slots, the MDP is ABL's set-up, CA's chain is in the
 * slots). Afterwards nothing differs from the live poke: display off leaves the direct geometry (0989) with
 * sweet_scan.on kept, and the next slot frames (3 in a row, 0979) enter it again. p scanout 0|1 before that disarms it.
 */
static void
sweet_scan_auto(AppleCLCD *fb, const uint8_t *rec)
{
	uint32_t mask = sweet_swap_mask(rec);
	if (mask == 0 || (mask & (mask - 1)) || fb->fPowerOff) {
		return;
	}
	uint32_t l = (uint32_t)__builtin_ctz(mask);
	uint32_t id = l < SWEET_FB_LAYERS ? get32(rec, 0x54 + 4 * l) : 0;
	SweetSurface *s = id != 0 ? sweet_surface_copy(id) : NULL;
	if (s == NULL) {
		return;
	}
	uint32_t lw = fb->fLogicalW ? fb->fLogicalW : SWEET_FB_LOGICAL_W;
	uint32_t lh = fb->fLogicalH ? fb->fLogicalH : SWEET_FB_LOGICAL_H;
	bool slot = s->scanSlot != 0 && s->width == lw && s->height == lh;
	uint32_t sid = s->id, n = s->scanSlot;
	s->release();
	if (!slot || !OSCompareAndSwap8(1, 0, (volatile UInt8 *)&sweet_scan_auto_armed)) {
		return;
	}
	char name[32];
	proc_selfname(name, sizeof(name));
	IOLog("SWEET SCANOUT: auto on (1046 default sweetscanout=2): swap %u from %s, surface %u in slot %u\n",
	    get32(rec, 0x50), name, sid, n - 1);
	sweet_scan_set(fb, true, "auto (1046: sweetscanout=2, first slot swap)");
}

/*
 * 1105: kern.sweet_scangate_mode / kern.sweet_scangate_tribuf (bsd/dev/sweet_gpu.c) and p scanout gate|tribuf. Before the
 * scanout has started (no thread yet) the value is kept and taken at the start instead of the boot-arg.
 */
static int sweet_scan_gate_req = -1, sweet_scan_tribuf_req = -1;
static int sweet_scan_queue_req = -1;   /* 1112: kern.sweet_scangate_queue written before the scanout's start */

/*
 * 1112: the frame queue is the default: tribuf 2 (SwapWait busy until a later swap latched, 1109) + queue 1 (a newer swap
 * queues behind a pending one, 1110), with the gate's default 1 (boot-arg sweetscangate). Boot-arg sweetframeq=0 restores
 * the old defaults (tribuf 0, or 1 with sweetfbx 0x40; queue 0). kern.sweet_scangate_tribuf / _queue / _mode stay
 * writable and win over these defaults (before or after the scanout's start).
 */
static int
sweet_frameq_boot(void)
{
	static int fq = -1;
	if (fq < 0) {
		uint32_t v = 1;
		PE_parse_boot_argn("sweetframeq", &v, sizeof(v));
		fq = v != 0;
	}
	return fq;
}

static int
sweet_scan_tribuf_default(void)
{
	return sweet_frameq_boot() ? 2 : ((sweet_fbx & SWEET_FBX_TRIBUF) != 0);
}

extern "C" int sweet_scan_gate_get(int what);
int
sweet_scan_gate_get(int what)
{
	if (what == 2) {
		if (!sweet_scan.thread) {
			return sweet_scan_queue_req >= 0 ? sweet_scan_queue_req : sweet_frameq_boot();   /* 1112 */
		}
		return sweet_scan.queue ? 1 : 0;        /* 1110 */
	}
	if (!sweet_scan.thread) {
		int r = what == 0 ? sweet_scan_gate_req : sweet_scan_tribuf_req;
		if (r >= 0) {
			return r;
		}
		if (what == 0) {
			uint32_t g = 1;
			PE_parse_boot_argn("sweetscangate", &g, sizeof(g));
			return g <= 4 ? (int)g : 1;
		}
		return sweet_scan_tribuf_default();     /* 1112 */
	}
	return what == 0 ? (int)sweet_scan.gate : (sweet_scan.pollRel ? 2 : (sweet_scan.tribuf ? 1 : 0));
}

extern "C" int sweet_scan_gate_put(int what, int v);
int
sweet_scan_gate_put(int what, int v)
{
	AppleCLCD *fb = sweet_fb_instance;
	if (v < 0 || v > (what == 0 ? 4 : (what == 1 ? 2 : 1))) {     /* 1109: gate 4, tribuf 2; 1110: queue 0|1 */
		return 22;     /* EINVAL (no errno.h in this file) */
	}
	if (what == 2) {
		/* 1110: the field alone (fLock not needed: read under fLock at each SwapEnd, a change takes the next one) */
		sweet_scan.queue = v != 0;
		sweet_scan_queue_req = v;       /* 1112: also the value at the scanout's start */
		IOLog("SWEET SCANOUT: queue %d (%s)\n", v, v ? "a newer swap queues behind a pending one (no replacement until 3 wait)" :
		    "a newer swap replaces a pending one (gate 2 queues)");
		return 0;
	}
	if (what == 0) {
		sweet_scan_gate_req = v;
	} else {
		sweet_scan_tribuf_req = v;
	}
	if (fb == NULL || !sweet_scan.thread) {
		IOLog("SWEET SCANOUT: %s %d at the scanout's start (1105)\n", what == 0 ? "gate" : "tribuf", v);
		return 0;
	}
	IOLockLock(fb->fLock);
	if (what == 0) {
		sweet_scan.gate = (uint32_t)v;
		sweet_scan_release_locked();    /* 0989: nothing armed survives a change */
		IOLockWakeup(fb->fLock, &sweet_scan, false);
	} else {
		sweet_scan.tribuf = v != 0;
		sweet_scan.pollRel = v == 2;    /* 1109 */
		sweet_scan.gateDepth = 2;
	}
	IOLockWakeup(fb->fLock, &sweet_scan.shownSeq, false);   /* waiters re-check under the new rule */
	IOLockUnlock(fb->fLock);
	if (what == 0) {
		IOLog("SWEET SCANOUT: gate %d (%s)\n", v, v == 0 ? "SwapEnd back pressure" : v == 1 ? "GPU submits wait on the CPU" :
		    v == 2 ? "the CP waits for the latch" : v == 3 ? "per surface: a display submit waits while its own surface is held" :
		    "none: CoreAnimation's ring (tribuf 2) keeps it off held surfaces");
	} else {
		IOLog("SWEET SCANOUT: tribuf %d (SwapWait polls %s, gate %s)\n", v,
		    v == 2 ? "busy until a later swap latched" : v ? "busy until latched" : "done at once for the newest",
		    v ? "K-1 on screen at chain 3" : "K on screen");
	}
	return 0;
}

/* p scanout 0|1 and the boot-arg: frames direct or the normal way. */
static void
sweet_scan_set(AppleCLCD *fb, bool on, const char *why)
{
	if (on && sweet_surface_scan_mode() == 0) {
		IOLog("SWEET SCANOUT: no scanout slots (boot-arg sweetscanout=1 or 2): stays off\n");
		return;
	}
	if (on && !sweet_scan.thread) {
		uint32_t g = 1;         /* 0989: boot-arg sweetscangate=0|1|2 (default 1, the CPU gate); 1105: 3 */
		PE_parse_boot_argn("sweetscangate", &g, sizeof(g));
		sweet_scan.gate = g <= 4 ? g : 1;
		/* 0996; 1112: tribuf 2 + queue 1 unless boot-arg sweetframeq=0 */
		int tb = sweet_scan_tribuf_default();
		sweet_scan.tribuf = tb != 0;
		sweet_scan.pollRel = tb == 2;
		sweet_scan.queue = (sweet_scan_queue_req >= 0 ? sweet_scan_queue_req : sweet_frameq_boot()) != 0;
		if (sweet_scan_gate_req >= 0) {
			sweet_scan.gate = (uint32_t)sweet_scan_gate_req;        /* 1105: kern.sweet_scangate_mode before the start */
		}
		if (sweet_scan_tribuf_req >= 0) {
			sweet_scan.tribuf = sweet_scan_tribuf_req != 0;         /* 1105: kern.sweet_scangate_tribuf */
			sweet_scan.pollRel = sweet_scan_tribuf_req == 2;        /* 1109 */
		}
		IOLog("SWEET SCANOUT: start: gate %u tribuf %u queue %u (1112: frame queue %s, boot-arg sweetframeq)\n",
		    sweet_scan.gate, sweet_scan.pollRel ? 2 : (sweet_scan.tribuf ? 1 : 0), sweet_scan.queue ? 1 : 0,
		    sweet_frameq_boot() ? "default" : "off");
		sweet_scan.thread = IOCreateThread(sweet_scan_thread, fb) != NULL;
		if (!sweet_scan.thread) {
			IOLog("SWEET SCANOUT: no thread: stays off\n");
			return;
		}
	}
	IOLockLock(fb->fLock);
	sweet_scan.on = on;
	IOLockWakeup(fb->fLock, &sweet_scan, false);
	IOLockWakeup(fb->fLock, &sweet_scan.shownSeq, false);
	IOLockUnlock(fb->fLock);
	if (!on) {
		sweet_scan_leave(fb, "scanout off");
	}
	uint64_t pa = 0;
	uint32_t held = 0;
	for (uint32_t n = 0; n < SWEET_SCAN_SLOTS; n++) {
		SweetSurface *s = sweet_surface_scan_copy(n, &pa);
		if (s != NULL) {
			IOLog("SWEET SCANOUT: slot %u PA %#llx: surface %u, display use %d, client use %d\n", n, pa, s->id,
			    (int)s->displayUse, (int)s->clientUse);
			s->release();
			held++;
		}
	}
	IOLog("SWEET SCANOUT: %s (%s), %u slot surfaces\n", on ? "on" : "off", why, held);
}

/*
 * 1264 (kern.sweet_wakefix bit 1): on the vsync tick, klog only. (a) The panel on while iOS's display is off for 3 s:
 * once per such period. (b) 3+ SwapEnds in 1 s while no frame reached the panel (kern.sweet_fb_frames still): one line
 * of the scanout, MDP and queue state per stall (frames moving again re-arms it).
 */
static void
sweet_wk_tick(AppleCLCD *fb, uint64_t now)
{
	static uint64_t fr, frAbs, sw;
	static bool said, saidOff;
	if (!(sweet_wakefix & 2)) {
		return;
	}
	if (fb->fPowerOff) {
		frAbs = 0;
		saidOff = false;
		return;
	}
	bool logOffOn = false;
	uint32_t offMs = 0;
	int offPid = 0;
	sweet_wk_lock_enter();
	if (sweet_wk.ios != 0) {
		saidOff = false;
	} else if (!saidOff && sweet_wk_ms(sweet_wk.iosAbs) >= 3000) {
		saidOff = true;
		sweet_wk.offOn++;
		logOffOn = true;
		offMs = sweet_wk_ms(sweet_wk.iosAbs);
		offPid = sweet_wk.iosPid;
	}
	sweet_wk_lock_exit();
	if (logOffOn) {
		IOLog("SWEET FB: wakefix (1264): panel on while iOS's display is off (%u ms, pid %d): frames stop by design until "
		    "iOS wakes (power key / pa wake); not a display-engine hang\n", offMs, offPid);
	}
	uint64_t f = sweet_fb_frames, s = sweet_fb_swap_count;
	if (frAbs == 0 || f != fr) {
		fr = f;
		frAbs = now;
		sw = s;
		said = false;
		return;
	}
	uint64_t ns;
	absolutetime_to_nanoseconds(now - frAbs, &ns);
	if (said || s - sw < 3 || ns < NSEC_PER_SEC) {
		return;
	}
	said = true;
	sweet_wk_lock_enter();
	sweet_wk.stalls++;
	const char *ios_name = sweet_wk_ios_name_locked();
	sweet_wk_lock_exit();
	IOLog("SWEET FB: wakefix (1264): stall: %llu swaps in %llu ms, no frame shown | scanout on %d geom %d entering %d next %u "
	    "flipping %u laterN %u shown %u last %u slotRun %u | mdp active %d scan %d busy %d | q %u dirty %d req %d | iOS %s | "
	    "intf1 frames %u ctl0 flush %x\n", s - sw, ns / NSEC_PER_MSEC, sweet_scan.on, sweet_scan.geom, sweet_scan.entering,
	    sweet_scan.nextSwap, sweet_scan.flipSwap, sweet_scan.laterN, sweet_scan.shownSwap, sweet_scan.lastSwap,
	    sweet_scan.slotRun, sweet_mdp.active, sweet_mdp.scan, sweet_mdp_busy, fb->fQn, fb->fDirty, fb->fPresentReq,
	    ios_name, sweet_mdp_rd(SWEET_INTF1 + INTF_FRAME_COUNT), sweet_mdp_rd(MDP_CTL(0) + MDP_CTL_FLUSH));
}

/*
 * Poke commands (bsd/dev/sweet_poke.c "p WORD"):
 *   p fc            INTF1's TE frame counter (and INTF frame counter) twice, 1 s apart: the panel's real rate,
 *                   with the tear-check configuration
 *   p hz 60|90 [tc] the panel's rate now (DCS 0x53), ticks and SyncRate with it; tc: tear-check line clock too
 *   p mdp ...       0948: display-engine dump and scanout tests (above)
 *   p scanout 0|1   0976: the direct scanout off / on (needs sweetscanout 1|2|3; 1046: 2 by default); no argument: the state
 *   p scanout gate 0|1|2|3 0985: SwapEnd back pressure (0), the swapper's GPU submits wait (1, default), 0989: the
 *                          CP waits for the latch (2; boot-arg sweetscangate); 1105: 3 per surface (kern.sweet_scangate_mode)
 *   p scanout corners 0|1  0986: corner mattes drawn into each direct frame (default off)
 *   p scanout tribuf 0|1   0996: SwapWait polls (0x80000000) answer Busy until latched; gate by chain depth (off)
 *   p vsync [MASK [LEAD_US]] | p vsync refresh [NS]   0995: tick timer options, IOMFBDisplayRefresh (above)
 *   p vsync vrr N [STEP_NS]                         0998: IOMFBDisplayRefresh max = N periods, step (above)
 */
extern "C" void sweet_gpu_stats_flush(void);     /* 0991 */
extern "C" void sweet_prof_cmd(const char *s, const char *end);   /* 0991 */

void
AppleCLCD::fbCmd(const char *s, const char *end)
{
	if (end - s >= 2 && !strncmp(s, "cm", 2) && (end - s == 2 || s[2] == ' ')) {
		sweet_cm_cmd(this, s + 2, end);         /* 1116 */
		return;
	}
	if (end - s >= 7 && !strncmp(s, "scaling", 7)) {
		const char *q = s + 7;
		while (q < end && *q == ' ') {
			q++;
		}
		if (q < end && (*q == '0' || *q == '1')) {
			publishScalingLimits(*q == '1');
		} else {
			IOLog("SWEET FB: IOMFBScalingLimits is %s\n", getProperty("IOMFBScalingLimits") ? "published" : "absent");
		}
		return;
	}
	if (end - s >= 4 && !strncmp(s, "disp", 4)) {
		/*
		 * 0991: p disp: the display power state, for scripts (tools-claude/redfin-fpsbench.sh, pa disp).
		 * 1162: p disp on|off: set it, exactly as IOMobileFramebuffer's RequestPowerChange (selector 12, the power
		 * button / auto-lock path) does, so `pa wake` / `pa sleep` are deterministic instead of toggling the
		 * injected power key. No argument: unchanged read-only print.
		 */
		const char *q = s + 4;
		while (q < end && *q == ' ') {
			q++;
		}
		int want = -1;
		if (end - q >= 2 && !strncmp(q, "on", 2)) {
			want = 0;
		} else if (end - q >= 3 && !strncmp(q, "off", 3)) {
			want = 1;
		}
		if (want >= 0) {
			bool off = want == 1;
			bool needVsync = false;
			bool blanking = off && (sweet_fb_sleep_blank & 1);
			if (blanking) {
				sleepBlank(true);
				sleepBlankWaitOff();
			}
			sweet_display_off = off ? 1 : 0;
			__asm__ volatile("dsb ishst" ::: "memory");
			IOLockLock(fLock);
			if (off != fPowerOff) {
				fPowerOff = off;
				fFadeStep = blanking ? 7 : 0;
				if (off) {
					fDirty = false;
					fPendingValid = false;
					if (fSwapQ && fQn != 0) {
						fQn = 0;
						IOLockWakeup(fLock, &fQn, true);
					}
				} else {
					fDirty = fPendingValid;
					needVsync = fVsyncPaused;
					fVsyncPaused = false;
					if (sweet_cm_st.touched) {
						sweet_cm_kick_locked(this);     /* 1116: PCC again, in case the display power lost it */
					}
				}
			}
			IOLockUnlock(fLock);
			if (needVsync) {
				resumeVsync();
			}
			vidleKick();    /* 1310: off needs its fade ticks; on its redraw */
			sweet_cpufreq_display_changed();
			sweet_sensors_wake();
			sweet_pm_notify_display_changed(off);
			if (off) {
				if (blanking && fPixels != 0) {
					bzero((void *)fPixels, (size_t)fRowBytes * fHeight);
					__asm__ volatile("dsb sy" ::: "memory");
				}
				if (sweet_scan_live()) {
					if (blanking) {
						sweet_gpu_panel_reset_front();
					}
					sweet_scan_leave(this, "display off");
				} else if (blanking) {
					sweet_gpu_scanout_front();
				}
			}
			IOLog("SWEET FB: display %s (p disp set)\n", off ? "off" : "on");
			if (blanking) {
				sleepBlankAllowSlpIn();
			} else {
				sleepBlank(off, false); /* 1186: p disp on unblanks without waiting for iOS swap */
			}
			if (!off) {
				sweet_wk_forced(this);  /* 1264 */
			}
			return;
		}
		sweet_wk_lock_enter();
		const char *ios_name = sweet_wk_ios_name_locked();
		uint32_t ios_s = sweet_wk.ios < 0 ? 0 : sweet_wk_ms(sweet_wk.iosAbs) / 1000;
		sweet_wk_lock_exit();
		IOLog("SWEET FB: display %s (p disp; scanout %s; iOS %s %u s)\n", fPowerOff ? "off" : "on",
		    sweet_scan_live() ? "direct" : "panel buffer", ios_name, ios_s);       /* 1264 */
		return;
	}
	if (end - s >= 5 && !strncmp(s, "phase", 5)) {
		/*
		 * 0991: p phase NAME: the FB, SCANOUT and GPU stats lines of the phase that ends now (when it had frames),
		 * their windows restart, then "SWEET PHASE: NAME" (and a profiler mark). Every stats line between two
		 * PHASE lines covers only that phase (tools-claude/fps-parse.py).
		 */
		const char *q = s + 5;
		while (q < end && *q == ' ') {
			q++;
		}
		uint64_t now = mach_absolute_time();
		IOLockLock(fLock);
		fStWin = 1;
		IOLockUnlock(fLock);
		statLine(now);
		IOLockLock(fLock);
		if (sweet_scan.on) {
			sweet_scan.stWin = 1;
			sweet_scan_stats_locked(now);
		}
		sweet_scan.stWin = now;
		IOLockUnlock(fLock);
		sweet_gpu_stats_flush();
		IOLog("SWEET PHASE: %.*s\n", (int)(end - q > 60 ? 60 : end - q), q);
		char mk[72];
		snprintf(mk, sizeof(mk), "prof mark %.*s", (int)(end - q > 56 ? 56 : end - q), q);
		sweet_prof_cmd(mk, mk + strlen(mk));
		return;
	}
	if (end - s >= 8 && !strncmp(s, "swapdone", 8)) {
		/* 0987: p swapdone [MASK | trace]: 1 swap-complete tick, 2 trace (trace = re-arm with 2 set); no argument: state */
		const char *q = s + 8;
		while (q < end && *q == ' ') {
			q++;
		}
		IOLockLock(fLock);
		if (end - q >= 5 && !strncmp(q, "trace", 5)) {
			sweet_swapdone |= SWEET_SWAPDONE_TRACE;
			sweet_st_n = 0;
		} else if (q < end && *q >= '0' && *q <= '9') {
			uint32_t v = 0;
			while (q < end && *q >= '0' && *q <= '9') {
				v = v * 10 + (uint32_t)(*q++ - '0');
			}
			if ((v & SWEET_SWAPDONE_TRACE) && !(sweet_swapdone & SWEET_SWAPDONE_TRACE)) {
				sweet_st_n = 0;
			}
			sweet_swapdone = v;
		}
		uint32_t ev = sweet_swapdone_events, tk = sweet_swapdone_ticks, cl = sweet_swapdone_close;
		sweet_swapdone_events = sweet_swapdone_ticks = sweet_swapdone_close = 0;
		IOLockUnlock(fLock);
		IOLog("SWEET FB: swapdone now %#x (1 tick at swap done, 2 trace %d/%u); since last: swap done %u, ticks %u, "
		    "within MIN %u\n", sweet_swapdone, (int)sweet_st_n, SWEET_ST_N, ev, tk, cl);
		return;
	}
	if (end - s >= 2 && s[0] == 'f' && s[1] == 'c') {
		uint32_t a0 = sweet_mdp_rd(SWEET_INTF1 + INTF_TEAR_INT_COUNT), f0 = sweet_mdp_rd(SWEET_INTF1 + INTF_FRAME_COUNT);
		uint64_t t0 = mach_absolute_time();
		IOSleep(1000);
		uint32_t a1 = sweet_mdp_rd(SWEET_INTF1 + INTF_TEAR_INT_COUNT), f1 = sweet_mdp_rd(SWEET_INTF1 + INTF_FRAME_COUNT);
		uint64_t ns;
		absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
		uint64_t te = (uint16_t)((a1 >> 16) - (a0 >> 16)), fr = (uint32_t)(f1 - f0);
		uint64_t te10 = ns ? te * 10000000000ULL / ns : 0, fr10 = ns ? fr * 10000000000ULL / ns : 0;
		uint32_t vs = sweet_mdp_rd(SWEET_INTF1 + INTF_TEAR_SYNC_VSYNC);
		IOLog("SWEET FB: fc: te %llu frames in %llu ms = %llu.%llu Hz (int_count %08x -> %08x); intf frame_count "
		    "%u -> %u = %llu.%llu Hz; panel set to %u Hz\n", te, ns / 1000000, te10 / 10, te10 % 10, a0, a1, f0, f1,
		    fr10 / 10, fr10 % 10, fHz);
		IOLog("SWEET FB: fc: tear en %x vsync %08x (count %u = line %llu ns) height %x init %x line %x autorefresh %08x\n",
		    sweet_mdp_rd(SWEET_INTF1 + INTF_TEAR_EN), vs, vs & 0x7ffff, (uint64_t)(vs & 0x7ffff) * 1000000000ULL / 19200000,
		    sweet_mdp_rd(SWEET_INTF1 + INTF_TEAR_SYNC_HEIGHT), sweet_mdp_rd(SWEET_INTF1 + INTF_TEAR_INIT_VAL),
		    sweet_mdp_rd(SWEET_INTF1 + INTF_TEAR_LINE_COUNT), sweet_mdp_rd(SWEET_INTF1 + INTF_TEAR_AUTOREFRESH));
		return;
	}
	if (end - s >= 2 && s[0] == 'h' && s[1] == 'z') {
		const char *q = s + 2;
		uint32_t hz = 0;
		while (q < end && *q == ' ') {
			q++;
		}
		while (q < end && *q >= '0' && *q <= '9') {
			hz = hz * 10 + (uint32_t)(*q++ - '0');
		}
		while (q < end && *q == ' ') {
			q++;
		}
		bool tc = end - q >= 2 && q[0] == 't' && q[1] == 'c';
		bool ok = setHz(hz, tc);
		IOLog("SWEET FB: hz %u%s -> %s (panel %u Hz)\n", hz, tc ? " tc" : "", ok ? "ok" : "FAILED", fHz);
		return;
	}
	if (end - s >= 3 && s[0] == 'f' && s[1] == 'b' && s[2] == 'x') {
		/* 0946: p fbx HEX: bits 0x2, 0x4 and 0x8 live (0x1 is published at boot) */
		const char *q = s + 3;
		uint32_t v = 0;
		while (q < end && *q == ' ') {
			q++;
		}
		if (end - q >= 2 && q[0] == '0' && (q[1] == 'x' || q[1] == 'X')) {
			q += 2;
		}
		for (; q < end; q++) {
			char c = *q;
			uint32_t d = c >= '0' && c <= '9' ? (uint32_t)(c - '0') : c >= 'a' && c <= 'f' ? (uint32_t)(c - 'a' + 10) :
			    c >= 'A' && c <= 'F' ? (uint32_t)(c - 'A' + 10) : 16;
			if (d == 16) {
				break;
			}
			v = v * 16 + d;
		}
		const uint32_t live = SWEET_FBX_NOCLEAN | SWEET_FBX_SWAPQ | SWEET_FBX_CPUPRESENT;
		IOLockLock(fLock);
		sweet_fbx = (sweet_fbx & ~live) | (v & live);
		bool q4 = fQ != NULL && fPresentThread && (sweet_fbx & SWEET_FBX_SWAPQ);
		if (fSwapQ && !q4 && fQn != 0) {
			/* queue off: its newest frame is fPending already; show that the old way */
			fDirty = true;
		}
		if (!q4) {
			fQn = 0;
			IOLockWakeup(fLock, &fQn, true);
		}
		fSwapQ = q4;
		fTeStale = 0;
		fFcEdge = 0;            /* the tick phase is found again */
		fPresentReq = true;     /* the present thread (re)binds itself */
		IOLockWakeup(fLock, &fPresentReq, true);
		IOLockUnlock(fLock);
		vidleKick();            /* 1310 */
		IOLog("SWEET FB: fbx now %#x (swap queue %s)\n", sweet_fbx, q4 ? "on" : "off");
		return;
	}
	if (end - s >= 3 && s[0] == 'm' && s[1] == 'd' && s[2] == 'p') {
		mdpCmd(s + 3, end);     /* 0948 */
		return;
	}
	if (end - s >= 5 && !strncmp(s, "vsync", 5)) {
		vsyncCmd(s + 5, end);   /* 0995 */
		return;
	}
	if (end - s >= 4 && !strncmp(s, "pace", 4)) {
		/* 0977: p pace N (0 = as before, 1 = ticks held for the SwapEnd of a frame in flight); 0983: p pace N [MIN_US] */
		const char *q = s + 4;
		uint32_t v = 0, min = 0;
		while (q < end && *q == ' ') {
			q++;
		}
		while (q < end && *q >= '0' && *q <= '9') {
			v = v * 10 + (uint32_t)(*q++ - '0');
		}
		while (q < end && *q == ' ') {
			q++;
		}
		while (q < end && *q >= '0' && *q <= '9') {
			min = min * 10 + (uint32_t)(*q++ - '0');
		}
		IOLockLock(fLock);
		sweet_pace = v;
		if (min != 0) {
			sweet_pace_min = min;
		}
		fPaceArmed = false;     /* a pending mode-3 timer finds nothing to do */
		bool owed = fPaceOwed;
		fPaceOwed = false;
		fPaceSwapped = false;
		if (owed) {
			sendVsync(fPaceOwedCount, mach_absolute_time());       /* nothing stays held */
		}
		IOLockUnlock(fLock);
		IOLog("SWEET FB: pace now %u min %u us\n", sweet_pace, sweet_pace_min);
		return;
	}
	if (end - s >= 6 && !strncmp(s, "canvas", 6)) {
		/* DSP-09 C: p canvas [320|360|375|390 | W H] (dynamic logical canvas / Display Zoom via DS0/DS1) */
		const char *q = s + 6;
		uint32_t a = 0, b = 0;
		while (q < end && *q == ' ') {
			q++;
		}
		while (q < end && *q >= '0' && *q <= '9') {
			a = a * 10u + (uint32_t)(*q++ - '0');
		}
		while (q < end && *q == ' ') {
			q++;
		}
		while (q < end && *q >= '0' && *q <= '9') {
			b = b * 10u + (uint32_t)(*q++ - '0');
		}
		if (a == 0) {
			IOLog("SWEET FB: canvas %ux%u (%u ppi, ds=%u lm_half=%u, panel %ux%u); presets: 320(960x2080) 360(1080x2340) 375(1125x2436) 390(1170x2532)\n",
			    fLogicalW, fLogicalH, fDotPitch, sweet_mdp_ds_mode, sweet_mdp_lm_half, fWidth, fHeight);
			return;
		}
		uint32_t w = a, h = b;
		if (b == 0) {
			if (a == 360u) {
				w = 1080u; h = 2340u;
			} else if (a == 375u) {
				w = 1125u; h = 2436u;
			} else if (a == 390u) {
				w = 1170u; h = 2532u;
			} else if (a == 320u) {
				w = 960u; h = 2080u;
			} else {
				IOLog("SWEET FB: unknown canvas preset %u (use 320|360|375|390 or W H)\n", a);
				return;
			}
		}
		(void)applyCanvasSize(w, h, "p canvas");
		return;
	}
	if (end - s >= 7 && !strncmp(s, "scanout", 7)) {
		/* 0976: p scanout 0|1 */
		const char *q = s + 7;
		while (q < end && *q == ' ') {
			q++;
		}
		if (end - q >= 7 && !strncmp(q, "corners", 7)) {
			/* 0986 / DSP-09 A: p scanout corners 0|1 (DMA2 SmartDMA hardware corners on UBWC/linear/NV12) */
			const char *v = q + 7;
			while (v < end && *v == ' ') {
				v++;
			}
			bool en = v < end && *v == '1';
			if (en) {
				uint32_t fw = sweet_mdp_ds_mode ? fLogicalW : fWidth;
				uint32_t fh = sweet_mdp_ds_mode ? fLogicalH : fHeight;
				(void)sweet_hw_corners_build(this, fw, fh);
			}
			IOLockLock(fLock);
			sweet_scan.corners = en;
			IOLockUnlock(fLock);
			IOLog("SWEET SCANOUT: corners %s (radius %u, %u rows, hw-dma2 %s)\n", sweet_scan.corners ? "on" : "off",
			    fCornerRadius, fCornerExt, sweet_hw_corners.ready ? "ready" : "off");
		} else if (end - q >= 4 && !strncmp(q, "gate", 4)) {
			/* 0985: p scanout gate 0|1; 0989: 2 */
			const char *v = q + 4;
			while (v < end && *v == ' ') {
				v++;
			}
			(void)sweet_scan_gate_put(0, v < end && *v >= '0' && *v <= '4' ? *v - '0' : 1);   /* 1105: 3; 1109: 4 */
		} else if (end - q >= 6 && !strncmp(q, "tribuf", 6)) {
			/* 0996: p scanout tribuf 0|1 */
			const char *v = q + 6;
			while (v < end && *v == ' ') {
				v++;
			}
			(void)sweet_scan_gate_put(1, v < end && (*v == '1' || *v == '2') ? *v - '0' : 0);  /* 1105; 1109: 2 */
		} else if (q < end && (*q == '0' || *q == '1')) {
			if (sweet_scan_auto_armed) {
				sweet_scan_auto_armed = false;  /* 1046: the poke decides from now on */
				IOLog("SWEET SCANOUT: auto disarmed (p scanout %c)\n", *q);
			}
			sweet_scan_set(this, *q == '1', "p scanout");
		} else {
			sweet_scan_set(this, sweet_scan.on, "p scanout (state)");
		}
		return;
	}
	IOLog("SWEET FB: poke p: fc | hz 60|90 [tc] | fbx HEX | mdp dump|smmu|test|scale|ca|restore | scanout 0|1 | pace N [MIN_US] | cm ...\n");
}

extern "C" void sweet_fb_cmd(const char *s, const char *end);
extern "C" void sweet_mesa_display(int off);   /* 1235: SweetMesa.cpp */
void
sweet_fb_cmd(const char *s, const char *end)
{
	if (sweet_fb_instance == NULL) {
		IOLog("SWEET FB: no framebuffer for p %.8s\n", s);
		return;
	}
	sweet_fb_instance->fbCmd(s, end);
}

/*
 * 1126: kern.sweet_swapdone / kern.sweet_pace / kern.sweet_pace_min (bsd/dev/sweet_gpu.c) read the 0984/0987
 * variables here and write them through fbCmd, the same code path as p swapdone N / p pace N [MIN_US] (so a pace
 * change drops a pending mode-3 timer and releases an owed tick exactly as the poke does). Before the framebuffer
 * has started (no instance) the variables are only stored; start() logs and uses them as for the boot-args.
 *   k 0 swapdone, 1 pace (mode), 2 pace_min (us)
 */
extern "C" uint32_t sweet_fb_knob_get(int k);
uint32_t
sweet_fb_knob_get(int k)
{
	return k == 0 ? sweet_swapdone : k == 1 ? sweet_pace : sweet_pace_min;
}

extern "C" void sweet_fb_knob_set(int k, uint32_t v);
void
sweet_fb_knob_set(int k, uint32_t v)
{
	char cmd[40];
	if (k == 0) {
		snprintf(cmd, sizeof(cmd), "swapdone %u", v);
	} else if (k == 1) {
		snprintf(cmd, sizeof(cmd), "pace %u", v);       /* no MIN: the poke keeps sweet_pace_min */
	} else {
		snprintf(cmd, sizeof(cmd), "pace %u %u", sweet_pace, v);
	}
	if (sweet_fb_instance == NULL) {
		if (k == 0) {
			sweet_swapdone = v;
		} else if (k == 1) {
			sweet_pace = v;
		} else {
			sweet_pace_min = v;
		}
		IOLog("SWEET FB: 1126 sysctl %s (no framebuffer yet: stored)\n", cmd);
		return;
	}
	IOLog("SWEET FB: 1126 sysctl -> p %s\n", cmd);
	sweet_fb_instance->fbCmd(cmd, cmd + strlen(cmd));
}

/*
 * ---- 0944 (sweetfbx & 4): present at SwapEnd, ticks on the TE ----
 *
 * SwapEnd queues the frame (two at most) and wakes the present thread, which blits it at once instead of on the
 * next tick (where it waited up to a period and then queued behind backboardd's next GPU job). A third SwapEnd is
 * held until the oldest frame has gone to the GPU (at most 50 ms, then it replaces the newest waiting frame):
 * back-pressure, as upstream hackios MiniIOMobileFramebuffer. A present put off because the GPU still has the
 * one before last is tried again every 1 ms; a newer frame waiting replaces it. With the fLock.
 */
bool
AppleCLCD::queueSwap(const uint8_t *rec, uint64_t now)
{
	if (fPowerOff) {
		fQn = 0;                /* off: the latest frame for when it comes back on (fPending) */
		IOLockWakeup(fLock, &fQn, true);
		return false;
	}
	if (fQn >= 2) {
		uint64_t dl;
		clock_interval_to_deadline(50, kMillisecondScale, &dl);
		while (fQn >= 2 && !fPowerOff &&
		    IOLockSleepDeadline(fLock, &fQn, dl, THREAD_UNINT) != THREAD_TIMED_OUT) {
		}
	}
	uint32_t slot;
	if (fQn >= 2) {
		slot = (fQHead + 1) % 2;        /* still full: the newest waiting frame is never shown */
		fStDropped++;
	} else {
		slot = (fQHead + fQn) % 2;
		fQn++;
	}
	memcpy(fQ + slot * SWEET_FB_SWAP_REC_SIZE, rec, SWEET_FB_SWAP_REC_SIZE);
	fQAbs[slot] = now;
	memcpy(fPending, rec, SWEET_FB_SWAP_REC_SIZE);  /* the latest, for a redraw */
	fPendingAbs = now;
	IOLockWakeup(fLock, &fPresentReq, true);
	return true;
}

/*
 * The vsync tick on the panel's TE: INTF1's tear check counts TE frames (INT_COUNT 31:16) and, since the last TE,
 * lines from VSYNC_INIT_VAL at one per vsync_count 19.2 MHz clocks. The next tick is put 0.5 ms after the TE
 * nearest a period from now. A frame counter that stops (4 ticks) leaves the ticks free-running; the 0905 flip
 * follows the same ticks. Register reads only inside the MDP window (sweet_mdp_rd).
 */
void
AppleCLCD::phaseTick(uint64_t now)
{
	uint32_t ic = sweet_mdp_rd(SWEET_INTF1 + INTF_TEAR_INT_COUNT);
	uint32_t cnt = sweet_mdp_rd(SWEET_INTF1 + INTF_TEAR_SYNC_VSYNC) & 0x7ffff;
	uint32_t init = sweet_mdp_rd(SWEET_INTF1 + INTF_TEAR_INIT_VAL) & 0xffff;
	uint32_t frame = ic >> 16, line = ic & 0xffff;
	if (frame == fTeFrame) {
		if (++fTeStale == 4) {
			IOLog("SWEET FB: TE frame counter stopped at %u (int_count %08x): ticks on the INTF frame counter\n",
			    frame, ic);
		}
		if (fTeStale >= 4) {
			phaseFrameCount(now);   /* 0946 */
		}
		return;
	}
	if (fTeStale >= 4) {
		IOLog("SWEET FB: TE frame counter moving again (%u)\n", frame);
	}
	fTeFrame = frame;
	fTeStale = 0;
	if (cnt == 0 || line < init || fVsyncAbs == 0) {
		return;
	}
	uint64_t ns = (uint64_t)(line - init) * cnt * 625 / 12, since, lead;   /* 19.2 MHz clocks -> ns */
	nanoseconds_to_absolutetime(ns, &since);
	nanoseconds_to_absolutetime(500000, &lead);
	if (since > 2 * fVsyncAbs || since > now) {
		return;
	}
	uint64_t next = now - since + lead;
	while (next < now + fVsyncAbs / 2) {
		next += fVsyncAbs;
	}
	if (fTeLogs < 3) {
		uint64_t in;
		absolutetime_to_nanoseconds(next - now, &in);
		fTeLogs++;
		IOLog("SWEET FB: tick phased: TE %llu us ago (frame %u line %u init %u count %u), next in %llu us\n",
		    ns / 1000, frame, line, init, cnt, in / 1000);
	}
	fNextVsync = next;
}

/*
 * ---- 0946 (sweetfbx & 8): the CPU puts each frame on the panel ----
 *
 * The GPU's present blit was queued within ~50 us of SwapEnd but landed 23-28 ms later, behind backboardd's next
 * frame on the one ring (no second ring or preemption in sweet_a6xx.c). Here the present thread scales the frame
 * itself, with the GPU path's geometry (fit, centred; 1125x2436 -> 1080x2339), nearest sample, through the corner
 * mattes (copyRow): the source's cache lines are cleaned+invalidated first (the GPU wrote it), the panel mapping
 * is write-combined. With sweetfbflip=1 it draws into the buffer not on screen and flips (latched at the next
 * frame start, no tearing); else into the scanned one. Not exactly one full-frame BGRA layer: the GPU / old CPU
 * path as before.
 */
/*
 * 0978: the source frame through a cacheable kernel mapping. SweetSurface::kernelAddress() maps a surface that is
 * not a kernel buffer (CA's, every other one on r36a) write-combined, i.e. uncached: the scaled copy read it at
 * 41 ms a frame against 4.3 ms for the cacheable one. Kept for the last 4 surfaces' memory (the map holds it);
 * the copy cleans+invalidates the lines first, as before.
 */
uintptr_t
AppleCLCD::cpuSource(SweetSurface *s)
{
	if (OSDynamicCast(IOBufferMemoryDescriptor, s->memory) != NULL) {
		return s->kernelAddress();      /* already a cacheable kernel buffer */
	}
	for (uint32_t i = 0; i < 4; i++) {
		if (fCpuSrc[i].md == s->memory && fCpuSrc[i].map != NULL) {
			return (uintptr_t)fCpuSrc[i].map->getVirtualAddress();
		}
	}
	IOMemoryMap *map = s->memory->map(kIOMapCopybackCache);
	if (map == NULL) {
		return s->kernelAddress();
	}
	uint32_t k = fCpuSrcNext;
	fCpuSrcNext = (k + 1) % 4;
	OSSafeReleaseNULL(fCpuSrc[k].map);
	fCpuSrc[k].md = s->memory;
	fCpuSrc[k].map = map;
	static uint32_t logs;
	if (logs < 4) {
		logs++;
		IOLog("SWEET FB: CPU present: surface %u mapped cacheable for the copy\n", s->id);
	}
	return (uintptr_t)map->getVirtualAddress();
}

uintptr_t
AppleCLCD::cpuBuffer(uint64_t pa)
{
	if (pa == fPhys) {
		return fPixels;
	}
	for (uint32_t i = 0; i < 2; i++) {
		if (fCpuMap[i] != NULL && fCpuPa[i] == pa) {
			return (uintptr_t)fCpuMap[i]->getVirtualAddress();
		}
	}
	for (uint32_t i = 0; i < 2; i++) {
		if (fCpuMap[i] == NULL) {
			uint64_t len = round_page((uint64_t)SWEET_FB_GPU_ROWBYTES * fHeight);
			IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(pa, len, kIODirectionInOut);
			fCpuMap[i] = md != NULL ? md->map(kIOMapWriteCombineCache) : NULL;
			OSSafeReleaseNULL(md);
			if (fCpuMap[i] == NULL) {
				return 0;
			}
			fCpuPa[i] = pa;
			bzero((void *)fCpuMap[i]->getVirtualAddress(), (size_t)len);    /* not on screen yet */
			IOLog("SWEET FB: CPU present: panel buffer %#llx mapped\n", pa);
			return (uintptr_t)fCpuMap[i]->getVirtualAddress();
		}
	}
	return 0;
}

/* DSP-07 B.2 / DSP-09 B: integer NV12/P010 -> BGRA row converter matching VIG_CSC_10 (0=BT.601, 1=BT.709, 2=BT.2020) */
static inline uint32_t
sweet_clamp8(int32_t v)
{
	return v < 0 ? 0u : (v > 255 ? 255u : (uint32_t)v);
}

static void
sweet_yuv_row_to_bgra(const uint8_t *yrow, const uint8_t *uvrow, const uint32_t *xmap,
    uint32_t *dst, uint32_t dw, bool full, uint8_t csc_std, bool is_p010)
{
	const int32_t cy_m = full ? 256 : 298;
	const int32_t y_off = full ? 0 : 16;
	const int32_t rv = csc_std == 2u ? (full ? 377 : 430) : (csc_std == 1u ? (full ? 403 : 459) : (full ? 359 : 409));
	const int32_t gu = csc_std == 2u ? (full ? 42 : 48) : (csc_std == 1u ? (full ? 48 : 55) : (full ? 88 : 100));
	const int32_t gv = csc_std == 2u ? (full ? 146 : 166) : (csc_std == 1u ? (full ? 120 : 136) : (full ? 183 : 208));
	const int32_t bu = csc_std == 2u ? (full ? 482 : 548) : (csc_std == 1u ? (full ? 475 : 541) : (full ? 454 : 516));
	if (is_p010) {
		const uint16_t *y16 = (const uint16_t *)yrow;
		const uint16_t *uv16 = (const uint16_t *)uvrow;
		for (uint32_t i = 0; i < dw; i++) {
			uint32_t sx = xmap[i];
			int32_t y = ((int32_t)(y16[sx] >> 8) - y_off) * cy_m + 128;
			uint32_t uvx = sx & ~1u;
			int32_t u = (int32_t)(uv16[uvx] >> 8) - 128;
			int32_t v = (int32_t)(uv16[uvx + 1u] >> 8) - 128;
			uint32_t r = sweet_clamp8((y + rv * v) >> 8);
			uint32_t g = sweet_clamp8((y - gu * u - gv * v) >> 8);
			uint32_t b = sweet_clamp8((y + bu * u) >> 8);
			dst[i] = 0xff000000u | (r << 16) | (g << 8) | b;
		}
		return;
	}
	for (uint32_t i = 0; i < dw; i++) {
		uint32_t sx = xmap[i];
		int32_t y = ((int32_t)yrow[sx] - y_off) * cy_m + 128;
		uint32_t uvx = sx & ~1u;
		int32_t u = (int32_t)uvrow[uvx] - 128;
		int32_t v = (int32_t)uvrow[uvx + 1u] - 128;
		uint32_t r = sweet_clamp8((y + rv * v) >> 8);
		uint32_t g = sweet_clamp8((y - gu * u - gv * v) >> 8);
		uint32_t b = sweet_clamp8((y + bu * u) >> 8);
		dst[i] = 0xff000000u | (r << 16) | (g << 8) | b;
	}
}

/* DSP-13: integer 'w30r' (BGR10_XR: [9:0]=B [19:10]=G [29:20]=R, 0.0=384 1.0=894) -> BGRA8 row converter */
static inline uint8_t
sweet_xr10_to_u8(uint32_t c)
{
	if (c <= 384u) {
		return 0u;
	}
	if (c >= 894u) {
		return 255u;
	}
	return (uint8_t)((c - 384u + 1u) >> 1);
}

static void
sweet_w30r_row_to_bgra(const uint32_t *srow, const uint32_t *xmap, uint32_t *dst, uint32_t dw)
{
	for (uint32_t i = 0; i < dw; i++) {
		uint32_t p = srow[xmap[i]];
		uint32_t b = sweet_xr10_to_u8(p & 0x3ffu);
		uint32_t g = sweet_xr10_to_u8((p >> 10) & 0x3ffu);
		uint32_t r = sweet_xr10_to_u8((p >> 20) & 0x3ffu);
		dst[i] = 0xff000000u | (r << 16) | (g << 8) | b;
	}
}

bool
AppleCLCD::presentCPU(const uint8_t *rec)
{
	static uint32_t why_logged, logs;
	uint32_t mask = sweet_swap_mask(rec), layer = 0, why = 0;
	bool isYuv = false, isP010 = false, isW30r = false, yuvFull = false;
	uint8_t yuvStd = 1u;
	SweetSurface *s = NULL;
	uintptr_t src = 0;
	if (mask == 0 || (mask & (mask - 1))) {
		why = 1;
	} else {
		while (!(mask & (1u << layer))) {
			layer++;
		}
		uint32_t id = layer < SWEET_FB_LAYERS ? get32(rec, 0x54 + 4 * layer) : 0;
		s = id ? sweet_surface_copy(id) : NULL;
		if (s == NULL || s == fSurface || s->memory == NULL) {
			why = 2;
		} else if (sweet_is_yuv420_fmt(s->pixelFormat) &&
		    s->planeCount >= 2 && s->ubwcLive == 0 && s->width >= 2 && s->height >= 2 &&
		    s->planes[0].bytesPerRow >= (sweet_is_p010_fmt(s->pixelFormat) ? s->width * 2u : s->width) &&
		    s->planes[1].bytesPerRow >= (sweet_is_p010_fmt(s->pixelFormat) ? ((s->width + 1u) & ~1u) * 2u : (s->width & ~1u)) &&
		    (uint64_t)s->planes[0].offset + (uint64_t)s->planes[0].bytesPerRow * s->planes[0].height <= s->memory->getLength() &&
		    (uint64_t)s->planes[1].offset + (uint64_t)s->planes[1].bytesPerRow * s->planes[1].height <= s->memory->getLength()) {
			isYuv = true;
			isP010 = sweet_is_p010_fmt(s->pixelFormat);
			sweet_yuv_pick_csc(s, &yuvFull, &yuvStd);
			if ((src = cpuSource(s)) == 0) {
				why = 4;
			}
		} else if ((s->pixelFormat != SWEET_FB_FORMAT_BGRA && !sweet_is_w30r_fmt(s->pixelFormat)) ||
		    s->ubwcLive != 0 || s->elementWidth != 1 || s->elementHeight != 1 ||
		    s->width == 0 || s->height == 0 || s->bytesPerRow < s->width * 4 ||
		    (uint64_t)s->offset + (uint64_t)s->bytesPerRow * s->height > s->memory->getLength()) {
			why = 3;
		} else if ((src = cpuSource(s)) == 0) {
			why = 4;
		} else {
			isW30r = sweet_is_w30r_fmt(s->pixelFormat);
		}
	}
	if (why == 0 && fCpuRow == NULL) {
		fCpuRow = (uint32_t *)IOMallocZeroData((vm_size_t)fWidth * 4);
		fCpuX = (uint32_t *)IOMallocZeroData((vm_size_t)fWidth * 4);
		why = fCpuRow == NULL || fCpuX == NULL ? 5 : 0;
	}
	if (why != 0) {
		if (!(why_logged & (1u << why))) {
			why_logged |= 1u << why;
			IOLog("SWEET FB: CPU present: not this frame (reason %u), the other paths\n", why);
		}
		OSSafeReleaseNULL(s);
		return false;
	}
	uint32_t w = s->width, h = s->height, pitch = s->bytesPerRow, pw = fWidth, ph = fHeight, dw, dh;
	if ((uint64_t)w * ph <= (uint64_t)pw * h) {
		dh = ph;
		dw = (uint32_t)(((uint64_t)w * ph + h / 2) / h);
	} else {
		dw = pw;
		dh = (uint32_t)(((uint64_t)h * pw + w / 2) / w);
	}
	dw = dw > pw ? pw : dw ? dw : 1;
	dh = dh > ph ? ph : dh ? dh : 1;
	dh = ph - dh <= 2 ? ph : dh;    /* 0947: as the GPU fit, the whole panel within 2 px */
	dw = pw - dw <= 2 ? pw : dw;
	uint32_t dx = (pw - dw) / 2, dy = (ph - dh) / 2;
	uint64_t key = (uint64_t)w << 32 | (uint64_t)dw << 16 | dx;
	if (key != fCpuXKey) {
		bzero(fCpuRow, (size_t)pw * 4);
		for (uint32_t i = 0; i < dw; i++) {
			fCpuX[i] = (uint32_t)(((2ULL * i + 1) * w) / (2ULL * dw));
		}
		fCpuXKey = key;
	}
	sweet_cpufreq_boost(2);         /* 0970: the copy on a boosted core (the gold idles at 650-900 MHz) */
	uint64_t pa = 0;
	if (sweet_gpu_cpu_target(&pa) == 1) {
		fPresentBusy = true;    /* the last flip has not latched: again soon */
		s->release();
		return true;
	}
	uintptr_t dst = cpuBuffer(pa);
	if (dst == 0) {
		s->release();
		return false;
	}
	/*
	 * 0949: the frame is read only once the GPU has drawn it. Copied at SwapEnd it was still being rendered
	 * (cleared, then filled bin by bin): black regions with a stepped edge where the GPU had got to. The fence
	 * submitted at this frame's SwapEnd (unknown: the latest), at most 50 ms.
	 */
	uint32_t fence = 0;
	IOLockLock(fLock);
	for (uint32_t i = 0; i < 4; i++) {
		if (fSwapFence[i].abs == fPresentingAbs && fPresentingAbs != 0) {
			fence = fSwapFence[i].fence;
		}
	}
	IOLockUnlock(fLock);
	if (fence == 0) {
		fence = sweet_gpu_fence_submitted();
	}
	uint64_t w0 = mach_absolute_time();
	bool late = sweet_gpu_fence_wait_soft(fence, 50) != 0;
	uint64_t t0 = mach_absolute_time();
	IOLockLock(fLock);
	fStWaitAbs += t0 - w0;
	fStWaitN++;
	fStWaitLate += late;
	IOLockUnlock(fLock);
	const uint8_t *base = (const uint8_t *)src + s->offset;
	if (isYuv) {
		const uint8_t *ybase = (const uint8_t *)src + s->planes[0].offset;
		const uint8_t *uvbase = (const uint8_t *)src + s->planes[1].offset;
		uint32_t yst = s->planes[0].bytesPerRow, uvst = s->planes[1].bytesPerRow;
		flush_dcache64((addr64_t)(uintptr_t)ybase, (unsigned)((uint64_t)yst * s->planes[0].height), FALSE);
		flush_dcache64((addr64_t)(uintptr_t)uvbase, (unsigned)((uint64_t)uvst * s->planes[1].height), FALSE);
		fCpuDst = dst;
		for (uint32_t y = 0; y < ph; y++) {
			if (y < dy || y >= dy + dh) {
				bzero((void *)(dst + (uint64_t)y * fRowBytes), (size_t)pw * 4);
				continue;
			}
			uint32_t sy = (uint32_t)(((2ULL * (y - dy) + 1) * h) / (2ULL * dh));
			if (sy >= h) {
				sy = h - 1u;
			}
			sweet_yuv_row_to_bgra(ybase + (uint64_t)sy * yst, uvbase + (uint64_t)(sy >> 1) * uvst,
			    fCpuX, fCpuRow + dx, dw, yuvFull, yuvStd, isP010);
			copyRow(0, y, fCpuRow, pw);
		}
	} else {
		flush_dcache64((addr64_t)(uintptr_t)base, (unsigned)((uint64_t)pitch * h), FALSE);
		fCpuDst = dst;
		for (uint32_t y = 0; y < ph; y++) {
			if (y < dy || y >= dy + dh) {
				bzero((void *)(dst + (uint64_t)y * fRowBytes), (size_t)pw * 4);
				continue;
			}
			const uint32_t *srow = (const uint32_t *)(base + (uint64_t)(((2ULL * (y - dy) + 1) * h) / (2ULL * dh)) * pitch);
			uint32_t *row = fCpuRow + dx;
			if (isW30r) {
				sweet_w30r_row_to_bgra(srow, fCpuX, row, dw);
			} else {
				for (uint32_t i = 0; i < dw; i++) {
					row[i] = srow[fCpuX[i]];
				}
			}
			copyRow(0, y, fCpuRow, pw);
		}
	}
	fCpuDst = 0;
	__asm__ volatile ("dsb sy" ::: "memory");
	sweet_gpu_cpu_flip();
	uint64_t t1 = mach_absolute_time();
	IOLockLock(fLock);
	fStCpuAbs += t1 - t0;
	fStCpuN++;
	if (fPresentingAbs != 0 && t1 > fPresentingAbs) {
		fStVisAbs += t1 - fPresentingAbs;
		fStVisN++;
	}
	IOLockUnlock(fLock);
	sweet_display_fit_x = (int)dx;
	sweet_display_fit_y = (int)dy;
	sweet_display_fit_w = (int)dw;
	sweet_display_fit_h = (int)dh;
	if (logs < 3) {
		uint64_t ns;
		absolutetime_to_nanoseconds(t1 - t0, &ns);
		logs++;
		IOLog("SWEET FB: CPU present: surface %u %ux%u pitch %u -> %ux%u at %u,%u into %#llx in %llu us\n", s->id, w, h,
		    pitch, dw, dh, dx, dy, pa, ns / 1000);
	}
	s->release();
	return true;
}

/*
 * 0946: ticks on INTF1's frame counter (0x0ac; it counts at the panel's rate, 89.9 Hz at 90, where the tear
 * check's counter reads 0). It gives no position inside a frame, so its edge is found by polling it every 20 us:
 * at the first tick (up to 1.5 periods), then every 32 ticks from a tick put 0.3 ms before the predicted edge.
 * Between, ticks go 0.5 ms after the predicted edges, with the period measured between two edges. Three edges
 * not found: free-running ticks.
 */
void
AppleCLCD::phaseFrameCount(uint64_t now)
{
	if (fFcDead || fVsyncAbs == 0) {
		return;
	}
	uint64_t lead, early, period = fFcPeriod ? fFcPeriod : fVsyncAbs;
	bool cal = (sweet_vsync & SWEET_VSYNC_CAL) != 0;
	nanoseconds_to_absolutetime((uint64_t)sweet_vsync_lead * 1000, &lead);     /* 0995: default 500 us */
	nanoseconds_to_absolutetime((uint64_t)(cal ? fFcEarlyUs : 300) * 1000, &early);
	if (fFcCal && fFcEdge != 0 && cal) {
		/* 0995: the edge this calibration tick was put before (the nearest predicted one) already went by? */
		uint32_t want = fFcFrame + (uint32_t)((now - fFcEdge + period / 2) / period);
		if ((int32_t)(sweet_mdp_rd(SWEET_INTF1 + INTF_FRAME_COUNT) - want) >= 0) {
			fFcCal = false;         /* no poll for the next edge: this tick goes out now, as a normal one */
			fFcTicks = 24;          /* calibrate again in 8 ticks, with a larger margin */
			fFcEarlyUs = fFcEarlyUs + 250 > 2000 ? 2000 : fFcEarlyUs + 250;
			sweet_vsync_cal_late++;
			sweet_vlock_late++;     /* 1042 */
		}
	}
	if (fFcEdge == 0 || fFcCal) {
		uint32_t f0 = sweet_mdp_rd(SWEET_INTF1 + INTF_FRAME_COUNT), f = f0;
		uint64_t t = now, limit = now + period * 3 / 2;
		while (f == f0 && t < limit) {
			IODelay(20);
			f = sweet_mdp_rd(SWEET_INTF1 + INTF_FRAME_COUNT);
			t = mach_absolute_time();
		}
		fFcCal = false;
		fFcTicks = 0;
		if (f == f0) {
			if (++fFcMiss >= 3) {
				fFcDead = true;
				IOLog("SWEET FB: INTF frame counter stopped at %u too: free-running ticks\n", f);
			}
			return;
		}
		fFcMiss = 0;
		if (fFcEdge != 0 && t - now > period / 2) {
			sweet_vsync_cal_lost++;         /* 0995: polled past an edge that had gone by: that edge got no tick */
			sweet_vlock_lost++;
		} else if (cal) {
			sweet_vsync_cal_ok++;
			sweet_vlock_ok++;
			fFcEarlyUs = fFcEarlyUs >= 350 ? fFcEarlyUs - 50 : 300;
		}
		uint32_t frames = f - fFcFrame;
		if (fFcEdge != 0 && frames >= 1 && frames < 4096) {
			/* 1042: how far the edge found is from the one predicted with the old period (the phase corrected) */
			uint64_t pred = fFcEdge + (uint64_t)frames * period, d = t > pred ? t - pred : pred - t;
			sweet_vlock_drift_abs += d;
			sweet_vlock_driftN++;
			if (d > sweet_vlock_drift_max) {
				sweet_vlock_drift_max = d;
			}
		}
		if (fFcEdge != 0 && frames >= 1 && frames < 4096) {
			uint64_t p = (t - fFcEdge) / frames;
			if (p > fVsyncAbs * 3 / 4 && p < fVsyncAbs * 5 / 4) {
				fFcPeriod = p;
				period = p;
				if (sweet_fb_refresh == 1) {
					/* 0995: the measured period as CA's heartbeat source, when it moved by more than 0.01 % */
					uint64_t ns;
					absolutetime_to_nanoseconds(p, &ns);
					if (fRefreshNs == 0 || (ns > fRefreshNs ? ns - fRefreshNs : fRefreshNs - ns) * 10000 > fRefreshNs) {
						publishRefresh(ns);
					}
				}
			}
		}
		if (fTeLogs < 3) {
			uint64_t ns;
			absolutetime_to_nanoseconds(period, &ns);
			fTeLogs++;
			IOLog("SWEET FB: tick phased on the INTF frame counter: frame %u, period %llu us\n", f, ns / 1000);
		}
		fFcEdge = t;
		fFcFrame = f;
		now = t;
	}
	uint64_t next = fFcEdge + ((now - fFcEdge) / period + 1) * period + lead;
	while (next < now + period / 2) {
		next += period;
	}
	if (++fFcTicks >= 32) {
		next -= lead + early;   /* just before the edge: the next tick looks for it */
		fFcCal = true;
	}
	fNextVsync = next;
}

static uint32_t sweet_fb_gpu_why_logged;

/* Why presentGPU fell back to the CPU copy, logged once per reason. */
static bool
gpu_fallback(uint32_t why, const char *what)
{
	if (!(sweet_fb_gpu_why_logged & (1u << why))) {
		sweet_fb_gpu_why_logged |= 1u << why;
		IOLog("SWEET FB: GPU present not used: %s\n", what);
	}
	return false;
}

/*
 * One row of the CPU copy, n pixels to panel (x, y): rows in the corner bands
 * are darkened on the way (the GPU path has its own mattes), so the panel
 * never shows the corners unmasked.
 */
void
AppleCLCD::copyRow(uint32_t x, uint32_t y, const uint32_t *src, uint32_t n)
{
	uint32_t *dst = (uint32_t *)((fCpuDst ? fCpuDst : fPixels) + (uint64_t)y * fRowBytes) + x;	/* 0946: fCpuDst */
	uint32_t e = fCornerExt;
	const uint8_t *cov = NULL;

	if (y < e) {
		cov = fCornerCov + (size_t)y * e;
	} else if (y >= fHeight - e) {
		cov = fCornerCov + (size_t)(fHeight - 1 - y) * e;
	}
	if (cov == NULL) {
		memcpy(dst, src, (size_t)n * 4);
		return;
	}
	/* [x, l): left corner, [l, r): plain, [r, end): right corner. */
	uint32_t end = x + n, l = e < end ? e : end, r = fWidth - e;
	l = l < x ? x : l;
	r = r < l ? l : (r > end ? end : r);
	for (uint32_t px = x; px < l; px++) {
		dst[px - x] = cov[px] == 255 ? src[px - x] : sweet_display_dim(src[px - x], cov[px]);
	}
	memcpy(&dst[l - x], &src[l - x], (size_t)(r - l) * 4);
	for (uint32_t px = r; px < end; px++) {
		uint32_t c = cov[fWidth - 1 - px];
		dst[px - x] = c == 255 ? src[px - x] : sweet_display_dim(src[px - x], c);
	}
}

/*
 * One full-frame BGRA layer (what backboardd swaps): the GPU scales the whole
 * iOS frame (1125x2436) to fit the panel (1053x2280 at x 13), instead of the
 * CPU copying its centre (cropping the status bar and home indicator). The
 * first time, the panel switches to the GPU's row stride and is cleared, so
 * the bars stay black. False: use the CPU copy.
 */
static int
sweet_fb_map_md(uint64_t key, IOMemoryDescriptor *md, int *out_slot, bool *prepared_here)
{
	*prepared_here = false;
	int slot = sweet_gpu_surface_slot(key);
	if (slot >= 0) {
		*out_slot = slot;
		return 0;
	}
	/* Wire the pages for the GPU (left wired: surfaces live as long as backboardd). */
	if (md->prepare() != kIOReturnSuccess) {
		return 1;
	}
	uint64_t len = md->getLength();
	uint64_t npages64 = (len + PAGE_SIZE - 1) / PAGE_SIZE;
	if (len == 0 || npages64 > 1024) {
		md->complete();
		return 2;
	}
	uint32_t npages = (uint32_t)npages64;
	size_t bytes = (size_t)npages * sizeof(uint64_t);
	uint64_t *pages = (uint64_t *)IOMallocData(bytes);
	if (pages == NULL) {
		md->complete();
		return 2;
	}
	uint32_t n = 0;
	bool ok = true;
	for (uint64_t off = 0; off < len; off += PAGE_SIZE) {
		IOByteCount seg = 0;
		addr64_t pa = md->getPhysicalSegment(off, &seg, kIOMemoryMapperNone);
		if (pa == 0 || (pa & PAGE_MASK) != 0 || n >= npages) {
			ok = false;
			break;
		}
		pages[n++] = pa;
	}
	slot = ok ? sweet_gpu_map_surface(key, pages, n, PAGE_SIZE) : -1;
	IOFreeData(pages, bytes);
	if (slot < 0) {
		md->complete();
		return ok ? 3 : 2;
	}
	*out_slot = slot;
	*prepared_here = true;
	return 0;
}

static int
sweet_fb_map_surface(uint32_t id, SweetSurface *s, int *out_slot, uint64_t *out_key, bool *prepared_here)
{
	uint64_t key = ((uint64_t)id << 48) ^ (uint64_t)(uintptr_t)s->memory;
	*out_key = key;
	return sweet_fb_map_md(key, s->memory, out_slot, prepared_here);
}

/* DSP-07 B.2: convert one NV12 ('420v'/'420f') layer into a cached BGRA staging buffer for presentGPULayers */
bool
AppleCLCD::stageYuvLayer(uint32_t idx, SweetSurface *s, uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh,
    uint32_t dx, uint32_t dy, uint32_t dw, uint32_t dh, bool fullPanel,
    IOBufferMemoryDescriptor **outMd, uint64_t *outKey, uint32_t *outPitch, uint32_t *outW, uint32_t *outH,
    uintptr_t *outKva)
{
	bool isW30r = (s != NULL && sweet_is_w30r_fmt(s->pixelFormat));
	if (idx >= SWEET_FB_LAYERS || s == NULL || s->memory == NULL || s->ubwcLive != 0 ||
	    (!isW30r && (!sweet_is_yuv420_fmt(s->pixelFormat) || s->planeCount < 2 || sw < 2 || sh < 2)) ||
	    sw == 0 || sh == 0 || dw == 0 || dh == 0 || dw > fWidth || dh > fHeight) {
		return false;
	}
	uint32_t yOff = 0, ySt = 0, uvOff = 0, uvSt = 0;
	uint64_t memLen = s->memory->getLength();
	bool isP010 = false;
	if (isW30r) {
		if (s->bytesPerRow < s->width * 4u ||
		    (uint64_t)s->offset + (uint64_t)s->bytesPerRow * s->height > memLen) {
			return false;
		}
	} else {
		yOff = s->planes[0].offset;
		ySt = s->planes[0].bytesPerRow;
		uvOff = s->planes[1].offset;
		uvSt = s->planes[1].bytesPerRow;
		isP010 = sweet_is_p010_fmt(s->pixelFormat);
		uint32_t minY = isP010 ? s->width * 2u : s->width;
		uint32_t minUv = isP010 ? ((s->width + 1u) & ~1u) * 2u : (s->width & ~1u);
		if (ySt < minY || uvSt < minUv ||
		    (uint64_t)yOff + (uint64_t)ySt * s->planes[0].height > memLen ||
		    (uint64_t)uvOff + (uint64_t)uvSt * s->planes[1].height > memLen) {
			return false;
		}
	}
	uintptr_t srcVa = s->kernelAddress();
	if (srcVa == 0) {
		srcVa = cpuSource(s);
		if (srcVa == 0) {
			return false;
		}
	}
	if (fYuvX == NULL) {
		fYuvX = (uint32_t *)IOMallocZeroData((vm_size_t)fWidth * sizeof(uint32_t));
		if (fYuvX == NULL) {
			return false;
		}
	}
	uint32_t bw = fullPanel ? fWidth : dw;
	uint32_t bh = fullPanel ? fHeight : dh;
	uint32_t pitch = (bw * 4u + 63u) & ~63u;
	uint64_t need = ((uint64_t)pitch * bh + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
	if (need == 0 || need > 1024ULL * PAGE_SIZE) {
		return false;
	}
	if (fYuvStage[idx] == NULL || fYuvStageCap[idx] < need) {
		if (fYuvStage[idx] != NULL) {
			if (sweet_gpu_surface_slot(fYuvStageKey[idx]) >= 0) {
				sweet_gpu_drop_surface(fYuvStageKey[idx]);
			}
			if (fYuvStagePrep[idx]) {
				fYuvStage[idx]->complete();
				fYuvStagePrep[idx] = false;
			}
			OSSafeReleaseNULL(fYuvStage[idx]);
			fYuvStageCap[idx] = 0;
			fYuvStageKey[idx] = 0;
		}
		IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
		    kIODirectionInOut | kIOMemoryKernelUserShared, (mach_vm_size_t)need, page_size);
		if (md == NULL) {
			return false;
		}
		fYuvStage[idx] = md;
		fYuvStageCap[idx] = (uint32_t)need;
		fYuvStageKey[idx] = ((uint64_t)(0x7fffu - idx) << 48) ^ (uint64_t)(uintptr_t)md;
	}
	uint8_t *dstBase = (uint8_t *)fYuvStage[idx]->getBytesNoCopy();
	if (dstBase == NULL) {
		return false;
	}
	const uint8_t *wbase = isW30r ? ((const uint8_t *)srcVa + s->offset) : NULL;
	const uint8_t *ybase = isW30r ? NULL : ((const uint8_t *)srcVa + yOff);
	const uint8_t *uvbase = isW30r ? NULL : ((const uint8_t *)srcVa + uvOff);
	if (isW30r) {
		flush_dcache64((addr64_t)(uintptr_t)wbase, (unsigned)((uint64_t)s->bytesPerRow * s->height), FALSE);
	} else {
		flush_dcache64((addr64_t)(uintptr_t)ybase, (unsigned)((uint64_t)ySt * s->planes[0].height), FALSE);
		flush_dcache64((addr64_t)(uintptr_t)uvbase, (unsigned)((uint64_t)uvSt * s->planes[1].height), FALSE);
	}
	for (uint32_t i = 0; i < dw; i++) {
		uint32_t x = sx + (uint32_t)(((2ULL * i + 1) * sw) / (2ULL * dw));
		if (x >= s->width) {
			x = s->width - 1u;
		}
		fYuvX[i] = x;
	}
	bool yuvFull = false;
	uint8_t yuvStd = 1u;
	if (!isW30r) {
		sweet_yuv_pick_csc(s, &yuvFull, &yuvStd);
	}
	uint32_t ox = fullPanel ? dx : 0u;
	uint32_t oy = fullPanel ? dy : 0u;
	if (fullPanel) {
		if (oy > 0) {
			bzero(dstBase, (size_t)oy * pitch);
		}
		if (oy + dh < bh) {
			bzero(dstBase + (size_t)(oy + dh) * pitch, (size_t)(bh - (oy + dh)) * pitch);
		}
	}
	for (uint32_t y = 0; y < dh; y++) {
		uint32_t srcy = sy + (uint32_t)(((2ULL * y + 1) * sh) / (2ULL * dh));
		if (srcy >= s->height) {
			srcy = s->height - 1u;
		}
		uint32_t *drow = (uint32_t *)(dstBase + (size_t)(oy + y) * pitch);
		if (fullPanel) {
			if (ox > 0) {
				bzero(drow, (size_t)ox * 4u);
			}
			if (ox + dw < bw) {
				bzero(drow + ox + dw, (size_t)(bw - (ox + dw)) * 4u);
			}
		}
		if (isW30r) {
			sweet_w30r_row_to_bgra((const uint32_t *)(wbase + (uint64_t)srcy * s->bytesPerRow),
			    fYuvX, drow + ox, dw);
		} else {
			sweet_yuv_row_to_bgra(ybase + (uint64_t)srcy * ySt, uvbase + (uint64_t)(srcy >> 1) * uvSt,
			    fYuvX, drow + ox, dw, yuvFull, yuvStd, isP010);
		}
	}
	*outMd = fYuvStage[idx];
	*outKey = fYuvStageKey[idx];
	*outPitch = pitch;
	*outW = bw;
	*outH = bh;
	*outKva = (uintptr_t)dstBase;
	return true;
}

bool
AppleCLCD::presentGPU(const uint8_t *rec)
{
	uint32_t mask = sweet_swap_mask(rec), layer = 0;
	if (sweet_present_layers && mask != 0 && (mask & (mask - 1))) {
		return presentGPULayers(rec, mask);    /* 1262 */
	}
	if (mask == 0 || (mask & (mask - 1))) {
		return gpu_fallback(0, "not exactly one layer");
	}
	while (!(mask & (1u << layer))) {
		layer++;
	}
	if (layer >= SWEET_FB_LAYERS) {
		return gpu_fallback(1, "layer out of range");
	}
	uint32_t id = get32(rec, 0x54 + 4 * layer);
	SweetSurface *s = id ? sweet_surface_copy(id) : NULL;
	if (s == NULL || s == fSurface || s->memory == NULL) {
		OSSafeReleaseNULL(s);
		return gpu_fallback(2, "no surface (or the panel's own)");
	}
	if (s->ubwcLive || sweet_is_yuv420_fmt(s->pixelFormat) || sweet_is_w30r_fmt(s->pixelFormat)) {
		s->release();
		return presentGPULayers(rec, mask);
	}
	if (s->pixelFormat != SWEET_FB_FORMAT_BGRA || s->elementWidth != 1 || s->elementHeight != 1 ||
	    (s->bytesPerRow & 63) || s->width == 0 || s->height == 0 ||
	    (uint64_t)s->offset + (uint64_t)s->bytesPerRow * s->height > s->memory->getLength()) {
		s->release();
		return gpu_fallback(3, "surface format/size/pitch");
	}
	int slot = -1;
	uint64_t key = 0;
	bool prep_here = false;
	int mrc = sweet_fb_map_surface(id, s, &slot, &key, &prep_here);
	if (mrc != 0) {
		s->release();
		if (mrc == 1) {
			return gpu_fallback(4, "prepare() failed");
		}
		if (mrc == 2) {
			return gpu_fallback(5, "surface pages not page-aligned physical memory");
		}
		return gpu_fallback(6, "GPU mapping failed");
	}
	if (!fGPU) {
		IOLockLock(fLock);
		sweet_gpu_panel_stride(SWEET_FB_GPU_ROWBYTES);
		fRowBytes = SWEET_FB_GPU_ROWBYTES;
		bzero((void *)fPixels, (size_t)fRowBytes * fHeight);
		fGPU = true;
		IOLockUnlock(fLock);
		IOLog("SWEET FB: frames now scaled to fit by the GPU (panel stride %u)\n", fRowBytes);
	}
	uint32_t dx = 0, dy = 0, dw = 0, dh = 0;
	/* 0943 (sweetfbx & 2): no cache clean of a surface the CPU has not written (locked) since its last present */
	uintptr_t clean = (sweet_fbx & SWEET_FBX_NOCLEAN) && !cpuWrote(s) ? 0 : s->kernelAddress();
	sweet_gpu_present_tag(fPresentingAbs);	/* 0946: SwapEnd -> landed */
	int rc = sweet_gpu_present(slot, clean, s->offset, s->width, s->height, s->bytesPerRow,
	    fRowBytes, fCornerRadius, &dx, &dy, &dw, &dh);
	s->release();
	if (rc == 1) {
		fPresentBusy = true;	/* 0158: the GPU still has the present before last: next tick */
		return true;
	}
	if (rc) {
		return gpu_fallback(7, "GPU blit failed");
	}
	sweet_display_fit_x = (int)dx;
	sweet_display_fit_y = (int)dy;
	sweet_display_fit_w = (int)dw;
	sweet_display_fit_h = (int)dh;
	return true;
}

/*
 * 1262: a swap of 2-4 live layers (kern.sweet_present_layers 1): each layer's surface mapped for the GPU as in
 * presentGPU, its rectangles taken from the record, then one composite (sweet_gpu_present_layers). A layer whose
 * surface is gone or is the panel's own is left out; any other layer the GPU cannot take fails the frame (the last one
 * stays: "not fitted"), never a frame with a layer missing.
 */
bool
AppleCLCD::presentGPULayers(const uint8_t *rec, uint32_t mask)
{
	struct sweet_gpu_layer ly[SWEET_FB_LAYERS];
	SweetSurface *held[SWEET_FB_LAYERS];
	uint32_t held_id[SWEET_FB_LAYERS];
	IOBufferMemoryDescriptor *stage_md[SWEET_FB_LAYERS];
	uint64_t stage_key[SWEET_FB_LAYERS];
	uint64_t keys[SWEET_FB_LAYERS];
	bool prep_here[SWEET_FB_LAYERS];
	bzero(stage_md, sizeof(stage_md));
	bzero(stage_key, sizeof(stage_key));
	bzero(keys, sizeof(keys));
	bzero(prep_here, sizeof(prep_here));
	uint32_t nl = 0, why = 0;
	const char *what = NULL;
	uint32_t lw = fLogicalW ? fLogicalW : SWEET_FB_LOGICAL_W, lh = fLogicalH ? fLogicalH : SWEET_FB_LOGICAL_H;
	for (uint32_t l = 0; l < SWEET_FB_LAYERS && why == 0; l++) {
		if (!(mask & (1u << l))) {
			continue;
		}
		uint32_t id = get32(rec, 0x54 + 4 * l);
		SweetSurface *s = id != 0 ? sweet_surface_copy(id) : NULL;
		if (s == NULL || s == fSurface || s->memory == NULL) {
			OSSafeReleaseNULL(s);
			continue;
		}
		bool isYuv = ((sweet_is_yuv420_fmt(s->pixelFormat) && s->planeCount >= 2) ||
		    sweet_is_w30r_fmt(s->pixelFormat)) && s->ubwcLive == 0;
		if (isYuv && sweet_gpu_present_busy()) {
			/* DSP-07 B.2: wait for prior GPU present before overwriting fYuvStage */
			s->release();
			for (uint32_t i = 0; i < nl; i++) {
				held[i]->release();
			}
			fPresentBusy = true;
			return true;
		}
		held[nl] = s;
		held_id[nl] = id;
		uint32_t cur = nl;
		struct sweet_gpu_layer *g = &ly[nl++];
		bzero(g, sizeof(*g));
		if (!isYuv && (s->pixelFormat != SWEET_FB_FORMAT_BGRA || s->elementWidth != 1 || s->elementHeight != 1 ||
		    (s->bytesPerRow & 63) || s->width == 0 || s->height == 0 ||
		    (uint64_t)s->offset + (uint64_t)s->bytesPerRow * s->height > s->memory->getLength())) {
			why = 11;
			what = "layers: a surface's format/size/pitch";
			break;
		}
		const uint8_t *a = rec + 0x64 + 16 * l, *b = rec + 0xc4 + 16 * l;
		uint32_t sx = get32(a, 0), sy = get32(a, 4), sw = get32(a, 8), sh = get32(a, 12);
		int32_t dx = (int32_t)get32(b, 0), dy = (int32_t)get32(b, 4);
		uint32_t dw = get32(b, 8), dh = get32(b, 12);
		if (sw == 0 || sh == 0) {
			sx = sy = 0;
			sw = s->width;
			sh = s->height;
		}
		if (dw == 0 || dh == 0) {
			dx = dy = 0;
			dw = lw;
			dh = lh;
		}
		if ((uint64_t)sx + sw > s->width || (uint64_t)sy + sh > s->height || dx < 0 || dy < 0 ||
		    (uint64_t)dx + dw > lw || (uint64_t)dy + dh > lh) {
			why = 12;
			what = "layers: a rectangle outside its surface or the display";
			break;
		}
		g->sx = sx;
		g->sy = sy;
		g->sw = sw;
		g->sh = sh;
		/* display points -> panel pixels (1125x2436 -> 1080x2340: the whole panel, as presentGPU's fit) */
		g->dx = (uint32_t)((uint64_t)dx * fWidth / lw);
		g->dy = (uint32_t)((uint64_t)dy * fHeight / lh);
		g->dw = (uint32_t)(((uint64_t)dx + dw) * fWidth / lw) - g->dx;
		g->dh = (uint32_t)(((uint64_t)dy + dh) * fHeight / lh) - g->dy;
		/* within 3 px of a panel edge: to the edge (Photos' grid comes as 1125x2435: row 2339 would never be drawn,
		 * as 0947 found for the single-layer fit) */
		if (g->dx <= 3) {
			g->dw += g->dx;
			g->dx = 0;
		}
		if (g->dy <= 3) {
			g->dh += g->dy;
			g->dy = 0;
		}
		if (g->dx + g->dw < fWidth && fWidth - (g->dx + g->dw) <= 3) {
			g->dw = fWidth - g->dx;
		}
		if (g->dy + g->dh < fHeight && fHeight - (g->dy + g->dh) <= 3) {
			g->dh = fHeight - g->dy;
		}
		if (g->dw == 0 || g->dh == 0) {
			s->release();
			nl--;
			continue;
		}
		g->blend = nl > 1;      /* layer 0 (the lowest live one) is copied, the ones above blended over it */
		if (isYuv) {
			/* DSP-07 B.2: convert NV12 to cached BGRA staging buffer (letterbox layer 0 to full panel if needed) */
			bool fullPanel = (cur == 0 && (g->dx != 0 || g->dy != 0 || g->dw != fWidth || g->dh != fHeight));
			uint32_t stPitch = 0, stW = 0, stH = 0;
			uintptr_t stKva = 0;
			if (!stageYuvLayer(cur, s, sx, sy, sw, sh, g->dx, g->dy, g->dw, g->dh, fullPanel,
			    &stage_md[cur], &stage_key[cur], &stPitch, &stW, &stH, &stKva)) {
				why = 11;
				what = "layers: NV12 staging failed";
				break;
			}
			g->offset = 0;
			g->w = stW;
			g->h = stH;
			g->pitch = stPitch;
			g->sx = 0;
			g->sy = 0;
			g->sw = stW;
			g->sh = stH;
			if (fullPanel) {
				g->dx = 0;
				g->dy = 0;
				g->dw = fWidth;
				g->dh = fHeight;
			}
			g->kva = stKva;
			continue;
		}
		g->offset = s->offset;
		g->w = s->width;
		g->h = s->height;
		g->pitch = s->bytesPerRow;
		if (s->ubwcLive) {
			if (s->ubwcDataPitch == 0 || (s->ubwcDataPitch & 63) ||
			    s->ubwcMetaPitch == 0 || (s->ubwcMetaPitch & 63) ||
			    (uint64_t)s->ubwcData + (uint64_t)s->ubwcDataPitch * ((s->height + 15) & ~15u) > s->memory->getLength()) {
				why = 18;
				what = "layers: UBWC geometry";
				break;
			}
			g->ubwc = 1;
			g->ubwc_meta = s->ubwcMeta;
			g->ubwc_meta_pitch = s->ubwcMetaPitch;
			g->ubwc_data = s->ubwcData;
			g->ubwc_data_pitch = s->ubwcDataPitch;
			g->kva = 0;
		} else {
			g->kva = (sweet_fbx & SWEET_FBX_NOCLEAN) && !cpuWrote(s) ? 0 : s->kernelAddress();
		}
	}
	if (why == 0 && nl == 0) {
		why = 16;
		what = "layers: no live layer with a surface";
	}
	/* Map surfaces only after all layers pass geometry/format checks. */
	for (uint32_t i = 0; why == 0 && i < nl; i++) {
		int slot = -1;
		int mrc;
		if (stage_md[i] != NULL) {
			keys[i] = stage_key[i];
			mrc = sweet_fb_map_md(keys[i], stage_md[i], &slot, &prep_here[i]);
			if (mrc == 0 && prep_here[i]) {
				fYuvStagePrep[i] = true;
			}
		} else {
			mrc = sweet_fb_map_surface(held_id[i], held[i], &slot, &keys[i], &prep_here[i]);
		}
		if (mrc != 0) {
			why = (mrc == 1) ? 13 : 14;
			what = (mrc == 1) ? "layers: prepare() failed" : "layers: GPU mapping failed";
			break;
		}
		ly[i].slot = slot;
	}
	/* 1262: every layer's slot is looked up again just before the composite: a later layer's mapping may not evict
	 * an earlier one's (LRU), checked here rather than assumed */
	for (uint32_t i = 0; why == 0 && i < nl; i++) {
		if (sweet_gpu_surface_slot(keys[i]) != ly[i].slot) {
			why = 15;
			what = "layers: a surface's GPU slot was reused within the frame";
		}
	}
	int rc = -1;
	if (why == 0) {
		if (!fGPU) {
			IOLockLock(fLock);
			sweet_gpu_panel_stride(SWEET_FB_GPU_ROWBYTES);
			fRowBytes = SWEET_FB_GPU_ROWBYTES;
			bzero((void *)fPixels, (size_t)fRowBytes * fHeight);
			fGPU = true;
			IOLockUnlock(fLock);
			IOLog("SWEET FB: frames now scaled to fit by the GPU (panel stride %u)\n", fRowBytes);
		}
		sweet_gpu_present_tag(fPresentingAbs);
		rc = sweet_gpu_present_layers(ly, nl, fRowBytes, fCornerRadius);
		if (rc < 0) {
			why = 17;
			what = "layers: the GPU composite refused (no flip, layer 0 not the whole panel, or a bad rectangle)";
		}
	}
	for (uint32_t i = 0; i < nl; i++) {
		if (why != 0 && prep_here[i]) {
			sweet_gpu_drop_surface(keys[i]);
			if (stage_md[i] != NULL) {
				stage_md[i]->complete();
				fYuvStagePrep[i] = false;
			} else {
				held[i]->memory->complete();
			}
		}
		held[i]->release();
	}
	IOLockLock(fLock);
	if (why != 0) {
		sweet_lay_st[3]++;
	} else if (rc == 1) {
		sweet_lay_st[4]++;
	} else {
		sweet_lay_st[1]++;
		sweet_lay_st[2] += nl;
	}
	IOLockUnlock(fLock);
	if (why != 0) {
		return gpu_fallback(why, what);
	}
	if (rc == 1) {
		fPresentBusy = true;    /* the GPU still has the present before last: next tick (as presentGPU) */
		return true;
	}
	sweet_display_fit_x = 0;
	sweet_display_fit_y = 0;
	sweet_display_fit_w = (int)fWidth;
	sweet_display_fit_h = (int)fHeight;
	return true;
}

void
AppleCLCD::present(const uint8_t *rec)
{
	fPresentOut = SWEET_PO_DRAWN;
	presentInner(rec);
	uint32_t mask = sweet_swap_mask(rec, true);
	IOLockLock(fLock);
	sweet_po_st[fPresentOut < SWEET_PO_N ? fPresentOut : 0]++;
	sweet_po_masks[mask & 15]++;
	IOLockUnlock(fLock);
	presentLayoutLog(rec);
}

/*
 * 1260: one line whenever the presented swaps' layout changes (layer mask, each layer's surface: size, format, slot,
 * UBWC, the panel's own) or the outcome does; at most 12 lines a minute.
 */
void
AppleCLCD::presentLayoutLog(const uint8_t *rec)
{
	static uint64_t lastSig, winAbs;
	static uint32_t lastOut = ~0u, winN;
	uint32_t mask = get32(rec, 0x104);
	uint64_t sig = mask;
	char buf[300];
	int n = 0;
	for (uint32_t l = 0; l < SWEET_FB_LAYERS; l++) {
		uint32_t id = get32(rec, 0x54 + 4 * l);
		if (!(mask & (1u << l))) {
			continue;
		}
		SweetSurface *s = id != 0 ? sweet_surface_copy(id) : NULL;
		uint32_t k = s == NULL ? 1 : (s->width * 31 + s->height) ^ (s->pixelFormat * 7) ^ (s->scanSlot ? 0x100000 : 0) ^
		    (s->ubwcLive ? 0x200000 : 0) ^ (s == fSurface ? 0x400000 : 0);
		sig = sig * 1000003ULL ^ k;
		if (n < (int)sizeof(buf) - 80) {
			const uint8_t *a = rec + 0x64 + 16 * l, *b = rec + 0xc4 + 16 * l;
			n += snprintf(buf + n, sizeof(buf) - n, " | l%u id %u %ux%u fmt %#x slot %u%s%s a %ux%u b %d,%d %ux%u f %x/%x", l,
			    id, s ? s->width : 0, s ? s->height : 0, s ? s->pixelFormat : 0, s ? s->scanSlot : 0,
			    s && s->ubwcLive ? " ubwc" : "", s && s == fSurface ? " panel" : "", get32(a, 8), get32(a, 12),
			    (int32_t)get32(b, 0), (int32_t)get32(b, 4), get32(b, 8), get32(b, 12), get32(rec, 0xa4 + 4 * l),
			    get32(rec, 0xb4 + 4 * l));
		}
		OSSafeReleaseNULL(s);
	}
	if (sig == lastSig && fPresentOut == lastOut) {
		return;
	}
	lastSig = sig;
	lastOut = fPresentOut;
	uint64_t now = mach_absolute_time(), ns = 0;
	absolutetime_to_nanoseconds(now - winAbs, &ns);
	if (ns > 60 * NSEC_PER_SEC) {
		winAbs = now;
		winN = 0;
	}
	if (winN++ >= 12) {
		return;
	}
	IOLog("SWEET FB: present layout (1260): swap %u layers %#x (live %#x) -> %s%s\n", get32(rec, 0x50), mask,
	    sweet_swap_mask(rec),
	    sweet_po_name[fPresentOut < SWEET_PO_N ? fPresentOut : 0], buf);
}

void
AppleCLCD::presentInner(const uint8_t *rec)
{
	if (sweet_mdp_busy) {
		fPresentOut = SWEET_PO_MDPBUSY;
		return;         /* 0948: a p mdp test owns the pipes; the latest frame goes out after p mdp restore */
	}
	uint32_t mask = sweet_swap_mask(rec);       /* 1261 */
	/*
	 * 1111: a compressed (UBWC) surface is only ever scanned out directly: every present below reads it as linear rows
	 * (CPU copy, GPU blit, crop copy) and would put its compressed bytes on the panel. Such a frame is not presented
	 * (the last one stays); the direct path shows the next.
	 */
	if (!sweet_gpu_ready()) {
		for (uint32_t l = 0; sweet_surface_ubwc_boot() != 0 && mask != 0 && l < SWEET_FB_LAYERS; l++) {
			uint32_t id = (mask & (1u << l)) ? get32(rec, 0x54 + 4 * l) : 0;
			SweetSurface *u = id != 0 ? sweet_surface_copy(id) : NULL;
			bool live = u != NULL && u->ubwcLive;
			OSSafeReleaseNULL(u);
			if (live) {
				static uint32_t logs;
				sweet_ubwc_st.skipped++;
				if (logs < 4) {
					logs++;
					IOLog("SWEET FB: swap %u: surface %u is UBWC-compressed: not presented (only the direct scanout shows it)\n",
					    get32(rec, 0x50), id);
				}
				fPresentOut = SWEET_PO_UBWC;
				return;
			}
		}
	}


	if (!fConsolePaused) {
		int quiet = 0;
		fConsolePaused = true;
		if (PE_parse_boot_argn("sweetfb_noconsole", &quiet, sizeof(quiet)) && quiet != 0) {
			/* Not PE_initialize_console(kPEDisableScreen): its console switch
			 * writes the read-only-late cons_ops_index and panics. */
			sweet_console_muted = 1;
		}
	}

	/*
	 * 0947: once frames are fitted (GPU blit or CPU present), a swap that sets no layer (the others keep theirs)
	 * or only the panel's own surface changes nothing: it used to fall through to the crop copy below, which flips
	 * back to the first buffer and draws the cropped frame over the fitted ones: the tearing/flicker seen with
	 * the CPU present, and with the GPU path whenever it fell back.
	 */
	if (fGPU || fCpuXKey) {
		bool keep = mask == 0;
		if (!keep && !(mask & (mask - 1))) {
			uint32_t l = (uint32_t)__builtin_ctz(mask);
			uint32_t id = l < SWEET_FB_LAYERS ? get32(rec, 0x54 + 4 * l) : 0;
			keep = id == 0 || (fSurface != NULL && id == fSurface->id);
		}
		if (keep) {
			static uint32_t logs;
			if (logs < 4) {
				logs++;
				IOLog("SWEET FB: swap %u (layers %#x) kept the fitted frame on screen\n", get32(rec, 0x50), mask);
			}
			fPresentOut = SWEET_PO_KEEP;
			return;
		}
	}
	if ((sweet_fbx & SWEET_FBX_CPUPRESENT) && presentCPU(rec)) {
		return;         /* 0946 */
	}
	if (sweet_gpu_ready() && presentGPU(rec)) {
		return;
	}
	if (fGPU || fCpuXKey) {
		/* 0947: frames are fitted: a frame neither fit path takes is not cropped over them (see above) */
		static uint32_t logs;
		if (logs < 4) {
			logs++;
			IOLog("SWEET FB: swap %u (layers %#x) not fitted: the last frame stays\n", get32(rec, 0x50), mask);
		}
		fPresentOut = SWEET_PO_NOTFIT;
		return;
	}
	sweet_gpu_scanout_front();	/* 0905: the CPU copy below draws into the first panel buffer */
	if (sweet_display_fit_w) {
		sweet_display_fit_w = 0;        /* touch back to the crop mapping */
		sweet_display_fit_x = sweet_display_fit_y = sweet_display_fit_h = 0;
	}

	for (uint32_t layer = 0; layer < SWEET_FB_LAYERS; layer++) {
		uint32_t id = get32(rec, 0x54 + 4 * layer);
		const uint8_t *a = rec + 0x64 + 16 * layer;
		const uint8_t *b = rec + 0xc4 + 16 * layer;
		int32_t sx = (int32_t)get32(a, 0), sy = (int32_t)get32(a, 4);
		int32_t dx = (int32_t)get32(b, 0), dy = (int32_t)get32(b, 4);
		int32_t w = (int32_t)get32(b, 8), h = (int32_t)get32(b, 12);

		if (!(mask & (1u << layer)) || id == 0) {
			continue;
		}
		SweetSurface *s = sweet_surface_copy(id);
		if (sweet_fb_swaps_logged < 16) {
			sweet_fb_swaps_logged++;
			IOLog("SWEET FB: swap %u layer %u surface %u %ux%u fmt 0x%x bpr %u a %d,%d %ux%u b %d,%d %dx%d\n",
			    get32(rec, 0x50), layer, id, s ? s->width : 0, s ? s->height : 0,
			    s ? s->pixelFormat : 0, s ? s->bytesPerRow : 0, sx, sy, get32(a, 8),
			    get32(a, 12), dx, dy, w, h);
		}
		if (s == NULL || s == fSurface) {
			OSSafeReleaseNULL(s);
			continue;
		}
		uintptr_t src = s->kernelAddress();
		uint32_t bpe = s->bytesPerElement ? s->bytesPerElement : 4;
		if (w <= 0 || h <= 0) {
			w = (int32_t)s->width;
			h = (int32_t)s->height;
		}
		if (sx < 0 || sy < 0) {
			sx = sy = 0;
		}
		if (dx < 0 || dy < 0) {
			dx = dy = 0;
		}
		/* Logical (presented) display coordinates -> panel coordinates. */
		dx -= fOffX;
		dy -= fOffY;
		if (dx < 0) {
			sx -= dx;
			w += dx;
			dx = 0;
		}
		if (dy < 0) {
			sy -= dy;
			h += dy;
			dy = 0;
		}
		if (w > (int32_t)s->width - sx) {
			w = (int32_t)s->width - sx;
		}
		if (h > (int32_t)s->height - sy) {
			h = (int32_t)s->height - sy;
		}
		if (w > (int32_t)fWidth - dx) {
			w = (int32_t)fWidth - dx;
		}
		if (h > (int32_t)fHeight - dy) {
			h = (int32_t)fHeight - dy;
		}
		uint64_t last = (uint64_t)s->offset + (uint64_t)(sy + h - 1) * s->bytesPerRow +
		    (uint64_t)(sx + w) * 4;
		if (w <= 0 || h <= 0 || s->elementWidth != 1 || s->elementHeight != 1 ||
		    s->memory == NULL || last > s->memory->getLength()) {
			src = 0;
		}
		if (src != 0 && bpe == 4) {
			for (int32_t y = 0; y < h; y++) {
				copyRow((uint32_t)dx, (uint32_t)(dy + y),
				    (const uint32_t *)(src + s->offset + (uint64_t)(sy + y) * s->bytesPerRow + (uint64_t)sx * 4),
				    (uint32_t)w);
			}
		}
		s->release();
	}
}

bool
IOMobileFramebufferUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type)) {
		return false;
	}
	fTask = owningTask;
	fPid = proc_selfpid();  /* 0994 */
	return true;
}

bool
IOMobileFramebufferUserClient::start(IOService *provider)
{
	fFB = OSDynamicCast(AppleCLCD, provider);
	if (fFB == NULL || !IOUserClient::start(provider)) {
		return false;
	}
	fFB->addClient(this);
	return true;
}

IOReturn
IOMobileFramebufferUserClient::clientClose(void)
{
	if (fFB != NULL && fPid != 0) {
		const char *was = NULL;
		sweet_wk_lock_enter();
		if (fPid == sweet_wk.iosPid && sweet_wk.ios >= 0) {
			was = sweet_wk_ios_name_locked();
			sweet_wk.ios = -1;      /* 1264: a backboardd restart */
		}
		sweet_wk_lock_exit();
		if (was != NULL) {
			IOLog("SWEET FB: wakefix (1264): pid %d closed: iOS display state unknown (was %s)\n", fPid, was);
		}
	}
	if (fFB != NULL) {
		fFB->removeClient(this);
		IOLockLock(fFB->fLock);
		mach_port_t old = fPort;
		fPort = MACH_PORT_NULL;
		IOLockUnlock(fFB->fLock);
		if (old != MACH_PORT_NULL) {
			releaseNotificationPort(old);
		}
	}
	terminate();
	return kIOReturnSuccess;
}

IOReturn
IOMobileFramebufferUserClient::registerNotificationPort(mach_port_t port, __unused UInt32 type,
    __unused io_user_reference_t refCon)
{
	mach_port_t old;
	IOLockLock(fFB->fLock);
	old = fPort;
	fPort = port;
	IOLockUnlock(fFB->fLock);
	if (old != MACH_PORT_NULL) {
		releaseNotificationPort(old);
	}
	return kIOReturnSuccess;
}

/* Called with the framebuffer lock held. */
void
IOMobileFramebufferUserClient::notify(uint32_t type, const uint64_t *values, uint32_t count)
{
	OSAsyncReference64 ref;

	if (type >= SWEET_FB_NOTIFY_TYPES || fFunc[type] == 0 || fPort == MACH_PORT_NULL) {
		return;
	}
	bzero(ref, sizeof(ref));
	setAsyncReference64(ref, fPort, (mach_vm_address_t)fFunc[type], fRefcon[type], fTask);
	IOReturn r = sendAsyncResult64WithOptions(ref, kIOReturnSuccess, (io_user_reference_t *)values, count,
	    kIOUserNotifyOptionCanDrop);
	SWEET_TRACE(SWT_NOTIFY, type, fPid, r, count > 0 ? values[0] : 0);      /* 0994: r != 0: dropped */
}

static uint64_t sweet_fb_logged[2];     /* selectors already logged (< 128; 0943: each once) */

IOReturn
IOMobileFramebufferUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    __unused IOExternalMethodDispatch *dispatch, __unused OSObject *target,
    __unused void *reference)
{
	IOReturn ret = kIOReturnSuccess;
	uint64_t out[2] = { 0, 0 };
	uint32_t outCount = 0;
	bool structDone = false;        /* 0943: structureOutput filled in, not to be zeroed */
	uint32_t traceSwap = 0;         /* 0994 */
	const char *cmNote = NULL;      /* 1116 */
	SWEET_TRACE_START(SWT_IOMFB_SEL, selector, args->scalarInputCount > 0 ? args->scalarInput[0] : 0,
	    args->scalarInputCount > 1 ? args->scalarInput[1] : 0, args->structureInputSize);

	switch (selector) {
	case kSweetFBGetLayerDefaultSurface:
		if (fFB->fWantGPU || sweet_surface_scan_mode() != 0) {
			/*
			 * DSP-02: never hand the live linear panel buffer (fSurface) back
			 * to CoreAnimation as a default framebuffer when GPU present or
			 * direct scanout is enabled. At 1125x2436 CA ignored it for size
			 * mismatch; at native 1080x2340 it matches, making CA alternate
			 * between the panel buffer and a UBWC scanSlot surface.
			 */
			ret = kIOReturnUnsupported;
			break;
		}
		out[0] = sweet_surface_port_in_task(fFB->fSurface, fTask);
		outCount = 1;
		break;
	case kSweetFBSwapBegin: {
		uint64_t ptAbs = __improbable(sweet_pace_trace) ? mach_absolute_time() : 0;    /* 1113 */
		IOLockLock(fFB->fLock);
		out[0] = ++fFB->fSwapID;
		IOLockUnlock(fFB->fLock);
		if (ptAbs != 0) {
			sweet_pt_begin((uint32_t)out[0], ptAbs);
		}
		outCount = 1;
		sweet_swaptrace('B', (uint32_t)out[0]);  /* 0987 */
		break;
	}
	case kSweetFBSwapEnd: {
		uint8_t rec[SWEET_FB_SWAP_REC_SIZE];
		if (args->structureInputDescriptor != NULL ||
		    args->structureInputSize < SWEET_FB_SWAP_REC_SIZE) {
			ret = kIOReturnBadArgument;
			break;
		}
		memcpy(rec, args->structureInput, sizeof(rec));
		IOLockLock(fFB->fLock);
		sweet_swap_layers_fill(rec);    /* 1262 */
		IOLockUnlock(fFB->fLock);
		sweet_swaptrace('E', get32(rec, 0x50));  /* 0987 */
		traceSwap = get32(rec, 0x50);   /* 0994 */
		fFB->swap(rec);
		break;
	}
	case kSweetFBGetID:
		out[0] = 0;
		outCount = 1;
		break;
	case kSweetFBGetDisplaySize:
		out[0] = fFB->fLogicalW;
		out[1] = fFB->fLogicalH;
		outCount = 2;
		break;
	case kSweetFBIsMainDisplay:
		out[0] = 1;
		outCount = 1;
		break;
	case kSweetFBGetDotPitch:
		out[0] = fFB->fDotPitch ? fFB->fDotPitch : SWEET_FB_DOT_PITCH;
		outCount = 1;
		break;
	case kSweetFBSetCanvasSize:
		if (args->scalarInputCount >= 2) {
			if (!fFB->applyCanvasSize((uint32_t)args->scalarInput[0], (uint32_t)args->scalarInput[1], "IOMFBSetCanvasSize")) {
				ret = kIOReturnBadArgument;
			}
		}
		break;
	case kSweetFBNotifications:
		if (args->scalarInputCount >= 3 && args->scalarInput[2] < SWEET_FB_NOTIFY_TYPES) {
			uint32_t type = (uint32_t)args->scalarInput[2];
			IOLockLock(fFB->fLock);
			fFunc[type] = args->scalarInput[0];
			fRefcon[type] = args->scalarInput[1];
			IOLockUnlock(fFB->fLock);
			if (type == SWEET_FB_NOTIFY_VSYNC && args->scalarInput[0] != 0) {
				fFB->vidleKick();       /* 1310: a vsync client: ticks again */
			}
			char name[32];
			proc_selfname(name, sizeof(name));
			IOLog("SWEET FB: %s notifications type %u %s\n", name, type,
			    args->scalarInput[0] ? "on" : "off");
		}
		break;
	case kSweetFBRequestPowerChange:
		if (args->scalarInputCount >= 1) {
			bool off = args->scalarInput[0] == 0;
			bool resumeVsync = false;
			bool blanking = off && (sweet_fb_sleep_blank & 1);
			if (blanking) {
				/* DSP-17: blank OLED (DCS 0x28 + 0x51 0) BEFORE leaving direct scanout so no stale buffer flashes */
				fFB->sleepBlank(true);
				fFB->sleepBlankWaitOff();
			}
			sweet_display_off = off ? 1 : 0;
			__asm__ volatile("dsb ishst" ::: "memory");
			IOLockLock(fFB->fLock);
			if (off != fFB->fPowerOff) {
				fFB->fPowerOff = off;
				fFB->fFadeStep = blanking ? 7 : 0;
				if (off) {
					fFB->fDirty = false;
					fFB->fPendingValid = false;
					if (fFB->fSwapQ && fFB->fQn != 0) {
						fFB->fQn = 0;
						IOLockWakeup(fFB->fLock, &fFB->fQn, true);
					}
				} else {
					/* DSP-17: never resurrect stale pre-sleep fPending on iOS wake; wait for fresh wake swap */
					fFB->fDirty = false;
					resumeVsync = fFB->fVsyncPaused;
					fFB->fVsyncPaused = false;
					if (sweet_cm_st.touched) {
						sweet_cm_kick_locked(fFB);      /* 1116: PCC again, in case the display power lost it */
					}
				}
			}
			IOLockUnlock(fFB->fLock);
			if (!off) {
				/* DSP-17: arm wake-frame gate before vsync resumes (and start DCS 0x11 early if in Sleep In) */
				fFB->sleepBlank(false, true);
			}
			if (resumeVsync) {
				fFB->resumeVsync();
			}
			fFB->vidleKick();       /* 1310: off pauses vsync; on restarts ticks */
			sweet_cpufreq_display_changed();
			sweet_sensors_wake();
			sweet_pm_notify_display_changed(off);
			if (off) {
				/* DSP-17: clear buffer 0 to pure black and point DMA0 at it while panel is blanked */
				if (sweet_scan_live()) {
					if (blanking) {
						if (fFB->fPixels != 0) {
							bzero((void *)fFB->fPixels, (size_t)fFB->fRowBytes * fFB->fHeight);
							__asm__ volatile("dsb sy" ::: "memory");
						}
						sweet_gpu_panel_reset_front();
					}
					sweet_scan_leave(fFB, "display off");
				} else if (blanking) {
					sweet_gpu_scanout_front();
					if (fFB->fPixels != 0) {
						bzero((void *)fFB->fPixels, (size_t)fFB->fRowBytes * fFB->fHeight);
						__asm__ volatile("dsb sy" ::: "memory");
					}
				}
			}
			sweet_wk_ios(off, proc_selfpid());     /* 1264 */
			IOLog("SWEET FB: display %s\n", off ? "off" : "on");
			if (blanking) {
				fFB->sleepBlankAllowSlpIn();
			} else if (off) {
				fFB->sleepBlank(true, false);
			}
			sweet_mesa_display(off);        /* 1235: SweetMesa screen-off Touch ID wake */
		}
		break;
	case kSweetFBGetCurrentAbsoluteTime:
		/* 0943 (sweetfbx & 1): was 0 through the default case */
		if (sweet_fbx & SWEET_FBX_MODES) {
			out[0] = (sweet_vsync_cont & 2) ? mach_continuous_time() : mach_absolute_time();     /* PWR-12 */
			outCount = 1;
		}
		break;
	case kSweetFBGetBlock:
		/* 0943 (sweetfbx & 1): block 0x40 = the current mode: colour and timing ids at +4 */
		if ((sweet_fbx & SWEET_FBX_MODES) && args->structureOutputDescriptor == NULL && args->structureOutput != NULL) {
			bzero(args->structureOutput, args->structureOutputSize);
			if (args->scalarInputCount >= 1 && args->scalarInput[0] == 0x40 && args->structureOutputSize >= 12) {
				uint32_t ids[2] = { SWEET_FB_COLOR_ID, SWEET_FB_TIMING_ID };
				memcpy((uint8_t *)args->structureOutput + 4, ids, sizeof(ids));
			}
			structDone = true;
		}
		break;
	case kSweetFBSwapWait:
		sweet_swaptrace('W', args->scalarInputCount >= 1 ? (uint32_t)args->scalarInput[0] : 0);  /* 0987 */
		/* 0976: with the direct scanout, until that swap is on screen (50 ms at most) */
		if (sweet_scan_live() && args->scalarInputCount >= 1) {
			static uint32_t logs;
			uint32_t id = (uint32_t)args->scalarInput[0], last = fFB->fSwapID;
			if (logs < 4) {
				logs++;
				IOLog("SWEET SCANOUT: SwapWait scalars %u: %#llx %#llx (last swap %u)\n", args->scalarInputCount,
				    args->scalarInput[0], args->scalarInputCount > 1 ? args->scalarInput[1] : 0, last);
			}
			if ((uint32_t)(last - id) < 16) {
				if ((sweet_scan.tribuf || (sweet_scan_adapt && sweet_scan.adaptActive)) && args->scalarInputCount >= 2 && (args->scalarInput[1] & 0x80000000ULL)) {
					ret = sweet_scan_poll(fFB, id);         /* 0996 */
				} else {
					sweet_scan_wait(fFB, id);
				}
			}
		} else if ((sweet_fb_early_retire & 4) && args->scalarInputCount >= 2 &&
		    (args->scalarInput[1] & 0x80000000ULL)) {
			ret = fFB->erPoll((uint32_t)args->scalarInput[0]);      /* 1035 */
		}
		sweet_swaptrace('w', args->scalarInputCount >= 1 ? (uint32_t)args->scalarInput[0] : 0);  /* 0987 */
		if (__improbable(sweet_pace_trace & 4)) {
			sweet_pt_wait(ret);     /* 1114: CA's can_update_ poll and its answer */
		}
		break;
	/*
	 * 1116: colour management (see sweet_cm_st). With kern.sweet_cm 0 the answers are as before 1116 (success, outputs
	 * zero-filled below); 55/17/50 are only stored.
	 */
	case kSweetFBSetMatrix:
		if (args->scalarInputCount >= 1 && args->structureInputDescriptor == NULL && args->structureInput != NULL &&
		    args->structureInputSize >= 72) {
			int64_t m[9];
			memcpy(m, args->structureInput, sizeof(m));
			cmNote = sweet_cm_set_matrix(fFB, (uint32_t)args->scalarInput[0], m);
		}
		break;
	case kSweetFBGetMatrix:
		if ((sweet_cm & 1) && args->structureOutputDescriptor == NULL && args->structureOutput != NULL &&
		    args->structureOutputSize >= 72) {
			int64_t m[9];
			sweet_cm_get_matrix(fFB, args->scalarInputCount ? (uint32_t)args->scalarInput[0] : 9, m, &cmNote);
			bzero(args->structureOutput, args->structureOutputSize);
			memcpy(args->structureOutput, m, sizeof(m));
			structDone = true;
		}
		break;
	case kSweetFBSetGammaTable:
		if (args->structureInputDescriptor == NULL && args->structureInput != NULL && args->structureInputSize > 0) {
			uint32_t n = args->structureInputSize < SWEET_CM_GAMMA_BYTES ? args->structureInputSize : SWEET_CM_GAMMA_BYTES;
			IOLockLock(fFB->fLock);
			bzero(sweet_cm_st.gamma, sizeof(sweet_cm_st.gamma));
			memcpy(sweet_cm_st.gamma, args->structureInput, n);
			sweet_cm_st.gammaSize = n;
			IOLockUnlock(fFB->fLock);
			cmNote = "(stored; GC not written)";
		}
		break;
	case kSweetFBGetGammaTable:
		if ((sweet_cm & 1) && args->structureOutputDescriptor == NULL && args->structureOutput != NULL) {
			IOLockLock(fFB->fLock);
			bzero(args->structureOutput, args->structureOutputSize);
			uint32_t n = sweet_cm_st.gammaSize < args->structureOutputSize ? sweet_cm_st.gammaSize : args->structureOutputSize;
			memcpy(args->structureOutput, sweet_cm_st.gamma, n);
			IOLockUnlock(fFB->fLock);
			structDone = true;
			cmNote = n ? "(the stored table)" : "(zeros: no table set yet)";
		}
		break;
	case kSweetFBSetBrightnessCorrection:
		if (args->scalarInputCount >= 1) {
			sweet_cm_st.bc = (uint32_t)args->scalarInput[0];
		}
		break;
	default:
		break;
	}

	for (uint32_t i = 0; i < args->scalarOutputCount; i++) {
		args->scalarOutput[i] = i < outCount ? out[i] : 0;
	}
	if (!structDone && args->structureOutputDescriptor == NULL && args->structureOutput != NULL) {
		bzero(args->structureOutput, args->structureOutputSize);
	}
	SWEET_TRACE_END(SWT_IOMFB_SEL, selector, ret, out[0], traceSwap);      /* 0994 */
	if (__improbable(sweet_cm_trace & 1)) {
		sweet_cm_trace_sel(selector, args, ret, cmNote);        /* 1116 */
	}
	if ((sweet_bl_trace & 2) && selector != kSweetFBSwapBegin && selector != kSweetFBSwapEnd &&
	    selector != kSweetFBSwapWait && selector != kSweetFBGetCurrentAbsoluteTime &&
	    selector != kSweetFBNotifications) {         /* 1100: 72 toggles the vsync callback ~20 times a second */
		uint32_t dropped = 0;
		if (sweet_blt_take(&dropped)) {         /* 1099 */
			char name[32];
			proc_selfname(name, sizeof(name));
			if (dropped != 0) {
				IOLog("SWEET BLT: (%u lines dropped by the rate limit)\n", dropped);
			}
			IOLog("SWEET BLT: %s[%d] IOMFB sel %u in %u/%u [%#llx %#llx] out %u/%u [%#llx] -> 0x%x\n", name,
			    proc_selfpid(), selector, args->scalarInputCount, args->structureInputSize,
			    args->scalarInputCount ? args->scalarInput[0] : 0ULL,
			    args->scalarInputCount > 1 ? args->scalarInput[1] : 0ULL, args->scalarOutputCount,
			    args->structureOutputSize, args->scalarOutputCount ? args->scalarOutput[0] : 0ULL, ret);
		}
	}
	if (selector >= 128 || !(sweet_fb_logged[selector / 64] & (1ULL << (selector % 64)))) {
		if (selector < 128) {
			sweet_fb_logged[selector / 64] |= 1ULL << (selector % 64);
		}
		char name[32];
		proc_selfname(name, sizeof(name));
		IOLog("SWEET FB: %s sel %u in %u/%u [%#llx] out %u/%u -> 0x%x\n", name, selector,
		    args->scalarInputCount, args->structureInputSize, args->scalarInputCount ? args->scalarInput[0] : 0ULL,
		    args->scalarOutputCount, args->structureOutputSize, ret);
	}
	return ret;
}
#endif /* SWEET */
