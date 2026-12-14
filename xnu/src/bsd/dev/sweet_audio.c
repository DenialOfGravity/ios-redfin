/*
 * redfin: the kernel ends of HackiOS's RedwoodAudio.driver (phone/audio, after
 * github.com/oosexgang/hackios-xnu-userland userland/src/audio_plugin.c, MIT), the CoreAudio HAL
 * plug-in that gives iOS the iPhone X's built-in audio devices:
 *
 *   /dev/redwood-audio   the "Speaker" output: whole frames of 48 kHz 16-bit stereo, written by the
 *                        audio server's real-time thread, never waited on. 0954 (WS-A): handed to the
 *                        sink a driver sets with redwood_audio_set_sink() (sound=4: bsd/dev/sweet_sound.c,
 *                        the speakers through the ADSP); without one, counted and dropped as before.
 *                        ioctl _IOW('r', 1, {below, muted}) is the volume iOS sets, read by the sink with
 *                        redwood_audio_volume().
 *   /dev/redwood-haptic  the "Actuator" output: 48 kHz 16-bit mono, the waveforms iOS plays on an
 *                        iPhone X's Taptic Engine (UIKit feedback, CoreHaptics, system vibrations).
 *                        Each write's peak becomes a drive level for the DRV2624 (sweet_haptic_drive):
 *                        on while the waveform is above HAP_FLOOR, at a level that follows its peak
 *                        (full from a third of full scale, never under HAP_LEVEL_MIN).
 *
 * iOS plays haptics on the actuator only when the device tree's /product/haptics says closed-loop
 * (tools/mkadt.py copies it from the D22 tree). Boot-arg sweetaudio=0 makes neither node.
 */
#if defined(ARM64_BOARD_CONFIG_SWEET)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/ioccom.h>
#include <sys/proc.h>
#include <sys/uio.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <kern/locks.h>
#include <sys/sysctl.h>
#include <sys/redwood_audio.h>
#include "sweet_audio_abi.h"

void sweet_audio_init(void);
extern int sweet_haptic_drive(unsigned ms, unsigned strength);

struct sweet_audio_volume {
	uint32_t below;                 /* eighths of a dB under the loudest */
	uint32_t muted;
};
#define SWEET_AUDIO_SET_VOLUME  _IOW('r', 1, struct sweet_audio_volume)
#define SWEET_AUDIO_SET_CALL_ROUTE _IOW('r', 2, uint32_t)      /* 1086: 1 Receiver, 2 Speaker (sweet_voice.c) */
extern int sweet_voice_route_from_ios(int route);
#define AUDIO_RATE              48000u
#define MINOR_AUDIO             0
#define MINOR_HAPTIC            1
#define HAP_FLOOR               1000    /* peak under this: silence (3 % of full scale) */
#define HAP_FULL                10923   /* a third of full scale: full level */
#define HAP_LEVEL_MIN           48
#define HAP_MIN_MS              14      /* the shortest drive: one tap */

static struct {
	uint64_t audio_frames, haptic_frames, sunk_frames;
	uint32_t audio_writes, haptic_writes, haptic_drives;
	struct sweet_audio_volume volume;
	uint32_t volume_set;
} sa;

/* 0954: the sink (a driver that plays the frames) and the lock that guards its replacement */
static LCK_GRP_DECLARE(sa_lock_group, "sweet-audio");
static LCK_MTX_DECLARE(sa_sink_lock, &sa_lock_group);
static redwood_audio_sink_t sa_sink;
static const char *sa_sink_name = "nothing";

void
redwood_audio_set_sink(const char *name, redwood_audio_sink_t sink)
{
	lck_mtx_lock(&sa_sink_lock);
	sa_sink = sink;
	sa_sink_name = sink != NULL ? name : "nothing";
	lck_mtx_unlock(&sa_sink_lock);
	printf("SWEET AUDIO: /dev/redwood-audio now goes to %s\n", sink != NULL ? name : "nothing (dropped)");
}

bool
redwood_audio_volume(uint32_t *below, bool *muted, uint32_t *generation)
{
	if (sa.volume_set == 0) {
		return false;
	}
	*below = sa.volume.below;
	*muted = sa.volume.muted != 0;
	*generation = sa.volume_set;
	return true;
}

static int
sa_open(__unused dev_t dev, __unused int flags, __unused int devtype, __unused proc_t p)
{
	return 0;
}

static int
sa_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused proc_t p)
{
	return 0;
}

static int
sa_read(__unused dev_t dev, __unused struct uio *uio, __unused int ioflag)
{
	return ENODEV;
}

static void
sa_haptic(const int16_t *s, unsigned n)
{
	int peak = 0;
	for (unsigned i = 0; i < n; i++) {
		int v = s[i] < 0 ? -(int)s[i] : s[i];
		peak = v > peak ? v : peak;
	}
	sa.haptic_frames += n;
	if (peak < HAP_FLOOR) {
		return;
	}
	unsigned level = (unsigned)(127u * (unsigned)peak / HAP_FULL);
	level = level < HAP_LEVEL_MIN ? HAP_LEVEL_MIN : level > 127 ? 127 : level;
	unsigned ms = n * 1000u / AUDIO_RATE + 4;
	ms = ms < HAP_MIN_MS ? HAP_MIN_MS : ms;
	if (sa.haptic_drives++ < 16) {
		printf("SWEET AUDIO: actuator %u frames, peak %d -> level %u for %u ms\n", n, peak, level, ms);
	}
	(void)sweet_haptic_drive(ms, level);
}

static int
sa_write(dev_t dev, struct uio *uio, __unused int ioflag)
{
	int16_t buf[1024];
	bool haptic = minor(dev) == MINOR_HAPTIC;
	while (uio_resid(uio) > 0) {
		int n = (int)MIN(uio_resid(uio), (user_ssize_t)sizeof(buf));
		int e = uiomove((caddr_t)buf, n, uio);
		if (e) {
			return e;
		}
		if (haptic) {
			sa_haptic(buf, (unsigned)n / 2);
		} else {
			sa.audio_frames += (unsigned)n / 4;
			lck_mtx_lock(&sa_sink_lock);
			if (sa_sink != NULL) {
				sa.sunk_frames += sa_sink(buf, (uint32_t)n / 4);
			}
			lck_mtx_unlock(&sa_sink_lock);
		}
	}
	uint32_t w = haptic ? ++sa.haptic_writes : ++sa.audio_writes;
	if (w == 1 || (w & 0xfff) == 0) {
		printf("SWEET AUDIO: %s: %u writes, %llu frames (%llu s)%s%s%s\n", haptic ? "actuator" : "speaker", w,
		    haptic ? sa.haptic_frames : sa.audio_frames, (haptic ? sa.haptic_frames : sa.audio_frames) / AUDIO_RATE,
		    haptic ? "" : ", to ", haptic ? "" : sa_sink_name, haptic || sa_sink != NULL ? "" : " (dropped)");
	}
	return 0;
}

static int
sa_ioctl(dev_t dev, u_long cmd, caddr_t data, __unused int fflag, __unused proc_t p)
{
	if (minor(dev) == MINOR_AUDIO && cmd == SWEET_AUDIO_SET_CALL_ROUTE) {
		return sweet_voice_route_from_ios((int)*(uint32_t *)data);      /* 1086 */
	}
	if (minor(dev) != MINOR_AUDIO || cmd != SWEET_AUDIO_SET_VOLUME) {
		return ENOTTY;
	}
	sa.volume = *(struct sweet_audio_volume *)data;
	__asm__ volatile ("dmb ish" ::: "memory");      /* (the generation last: redwood_audio_volume() reads it) */
	if (sa.volume_set++ < 8) {
		printf("SWEET AUDIO: speaker volume %u.%u dB under the loudest%s\n", sa.volume.below / 8,
		    sa.volume.below % 8 * 125 / 100, sa.volume.muted ? ", muted" : "");
	}
	return 0;
}

static const struct cdevsw sa_cdevsw = {
	.d_open       = sa_open,
	.d_close      = sa_close,
	.d_read       = sa_read,
	.d_write      = sa_write,
	.d_ioctl      = sa_ioctl,
	.d_stop       = eno_stop,
	.d_reset      = eno_reset,
	.d_ttys       = NULL,
	.d_select     = eno_select,
	.d_mmap       = eno_mmap,
	.d_strategy   = eno_strat,
	.d_reserved_1 = eno_getc,
	.d_reserved_2 = eno_putc,
	.d_type       = 0,
};

void
sweet_audio_init(void)
{
	uint32_t on = 1;
	PE_parse_boot_argn("sweetaudio", &on, sizeof(on));
	if (!on) {
		return;
	}
	int major = cdevsw_add(-1, &sa_cdevsw);
	if (major < 0) {
		printf("SWEET AUDIO: cdevsw_add failed (%d)\n", major);
		return;
	}
	void *a = devfs_make_node(makedev(major, MINOR_AUDIO), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "redwood-audio");
	void *h = devfs_make_node(makedev(major, MINOR_HAPTIC), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "redwood-haptic");
	printf("SWEET AUDIO: /dev/redwood-audio %s, /dev/redwood-haptic %s (major %d)\n", a ? "ready" : "failed",
	    h ? "ready" : "failed", major);
}

/* ---- KMV-09: kernel-internal bridge for SweetAudio2.cpp (IOAudio2Device) ---- */
int sweet_haptic_mode = 0;      /* 0 decoupled (default), 1 coupled, 2 strict */
int sweet_ioaudio2_debug = 0;

SYSCTL_INT(_kern, OID_AUTO, sweet_haptic_mode, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_haptic_mode, 0,
    "KMV-09: actuator haptic decoupling mode (0=decoupled, 1=coupled, 2=strict)");
SYSCTL_INT(_kern, OID_AUTO, sweet_ioaudio2_debug, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_ioaudio2_debug, 0,
    "KMV-09: verbose IOAudio2Device kernel logging");

static int
sysctl_sweet_ioaudio2(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int v = SweetIOAudio2IsEnabled(), changed = 0;
	int e = sysctl_io_number(req, v, sizeof(v), &v, &changed);
	if (e == 0 && changed) {
		if (proc_suser(req->p) != 0) {
			return EPERM;
		}
		e = SweetIOAudio2SetEnabled(v != 0, v ? "kern.sweet_ioaudio2=1" : "kern.sweet_ioaudio2=0");
		if (e == EALREADY) {
			e = 0;
		}
	}
	return e;
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_ioaudio2, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, sysctl_sweet_ioaudio2, "I",
    "KMV-09: 1 = native kernel IOAudio2Device services published (Speaker/Hawking/Actuator/Codec/Baseband Voice)");

uint32_t
sweet_audio_write_speaker(const int16_t *frames, uint32_t count)
{
	uint32_t took = 0;

	if (frames == NULL || count == 0) {
		return 0;
	}
	sa.audio_frames += count;
	lck_mtx_lock(&sa_sink_lock);
	if (sa_sink != NULL) {
		took = sa_sink(frames, count);
		sa.sunk_frames += took;
	}
	lck_mtx_unlock(&sa_sink_lock);
	uint32_t w = ++sa.audio_writes;
	if (w == 1 || (w & 0xfff) == 0) {
		printf("SWEET AUDIO: speaker (IOAudio2): %u writes, %llu frames (%llu s), to %s%s\n", w,
		    sa.audio_frames, sa.audio_frames / AUDIO_RATE, sa_sink_name,
		    sa_sink != NULL ? "" : " (dropped)");
	}
	return took;
}

void
sweet_audio_write_haptic(const int16_t *samples, uint32_t count)
{
	if (samples == NULL || count == 0) {
		return;
	}
	sa_haptic(samples, count);
	uint32_t w = ++sa.haptic_writes;
	if (w == 1 || (w & 0xfff) == 0) {
		printf("SWEET AUDIO: actuator (IOAudio2): %u writes, %llu frames (%llu s)\n", w,
		    sa.haptic_frames, sa.haptic_frames / AUDIO_RATE);
	}
}

void
sweet_audio_set_volume(uint32_t below_eighths_db, bool muted)
{
	sa.volume.below = below_eighths_db;
	sa.volume.muted = muted ? 1u : 0u;
	__asm__ volatile ("dmb ish" ::: "memory");
	if (sa.volume_set++ < 16) {
		printf("SWEET AUDIO: speaker volume %u.%u dB under the loudest%s\n", sa.volume.below / 8,
		    sa.volume.below % 8 * 125 / 100, sa.volume.muted ? ", muted" : "");
	}
}

int
sweet_audio_set_call_route(int route)
{
	return sweet_voice_route_from_ios(route);
}

#endif /* ARM64_BOARD_CONFIG_SWEET */
