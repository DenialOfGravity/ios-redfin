/*
 * redfin (Pixel 5) 1307: in-kernel QMI LOC client + PDS bridge for locationd ("Eureka").
 *
 * Replaces userland sweetlocd (phone/locd/{sweetlocd.c,loc.c,pdsemu.c,englock.c}):
 *   1. Hooks PDS (service 0x06) requests/client lifecycle directly inside sweet_qmux.c (no
 *      /dev/sweet-mqrtr-aux or pdsr QRTR relay hops) and sends PDS EVENT_REPORT /
 *      GPS_SERVICE_STATE_IND indications directly back to locationd.
 *   2. Speaks QMI LOC (service 0x10) on dedicated kernel QRTR port SBB_LOC_PORT directly
 *      through sweet_bb.c (`sbb_qrtr_send` + `sweet_loc_qrtr_enqueue`).
 *   3. Honours /private/var/local/loc.on (pds=1, unlock=mi|none|mi-keep|restore, time=1,
 *      timeunc=N, xtra=PATH, xtramsg=35, session=N, probe=1, client=afw|nfw, clientid=1,
 *      opmode=standalone, start=android, pdsform=raw, lockev=1, master=1, measconfig=1),
 *      /private/var/local/locd.lock-orig, /private/var/local/locd.lock-kept, EFS watch
 *      on /private/var/local/fw/rmtfs/modemst{1,2}.img, and /private/var/local/loc.status.
 *   4. Interrupt/event-driven sleep via msleep on loc_wake_flag (re-checks loc.on every
 *      10 s unless woken immediately by modem QRTR packets or locationd PDS requests).
 *   5. Pure integer math throughout (zero floating-point / NEON instructions).
 *
 * Boot-arg: sweetlock=1 (default 1; 0 disables kernel GNSS bridge and leaves sweetlocd).
 * Sysctls:  kern.sweet_loc_kernel (RO), kern.sweet_loc_stats (RO), kern.sweet_loc_reload (RW).
 */
#if defined(ARM64_BOARD_CONFIG_SWEET)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <sys/vnode_internal.h>
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include "sweet_bb.h"

extern kern_return_t kernel_thread_start(thread_continue_t, void *, thread_t *);
extern void thread_deallocate(thread_t);
extern int sweet_vfs_unlink(const char *path);
extern int32_t sweet_f32_to_milli(uint32_t bits);

/* Exported by sweet_qmux.c */
extern void sweet_qmux_pds_ind(uint32_t pipe, uint32_t sess, uint32_t cid, uint16_t msg, const uint8_t *tl, uint32_t tn);

#define LOC_SAY(fmt, ...)       printf("SWEET LOC: " fmt, ##__VA_ARGS__)

#define LOC_ON_PATH             "/private/var/local/loc.on"
#define LOC_STATUS_PATH         "/private/var/local/loc.status"
#define LOCK_ORIG_PATH          "/private/var/local/locd.lock-orig"
#define LOCK_KEPT_PATH          "/private/var/local/locd.lock-kept"
#define LOCK_KEPT_RESTORED      "/private/var/local/locd.lock-kept.restored"
#define EFS_IMG1_PATH           "/private/var/local/fw/rmtfs/modemst1.img"
#define EFS_IMG2_PATH           "/private/var/local/fw/rmtfs/modemst2.img"

/* ---- QMI / PDS / LOC protocol constants ---- */
#define QMI_REQUEST             0x00u
#define QMI_RESPONSE            0x02u
#define QMI_INDICATION          0x04u

#define PDS_SVC                 0x06u
#define PDS_RESET               0x0000u
#define PDS_EVENT_REPORT        0x0001u
#define PDS_GET_SVC_STATE       0x0020u
#define PDS_SVC_STATE_IND       0x0020u
#define PDS_SET_SVC_STATE       0x0021u
#define PDS_GET_DEF_TRACKING    0x0029u
#define PDS_SET_DEF_TRACKING    0x002au
#define PDS_GET_AUTO_TRACKING   0x0030u
#define PDS_SET_AUTO_TRACKING   0x0031u
#define PDS_CANCEL_SESSION      0x0084u
#define PDS_TRK_INACTIVE        1u
#define PDS_TRK_ACTIVE          2u
#define PDS_STATUS_FAILURE      2u
#define PDS_STATUS_ENG_LOCKED   7u
#define PDS_FIX_TLV_LEN         105u

#define LOC_SVC                 0x10u
#define LOC_INFORM_CLIENT_REV   0x0020u
#define LOC_REG_EVENTS          0x0021u
#define LOC_START               0x0022u
#define LOC_STOP                0x0023u
#define LOC_IND_POSITION        0x0024u
#define LOC_IND_SV_INFO         0x0025u
#define LOC_IND_INJECT_TIME_REQ 0x0028u
#define LOC_IND_XTRA_REQ        0x0029u
#define LOC_IND_INJECT_POS_REQ  0x002au
#define LOC_IND_ENGINE_STATE    0x002bu
#define LOC_IND_FIX_SESSION     0x002cu
#define LOC_GET_SERVICE_REV     0x0032u
#define LOC_GET_FIX_CRITERIA    0x0033u
#define LOC_INJECT_PRED_ORBITS  0x0035u
#define LOC_GET_XTRA_SOURCE     0x0036u
#define LOC_GET_XTRA_VALIDITY   0x0037u
#define LOC_INJECT_UTC_TIME     0x0038u
#define LOC_SET_ENGINE_LOCK     0x003au
#define LOC_GET_ENGINE_LOCK     0x003bu
#define LOC_SET_OPERATION_MODE  0x004au
#define LOC_SET_CONSTELL_REPORT 0x0088u
#define LOC_INJECT_XTRA_DATA    0x00a7u
#define LOC_REG_MASTER          0x00bau
#define LOC_IND_ENG_LOCK_STATE  0x00bbu
#define LOC_XTRA_GATE           0xfffeu

#define LOC_OPMODE_STANDALONE   4u
#define LOC_CLIENT_AFW          1u
#define LOC_CLIENT_NFW          2u
#define LOC_SESSION_ID          1u
#define LOC_MASTER_KEY          0xbaabcdefu
#define LOC_SYSTEMS_ALL         0x3full
#define LOC_XTRA_PART           1024u

#define LOC_EVMASK_BRIDGE       0x183ull
#define LOC_EVMASK_ASSIST       0x70ull
#define LOC_EVMASK_ENG_LOCK     0x2000000000ull
#define LOC_EVMASK_GNSS_MEAS    0x01000000ull

#define LK_TYPE_NONE            1u
#define LK_TYPE_MI              2u
#define LK_TYPE_MT              3u
#define LK_TYPE_ALL             4u
#define LK_SUB_DV               1u
#define LK_SUB_ALL              3u
#define LK_AFW                  1ull
#define LK_NFW                  2ull
#define LK_PRIV                 4ull
#define LK_KIND_TYPE            1u
#define LK_KIND_CLIENT          2u

#define LOC_SV_NSYS             9u
#define MAX_FAILS               3
#define RESP_MS                 5000ull
#define IND_MS                  6000ull
#define EFS_WAIT_MS             900000ull
#define START_RETRY_MIN_MS      30000ull
#define START_RETRY_MAX_MS      600000ull
#define START_TRIES_MAX         8u
#define TIME_SANE_S             1735689600LL /* 2025-01-01 */
#define NQ                      16

/* ---- kernel configuration & sysctls ---- */
static int sweetlock = 1;
static bool loc_active = false;
static int loc_reload_req = 0;

static LCK_GRP_DECLARE(loc_grp, "sweet-loc");
static LCK_MTX_DECLARE(loc_lock, &loc_grp);
static bool loc_wake_flag = false;

struct loc_pkt {
	struct loc_pkt *next;
	struct sbb_qrtr_hdr h;
	uint32_t n;
	uint8_t d[];
};
static struct loc_pkt *pkt_first, *pkt_last;
static uint32_t pkt_q_cnt, pkt_q_drop;
#define LOC_Q_MAX 256u

/* ---- PDS state & parsed fix (integer-only / raw IEEE-754 bytes) ---- */
struct pds_client {
	uint32_t pipe, sess;
	unsigned cid;
	int valid;
};

struct pds_state {
	int svc_on;
	int auto_on;
	int cancelled;
	uint8_t def_mode, def_timeout;
	uint32_t def_interval, def_accuracy;
	int have_def;
	uint32_t evmask;
	struct pds_client client;
	unsigned nreq, nfix, nind;
	uint8_t ind_svc, ind_trk;
	int ind_dirty;
	unsigned auto_gen;
	unsigned nreset;
};

struct loc_fix {
	uint32_t status;
	uint8_t session;
	int has_lat, has_lon, has_unc, has_semimin, has_semimaj, has_azim, has_hconf, has_speed, has_speedunc;
	int has_alt_ell, has_alt_msl, has_vunc, has_vspeed, has_heading, has_dop, has_utc, has_leap, has_gpstime, has_tunc;
	int has_tsrc, has_svused;
	uint8_t raw_lat[8], raw_lon[8];
	uint8_t raw_unc[4], raw_semimin[4], raw_semimaj[4], raw_azim[4], raw_speed[4], raw_speedunc[4];
	uint8_t raw_alt_ell[4], raw_alt_msl[4], raw_vunc[4], raw_vspeed[4], raw_heading[4];
	uint8_t raw_pdop[4], raw_hdop[4], raw_vdop[4];
	uint32_t raw_tunc;
	uint8_t hconf, leap;
	uint64_t utc_ms;
	uint16_t gps_week;
	uint32_t gps_tow_ms;
	uint32_t tech, time_src;
	unsigned sv_used;
};

struct loc_sv_sum {
	unsigned expanded, listed, searching, tracked, with_snr, ge30, ge20;
	int32_t best_snr_milli, sum_top4_milli;
	unsigned sys[LOC_SV_NSYS], lsys[LOC_SV_NSYS];
	uint32_t entry_size;
};

struct loc_req {
	uint16_t id, tn;
	uint8_t tl[64];
	uint8_t want_ind;
	const char *why;
};

struct lk_val {
	int has_status, has_type, has_sub, has_client;
	uint32_t status, type, sub;
	uint64_t client;
};

struct lk_file {
	uint64_t mask;
	unsigned tries, kind, efs;
	long long m1, m2;
};

enum {
	LK_IDLE = 0, LK_RD, LK_RD_DV, LK_SET, LK_CHK, LK_UNLOCKED,
	LK_RS_SET, LK_RS_CHK, LK_RP_RD, LK_NOOP, LK_FAILED, LK_RS_FAILED,
	LK_EFS, LK_RESTORED
};

static const char *const lk_names[] = {
	"idle", "reading", "reading DV", "setting", "checking", "UNLOCKED",
	"restoring", "checking restore", "repair read", "no change needed",
	"unlock failed", "RESTORE FAILED", "restored, waiting for EFS", "restored (unlock=restore)"
};

/* ---- module state (protected by loc_lock for shared fields, thread-owned for QMI TX) ---- */
static uint64_t boot_t0_ms;
static int srv_up;
static uint32_t srv_node, srv_port, srv_inst;
static int on_present, on_checked, fs_ready;
static int w_probe, w_pds, w_session, w_unlock; /* unlock: 1 mi, 2 none, 3 mi-keep, 4 restore */
static int w_client, w_clientid, w_opmode, w_start_android, w_lockev, w_pdsraw;
static int w_time, w_master, w_measconfig, w_xtramsg;
static char w_xtra[128], on_text[256];
static uint32_t w_timeunc = 5000;
static uint64_t on_gen, next_check, probe_gen_done = ~0ULL, sess_gen_done = ~0ULL;

static int master_sent, rev_sent, fails, dropped, after_drop;
static unsigned n_master_ok, n_measconfig_ok, n_meas_ind;
static unsigned n_time_req, n_time_inj, n_time_ok, n_xtra_req, n_pos_req, n_sv;
static uint64_t time_last_inject;

static struct {
	uint8_t *buf;
	uint32_t size, parts, next, max_file, max_part;
	int state; /* 0 idle, 1 sending, 2 done, 3 failed */
	uint16_t msg;
	long long mtime, done_mtime, fsize, done_size;
	uint64_t t0, last_req;
	unsigned n_inj, n_fail;
	uint64_t cmask;
} xt;

static struct loc_sv_sum sv_last;
static int sv_have;

static struct loc_req q[NQ];
static int qn;
static struct {
	int busy, got_resp, lk;
	uint16_t id, txn;
	uint8_t want_ind;
	uint64_t sent, resp_at;
	const char *why;
} cur;
static uint16_t txn_next = 1;

static int sess, sess_owner; /* sess: 0 idle, 1 starting, 2 running, 3 stopping; owner: 1 pds, 2 test */
static uint32_t sess_interval;
static uint64_t sess_t0, test_until, last_fail_ind, status_at, ttff_ms;
static unsigned nfix_good, nfix_all, npos_sent, npos_good_sent, last_nsv, engine;
static struct loc_fix last_fix;
static int have_last, status_dirty;

static struct pds_state pds;
static int pds_inited;
static unsigned st_refused, st_tries, st_err, st_gen = ~0U;
static uint64_t st_next, st_last;
static int st_gave_up, lockread_state, refusal_report_pending;
static int64_t pds_lockmask = -1;

static int lk, lk_try, lk_mode, lk_rs_tries, lk_rd_tries, lk_verify, lk_now_known;
static unsigned lk_orig_kind;
static int lk_orig_dv_known;
static uint64_t lk_orig_dv, lk_orig, lk_target, lk_now_mask;
static uint64_t lk_gen_done = ~0ULL, lk_fail_gen = ~0ULL, lk_repair_gen = ~0ULL, lk_retry_at;
static long long efs_m[2];
static int efs_watch;
static uint64_t efs_t0, efs_next;
static const char *efs_why;
static struct {
	int pending;
	uint16_t id, tn;
	uint8_t tl[32];
	const char *why;
} lkq;

static uint64_t
now_ms(void)
{
	uint64_t m = sbb_ms();
	return boot_t0_ms ? (m >= boot_t0_ms ? m - boot_t0_ms : 0) : m;
}

static void
loc_wake_locked(void)
{
	loc_wake_flag = true;
	wakeup(&loc_wake_flag);
}

void
sweet_loc_wake(void)
{
	if (!loc_active) {
		return;
	}
	lck_mtx_lock(&loc_lock);
	loc_wake_locked();
	lck_mtx_unlock(&loc_lock);
}

bool
sweet_loc_on(void)
{
	if (!loc_active) {
		return false;
	}
	lck_mtx_lock(&loc_lock);
	bool on = on_present && w_pds;
	lck_mtx_unlock(&loc_lock);
	return on;
}

/* ---- Pure integer numeric / time helpers ---- */

static uint32_t
loc_f32_round_u32(uint32_t bits)
{
	if ((bits & 0x80000000u) != 0) {
		return 0;
	}
	uint32_t exp = (bits >> 23) & 0xffu;
	uint32_t frac = bits & 0x7fffffu;
	if (exp == 0xffu) {
		return 0xffffffffu;
	}
	if (exp < 126u) {
		return 0;
	}
	if (exp == 126u) {
		return 1u; /* [0.5, 1.0) rounds to 1 matching +0.5f truncation */
	}
	uint32_t mant = 0x800000u | frac;
	int e = (int)exp - 127;
	if (e >= 32) {
		return 0xffffffffu;
	}
	if (e >= 23) {
		uint64_t v = (uint64_t)mant << (e - 23);
		return v > 0xffffffffULL ? 0xffffffffu : (uint32_t)v;
	}
	int sh = 23 - e;
	uint32_t intp = mant >> sh;
	uint32_t rem = mant & ((1u << sh) - 1u);
	uint32_t half = 1u << (sh - 1);
	if (rem >= half) {
		intp++;
	}
	return intp;
}

static void
loc_utc_calendar(uint64_t utc_ms, uint16_t *yr, uint8_t *mon, uint8_t *wday, uint8_t *mday, uint8_t *hr, uint8_t *mi, uint8_t *sc,
    uint16_t *ms)
{
	uint64_t sec_total = utc_ms / 1000u;
	*ms = (uint16_t)(utc_ms % 1000u);
	int64_t days = (int64_t)(sec_total / 86400u);
	uint32_t sod = (uint32_t)(sec_total % 86400u);
	*hr = (uint8_t)(sod / 3600u);
	*mi = (uint8_t)((sod % 3600u) / 60u);
	*sc = (uint8_t)(sod % 60u);
	*wday = (uint8_t)((days + 4) % 7);
	int64_t z = days + 719468;
	int64_t era = (z >= 0 ? z : z - 146096) / 146097;
	uint32_t doe = (uint32_t)(z - era * 146097);
	uint32_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	int64_t y = (int64_t)yoe + era * 400;
	uint32_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
	uint32_t mp = (5 * doy + 2) / 153;
	uint32_t d = doy - (153 * mp + 2) / 5 + 1;
	uint32_t m = mp + (mp < 10 ? 3u : (uint32_t)-9);
	y += (m <= 2);
	*yr = (uint16_t)y;
	*mon = (uint8_t)m;
	*mday = (uint8_t)d;
}

static uint64_t
rd_le(const uint8_t *p, uint16_t l)
{
	uint64_t v = 0;
	for (int i = (int)l - 1; i >= 0; i--) {
		v = (v << 8) | p[i];
	}
	return v;
}

static const uint8_t *
tlv_find(const uint8_t *p, uint32_t n, uint8_t id, uint16_t *len)
{
	for (uint32_t i = 0; i + 3 <= n;) {
		uint16_t l = (uint16_t)(p[i + 1] | (p[i + 2] << 8));
		if (i + 3u + l > n) {
			return NULL;
		}
		if (p[i] == id) {
			*len = l;
			return p + i + 3;
		}
		i += 3u + l;
	}
	return NULL;
}

static void
tlv_put(uint8_t *b, uint32_t *o, uint8_t t, const void *v, uint16_t l)
{
	b[(*o)++] = t;
	b[(*o)++] = (uint8_t)l;
	b[(*o)++] = (uint8_t)(l >> 8);
	if (l) {
		memcpy(b + *o, v, l);
		*o += l;
	}
}

/* ---- VFS helpers (called ONLY on sweetloc thread without loc_lock held) ---- */

static void
norm_path(const char *in, char *out, size_t n)
{
	if (strncmp(in, "/var/", 5) == 0) {
		snprintf(out, n, "/private%s", in);
	} else {
		strlcpy(out, in, n);
	}
}

static bool
loc_vfs_exists(const char *path)
{
	if (rootvnode == NULLVP) {
		return false;
	}
	char p[192];
	norm_path(path, p, sizeof(p));
	vfs_context_t ctx = vfs_context_kernel();
	vnode_t vp = NULLVP;
	if (vnode_lookup(p, 0, &vp, ctx) != 0) {
		return false;
	}
	vnode_put(vp);
	return true;
}

static int
loc_vfs_stat(const char *path, long long *size_out, long long *mtime_out)
{
	if (rootvnode == NULLVP) {
		return ENOENT;
	}
	char p[192];
	norm_path(path, p, sizeof(p));
	vfs_context_t ctx = vfs_context_kernel();
	vnode_t vp = NULLVP;
	int e = vnode_lookup(p, 0, &vp, ctx);
	if (e != 0) {
		return e;
	}
	struct vnode_attr va;
	VATTR_INIT(&va);
	VATTR_WANTED(&va, va_data_size);
	VATTR_WANTED(&va, va_modify_time);
	VATTR_WANTED(&va, va_type);
	e = vnode_getattr(vp, &va, ctx);
	vnode_put(vp);
	if (e != 0) {
		return e;
	}
	if (VATTR_IS_ACTIVE(&va, va_type) && va.va_type != VREG) {
		return EINVAL;
	}
	if (size_out) {
		*size_out = (long long)va.va_data_size;
	}
	if (mtime_out) {
		*mtime_out = (long long)va.va_modify_time.tv_sec * 1000000000LL + (long long)va.va_modify_time.tv_nsec;
	}
	return 0;
}

static uint8_t *
loc_read_file(const char *path, size_t *out_len, size_t max_len)
{
	*out_len = 0;
	if (rootvnode == NULLVP) {
		return NULL;
	}
	char p[192];
	norm_path(path, p, sizeof(p));
	vfs_context_t ctx = vfs_context_kernel();
	vnode_t vp = NULLVP;
	if (vnode_lookup(p, 0, &vp, ctx) != 0) {
		return NULL;
	}
	struct vnode_attr va;
	VATTR_INIT(&va);
	VATTR_WANTED(&va, va_data_size);
	if (vnode_getattr(vp, &va, ctx) != 0 || va.va_data_size == 0 || va.va_data_size > max_len) {
		vnode_put(vp);
		return NULL;
	}
	size_t sz = (size_t)va.va_data_size;
	uint8_t *buf = kalloc_data(sz + 1, Z_WAITOK);
	if (!buf) {
		vnode_put(vp);
		return NULL;
	}
	int left = 0;
	int e = vn_rdwr(UIO_READ, vp, (caddr_t)buf, (int)sz, 0, UIO_SYSSPACE, 0,
	    vfs_context_ucred(ctx), &left, vfs_context_proc(ctx));
	vnode_put(vp);
	if (e != 0 || left != 0) {
		kfree_data(buf, sz + 1);
		return NULL;
	}
	buf[sz] = 0;
	*out_len = sz;
	return buf;
}

static int
loc_write_file(const char *path, const char *str, size_t len)
{
	if (rootvnode == NULLVP) {
		return ENOENT;
	}
	char p[192];
	norm_path(path, p, sizeof(p));
	vfs_context_t ctx = vfs_context_kernel();
	vnode_t vp = NULLVP;
	int err = vnode_open(p, O_CREAT | O_TRUNC | FWRITE, 0644, 0, &vp, ctx);
	if (err) {
		return err;
	}
	(void)vnode_setsize(vp, 0, 0, ctx);
	int resid = 0;
	err = vn_rdwr(UIO_WRITE, vp, (caddr_t)__DECONST(char *, str), (int)len, 0, UIO_SYSSPACE, IO_UNIT,
	    vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
	struct vnode_attr va;
	VATTR_INIT(&va);
	VATTR_SET(&va, va_mode, 0644);
	(void)vnode_setattr(vp, &va, ctx);
	vnode_close(vp, FWRITE, ctx);
	return (err || resid) ? EIO : 0;
}

static void
loc_unlink_file(const char *path)
{
	if (rootvnode == NULLVP) {
		return;
	}
	char p[192];
	norm_path(path, p, sizeof(p));
	(void)sweet_vfs_unlink(p);
}

/* ---- PDS emulation (matches wt/gnss-fix/phone/locd/pdsemu.c) ---- */

static void
pds_state_reset(struct pds_state *p)
{
	p->svc_on = 1;
	p->auto_on = 0;
	p->cancelled = 0;
	p->ind_svc = 1;
	p->ind_trk = PDS_TRK_INACTIVE;
	p->ind_dirty = 0;
}

static void
pdsemu_init(struct pds_state *p)
{
	bzero(p, sizeof(*p));
	p->def_interval = 1;
	pds_state_reset(p);
}

static uint8_t
pdsemu_tracking(const struct pds_state *p)
{
	return p->auto_on ? (uint8_t)PDS_TRK_ACTIVE : (uint8_t)PDS_TRK_INACTIVE;
}

static uint32_t
pdsemu_state_ind(const struct pds_state *p, uint8_t *out, uint32_t room, uint8_t *svc, uint8_t *trk)
{
	if (!p->ind_dirty || room < 5) {
		return 0;
	}
	*svc = (uint8_t)(p->svc_on != 0);
	*trk = pdsemu_tracking(p);
	uint32_t o = 0;
	uint8_t v[2] = { *svc, *trk };
	tlv_put(out, &o, 0x01, v, 2);
	return o;
}

static void
pdsemu_state_ind_sent(struct pds_state *p, uint8_t svc, uint8_t trk)
{
	p->ind_svc = svc;
	p->ind_trk = trk;
	if (svc == (uint8_t)(p->svc_on != 0) && trk == pdsemu_tracking(p)) {
		p->ind_dirty = 0;
	}
}

static int
pdsemu_want_session(const struct pds_state *p, uint32_t *interval_ms)
{
	uint32_t i = p->def_interval;
	if (i == 0) {
		i = 1000;
	} else if (i < 1000) {
		i *= 1000;
	}
	if (i > 60000) {
		i = 60000;
	}
	if (interval_ms) {
		*interval_ms = i;
	}
	return p->auto_on && !p->cancelled && p->client.valid;
}

static int
pdsemu_request_locked(struct pds_state *p, const struct pds_client *c, const uint8_t *s, uint32_t sn, int *fail_out, int *code_out,
    uint8_t *tl_out, uint16_t *tn_out)
{
	if (sn < 7 || s[0] != 0) {
		return 0;
	}
	unsigned msg = (unsigned)(s[3] | (s[4] << 8));
	unsigned ml = (unsigned)(s[5] | (s[6] << 8));
	const uint8_t *tl = s + 7;
	uint32_t tn = sn - 7 < ml ? sn - 7 : ml;
	uint16_t l = 0;
	const uint8_t *v;
	*fail_out = 0;
	*code_out = 0;
	*tn_out = 0;

	switch (msg) {
	case PDS_RESET:
		pds_state_reset(p);
		p->nreset++;
		if (c && c->valid) {
			p->client = *c;
		}
		return 0; /* let sweet_qmux's normal policy answer PDS_RESET */
	case PDS_EVENT_REPORT:
		for (unsigned t = 0x10; t < 0x30; t++) {
			if ((v = tlv_find(tl, tn, (uint8_t)t, &l)) != NULL && l >= 1 && v[0]) {
				p->evmask |= 1u << (t - 0x10);
			}
		}
		break;
	case PDS_GET_SVC_STATE:
		tl_out[0] = 0x01;
		tl_out[1] = 2;
		tl_out[2] = 0;
		tl_out[3] = (uint8_t)(p->svc_on != 0);
		tl_out[4] = pdsemu_tracking(p);
		*tn_out = 5;
		break;
	case PDS_SET_SVC_STATE:
		if ((v = tlv_find(tl, tn, 0x01, &l)) != NULL && l >= 1) {
			int on = v[0] != 0;
			if (on != p->svc_on) {
				p->ind_dirty = 1;
			}
			p->svc_on = on;
		}
		break;
	case PDS_GET_DEF_TRACKING: {
		uint32_t o = 0;
		uint8_t b[10];
		b[0] = p->def_mode;
		b[1] = p->have_def ? p->def_timeout : 255;
		memcpy(b + 2, &p->def_interval, 4);
		memcpy(b + 6, &p->def_accuracy, 4);
		tlv_put(tl_out, &o, 0x01, b, 10);
		*tn_out = (uint16_t)o;
		break;
	}
	case PDS_SET_DEF_TRACKING:
		if ((v = tlv_find(tl, tn, 0x01, &l)) != NULL && l >= 10) {
			p->def_mode = v[0];
			p->def_timeout = v[1];
			memcpy(&p->def_interval, v + 2, 4);
			memcpy(&p->def_accuracy, v + 6, 4);
			p->have_def = 1;
		}
		break;
	case PDS_GET_AUTO_TRACKING:
		tl_out[0] = 0x01;
		tl_out[1] = 1;
		tl_out[2] = 0;
		tl_out[3] = (uint8_t)(p->auto_on != 0);
		*tn_out = 4;
		break;
	case PDS_SET_AUTO_TRACKING:
		if ((v = tlv_find(tl, tn, 0x01, &l)) != NULL && l >= 1) {
			p->auto_on = v[0] != 0;
			p->cancelled = 0;
			p->ind_dirty = 1;
			if (p->auto_on) {
				p->auto_gen++;
			}
		}
		break;
	case PDS_CANCEL_SESSION:
		p->cancelled = 1;
		break;
	default:
		return 0;
	}
	if (c && c->valid) {
		p->client = *c;
	}
	p->nreq++;
	return 1;
}

static void
pds_ind_flush_locked(void)
{
	uint8_t b[16], svc = 0, trk = 0;
	if (!pds_inited || !pds.client.valid) {
		return;
	}
	uint32_t n = pdsemu_state_ind(&pds, b, sizeof(b), &svc, &trk);
	if (!n) {
		return;
	}
	uint32_t pipe = pds.client.pipe, sess_id = pds.client.sess, cid = pds.client.cid;
	pdsemu_state_ind_sent(&pds, svc, trk);
	pds.nind++;
	status_dirty = 1;
	lck_mtx_unlock(&loc_lock);
	sweet_qmux_pds_ind(pipe, sess_id, cid, PDS_SVC_STATE_IND, b, n);
	lck_mtx_lock(&loc_lock);
	LOC_SAY("PDS: GPS_SERVICE_STATE_IND (pipe %u sess %u cid %u): svc %u, trk %u\n", pipe, sess_id, cid, svc, trk);
}

/* Hooks called from sweet_qmux.c (sbb_thread) */
int
sweet_loc_pds_request(uint32_t pipe, uint32_t sess_id, unsigned cid, const uint8_t *sdu, uint32_t sn,
    int *fail_out, int *code_out, uint8_t *tl_out, uint16_t *tn_out)
{
	if (!loc_active) {
		return 0;
	}
	lck_mtx_lock(&loc_lock);
	/* TEL-12: always serve consistent stateful PDS replies + GPS_SERVICE_STATE_IND even when loc.on is
	 * absent; otherwise static PDS 0x0020 (tracking=INACTIVE) makes locationd request a hard baseband
	 * reset every 35 s under real ABM boot. LOC hardware still starts only when on_present && w_pds. */
	int loc_hw = (on_present && w_pds);
	if (!pds_inited) {
		pdsemu_init(&pds);
		pds_inited = 1;
	}
	struct pds_client c = { pipe, sess_id, cid, 1 };
	int mine = pdsemu_request_locked(&pds, &c, sdu, sn, fail_out, code_out, tl_out, tn_out);
	if (mine) {
		pds_ind_flush_locked();
		if (loc_hw) {
			status_dirty = 1;
			loc_wake_locked();
		}
	}
	lck_mtx_unlock(&loc_lock);
	return mine;
}

void
sweet_loc_pds_gone(uint32_t pipe, uint32_t sess_id)
{
	if (!loc_active) {
		return;
	}
	lck_mtx_lock(&loc_lock);
	if (pds_inited && pds.client.valid && pds.client.pipe == pipe && pds.client.sess == sess_id) {
		pds.client.valid = 0;
		pds.auto_on = 0;
		status_dirty = 1;
		loc_wake_locked();
	}
	lck_mtx_unlock(&loc_lock);
}

void
sweet_loc_pds_cid(int alloc, uint32_t pipe, uint32_t sess_id, unsigned cid)
{
	if (!loc_active) {
		return;
	}
	lck_mtx_lock(&loc_lock);
	if (!alloc && pds_inited && pds.client.valid && pds.client.pipe == pipe && pds.client.sess == sess_id &&
	    pds.client.cid == cid) {
		pds.client.valid = 0;
		pds.auto_on = 0;
		status_dirty = 1;
		loc_wake_locked();
	}
	lck_mtx_unlock(&loc_lock);
}

/* ---- QRTR ingress from sweet_bb.c ---- */

void
sweet_loc_qrtr_enqueue(const struct sbb_qrtr_hdr *h, const uint8_t *d, uint32_t n)
{
	if (!loc_active || n > 65536u) {
		return;
	}
	struct loc_pkt *p = kalloc_data(sizeof(*p) + n, Z_WAITOK);
	if (!p) {
		lck_mtx_lock(&loc_lock);
		pkt_q_drop++;
		lck_mtx_unlock(&loc_lock);
		return;
	}
	p->next = NULL;
	p->h = *h;
	p->n = n;
	if (n) {
		memcpy(p->d, d, n);
	}
	lck_mtx_lock(&loc_lock);
	if (pkt_q_cnt >= LOC_Q_MAX) {
		pkt_q_drop++;
		lck_mtx_unlock(&loc_lock);
		kfree_data(p, sizeof(*p) + n);
		return;
	}
	if (pkt_last) {
		pkt_last->next = p;
	} else {
		pkt_first = p;
	}
	pkt_last = p;
	pkt_q_cnt++;
	loc_wake_locked();
	lck_mtx_unlock(&loc_lock);
}

/* ---- Engine lock encoding / storage ---- */

static uint64_t
lk_mask_of_type(uint32_t type)
{
	switch (type) {
	case LK_TYPE_NONE: return 0;
	case LK_TYPE_MI:   return LK_AFW;
	case LK_TYPE_MT:   return LK_NFW;
	case LK_TYPE_ALL:  return LK_AFW | LK_NFW;
	default:           return ~0ULL;
	}
}

static uint32_t
lk_type_safe(uint64_t mask)
{
	switch (mask & 3u) {
	case 0:  return LK_TYPE_NONE;
	case 1:  return LK_TYPE_MI;
	case 2:  return LK_TYPE_MT;
	default: return LK_TYPE_ALL;
	}
}

static void
lk_parse(const uint8_t *tl, uint32_t tn, struct lk_val *v)
{
	const uint8_t *p;
	uint16_t l = 0;
	bzero(v, sizeof(*v));
	if ((p = tlv_find(tl, tn, 0x01, &l)) != NULL && l == 4) {
		v->has_status = 1;
		v->status = (uint32_t)rd_le(p, 4);
	}
	if ((p = tlv_find(tl, tn, 0x10, &l)) != NULL && l == 4) {
		v->has_type = 1;
		v->type = (uint32_t)rd_le(p, 4);
	}
	if ((p = tlv_find(tl, tn, 0x11, &l)) != NULL && l == 4) {
		v->has_sub = 1;
		v->sub = (uint32_t)rd_le(p, 4);
	}
	if ((p = tlv_find(tl, tn, 0x12, &l)) != NULL && l == 8) {
		v->has_client = 1;
		v->client = rd_le(p, 8);
	}
}

static int64_t
lk_mask(const struct lk_val *v)
{
	if (v->has_client) {
		return (int64_t)(v->client & 0x7fffffffffffffffull);
	}
	if (v->has_type && lk_mask_of_type(v->type) != ~0ULL) {
		return (int64_t)lk_mask_of_type(v->type);
	}
	return -1;
}

static const char *
lk_str(uint64_t mask, char *b, size_t n)
{
	snprintf(b, n, "0x%llx (MI %s, NI %s%s)", (unsigned long long)mask,
	    (mask & LK_AFW) ? "locked" : "open",
	    (mask & LK_NFW) ? "locked" : "open",
	    (mask & LK_PRIV) ? ", priv locked" : "");
	return b;
}

static const char *
lk_word(int w)
{
	return w == 1 ? "unlock=mi" : w == 2 ? "unlock=none" : w == 3 ? "unlock=mi-keep" : w == 4 ? "unlock=restore" : "none";
}

#define LK_FILE_PATH    (lk_mode >= 3 ? LOCK_KEPT_PATH : LOCK_ORIG_PATH)

static bool
parse_ll(const char *s, const char *key, long long *out)
{
	const char *p = strnstr(s, key, 256);
	if (!p) {
		return false;
	}
	p += strlen(key);
	char *end = NULL;
	long long v = strtoq(p, &end, 0);
	if (end == p) {
		return false;
	}
	*out = v;
	return true;
}

static int
lk_load_ex(const char *path, struct lk_file *lf)
{
	if (!loc_vfs_exists(path)) {
		return -1;
	}
	size_t n = 0;
	uint8_t *buf = loc_read_file(path, &n, 512);
	if (!buf) {
		return -2;
	}
	const char *s = (const char *)buf;
	long long m = 0, t = 0, k = 0, e = 0, m1 = 0, m2 = 0;
	if (!parse_ll(s, "mask=", &m)) {
		kfree_data(buf, n + 1);
		return -2;
	}
	(void)parse_ll(s, "tries=", &t);
	(void)parse_ll(s, "kind=", &k);
	(void)parse_ll(s, "efs=", &e);
	(void)parse_ll(s, "m1=", &m1);
	(void)parse_ll(s, "m2=", &m2);
	kfree_data(buf, n + 1);
	bzero(lf, sizeof(*lf));
	lf->mask = (uint64_t)m;
	lf->tries = (unsigned)t;
	lf->kind = (unsigned)k;
	lf->efs = (unsigned)e;
	lf->m1 = m1;
	lf->m2 = m2;
	return 0;
}

static int
lk_save_ex(const char *path, const struct lk_file *lf)
{
	char line[192];
	int n = snprintf(line, sizeof(line), "mask=0x%llx tries=%u kind=%u efs=%u m1=%lld m2=%lld\n",
	    (unsigned long long)lf->mask, lf->tries, lf->kind, lf->efs, lf->m1, lf->m2);
	return loc_write_file(path, line, (size_t)n);
}

static int
lk_save_kind_to(const char *path, uint64_t mask, unsigned tries, int efs)
{
	struct lk_file lf;
	bzero(&lf, sizeof(lf));
	lf.mask = mask;
	lf.tries = tries;
	lf.kind = lk_orig_kind;
	lf.efs = (unsigned)efs;
	if (efs) {
		lf.m1 = efs_m[0];
		lf.m2 = efs_m[1];
	}
	return lk_save_ex(path, &lf);
}

static void
efs_snap(long long m[2])
{
	m[0] = m[1] = 0;
	long long mt = 0;
	if (loc_vfs_stat(EFS_IMG1_PATH, NULL, &mt) == 0) {
		m[0] = mt;
	}
	if (loc_vfs_stat(EFS_IMG2_PATH, NULL, &mt) == 0) {
		m[1] = mt;
	}
}

static int
efs_changed(const long long ref[2], int *which)
{
	long long cur_m[2];
	efs_snap(cur_m);
	for (int i = 0; i < 2; i++) {
		if (cur_m[i] && cur_m[i] != ref[i]) {
			if (which) {
				*which = i + 1;
			}
			return 1;
		}
	}
	return 0;
}

/* ---- QMI LOC TLV builders & parsers ---- */

static uint32_t
loc_tlv_reg_events(uint8_t *out, uint64_t mask, uint32_t ctype, const char *strid)
{
	uint32_t o = 0;
	uint8_t notif = 0;
	tlv_put(out, &o, 0x01, &mask, 8);
	if (strid) {
		tlv_put(out, &o, 0x10, strid, (uint16_t)strlen(strid));
	}
	if (ctype) {
		tlv_put(out, &o, 0x11, &ctype, 4);
		tlv_put(out, &o, 0x12, &notif, 1);
	}
	return o;
}

static uint32_t
loc_tlv_start_raw(uint8_t *out, uint32_t interval_ms)
{
	uint32_t o = 0, rec = 1, inter = 2;
	uint8_t id = LOC_SESSION_ID;
	tlv_put(out, &o, 0x01, &id, 1);
	tlv_put(out, &o, 0x10, &rec, 4);
	tlv_put(out, &o, 0x12, &inter, 4);
	tlv_put(out, &o, 0x13, &interval_ms, 4);
	return o;
}

static uint32_t
loc_tlv_start_android(uint8_t *out, uint32_t interval_ms)
{
	uint32_t o = 0, rec = 1, acc = 3, alt = 2;
	uint8_t id = LOC_SESSION_ID, share = 1;
	tlv_put(out, &o, 0x01, &id, 1);
	tlv_put(out, &o, 0x10, &rec, 4);
	tlv_put(out, &o, 0x11, &acc, 4);
	tlv_put(out, &o, 0x13, &interval_ms, 4);
	tlv_put(out, &o, 0x15, &alt, 4);
	tlv_put(out, &o, 0x18, &share, 1);
	return o;
}

static uint32_t
loc_tlv_stop(uint8_t *out)
{
	uint32_t o = 0;
	uint8_t id = LOC_SESSION_ID;
	tlv_put(out, &o, 0x01, &id, 1);
	return o;
}

static int
loc_parse_position(const uint8_t *tl, uint32_t tn, struct loc_fix *f)
{
	uint16_t l = 0;
	const uint8_t *v;
	bzero(f, sizeof(*f));
	if ((v = tlv_find(tl, tn, 0x01, &l)) == NULL || l != 4) {
		return -1;
	}
	memcpy(&f->status, v, 4);
	if ((v = tlv_find(tl, tn, 0x02, &l)) != NULL && l == 1) {
		f->session = v[0];
	}
#define FCPY(id, has, field, sz) \
	if ((v = tlv_find(tl, tn, (id), &l)) != NULL && l == (sz)) { memcpy(f->field, v, (sz)); f->has = 1; }
	FCPY(0x10, has_lat, raw_lat, 8)
	FCPY(0x11, has_lon, raw_lon, 8)
	FCPY(0x12, has_unc, raw_unc, 4)
	FCPY(0x13, has_semimin, raw_semimin, 4)
	FCPY(0x14, has_semimaj, raw_semimaj, 4)
	FCPY(0x15, has_azim, raw_azim, 4)
	FCPY(0x18, has_speed, raw_speed, 4)
	FCPY(0x19, has_speedunc, raw_speedunc, 4)
	FCPY(0x1a, has_alt_ell, raw_alt_ell, 4)
	FCPY(0x1b, has_alt_msl, raw_alt_msl, 4)
	FCPY(0x1c, has_vunc, raw_vunc, 4)
	FCPY(0x1f, has_vspeed, raw_vspeed, 4)
	FCPY(0x20, has_heading, raw_heading, 4)
#undef FCPY
	if ((v = tlv_find(tl, tn, 0x16, &l)) != NULL && l == 1) {
		f->hconf = v[0];
		f->has_hconf = 1;
	}
	if ((v = tlv_find(tl, tn, 0x25, &l)) != NULL && l == 8) {
		memcpy(&f->utc_ms, v, 8);
		f->has_utc = 1;
	}
	if ((v = tlv_find(tl, tn, 0x26, &l)) != NULL && l == 1) {
		f->leap = v[0];
		f->has_leap = 1;
	}
	if ((v = tlv_find(tl, tn, 0x28, &l)) != NULL && l == 4) {
		memcpy(&f->raw_tunc, v, 4);
		f->has_tunc = 1;
	}
	if ((v = tlv_find(tl, tn, 0x23, &l)) != NULL && l == 4) {
		memcpy(&f->tech, v, 4);
	}
	if ((v = tlv_find(tl, tn, 0x29, &l)) != NULL && l == 4) {
		memcpy(&f->time_src, v, 4);
		f->has_tsrc = 1;
	}
	if ((v = tlv_find(tl, tn, 0x2c, &l)) != NULL && l >= 1 && (uint32_t)l == 1u + 2u * v[0]) {
		f->sv_used = v[0];
		f->has_svused = 1;
	}
	if ((v = tlv_find(tl, tn, 0x24, &l)) != NULL && l == 12) {
		memcpy(f->raw_pdop, v, 4);
		memcpy(f->raw_hdop, v + 4, 4);
		memcpy(f->raw_vdop, v + 8, 4);
		f->has_dop = 1;
	}
	if ((v = tlv_find(tl, tn, 0x27, &l)) != NULL && l == 6) {
		memcpy(&f->gps_week, v, 2);
		memcpy(&f->gps_tow_ms, v + 2, 4);
		f->has_gpstime = 1;
	}
	return 0;
}

static uint32_t
pdsemu_event_report(const struct loc_fix *f, uint8_t *out, uint32_t room)
{
	uint32_t o = 0;
	if (room < 3u + 1u + 3u + PDS_FIX_TLV_LEN) {
		return 0;
	}
	uint8_t st = f->status <= 7 ? (uint8_t)f->status : 2u;
	tlv_put(out, &o, 0x12, &st, 1);
	if (f->status == 0 && f->has_lat && f->has_lon) {
		uint8_t v[PDS_FIX_TLV_LEN];
		uint32_t m = 0;
		bzero(v, sizeof(v));
		if (f->has_utc) {
			uint16_t yr = 0, ms = 0;
			uint8_t mon = 0, wday = 0, mday = 0, hr = 0, mi = 0, sc = 0;
			loc_utc_calendar(f->utc_ms, &yr, &mon, &wday, &mday, &hr, &mi, &sc, &ms);
			memcpy(v + 0x04, &yr, 2);
			v[0x06] = mon;
			v[0x07] = wday;
			v[0x08] = mday;
			v[0x09] = hr;
			v[0x0a] = mi;
			v[0x0b] = sc;
			memcpy(v + 0x0c, &ms, 2);
			memcpy(v + 0x0f, &f->utc_ms, 8);
			m |= (1u << 0) | (1u << 1);
		}
		if (f->has_leap) {
			v[0x0e] = f->leap;
			m |= (1u << 2);
		}
		if (f->has_tunc) {
			uint32_t u = loc_f32_round_u32(f->raw_tunc);
			memcpy(v + 0x17, &u, 4);
			m |= (1u << 3);
		}
		memcpy(v + 0x1b, f->raw_lat, 8);
		memcpy(v + 0x23, f->raw_lon, 8);
		m |= (1u << 4) | (1u << 5);
#define PCPY(bit, has, field, off) if (f->has) { memcpy(v + (off), f->field, 4); m |= 1u << (bit); }
		PCPY(6, has_alt_ell, raw_alt_ell, 0x2b)
		PCPY(7, has_alt_msl, raw_alt_msl, 0x2f)
		PCPY(8, has_speed, raw_speed, 0x33)
		PCPY(9, has_vspeed, raw_vspeed, 0x37)
		PCPY(10, has_heading, raw_heading, 0x3b)
		PCPY(11, has_unc, raw_unc, 0x3f)
		PCPY(12, has_semimaj, raw_semimaj, 0x43)
		PCPY(13, has_semimin, raw_semimin, 0x47)
		PCPY(14, has_azim, raw_azim, 0x4b)
		PCPY(15, has_vunc, raw_vunc, 0x4f)
		PCPY(16, has_speedunc, raw_speedunc, 0x53)
#undef PCPY
		if (f->has_hconf) {
			v[0x5b] = f->hconf;
			m |= (1u << 18);
		}
		if (f->has_dop) {
			memcpy(v + 0x5c, f->raw_pdop, 4);
			memcpy(v + 0x60, f->raw_hdop, 4);
			memcpy(v + 0x64, f->raw_vdop, 4);
			m |= (1u << 19) | (1u << 20) | (1u << 21);
		}
		v[0x68] = 0; /* standalone */
		m |= (1u << 22);
		memcpy(v, &m, 4);
		tlv_put(out, &o, 0x13, v, PDS_FIX_TLV_LEN);
	} else if (f->status == 1) {
		return 0;
	}
	return o;
}

static int
loc_sv_summary(const uint8_t *tl, uint32_t tn, struct loc_sv_sum *s)
{
	uint16_t l = 0, lx = 0;
	const uint8_t *v = tlv_find(tl, tn, 0x10, &l);
	const uint8_t *vx = tlv_find(tl, tn, 0x11, &lx);
	int32_t top[4] = { 0, 0, 0, 0 };
	unsigned esz = 28;
	bzero(s, sizeof(*s));
	if (vx && lx >= 1) {
		v = vx;
		l = lx;
		esz = 29;
		s->expanded = 1;
	}
	if (!v || l < 1) {
		return -1;
	}
	s->listed = v[0];
	if (!s->listed) {
		return 0;
	}
	if ((uint32_t)(l - 1) % s->listed) {
		return -2;
	}
	s->entry_size = (uint32_t)(l - 1) / s->listed;
	if (s->entry_size != esz) {
		return -2;
	}
	for (unsigned i = 0; i < s->listed; i++) {
		const uint8_t *e = v + 1 + esz * i;
		uint32_t vm = 0, sys = 0, st = 0, snr_bits = 0;
		memcpy(&vm, e, 4);
		memcpy(&sys, e + 4, 4);
		memcpy(&st, e + 11, 4);
		memcpy(&snr_bits, e + 24, 4);
		unsigned si = (vm & 0x01u) && sys < LOC_SV_NSYS ? sys : 0u;
		s->lsys[si]++;
		if ((vm & 0x08u) && st == 3) {
			s->tracked++;
		}
		if ((vm & 0x08u) && st == 2) {
			s->searching++;
		}
		if (!(vm & 0x80u)) {
			continue;
		}
		int32_t snr_milli = sweet_f32_to_milli(snr_bits);
		if (snr_milli <= 0 || snr_milli > 99000) {
			continue;
		}
		s->with_snr++;
		s->sys[si]++;
		if (snr_milli >= 30000) {
			s->ge30++;
		}
		if (snr_milli >= 20000) {
			s->ge20++;
		}
		if (snr_milli > s->best_snr_milli) {
			s->best_snr_milli = snr_milli;
		}
		for (int k = 0; k < 4; k++) {
			if (snr_milli > top[k]) {
				for (int j = 3; j > k; j--) {
					top[j] = top[j - 1];
				}
				top[k] = snr_milli;
				break;
			}
		}
	}
	for (int k = 0; k < 4; k++) {
		s->sum_top4_milli += top[k];
	}
	return 0;
}

static void
loc_sv_summary_str(const struct loc_sv_sum *s, char *b, size_t n)
{
	static const char *const nm[LOC_SV_NSYS] = { "other", "GPS", "GAL", "SBAS", "COMPASS", "GLO", "BDS", "QZSS", "NavIC" };
	unsigned k = s->with_snr < 4 ? s->with_snr : 4;
	int32_t best_m = s->best_snr_milli;
	int32_t avg_m = k ? s->sum_top4_milli / (int32_t)k : 0;
	int o = snprintf(b, n, "%u listed, %u tracked, %u with CN0 (>=30: %u, >=20: %u), best %d.%d dB-Hz, top%u avg %d.%d;",
	    s->listed, s->tracked, s->with_snr, s->ge30, s->ge20, best_m / 1000, (best_m % 1000) / 100, k, avg_m / 1000,
	    (avg_m % 1000) / 100);
	for (int i = 1; i <= (int)LOC_SV_NSYS && o > 0 && (size_t)o < n; i++) {
		int j = i % (int)LOC_SV_NSYS;
		if (s->sys[j]) {
			o += snprintf(b + o, n - (size_t)o, " %s %u", nm[j], s->sys[j]);
		}
	}
	if (!s->with_snr && o > 0 && (size_t)o < n) {
		o += snprintf(b + o, n - (size_t)o, " none");
	}
	if (s->listed && o > 0 && (size_t)o < n) {
		o += snprintf(b + o, n - (size_t)o, "; listed");
		for (int i = 1; i <= (int)LOC_SV_NSYS && o > 0 && (size_t)o < n; i++) {
			int j = i % (int)LOC_SV_NSYS;
			if (s->lsys[j]) {
				o += snprintf(b + o, n - (size_t)o, " %s %u", nm[j], s->lsys[j]);
			}
		}
		if (o > 0 && (size_t)o < n) {
			o += snprintf(b + o, n - (size_t)o, " (searching %u, %s)", s->searching, s->expanded ? "expanded" : "legacy");
		}
	}
}

static void
loc_fix_str(const struct loc_fix *f, char *b, size_t n)
{
	int o = snprintf(b, n, "status %u", f->status);
	if (f->has_unc && o > 0 && (size_t)o < n) {
		uint32_t raw;
		memcpy(&raw, f->raw_unc, 4);
		o += snprintf(b + o, n - (size_t)o, " hunc %u m", loc_f32_round_u32(raw));
	}
	if (f->has_vunc && o > 0 && (size_t)o < n) {
		uint32_t raw;
		memcpy(&raw, f->raw_vunc, 4);
		o += snprintf(b + o, n - (size_t)o, " vunc %u m", loc_f32_round_u32(raw));
	}
	if (o > 0 && (size_t)o < n) {
		o += snprintf(b + o, n - (size_t)o, f->has_svused ? " svs used %u" : " svs used n/a", f->sv_used);
	}
	if (o > 0 && (size_t)o < n) {
		if (ttff_ms) {
			o += snprintf(b + o, n - (size_t)o, " ttff %llu.%llu s", (unsigned long long)(ttff_ms / 1000u),
			    (unsigned long long)((ttff_ms % 1000u) / 100u));
		} else {
			o += snprintf(b + o, n - (size_t)o, " ttff none");
		}
	}
	if (o > 0 && (size_t)o < n) {
		o += snprintf(b + o, n - (size_t)o, f->has_tsrc ? " timesrc %u" : " timesrc n/a", f->time_src);
	}
	if (o > 0 && (size_t)o < n) {
		o += snprintf(b + o, n - (size_t)o, " tech 0x%x utc %s", f->tech, f->has_utc ? "yes" : "no");
	}
}

/* ---- QMI send & queue helpers ---- */

static int
qmi_send_loc(uint16_t txn, uint16_t id, const uint8_t *tl, uint32_t tn)
{
	uint32_t tot = 7u + tn;
	uint8_t *buf = kalloc_data(tot, Z_WAITOK);
	if (!buf) {
		return -1;
	}
	buf[0] = QMI_REQUEST;
	buf[1] = (uint8_t)txn;
	buf[2] = (uint8_t)(txn >> 8);
	buf[3] = (uint8_t)id;
	buf[4] = (uint8_t)(id >> 8);
	buf[5] = (uint8_t)tn;
	buf[6] = (uint8_t)(tn >> 8);
	if (tn) {
		memcpy(buf + 7, tl, tn);
	}
	int e = sbb_qrtr_send(SBB_QRTR_DATA, SBB_LOC_PORT, srv_node, srv_port, buf, tot);
	kfree_data(buf, tot);
	return e;
}

static uint16_t
alloc_txn(void)
{
	uint16_t t = txn_next++;
	if (!txn_next) {
		txn_next = 1;
	}
	return t;
}

static void
loc_enqueue(uint16_t id, const uint8_t *tl, uint16_t tn, int want_ind, const char *why)
{
	if (qn >= NQ) {
		LOC_SAY("queue full, %s (0x%04x) dropped\n", why, id);
		return;
	}
	q[qn].id = id;
	if (tn > sizeof(q[qn].tl)) {
		tn = sizeof(q[qn].tl);
	}
	if (tn) {
		memcpy(q[qn].tl, tl, tn);
	}
	q[qn].tn = tn;
	q[qn].want_ind = (uint8_t)want_ind;
	q[qn].why = why;
	qn++;
}

static void
loc_enqueue_front(uint16_t id, const uint8_t *tl, uint16_t tn, int want_ind, const char *why)
{
	if (qn >= NQ) {
		return;
	}
	loc_enqueue(id, tl, tn, want_ind, why);
	struct loc_req tail = q[qn - 1];
	memmove(q + 1, q, (size_t)(qn - 1) * sizeof(q[0]));
	q[0] = tail;
}

static int
soft_id(uint16_t id)
{
	return id == LOC_REG_MASTER || id == LOC_SET_CONSTELL_REPORT || id == LOC_INJECT_XTRA_DATA ||
	       id == LOC_INJECT_PRED_ORBITS || id == LOC_GET_XTRA_VALIDITY || id == LOC_GET_ENGINE_LOCK;
}

static int
time_ok(uint64_t *ms_out)
{
	struct timeval tv;
	microtime(&tv);
	if ((long long)tv.tv_sec < TIME_SANE_S) {
		return 0;
	}
	*ms_out = (uint64_t)tv.tv_sec * 1000u + (uint64_t)tv.tv_usec / 1000u;
	return 1;
}

static void
xtra_free(void)
{
	if (xt.buf) {
		kfree_data(xt.buf, xt.size);
		xt.buf = NULL;
	}
}

static void
xtra_end(int ok, const char *why)
{
	if (xt.state != 1) {
		return;
	}
	xt.state = ok ? 2 : 3;
	if (ok) {
		xt.n_inj++;
		xt.done_mtime = xt.mtime;
		xt.done_size = xt.fsize;
		LOC_SAY("XTRA injected: %u bytes in %u parts with 0x%04x in %llu ms; cmask %#llx\n",
		    xt.size, xt.parts, xt.msg, (unsigned long long)(now_ms() - xt.t0), (unsigned long long)xt.cmask);
		loc_enqueue_front(LOC_GET_XTRA_VALIDITY, NULL, 0, 1, "GET_PREDICTED_ORBITS_DATA_VALIDITY");
	} else {
		xt.n_fail++;
		LOC_SAY("XTRA NOT injected (%s) at part %u/%u\n", why, xt.next, xt.parts);
	}
	xtra_free();
	status_dirty = 1;
}

static int
xtra_prepare(const char *why)
{
	if (!w_xtra[0] || xt.state == 1) {
		return 0;
	}
	long long fsz = 0, mt_ns = 0;
	if (loc_vfs_stat(w_xtra, &fsz, &mt_ns) != 0) {
		LOC_SAY("xtra=%s missing (%s)\n", w_xtra, why);
		return 0;
	}
	long long mt = mt_ns / 1000000000LL;
	if (xt.n_inj && xt.done_mtime == mt && xt.done_size == fsz) {
		return 0;
	}
	uint32_t lim = xt.max_file && xt.max_file < 400u * 1024u ? xt.max_file : 400u * 1024u;
	if (fsz < 64 || (uint64_t)fsz > lim) {
		LOC_SAY("xtra=%s size %lld outside 64..%u: skipped\n", w_xtra, fsz, lim);
		return 0;
	}
	size_t rsz = 0;
	uint8_t *b = loc_read_file(w_xtra, &rsz, lim);
	if (!b) {
		LOC_SAY("xtra=%s read failed\n", w_xtra);
		return 0;
	}
	/* Shrink buffer from rsz+1 down to exact size for kfree_data(xt.buf, xt.size) */
	uint8_t *exact = kalloc_data(rsz, Z_WAITOK);
	if (!exact) {
		kfree_data(b, rsz + 1);
		return 0;
	}
	memcpy(exact, b, rsz);
	kfree_data(b, rsz + 1);
	xtra_free();
	xt.buf = exact;
	xt.size = (uint32_t)rsz;
	xt.parts = (xt.size + LOC_XTRA_PART - 1u) / LOC_XTRA_PART;
	xt.next = 1;
	xt.state = 1;
	xt.msg = w_xtramsg == 0x35 ? LOC_INJECT_PRED_ORBITS : LOC_INJECT_XTRA_DATA;
	xt.mtime = mt;
	xt.fsize = fsz;
	xt.t0 = now_ms();
	xt.cmask = 0;
	LOC_SAY("XTRA (%s): %s %u B (%u parts, msg 0x%04x)\n", why, w_xtra, xt.size, xt.parts, xt.msg);
	status_dirty = 1;
	return 1;
}

static int
xtra_send_part(void)
{
	if (xt.state != 1 || !xt.buf || xt.next > xt.parts) {
		return 0;
	}
	uint32_t off = (xt.next - 1u) * LOC_XTRA_PART;
	uint32_t len = xt.size - off < LOC_XTRA_PART ? xt.size - off : LOC_XTRA_PART;
	uint8_t *tl = kalloc_data(LOC_XTRA_PART + 64u, Z_WAITOK);
	if (!tl) {
		xtra_end(0, "oom");
		return 0;
	}
	uint32_t o = 0, fmt = 0;
	uint16_t parts16 = (uint16_t)xt.parts, next16 = (uint16_t)xt.next, len16 = (uint16_t)len;
	tlv_put(tl, &o, 0x01, &xt.size, 4);
	tlv_put(tl, &o, 0x02, &parts16, 2);
	tlv_put(tl, &o, 0x03, &next16, 2);
	tl[o] = 0x04;
	tl[o + 1] = (uint8_t)((len16 + 2u) & 0xffu);
	tl[o + 2] = (uint8_t)((len16 + 2u) >> 8);
	tl[o + 3] = (uint8_t)(len16 & 0xffu);
	tl[o + 4] = (uint8_t)(len16 >> 8);
	memcpy(tl + o + 5, xt.buf + off, len);
	o += 5u + len;
	tlv_put(tl, &o, 0x10, &fmt, 4);

	uint16_t txn = alloc_txn();
	int se = qmi_send_loc(txn, xt.msg, tl, o);
	kfree_data(tl, LOC_XTRA_PART + 64u);
	if (se != 0) {
		xtra_end(0, "send failed");
		return 0;
	}
	bzero(&cur, sizeof(cur));
	cur.busy = 1;
	cur.id = xt.msg;
	cur.txn = txn;
	cur.want_ind = 1;
	cur.sent = now_ms();
	cur.why = "XTRA part";
	return 1;
}

/* ---- Session control ---- */

static void
q_start(uint32_t interval)
{
	uint8_t t[64];
	uint32_t o;
	if (!rev_sent) {
		uint32_t rev = 2;
		o = 0;
		tlv_put(t, &o, 0x01, &rev, 4);
		loc_enqueue(LOC_INFORM_CLIENT_REV, t, (uint16_t)o, 0, "INFORM_CLIENT_REVISION 2");
		rev_sent = 1;
	}
	if (w_master && !master_sent) {
		uint32_t key = LOC_MASTER_KEY;
		o = 0;
		tlv_put(t, &o, 0x01, &key, 4);
		loc_enqueue(LOC_REG_MASTER, t, (uint16_t)o, 1, "REGISTER_MASTER_CLIENT");
		master_sent = 1;
	}
	uint64_t evm = LOC_EVMASK_BRIDGE | (w_lockev ? LOC_EVMASK_ENG_LOCK : 0) |
	    (w_time ? LOC_EVMASK_ASSIST : 0) | (w_measconfig ? LOC_EVMASK_GNSS_MEAS : 0);
	const char *sid = (w_client && w_master) ? "MHAL" : (w_client && w_clientid) ? "HAL" : NULL;
	o = loc_tlv_reg_events(t, evm, (uint32_t)w_client, sid);
	loc_enqueue(LOC_REG_EVENTS, t, (uint16_t)o, 0, "REG_EVENTS");
	if (w_measconfig) {
		uint64_t meas = LOC_SYSTEMS_ALL, poly = 0;
		o = 0;
		tlv_put(t, &o, 0x10, &meas, 8);
		tlv_put(t, &o, 0x11, &poly, 8);
		loc_enqueue(LOC_SET_CONSTELL_REPORT, t, (uint16_t)o, 1, "SET_GNSS_CONSTELL_REPORT_CONFIG");
	}
	if (w_time) {
		uint64_t ms = 0;
		if (time_ok(&ms)) {
			loc_enqueue(LOC_INJECT_UTC_TIME, NULL, 0, 1, "INJECT_UTC_TIME (start)");
		}
	}
	if (xtra_prepare("session start")) {
		loc_enqueue(LOC_XTRA_GATE, NULL, 0, 0, "XTRA gate");
	}
	if (w_opmode) {
		uint32_t mode = LOC_OPMODE_STANDALONE;
		o = 0;
		tlv_put(t, &o, 0x01, &mode, 4);
		loc_enqueue(LOC_SET_OPERATION_MODE, t, (uint16_t)o, 1, "SET_OPERATION_MODE STANDALONE");
	}
	o = w_start_android ? loc_tlv_start_android(t, interval) : loc_tlv_start_raw(t, interval);
	loc_enqueue(LOC_START, t, (uint16_t)o, 0, w_start_android ? "START (HAL TLVs)" : "START");
}

static void
q_stop(void)
{
	uint8_t t[64];
	uint32_t o = loc_tlv_stop(t);
	loc_enqueue(LOC_STOP, t, (uint16_t)o, 0, "STOP");
	const char *sid = (w_client && w_master) ? "MHAL" : (w_client && w_clientid) ? "HAL" : NULL;
	o = loc_tlv_reg_events(t, 0, (uint32_t)w_client, sid);
	loc_enqueue(LOC_REG_EVENTS, t, (uint16_t)o, 0, "REG_EVENTS 0");
}

static void
fail(const char *what)
{
	fails++;
	LOC_SAY("%s (failure %d of %d)\n", what, fails, MAX_FAILS);
	if (fails >= MAX_FAILS && !dropped) {
		dropped = 1;
		qn = 0;
		if (sess == 1 || sess == 2) {
			q_stop();
			after_drop = qn;
		}
		sess = 0;
		sess_owner = 0;
		LOC_SAY("DROPPED after %d failures: no LOC requests until loc.on changes\n", fails);
	}
	status_dirty = 1;
}

static void
session_start(int owner, uint32_t interval)
{
	if (owner == 1) {
		st_tries++;
		st_last = now_ms();
	}
	sess_owner = owner;
	sess_interval = interval;
	sess_t0 = now_ms();
	nfix_all = nfix_good = 0;
	ttff_ms = 0;
	q_start(interval);
	sess = 1;
	status_dirty = 1;
	LOC_SAY("session start (%s, interval %u ms)\n", owner == 1 ? "locationd pds=1" : "test session=", interval);
}

static void
session_stop(const char *why)
{
	if (sess == 1 || sess == 2) {
		LOC_SAY("session stop (%s): %u fixes (%u good) in %llu s\n", why, nfix_all, nfix_good,
		    (unsigned long long)((now_ms() - sess_t0) / 1000u));
		for (int i = 0; i < qn;) {
			if (q[i].id == LOC_START || (q[i].id == LOC_REG_EVENTS && q[i].tn >= 4 && q[i].tl[3])) {
				memmove(q + i, q + i + 1, (size_t)(qn - i - 1) * sizeof(q[0]));
				qn--;
			} else {
				i++;
			}
		}
		q_stop();
		sess = 3;
		status_dirty = 1;
	}
	sess_owner = 0;
}

static void
pds_refusal_report(void)
{
	lck_mtx_lock(&loc_lock);
	if (!refusal_report_pending) {
		lck_mtx_unlock(&loc_lock);
		return;
	}
	if (pds_lockmask < 0 && lockread_state == 1) {
		lck_mtx_unlock(&loc_lock);
		return;
	}
	if (!pds.client.valid || !pds.auto_on) {
		refusal_report_pending = 0;
		lck_mtx_unlock(&loc_lock);
		return;
	}
	uint8_t st = (pds_lockmask >= 0 && ((uint64_t)pds_lockmask & 0x1u)) ? PDS_STATUS_ENG_LOCKED : PDS_STATUS_FAILURE;
	uint8_t b[8];
	uint32_t o = 0;
	tlv_put(b, &o, 0x12, &st, 1);
	uint32_t pipe = pds.client.pipe, sess_id = pds.client.sess, cid = pds.client.cid;
	refusal_report_pending = 0;
	pds.nind++;
	lck_mtx_unlock(&loc_lock);
	sweet_qmux_pds_ind(pipe, sess_id, cid, PDS_EVENT_REPORT, b, o);
	LOC_SAY("PDS: EVENT_REPORT session status %u (%s)\n", st, st == PDS_STATUS_ENG_LOCKED ? "engine locked" : "failure");
}

static void
start_refused(unsigned err)
{
	uint64_t d = START_RETRY_MIN_MS;
	for (unsigned i = 1; i < st_tries && d < START_RETRY_MAX_MS; i++) {
		d *= 2;
	}
	if (d > START_RETRY_MAX_MS) {
		d = START_RETRY_MAX_MS;
	}
	st_refused++;
	st_err = err;
	st_next = now_ms() + d;
	status_dirty = 1;
	if (st_tries >= START_TRIES_MAX) {
		st_gave_up = 1;
		LOC_SAY("START refused (err 0x%x) attempt %u/%u: stopped until next locationd start\n", err, st_tries, START_TRIES_MAX);
	} else {
		LOC_SAY("START refused (err 0x%x) attempt %u/%u: retry in %llu s\n", err, st_tries, START_TRIES_MAX,
		    (unsigned long long)(d / 1000u));
	}
	if (pds_lockmask < 0 && lockread_state == 0) {
		loc_enqueue(LOC_GET_ENGINE_LOCK, NULL, 0, 1, "GET_ENGINE_LOCK (refusal diag)");
		lockread_state = 1;
	}
	refusal_report_pending = 1;
	pds_refusal_report();
}

/* ---- Engine lock state machine ---- */

static int
lk_active(void)
{
	return lk == LK_RD || lk == LK_RD_DV || lk == LK_SET || lk == LK_CHK ||
	       lk == LK_RS_SET || lk == LK_RS_CHK || lk == LK_RP_RD;
}

static int
lk_restore_wanted(void)
{
	if (lk != LK_UNLOCKED || lk_mode == 3) {
		return 0;
	}
	if (lk_mode == 4) {
		return on_present && w_unlock == 4;
	}
	return !on_present || w_unlock != lk_mode;
}

static int
lk_repair_wanted(void)
{
	return !w_unlock && !dropped && lk_repair_gen != on_gen && loc_vfs_exists(LOCK_ORIG_PATH);
}

static int
lk_hold(void)
{
	return srv_up && ((w_unlock && lk_gen_done != on_gen) || lk_active() || lkq.pending ||
	    lk_restore_wanted() || lk_repair_wanted());
}

static void
lk_req(uint16_t id, const uint8_t *tl, uint32_t tn, const char *why)
{
	lkq.pending = 1;
	lkq.id = id;
	lkq.tn = (uint16_t)(tn > sizeof(lkq.tl) ? sizeof(lkq.tl) : tn);
	if (lkq.tn) {
		memcpy(lkq.tl, tl, lkq.tn);
	}
	lkq.why = why;
}

static void
lk_get(unsigned sub, const char *why)
{
	uint8_t b[8];
	uint32_t n = 0;
	if (sub) {
		uint32_t s = sub;
		tlv_put(b, &n, 0x10, &s, 4);
	}
	lk_req(LOC_GET_ENGINE_LOCK, b, n, why);
}

static void
lk_set(uint64_t mask, const char *why)
{
	uint8_t b[16];
	uint32_t n = 0;
	uint32_t tp = lk_type_safe(mask), sub = LK_SUB_ALL;
	tlv_put(b, &n, 0x01, &tp, 4);
	tlv_put(b, &n, 0x10, &sub, 4);
	lk_req(LOC_SET_ENGINE_LOCK, b, n, why);
}

static void
lk_restore_start(const char *why)
{
	lk_rs_tries++;
	lk_set(lk_orig, why);
	lk = LK_RS_SET;
}

static void
lk_fail(int to, const char *msg)
{
	LOC_SAY("ENGINE LOCK: %s\n", msg);
	lk = to;
	lk_fail_gen = on_gen;
	status_dirty = 1;
}

static void
efs_watch_start(int kind, const char *why)
{
	efs_snap(efs_m);
	efs_watch = kind;
	efs_t0 = now_ms();
	efs_next = efs_t0 + 2000;
	efs_why = why;
	status_dirty = 1;
}

static void
lk_event(int ok, const uint8_t *tl, uint32_t tn)
{
	struct lk_val v;
	int64_t mask = -1;
	char a[96], b[96];
	bzero(&v, sizeof(v));
	if (ok && tl) {
		lk_parse(tl, tn, &v);
		if (v.has_status && v.status != 0) {
			ok = 0;
		}
	}
	if (ok) {
		mask = lk_mask(&v);
	}
	if (ok && mask >= 0 && lk != LK_RD_DV) {
		lk_now_mask = (uint64_t)mask;
		lk_now_known = 1;
	}
	if (lk == LK_RD) {
		if (!ok || mask < 0) {
			if (lk_rd_tries < 3) {
				lk_rd_tries++;
				lk_retry_at = now_ms() + 3000;
				lk_gen_done = ~0ULL;
				lk = LK_IDLE;
				LOC_SAY("ENGINE LOCK: cold GET failed/timeout, retry %d/3 in 3s\n", lk_rd_tries);
				return;
			}
		}
	}
	switch (lk) {
	case LK_RD:
	case LK_RP_RD: {
		if (!ok || mask < 0) {
			lk_fail(lk == LK_RD ? LK_FAILED : LK_RS_FAILED, "GET_ENGINE_LOCK failed/empty");
			break;
		}
		if (lk == LK_RP_RD) {
			struct lk_file rf;
			int rr = lk_load_ex(LOCK_ORIG_PATH, &rf);
			if (!lk_orig_kind) {
				lk_orig_kind = (v.has_type ? LK_KIND_TYPE : 0) | (v.has_client ? LK_KIND_CLIENT : 0);
			}
			if ((uint64_t)mask == lk_orig && rr == 0 && rf.efs) {
				long long ref[2] = { rf.m1, rf.m2 };
				int w = 0;
				if (efs_changed(ref, &w)) {
					LOC_SAY("engine lock repair: already at original and modemst%d written: %s removed\n", w, LOCK_ORIG_PATH);
					loc_unlink_file(LOCK_ORIG_PATH);
					lk = LK_IDLE;
				} else {
					efs_m[0] = rf.m1;
					efs_m[1] = rf.m2;
					efs_watch = 2;
					efs_t0 = now_ms();
					efs_next = efs_t0 + 2000;
					efs_why = "restore (repair)";
					lk = LK_EFS;
				}
			} else if ((uint64_t)mask == lk_orig) {
				loc_unlink_file(LOCK_ORIG_PATH);
				lk = LK_IDLE;
			} else {
				lk_restore_start("repair");
			}
			break;
		}
		struct lk_file lf;
		if (lk_mode == 4) {
			if (lk_load_ex(LOCK_KEPT_PATH, &lf)) {
				lk_fail(LK_FAILED, "unlock=restore: no readable locd.lock-kept");
				break;
			}
			lk_orig = lf.mask;
			lk_orig_kind = lf.kind ? lf.kind : ((v.has_type ? LK_KIND_TYPE : 0) | (v.has_client ? LK_KIND_CLIENT : 0));
			if ((uint64_t)mask == lk_orig) {
				(void)lk_save_ex(LOCK_KEPT_RESTORED, &lf);
				loc_unlink_file(LOCK_KEPT_PATH);
				lk_mode = 0;
				lk = LK_RESTORED;
				break;
			}
			lk_rs_tries = 0;
			lk_restore_start("unlock=restore");
			break;
		}
		int fr = lk_load_ex(LK_FILE_PATH, &lf);
		if (fr == -2) {
			lk_fail(LK_FAILED, "original lock file unreadable");
			break;
		}
		lk_orig_kind = (v.has_type ? LK_KIND_TYPE : 0) | (v.has_client ? LK_KIND_CLIENT : 0);
		if (fr != 0 && lk_mode == 3 && lk_load_ex(LOCK_ORIG_PATH, &lf) == 0) {
			if (lk_save_kind_to(LOCK_KEPT_PATH, lf.mask, 0, 0)) {
				lk_fail(LK_FAILED, "cannot write locd.lock-kept");
				break;
			}
			loc_unlink_file(LOCK_ORIG_PATH);
			fr = 0;
		}
		lk_orig = (fr == 0) ? lf.mask : (uint64_t)mask;
		if (fr == 0 && lf.kind) {
			lk_orig_kind = lf.kind;
		}
		LOC_SAY("ENGINE LOCK read: %s (orig %s)\n", lk_str((uint64_t)mask, a, sizeof(a)), lk_str(lk_orig, b, sizeof(b)));
		lk_get(LK_SUB_DV, "GET_ENGINE_LOCK DV");
		lk = LK_RD_DV;
		break;
	}
	case LK_RD_DV:
		if (!on_present || w_unlock != lk_mode) {
			lk = LK_IDLE;
			break;
		}
		if (ok && mask >= 0) {
			lk_orig_dv = (uint64_t)mask;
			lk_orig_dv_known = 1;
		}
		lk_target = lk_mode == 2 ? 0 : (lk_orig & ~LK_AFW);
		if (lk_now_mask == lk_target) {
			if (lk_target == lk_orig) {
				if (lk_mode != 3) {
					loc_unlink_file(LOCK_ORIG_PATH);
				}
				lk = LK_NOOP;
			} else {
				if (!loc_vfs_exists(LK_FILE_PATH) && lk_save_kind_to(LK_FILE_PATH, lk_orig, 0, 0)) {
					lk_fail(LK_FAILED, "cannot save original lock");
					break;
				}
				LOC_SAY("ENGINE LOCK already %s (orig %s in %s)\n",
				    lk_str(lk_target, a, sizeof(a)), lk_str(lk_orig, b, sizeof(b)), LK_FILE_PATH);
				lk = LK_UNLOCKED;
			}
			break;
		}
		if (!loc_vfs_exists(LK_FILE_PATH) && lk_save_kind_to(LK_FILE_PATH, lk_orig, 0, 0)) {
			lk_fail(LK_FAILED, "cannot write original lock file");
			break;
		}
		lk_try = 1;
		lk_set(lk_target, lk_word(lk_mode));
		lk = LK_SET;
		break;
	case LK_SET:
		if (!ok) {
			lk_fail(LK_FAILED, "SET_ENGINE_LOCK failed");
			break;
		}
		lk_get(0, "GET_ENGINE_LOCK check");
		lk = LK_CHK;
		break;
	case LK_CHK:
		if (ok && mask >= 0 && (uint64_t)mask == lk_target) {
			LOC_SAY("ENGINE LOCK now %s (orig %s, %s)\n", lk_str((uint64_t)mask, a, sizeof(a)),
			    lk_str(lk_orig, b, sizeof(b)), lk_mode == 3 ? "kept" : "temp");
			lk = LK_UNLOCKED;
			lk_verify = 0;
			efs_watch_start(1, "unlock");
			break;
		}
		if (lk_try == 1 && lk_verify) {
			lk_try = 2;
			lk_set(lk_target, lk_word(lk_mode));
			lk = LK_SET;
			break;
		}
		lk_restore_start("unlock not confirmed");
		break;
	case LK_RS_SET:
		if (!ok) {
			lk_restore_start("restore retry");
			break;
		}
		lk_get(0, "GET_ENGINE_LOCK restore check");
		lk = LK_RS_CHK;
		break;
	case LK_RS_CHK:
		if (ok && mask >= 0 && (uint64_t)mask == lk_orig && lk_mode == 4) {
			struct lk_file kf;
			if (lk_load_ex(LOCK_KEPT_PATH, &kf) == 0) {
				(void)lk_save_ex(LOCK_KEPT_RESTORED, &kf);
			}
			loc_unlink_file(LOCK_KEPT_PATH);
			LOC_SAY("ENGINE LOCK restored %s (unlock=restore)\n", lk_str(lk_orig, a, sizeof(a)));
			efs_watch_start(1, "unlock=restore");
			lk_mode = 0;
			lk_rs_tries = 0;
			lk = LK_RESTORED;
			break;
		}
		if (ok && mask >= 0 && (uint64_t)mask == lk_orig) {
			lk_mode = 0;
			lk_rs_tries = 0;
			efs_watch_start(2, "restore");
			if (!efs_m[0] && !efs_m[1]) {
				loc_unlink_file(LOCK_ORIG_PATH);
				lk = LK_IDLE;
			} else {
				(void)lk_save_kind_to(LOCK_ORIG_PATH, lk_orig, 0, 1);
				lk = LK_EFS;
			}
			break;
		}
		lk_restore_start("restore confirm failed");
		break;
	default:
		break;
	}
	status_dirty = 1;
}

static void
efs_poll(void)
{
	if (!efs_watch || now_ms() < efs_next) {
		return;
	}
	int w = 0;
	efs_next = now_ms() + 2000;
	if (efs_changed(efs_m, &w)) {
		LOC_SAY("ENGINE LOCK %s reached EFS (modemst%d)\n", efs_why, w);
		if (efs_watch == 2 && lk == LK_EFS) {
			loc_unlink_file(LOCK_ORIG_PATH);
			lk = LK_IDLE;
		}
		efs_watch = 0;
		status_dirty = 1;
	} else if (now_ms() - efs_t0 >= EFS_WAIT_MS) {
		if (lk == LK_EFS) {
			lk = LK_IDLE;
		}
		efs_watch = 0;
		status_dirty = 1;
	}
}

static void
lk_poll(void)
{
	if (!srv_up || cur.busy || lkq.pending || lk_active()) {
		return;
	}
	int idle = (qn == 0 && sess == 0);
	if (lk == LK_EFS && on_present && w_unlock && !dropped && lk_gen_done != on_gen) {
		lk = LK_IDLE;
		efs_watch = 0;
	}
	if ((lk == LK_FAILED || lk == LK_NOOP || lk == LK_RESTORED) && lk_gen_done != on_gen) {
		lk = LK_IDLE;
	}
	if (lk == LK_UNLOCKED && lk_mode >= 3 && on_present && w_unlock != lk_mode && !lk_verify) {
		lk = LK_IDLE;
		lk_mode = 0;
	}
	if (lk == LK_RS_FAILED && lk_fail_gen != on_gen) {
		lk = lk_mode ? LK_UNLOCKED : LK_IDLE;
	}
	if (lk == LK_UNLOCKED && lk_verify && idle) {
		lk_try = 2;
		lk_get(0, "GET_ENGINE_LOCK verify");
		lk = LK_CHK;
		return;
	}
	if (lk_restore_wanted()) {
		if (!idle) {
			return;
		}
		if (lk_rs_tries >= 3) {
			lk_fail(LK_RS_FAILED, "RESTORE FAILED 3 times");
			return;
		}
		lk_restore_start(!on_present ? "restore: loc.on gone" : "restore: unlock changed");
		return;
	}
	if (lk != LK_IDLE || !idle) {
		return;
	}
	if (on_present && w_unlock && !dropped && lk_gen_done != on_gen && now_ms() >= lk_retry_at) {
		if (lk_gen_done != on_gen && lk_retry_at == 0) {
			lk_rd_tries = 0;
		}
		lk_gen_done = on_gen;
		lk_mode = w_unlock;
		lk_rs_tries = 0;
		lk_verify = 0;
		lk_get(0, "GET_ENGINE_LOCK (before unlock)");
		lk = LK_RD;
		return;
	}
	if (lk_repair_wanted()) {
		struct lk_file rf;
		lk_repair_gen = on_gen;
		if (lk_load_ex(LOCK_ORIG_PATH, &rf) != 0 || rf.tries >= 5) {
			lk_fail(LK_RS_FAILED, "repair aborted");
			return;
		}
		rf.tries++;
		(void)lk_save_ex(LOCK_ORIG_PATH, &rf);
		lk_orig = rf.mask;
		lk_orig_kind = rf.kind;
		lk_mode = 0;
		lk_rs_tries = 0;
		lk_get(0, "GET_ENGINE_LOCK (repair)");
		lk = LK_RP_RD;
	}
}

/* ---- loc.on parser & status file writer ---- */

static size_t
word_len(const char *p)
{
	size_t n = 0;
	while (p[n] && p[n] != ' ' && p[n] != '\t' && p[n] != '\r' && p[n] != '\n') {
		n++;
	}
	return n;
}

static void
read_on(void)
{
	char b[256];
	bzero(b, sizeof(b));
	size_t r = 0;
	uint8_t *fb = loc_read_file(LOC_ON_PATH, &r, sizeof(b) - 1);
	int present = (fb != NULL);
	if (fb) {
		memcpy(b, fb, r);
		b[r] = 0;
		kfree_data(fb, r + 1);
	} else {
		/* Treat empty existing file as present (with no words) */
		present = loc_vfs_exists(LOC_ON_PATH);
	}
	if (on_checked && present == on_present && strcmp(b, on_text) == 0) {
		return;
	}
	lck_mtx_lock(&loc_lock);
	on_checked = 1;
	on_present = present;
	strlcpy(on_text, b, sizeof(on_text));
	on_gen++;
	const char *w;
	w_probe = strnstr(b, "probe=1", sizeof(b)) != NULL;
	w_pds = strnstr(b, "pds=1", sizeof(b)) != NULL;
	w_session = (w = strnstr(b, "session=", sizeof(b))) != NULL ? (int)strtol(w + 8, NULL, 10) : 0;
	if (w_session < 0) {
		w_session = 0;
	}
	if (w_session > 600) {
		w_session = 600;
	}
	w_unlock = 0;
	if ((w = strnstr(b, "unlock=", sizeof(b))) != NULL) {
		size_t k = word_len(w + 7);
		if (k == 2 && strncmp(w + 7, "mi", 2) == 0) {
			w_unlock = 1;
		} else if (k == 4 && strncmp(w + 7, "none", 4) == 0) {
			w_unlock = 2;
		} else if (k == 7 && strncmp(w + 7, "mi-keep", 7) == 0) {
			w_unlock = 3;
		} else if (k == 7 && strncmp(w + 7, "restore", 7) == 0) {
			w_unlock = 4;
		}
	}
	w_client = 0;
	if ((w = strnstr(b, "client=", sizeof(b))) != NULL) {
		size_t k = word_len(w + 7);
		if (k == 3 && strncmp(w + 7, "afw", 3) == 0) {
			w_client = LOC_CLIENT_AFW;
		} else if (k == 3 && strncmp(w + 7, "nfw", 3) == 0) {
			w_client = LOC_CLIENT_NFW;
		}
	}
	w_clientid = strnstr(b, "clientid=1", sizeof(b)) != NULL;
	w_opmode = strnstr(b, "opmode=standalone", sizeof(b)) != NULL;
	w_start_android = strnstr(b, "start=android", sizeof(b)) != NULL;
	w_lockev = strnstr(b, "lockev=1", sizeof(b)) != NULL;
	w_time = strnstr(b, "time=1", sizeof(b)) != NULL;
	w_master = strnstr(b, "master=1", sizeof(b)) != NULL;
	w_measconfig = strnstr(b, "measconfig=1", sizeof(b)) != NULL;
	w_xtramsg = strnstr(b, "xtramsg=35", sizeof(b)) != NULL ? 0x35 : 0;
	w_xtra[0] = 0;
	if ((w = strnstr(b, "xtra=", sizeof(b))) != NULL) {
		size_t k = word_len(w + 5);
		if (w[5] == '/' && k < sizeof(w_xtra)) {
			memcpy(w_xtra, w + 5, k);
			w_xtra[k] = 0;
		}
	}
	w_timeunc = 5000;
	if ((w = strnstr(b, "timeunc=", sizeof(b))) != NULL) {
		w_timeunc = (uint32_t)strtoul(w + 8, NULL, 10);
	}
	if (w_timeunc < 20) {
		w_timeunc = 20;
	}
	if (w_timeunc > 60000) {
		w_timeunc = 60000;
	}
	w_pdsraw = strnstr(b, "pdsform=raw", sizeof(b)) != NULL;
	if (w_pds && !w_pdsraw) {
		if (!w_client) {
			w_client = LOC_CLIENT_AFW;
		}
		w_opmode = 1;
		w_start_android = 1;
	}
	st_tries = 0;
	st_next = 0;
	st_gave_up = 0;
	st_gen = ~0U;
	dropped = 0;
	after_drop = 0;
	fails = 0;
	status_dirty = 1;
	lck_mtx_unlock(&loc_lock);
	LOC_SAY("loc.on %s:%s%s%s%s%s\n", present ? "present" : "absent",
	    w_probe ? " probe=1" : "", w_pds ? " pds=1" : "",
	    w_unlock ? " " : "", w_unlock ? lk_word(w_unlock) : "",
	    w_time ? " time=1" : "");
}

static void
write_status(void)
{
	if (!status_dirty || now_ms() < status_at || !fs_ready) {
		return;
	}
	status_dirty = 0;
	status_at = now_ms() + 2000;
	if (!on_present) {
		loc_unlink_file(LOC_STATUS_PATH);
		return;
	}
	char *buf = kalloc_data(2048, Z_WAITOK);
	if (!buf) {
		return;
	}
	bool has_orig = loc_vfs_exists(LOCK_ORIG_PATH);
	bool has_kept = loc_vfs_exists(LOCK_KEPT_PATH);
	int o = 0;
	size_t n = 2048;
	lck_mtx_lock(&loc_lock);
	o += snprintf(buf + o, n - (size_t)o,
	    "loc: kernel t+%llus server %s, words%s%s session=%d, %s, session %s%s, interval %u ms, fixes %u (good %u), pds ind %u, engine %s, svs %u, fails %d\n",
	    (unsigned long long)(now_ms() / 1000u), srv_up ? "up" : "down",
	    w_probe ? " probe=1" : "", w_pds ? " pds=1" : "", w_session, dropped ? "DROPPED" : "ok",
	    sess == 0 ? "idle" : sess == 1 ? "starting" : sess == 2 ? "running" : "stopping",
	    sess_owner == 1 ? " (locationd)" : sess_owner == 2 ? " (test)" : "",
	    sess_interval, nfix_all, nfix_good, npos_sent, engine == 1 ? "on" : engine == 2 ? "off" : "?",
	    last_nsv, fails);
	char a[96], b[96];
	o += snprintf(buf + o, n - (size_t)o,
	    "loc: engine lock %s (word %s), modem %s, original %s%s\n", lk_names[lk], lk_word(w_unlock),
	    lk_now_known ? lk_str(lk_now_mask, a, sizeof(a)) : "not read",
	    (lk_orig || lk_now_known) ? lk_str(lk_orig, b, sizeof(b)) : "-",
	    has_orig ? ", " LOCK_ORIG_PATH " present" :
	    has_kept ? ", " LOCK_KEPT_PATH " present" : "");
	o += snprintf(buf + o, n - (size_t)o,
	    "loc: client %s%s, opmode %s, start %s, lockev %d, original kind %s, EFS watch %s\n",
	    w_client == LOC_CLIENT_AFW ? "afw" : w_client == LOC_CLIENT_NFW ? "nfw" : "none",
	    w_clientid ? " +id HAL" : "", w_opmode ? "standalone" : "not sent",
	    w_start_android ? "android" : "ours", w_lockev,
	    (lk_orig_kind & LK_KIND_CLIENT) ? "lockClient" : (lk_orig_kind & LK_KIND_TYPE) ? "lockType" : "-",
	    efs_watch == 2 ? "restore pending" : efs_watch == 1 ? "unlock pending" : "idle");
	o += snprintf(buf + o, n - (size_t)o,
	    "loc: time %s (unc %u ms): asked %u, injected %u, ok %u; xtra %s state %s (inj %u fail %u max %u/%u req %u)\n",
	    w_time ? "on" : "off", w_timeunc, n_time_req, n_time_inj, n_time_ok,
	    w_xtra[0] ? w_xtra : "off",
	    xt.state == 1 ? "sending" : xt.state == 2 ? "done" : xt.state == 3 ? "failed" : "idle",
	    xt.n_inj, xt.n_fail, xt.max_file, xt.max_part, n_xtra_req);
	if (sv_have && o < (int)n - 320) {
		char sb[320];
		loc_sv_summary_str(&sv_last, sb, sizeof(sb));
		o += snprintf(buf + o, n - (size_t)o, "loc: sv reports %u, last: %s\n", n_sv, sb);
	}
	if (have_last && o < (int)n - 200) {
		char fb[200];
		loc_fix_str(&last_fix, fb, sizeof(fb));
		o += snprintf(buf + o, n - (size_t)o, "loc: last fix %s\n", fb);
	}
	if (pds_inited && o < (int)n - 320) {
		o += snprintf(buf + o, n - (size_t)o,
		    "loc: pds client %s pipe %u sess %u cid %u, svc %d auto %d cancelled %d, def interval %u acc %u, reqs %u\n",
		    pds.client.valid ? "known" : "none", pds.client.pipe, pds.client.sess, pds.client.cid,
		    pds.svc_on, pds.auto_on, pds.cancelled, pds.def_interval, pds.def_accuracy, pds.nreq);
		o += snprintf(buf + o, n - (size_t)o,
		    "loc: pds tracking %u (ind %u%s), inds %u, resets %u; START refused %u (err 0x%x) %u/%u%s, lock %s\n",
		    pdsemu_tracking(&pds), pds.ind_trk, pds.ind_dirty ? " pending" : "", pds.nind, pds.nreset,
		    st_refused, st_err, st_tries, START_TRIES_MAX, st_gave_up ? " (given up)" : "",
		    pds_lockmask < 0 ? "unknown" : ((uint64_t)pds_lockmask & 1u) ? "locked" : "unlocked");
	}
	lck_mtx_unlock(&loc_lock);
	if (o > 0) {
		size_t wl = (size_t)o < n ? (size_t)o : n - 1;
		(void)loc_write_file(LOC_STATUS_PATH, buf, wl);
	}
	kfree_data(buf, 2048);
}

/* ---- QMI RX handlers ---- */

static void
on_position(const uint8_t *tl, uint32_t tn)
{
	struct loc_fix f;
	if (loc_parse_position(tl, tn, &f) != 0) {
		return;
	}
	nfix_all++;
	int first_good = 0;
	if (f.status == 0 && f.has_lat && f.has_lon) {
		nfix_good++;
		if (!ttff_ms && sess_t0) {
			uint64_t d = now_ms() - sess_t0;
			ttff_ms = d ? d : 1;
			first_good = 1;
		}
	}
	last_fix = f;
	have_last = 1;
	status_dirty = 1;
	if (nfix_all <= 3 || nfix_all % 30 == 0 || f.status > 1 || first_good || (f.status == 0 && nfix_good <= 3)) {
		char fb[200];
		loc_fix_str(&f, fb, sizeof(fb));
		LOC_SAY("fix #%u %s%s\n", nfix_all, fb, first_good ? " (FIRST GOOD FIX)" : "");
	}
	if (sess_owner != 1) {
		return;
	}
	if (f.status > 1) {
		if (now_ms() - last_fail_ind < 10000) {
			return;
		}
		last_fail_ind = now_ms();
	}
	uint8_t b[160];
	uint32_t n = pdsemu_event_report(&f, b, sizeof(b));
	if (!n) {
		return;
	}
	lck_mtx_lock(&loc_lock);
	int valid = pds.client.valid;
	uint32_t pipe = pds.client.pipe, sess_id = pds.client.sess, cid = pds.client.cid;
	if (valid) {
		pds.nind++;
		pds.nfix++;
	}
	lck_mtx_unlock(&loc_lock);
	if (!valid) {
		return;
	}
	sweet_qmux_pds_ind(pipe, sess_id, cid, PDS_EVENT_REPORT, b, n);
	npos_sent++;
	if (f.status == 0) {
		npos_good_sent++;
	}
	if (npos_sent <= 3 || (f.status == 0 && npos_good_sent <= 3)) {
		LOC_SAY("EVENT_REPORT -> locationd (pipe %u sess %u cid %u): %u B status %u\n", pipe, sess_id, cid, n, f.status);
	}
}

static void
xtra_ind(const uint8_t *tl, uint32_t tn)
{
	uint16_t l = 0;
	const uint8_t *v = tlv_find(tl, tn, 0x01, &l);
	unsigned st = v && l >= 4 ? (unsigned)(v[0] | (v[1] << 8)) : 0xffffu;
	unsigned pn = xt.next;
	if ((v = tlv_find(tl, tn, 0x10, &l)) != NULL && l >= 2) {
		pn = (unsigned)(v[0] | (v[1] << 8));
	}
	if ((v = tlv_find(tl, tn, 0x11, &l)) != NULL && l >= 8) {
		memcpy(&xt.cmask, v, 8);
	}
	if (xt.state != 1) {
		return;
	}
	if (st != 0) {
		char w[64];
		snprintf(w, sizeof(w), "part %u ind status %u", pn, st);
		xtra_end(0, w);
		return;
	}
	xt.next++;
	if (xt.next > xt.parts) {
		xtra_end(1, "done");
	}
}

static void
on_server_up(uint32_t service, uint32_t instance, uint32_t node, uint32_t port)
{
	if (service != LOC_SVC || srv_up) {
		return;
	}
	srv_up = 1;
	srv_node = node;
	srv_port = port;
	srv_inst = instance;
	rev_sent = 0;
	master_sent = 0;
	probe_gen_done = ~0ULL;
	status_dirty = 1;
	LOC_SAY("LOC server (inst %#x) up at %u:%x\n", instance, node, port);
}

static void
on_server_gone(uint32_t node, uint32_t port)
{
	if (!srv_up || srv_node != node || (port != 0xffffffffu && srv_port != port)) {
		return;
	}
	srv_up = 0;
	bzero(&cur, sizeof(cur));
	qn = 0;
	sess = 0;
	sess_owner = 0;
	lkq.pending = 0;
	xtra_end(0, "LOC server gone");
	if (lk == LK_RD || lk == LK_RD_DV) {
		lk = LK_IDLE;
		lk_gen_done = ~0ULL;
	} else if (lk == LK_RP_RD) {
		lk = LK_IDLE;
		lk_repair_gen = ~0ULL;
	} else if (lk == LK_SET || lk == LK_CHK) {
		lk = LK_UNLOCKED;
		lk_verify = 1;
	} else if (lk == LK_RS_SET || lk == LK_RS_CHK) {
		lk = LK_UNLOCKED;
	}
	status_dirty = 1;
	LOC_SAY("LOC server gone\n");
}

static void
loc_handle_pkt(const struct loc_pkt *pkt)
{
	const struct sbb_qrtr_hdr *h = &pkt->h;
	const uint8_t *d = pkt->d;
	uint32_t n = pkt->n;

	if (h->type == SBB_QRTR_NEW_SERVER || h->type == SBB_QRTR_DEL_SERVER) {
		uint32_t w[5] = { 0, 0, 0, 0, 0 };
		memcpy(w, d, n < sizeof(w) ? n : sizeof(w));
		if (h->type == SBB_QRTR_NEW_SERVER) {
			on_server_up(w[1], w[2], w[3], w[4]);
		} else {
			on_server_gone(w[3], w[4]);
		}
		return;
	}
	if (h->type == SBB_QRTR_BYE) {
		on_server_gone(h->src_node, 0xffffffffu);
		return;
	}
	if (h->type != SBB_QRTR_DATA || h->dst_port != SBB_LOC_PORT) {
		return;
	}
	if (h->confirm_rx) {
		uint32_t rt[5] = { SBB_QRTR_RESUME_TX, SBB_NODE_APPS, h->dst_port, 0, 0 };
		(void)sbb_qrtr_send(SBB_QRTR_RESUME_TX, h->dst_port, h->src_node, h->src_port, rt, sizeof(rt));
	}
	if (n < 7) {
		return;
	}
	uint8_t mtype = d[0];
	uint16_t txn = (uint16_t)(d[1] | (d[2] << 8));
	uint16_t mid = (uint16_t)(d[3] | (d[4] << 8));
	uint16_t ml = (uint16_t)(d[5] | (d[6] << 8));
	const uint8_t *tl = d + 7;
	uint32_t tn = (n - 7 < ml) ? (n - 7) : ml;
	uint16_t l0 = 0;

	if (mtype == QMI_RESPONSE) {
		if (!cur.busy || txn != cur.txn) {
			return;
		}
		const uint8_t *r = tlv_find(tl, tn, 0x02, &l0);
		unsigned res = (r && l0 >= 4) ? (unsigned)(r[0] | (r[1] << 8)) : 1u;
		unsigned err = (r && l0 >= 4) ? (unsigned)(r[2] | (r[3] << 8)) : 0xffffu;
		if (cur.lk) {
			if (res) {
				cur.busy = 0;
				lk_event(0, NULL, 0);
			} else {
				cur.got_resp = 1;
				cur.resp_at = now_ms();
			}
			return;
		}
		if (res && soft_id(mid)) {
			cur.busy = 0;
			if (mid == LOC_INJECT_XTRA_DATA && xt.state == 1 && xt.next == 1 && (err == 0x29 || err == 0x5e) && !w_xtramsg) {
				xt.msg = LOC_INJECT_PRED_ORBITS;
			} else if (mid == LOC_INJECT_XTRA_DATA || mid == LOC_INJECT_PRED_ORBITS) {
				xtra_end(0, "resp error");
			}
			return;
		}
		if (res && mid == LOC_INJECT_UTC_TIME) {
			cur.busy = 0;
			return;
		}
		if (res) {
			cur.busy = 0;
			if (mid == LOC_START && sess == 1) {
				int own = sess_owner;
				sess = 0;
				sess_owner = 0;
				if (own == 1) {
					start_refused(err);
					return;
				}
			}
			fail("QMI error");
			return;
		}
		fails = 0;
		if (mid == LOC_START && sess == 1) {
			if (sess_owner == 1 && st_refused) {
				LOC_SAY("START accepted after %u refusals\n", st_refused);
			}
			st_tries = 0;
			st_gave_up = 0;
			st_next = 0;
			sess = 2;
			status_dirty = 1;
		}
		cur.got_resp = 1;
		cur.resp_at = now_ms();
		if (!cur.want_ind) {
			cur.busy = 0;
		}
		return;
	}
	if (mtype != QMI_INDICATION) {
		return;
	}
	if (cur.busy && cur.got_resp && cur.want_ind && mid == cur.id) {
		int xpart = (mid == LOC_INJECT_XTRA_DATA || mid == LOC_INJECT_PRED_ORBITS);
		if (xpart) {
			cur.busy = 0;
			xtra_ind(tl, tn);
			return;
		}
		if (mid == LOC_REG_MASTER) {
			const uint8_t *sv = tlv_find(tl, tn, 0x01, &l0);
			if (sv && l0 >= 4 && !(sv[0] | sv[1])) {
				n_master_ok++;
			}
		} else if (mid == LOC_SET_CONSTELL_REPORT) {
			const uint8_t *sv = tlv_find(tl, tn, 0x01, &l0);
			if (sv && l0 >= 4 && !(sv[0] | sv[1])) {
				n_measconfig_ok++;
			}
		} else if (mid == LOC_GET_ENGINE_LOCK && !cur.lk) {
			struct lk_val pv;
			lk_parse(tl, tn, &pv);
			int64_t pm = lk_mask(&pv);
			if (pm >= 0) {
				pds_lockmask = pm;
			}
		} else if (mid == LOC_INJECT_UTC_TIME) {
			const uint8_t *sv = tlv_find(tl, tn, 0x01, &l0);
			if (sv && l0 >= 4 && !(sv[0] | sv[1])) {
				n_time_ok++;
			}
		}
		cur.busy = 0;
		if (cur.lk) {
			lk_event(1, tl, tn);
		}
		return;
	}
	const uint8_t *v;
	uint16_t l = 0;
	switch (mid) {
	case LOC_IND_POSITION:
		on_position(tl, tn);
		break;
	case LOC_IND_SV_INFO: {
		if ((v = tlv_find(tl, tn, 0x10, &l)) != NULL && l >= 1 && last_nsv != v[0]) {
			last_nsv = v[0];
			status_dirty = 1;
		}
		struct loc_sv_sum ss;
		n_sv++;
		if (loc_sv_summary(tl, tn, &ss) == 0) {
			sv_last = ss;
			sv_have = 1;
			status_dirty = 1;
		}
		break;
	}
	case LOC_IND_ENGINE_STATE:
		if ((v = tlv_find(tl, tn, 0x01, &l)) != NULL && l >= 4) {
			engine = (unsigned)(v[0] | (v[1] << 8));
			status_dirty = 1;
		}
		break;
	case LOC_IND_FIX_SESSION:
		if ((v = tlv_find(tl, tn, 0x01, &l)) != NULL && l >= 4) {
			unsigned s = (unsigned)(v[0] | (v[1] << 8));
			if (s != 1 && sess == 2 && sess_owner == 1) {
				sess = 0;
			}
			status_dirty = 1;
		}
		break;
	case LOC_IND_INJECT_TIME_REQ:
		n_time_req++;
		status_dirty = 1;
		if (w_time && (sess == 1 || sess == 2) &&
		    (!time_last_inject || now_ms() - time_last_inject >= 10000)) {
			uint64_t ms = 0;
			if (time_ok(&ms)) {
				loc_enqueue(LOC_INJECT_UTC_TIME, NULL, 0, 1, "INJECT_UTC_TIME (req)");
			}
		}
		break;
	case LOC_IND_XTRA_REQ:
		n_xtra_req++;
		if ((v = tlv_find(tl, tn, 0x10, &l)) != NULL && l >= 8) {
			memcpy(&xt.max_file, v, 4);
			memcpy(&xt.max_part, v + 4, 4);
		}
		if (w_xtra[0] && (sess == 1 || sess == 2) && xt.state != 1 &&
		    (!xt.last_req || now_ms() - xt.last_req >= 60000)) {
			xt.last_req = now_ms();
			if (xtra_prepare("modem req")) {
				loc_enqueue(LOC_XTRA_GATE, NULL, 0, 0, "XTRA gate");
			}
		}
		status_dirty = 1;
		break;
	case LOC_IND_INJECT_POS_REQ:
		n_pos_req++;
		status_dirty = 1;
		break;
	default:
		break;
	}
}

static void
send_next(void)
{
	if (!cur.busy && lkq.pending && srv_up) {
		uint16_t ltxn = alloc_txn();
		lkq.pending = 0;
		bzero(&cur, sizeof(cur));
		cur.lk = 1;
		cur.id = lkq.id;
		cur.txn = ltxn;
		cur.want_ind = 1;
		cur.why = lkq.why;
		if (qmi_send_loc(ltxn, lkq.id, lkq.tl, lkq.tn) != 0) {
			lk_event(0, NULL, 0);
			return;
		}
		cur.busy = 1;
		cur.sent = now_ms();
		return;
	}
	if (cur.busy || !qn || !srv_up || (dropped && !after_drop)) {
		return;
	}
	if (q[0].id == LOC_XTRA_GATE) {
		if (xtra_send_part()) {
			return;
		}
		if (xt.state == 1) {
			xtra_end(0, "stopped");
		}
		memmove(q, q + 1, (size_t)(qn - 1) * sizeof(q[0]));
		qn--;
		send_next();
		return;
	}
	if (dropped) {
		after_drop--;
	}
	struct loc_req r = q[0];
	memmove(q, q + 1, (size_t)(qn - 1) * sizeof(q[0]));
	qn--;
	if (r.id == LOC_INJECT_UTC_TIME) {
		uint64_t ms = 0;
		if (!time_ok(&ms)) {
			return;
		}
		uint32_t unc = w_timeunc, o = 0;
		tlv_put(r.tl, &o, 0x01, &ms, 8);
		tlv_put(r.tl, &o, 0x02, &unc, 4);
		r.tn = (uint16_t)o;
		time_last_inject = now_ms();
		n_time_inj++;
	}
	uint16_t txn = alloc_txn();
	if (qmi_send_loc(txn, r.id, r.tl, r.tn) != 0) {
		fail("send failed");
		return;
	}
	bzero(&cur, sizeof(cur));
	cur.busy = 1;
	cur.id = r.id;
	cur.txn = txn;
	cur.want_ind = r.want_ind;
	cur.sent = now_ms();
	cur.why = r.why;
}

static int
lk_get_queued(void)
{
	for (int i = 0; i < qn; i++) {
		if (q[i].id == LOC_GET_ENGINE_LOCK) {
			return 1;
		}
	}
	return 0;
}

static void
loc_poll_step(void)
{
	uint64_t now = now_ms();

	if (!srv_up && (sweet_bb & SBB_LINK)) {
		uint32_t sn = 0, sp = 0, si = 0;
		if (sbb_server_svc(LOC_SVC, &sn, &sp, &si)) {
			on_server_up(LOC_SVC, si, sn, sp);
		}
	}

	if (now >= next_check || loc_reload_req) {
		loc_reload_req = 0;
		if (!fs_ready) {
			if (rootvnode != NULLVP && loc_vfs_exists("/private/var/local")) {
				fs_ready = 1;
				next_check = now + 10000;
				read_on();
			} else {
				next_check = now + 500;
			}
		} else {
			next_check = now + 10000;
			read_on();
		}
	}

	if (cur.busy) {
		if (!cur.got_resp && now - cur.sent > RESP_MS) {
			LOC_SAY("timeout resp 0x%04x %s\n", cur.id, cur.why);
			cur.busy = 0;
			if (cur.lk) {
				lk_event(0, NULL, 0);
			} else if (soft_id(cur.id)) {
				if (cur.id == LOC_INJECT_XTRA_DATA || cur.id == LOC_INJECT_PRED_ORBITS) {
					xtra_end(0, "no response");
				}
			} else {
				if (cur.id == LOC_START && sess == 1) {
					sess = 0;
				}
				fail("request timeout");
			}
		} else if (cur.got_resp && cur.want_ind && now - cur.resp_at > IND_MS) {
			LOC_SAY("timeout ind 0x%04x %s\n", cur.id, cur.why);
			cur.busy = 0;
			if (cur.lk) {
				lk_event(0, NULL, 0);
			} else if (cur.id == LOC_INJECT_XTRA_DATA || cur.id == LOC_INJECT_PRED_ORBITS) {
				xtra_end(0, "no indication");
			}
		}
	}

	int want_pds = 0, want_test = 0, hold = lk_hold(), allow_pds = 0;
	uint32_t ivl = 1000;
	lck_mtx_lock(&loc_lock);
	if (!pds_inited) {
		pdsemu_init(&pds);
		pds_inited = 1;
	}
	if (on_present && !dropped && srv_up) {
		want_pds = w_pds && pdsemu_want_session(&pds, &ivl);
		if (pds.auto_gen != st_gen) {
			st_gen = pds.auto_gen;
			st_tries = 0;
			st_gave_up = 0;
			if (st_next > st_last + START_RETRY_MIN_MS) {
				st_next = st_last + START_RETRY_MIN_MS;
			}
		}
		allow_pds = !st_gave_up && now >= st_next;
		if (w_session && sess_gen_done != on_gen && sess == 0 && !want_pds && !hold) {
			sess_gen_done = on_gen;
			want_test = 1;
		}
		if (w_probe && probe_gen_done != on_gen) {
			probe_gen_done = on_gen;
			if (!rev_sent) {
				uint8_t t[8];
				uint32_t o = 0, rev = 2;
				tlv_put(t, &o, 0x01, &rev, 4);
				loc_enqueue(LOC_INFORM_CLIENT_REV, t, (uint16_t)o, 0, "INFORM_CLIENT_REVISION 2");
				rev_sent = 1;
			}
			loc_enqueue(LOC_GET_SERVICE_REV, NULL, 0, 1, "GET_SERVICE_REVISION");
			loc_enqueue(LOC_GET_ENGINE_LOCK, NULL, 0, 1, "GET_ENGINE_LOCK");
			loc_enqueue(LOC_GET_FIX_CRITERIA, NULL, 0, 1, "GET_FIX_CRITERIA");
			loc_enqueue(LOC_GET_XTRA_SOURCE, NULL, 0, 1, "GET_XTRA_SOURCE");
		}
	}
	lck_mtx_unlock(&loc_lock);

	if (sess == 0 || sess == 3) {
		if (sess == 3 && !cur.busy && !qn) {
			sess = 0;
		}
		if (sess == 0 && want_pds && !hold && allow_pds) {
			session_start(1, ivl);
		} else if (sess == 0 && want_test) {
			session_start(2, 1000);
			test_until = now + (uint64_t)w_session * 1000u;
		}
	} else if (lk_restore_wanted()) {
		session_stop("engine lock restore");
	} else if (sess_owner == 0) {
		session_stop("no owner");
	} else if (sess_owner == 1 && !want_pds) {
		session_stop(!on_present || !w_pds ? "pds gone" : "locationd stopped");
	} else if (sess_owner == 2 && (now >= test_until || nfix_good >= 5 || !on_present || want_pds)) {
		session_stop("test done");
	} else if (sess_owner == 1 && ivl != sess_interval && sess == 2) {
		session_stop("interval changed");
	}
	if (!on_present && sess == 0) {
		qn = 0;
	}
	efs_poll();
	lk_poll();
	send_next();

	if (lockread_state == 1 && !(cur.busy && cur.id == LOC_GET_ENGINE_LOCK && !cur.lk) && !lk_get_queued()) {
		lockread_state = 2;
	}
	lck_mtx_lock(&loc_lock);
	pds_ind_flush_locked();
	lck_mtx_unlock(&loc_lock);
	pds_refusal_report();
	write_status();
}

static uint64_t
next_sleep_ms(void)
{
	uint64_t now = now_ms();
	uint64_t w = (next_check > now) ? (next_check - now) : 0;
	if (!fs_ready && w > 500) {
		w = 500;
	}
	if (cur.busy) {
		uint64_t tmo = cur.got_resp ? (cur.resp_at + IND_MS) : (cur.sent + RESP_MS);
		uint64_t d = (tmo > now) ? (tmo - now) : 10;
		if (d < w) {
			w = d;
		}
	} else if (qn > 0 || lkq.pending) {
		if (w > 50) {
			w = 50;
		}
	}
	if (efs_watch && efs_next > now && (efs_next - now) < w) {
		w = efs_next - now;
	}
	if (status_dirty) {
		uint64_t d = (status_at > now) ? (status_at - now) : 10;
		if (d < w) {
			w = d;
		}
	}
	if (sess == 2 && sess_owner == 2 && test_until > now && (test_until - now) < w) {
		w = test_until - now;
	}
	if (st_tries && !st_gave_up && st_next > now && (st_next - now) < w) {
		w = st_next - now;
	}
	if (w < 10) {
		w = 10;
	}
	return w;
}

static void
loc_thread(__unused void *param, __unused wait_result_t wr)
{
	LOC_SAY("worker thread up (SBB_LOC_PORT %#x)\n", SBB_LOC_PORT);
	for (;;) {
		for (unsigned k = 0; k < 64; k++) {
			lck_mtx_lock(&loc_lock);
			struct loc_pkt *p = pkt_first;
			if (p) {
				pkt_first = p->next;
				if (!pkt_first) {
					pkt_last = NULL;
				}
				pkt_q_cnt--;
			}
			lck_mtx_unlock(&loc_lock);
			if (!p) {
				break;
			}
			loc_handle_pkt(p);
			kfree_data(p, sizeof(*p) + p->n);
		}
		loc_poll_step();

		uint64_t wait_ms = next_sleep_ms();
		struct timespec ts;
		ts.tv_sec = (long)(wait_ms / 1000u);
		ts.tv_nsec = (long)((wait_ms % 1000u) * 1000000u);
		lck_mtx_lock(&loc_lock);
		if (!pkt_first && !loc_wake_flag) {
			(void)msleep(&loc_wake_flag, &loc_lock, PZERO, "sweetloc", &ts);
		}
		loc_wake_flag = false;
		lck_mtx_unlock(&loc_lock);
	}
}

/* ---- Sysctls & Init ---- */

static int
sysctl_loc_kernel SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int v = loc_active ? 1 : 0;
	return sysctl_io_number(req, v, sizeof(v), &v, NULL);
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_loc_kernel, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, sysctl_loc_kernel, "I",
    "redfin 1307: 1 = kernel QMI LOC + PDS bridge owns GNSS (sweetlocd unnecessary)");

static int
sysctl_loc_reload SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int v = 0, changed = 0;
	int e = sysctl_io_number(req, v, sizeof(v), &v, &changed);
	if (e == 0 && changed && v) {
		if (proc_suser(req->p) != 0) {
			return EPERM;
		}
		loc_reload_req = 1;
		sweet_loc_wake();
	}
	return e;
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_loc_reload, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, sysctl_loc_reload, "I",
    "redfin 1307: write 1 to re-read /var/local/loc.on immediately");

static int
sysctl_loc_stats SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[384];
	int n;
	lck_mtx_lock(&loc_lock);
	n = snprintf(buf, sizeof(buf),
	    "active %d srv %d(%u:%x) | on %d pds %d lock %s(%s) time %d xtra %s | "
	    "sess %d own %d | fix %u(good %u) ind %u sv %u | req %u clk %u xinj %u drop %u qdrop %u",
	    loc_active ? 1 : 0, srv_up, srv_node, srv_port, on_present, w_pds, lk_names[lk], lk_word(w_unlock),
	    w_time, xt.state == 2 ? "done" : xt.state == 1 ? "sending" : w_xtra[0] ? "idle" : "off",
	    sess, sess_owner, nfix_all, nfix_good, npos_sent, last_nsv,
	    pds_inited ? pds.nreq : 0u, n_time_ok, xt.n_inj, dropped, pkt_q_drop);
	lck_mtx_unlock(&loc_lock);
	if (n < 0) {
		n = 0;
	}
	return SYSCTL_OUT(req, buf, (size_t)n + 1);
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_loc_stats, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, sysctl_loc_stats, "A",
    "redfin 1307: kernel GNSS bridge state and counters");

void
sweet_loc_init(void)
{
	PE_parse_boot_argn("sweetlock", &sweetlock, sizeof(sweetlock));
	if (!sweetlock) {
		LOC_SAY("disabled by sweetlock=0\n");
		return;
	}
	if ((sweet_bb & (SBB_LINK | SBB_QMUX)) != (SBB_LINK | SBB_QMUX)) {
		LOC_SAY("disabled (needs sweetbb & 0x3, got 0x%x)\n", sweet_bb);
		return;
	}
	boot_t0_ms = sbb_ms();
	loc_active = true;
	thread_t th;
	if (kernel_thread_start(loc_thread, NULL, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
	} else {
		loc_active = false;
		LOC_SAY("failed to start kernel thread\n");
	}
}
#endif /* ARM64_BOARD_CONFIG_SWEET */
