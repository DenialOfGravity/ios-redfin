/*
 * KMV-02: In-kernel FPC TA engine replacing userland phone/fpc/sweetfpcd.
 * Talks directly to SweetMesa.cpp (sweet_mesa_kbackend_*) and sweet_qsee.c (QSEECOM + listeners),
 * with zero /dev/pmem usage and ~0 idle wakeups.
 *
 * Switch: kern.sweet_qsee_kernel (RW int, default 1; boot-arg sweetqseekernel=0 pins it off so userland
 * sweetfpcd can still attach to SweetMesaBridge as a fallback).
 * Preserves the exact SWCT v1 catacomb format and gatekeeper state (/var/local/tz/gk/handle-7e000001).
 */
#include <pexpert/arm64/board_config.h>

#if defined(ARM64_BOARD_CONFIG_SWEET)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/vnode.h>
#include <sys/kernel.h>
#include <sys/sysctl.h>
#include <sys/random.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <pexpert/pexpert.h>
#include <libkern/libkern.h>
#include "sweet_qsee.h"

extern kern_return_t kernel_thread_start(thread_continue_t, void *, thread_t *);
extern void thread_deallocate(thread_t);
extern int sweet_fpc_wait_edge_kern(int ms);

/* SweetMesa.cpp in-kernel backend hooks */
extern void sweet_mesa_kbackend_attach(void);
extern void sweet_mesa_kbackend_detach(void);
extern void sweet_mesa_kbackend_wake(void);
extern int sweet_mesa_kbackend_wait(uint32_t *seq, uint32_t *cmd, uint8_t *data, uint32_t *len, uint32_t cap, uint32_t timeout_ms);
extern int sweet_mesa_kbackend_reply(uint32_t seq, int32_t status, const uint8_t *data, uint32_t len);
extern int sweet_mesa_kbackend_event(uint32_t subtype, const uint8_t *data, uint32_t len);
extern uint32_t sweet_mesa_kbackend_flags(void);

void sweet_fpcd_boot_start(void);
int sweet_fpcd_is_active(void);

#define FSAY(fmt, ...)  printf("SWEET KFPCD: " fmt "\n", ##__VA_ARGS__)

/* ---- FPCD protocol constants (matching phone/fpc/fpcd_bridge.h & SweetMesa.cpp) ---- */
#define SMB_DATA_MAX            16376
#define SMB_SMALL_MAX           4096
#define SMB_REQ_HDR             12
#define SMB_UUID_MAGIC          0x50464d53u

#define FPCD_ABI_VERSION        2
#define FPCD_EV_MAGIC           0x44435046u
#define FPCD_OK                 0
#define FPCD_E_IO               (-5)
#define FPCD_E_BUSY             (-16)
#define FPCD_E_NOENT            (-2)
#define FPCD_E_INVAL            (-22)
#define FPCD_E_NOTREADY         (-35)
#define FPCD_E_NOTAUTH          (-13)
#define FPCD_E_UNSUPPORTED      (-45)

#define FPCD_FID_ALL            0xffffffffu
#define FPCD_CMD_STATUS         0x100
#define FPCD_CMD_WIPE_ALL       0x101
#define FPCD_CMD_PING           0x102
#define FPCD_CMD_CAT_PUT        0x110
#define FPCD_CMD_CAT_GET        0x111
#define FPCD_CMD_WAKEDET        0x120

#define FPCD_WD_PREMATCH        1u
#define FPCD_MM_EXTEND          1u
#define FPCD_MM_PREMATCHED      2u
#define FPCD_CAT_LOAD_MAGIC     0x4c435753u
#define FPCD_CAT_MAX            (1024 * 1024)
#define SWCT_MAGIC              0x54435753u
#define SWCT_VERSION            1

#define FPCD_EF_END_UNAUTH      1u
#define FPCD_MF_HAT_VERIFIED    1u
#define FPCD_MW_NO_ALLOW_FILE   1u
#define FPCD_MW_UNKNOWN_FID     2u
#define FPCD_MW_HAT_REFUSED     3u
#define FPCD_HAT_VERIFIED       0
#define FPCD_HAT_NONE           (-1)
#define FPCD_HAT_BAD            (-2)
#define FPCD_HAT_NO_VERIFIER    (-3)

#define CAT_DIR                 "/data/vendor_de/0/fpdata"
#define CAT_DB                  "user.db"
#define TA_DIR                  "/var/local/fpc/ta"
#define TA_FILE                 "fpctzappfingerprint"
#define ALLOW_MATCH_PATH        "/var/local/fpc/allow-match"

enum {
	FPCD_EV_FINGER_DOWN = 1, FPCD_EV_FINGER_UP, FPCD_EV_IMAGE, FPCD_EV_ENROL_PROGRESS,
	FPCD_EV_ENROL_DONE, FPCD_EV_ENROL_FAILED, FPCD_EV_NOMATCH, FPCD_EV_MATCH,
	FPCD_EV_MATCH_WITHHELD, FPCD_EV_TEMPLATES, FPCD_EV_OP_TIMEOUT, FPCD_EV_ERROR,
	FPCD_EV_TA_FRESH, FPCD_EV_PREMATCH, FPCD_EV_PREMATCH_NOMATCH
};

struct swct_hdr {
	uint32_t magic;
	uint16_t version, hdr_size;
	uint32_t total;
	uint32_t crc;
	uint32_t user;
	uint32_t gid;
	uint64_t dbid;
	uint32_t nfids, fids[5];
	uint32_t nfiles;
	uint32_t flags;
	char ta[16];
	uint32_t reserved[4];
};

struct fpcd_ids {
	uint32_t count;
	uint32_t ids[5];
};

struct fpcd_event {
	uint32_t magic;
	uint16_t version;
	uint16_t code;
	uint32_t evseq;
	uint32_t op_gen;
	int32_t status;
	uint32_t fid;
	int32_t score;
	uint32_t remaining;
	uint32_t samples;
	uint32_t flags;
	uint32_t n;
	uint32_t ids[5];
	uint32_t op;
	uint32_t percent;
	int32_t hat_status;
	uint32_t reserved;
};

struct fpcd_status {
	uint32_t abi, appid, op, op_gen, finger_on, allow_match;
	uint32_t captures, good_images, matches, nomatches, withheld;
	struct fpcd_ids ids;
};

static inline uint32_t rd_u32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline void put_u32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static inline void put_u64(uint8_t *p, uint64_t v)
{
	put_u32(p, (uint32_t)v); put_u32(p + 4, (uint32_t)(v >> 32));
}

static uint32_t
fpcd_ev_subtype(unsigned code)
{
	switch (code) {
	case FPCD_EV_TEMPLATES: return 0xa;
	case FPCD_EV_MATCH: return 0xb;
	default: return 0x1;
	}
}

static uint64_t
now_ms(void)
{
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000000ULL;
}

static void
sleep_ms(uint32_t ms)
{
	uint64_t dl;
	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &dl);
	static int slp_chan;
	(void)assert_wait_deadline(&slp_chan, THREAD_UNINT, dl);
	(void)thread_block(THREAD_CONTINUE_NULL);
}

static uint32_t
crc32_le(const uint8_t *p, size_t n)
{
	uint32_t c = 0xffffffffu;
	while (n--) {
		c ^= *p++;
		for (int k = 0; k < 8; k++) {
			c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1)));
		}
	}
	return ~c;
}

/* ---- State ---- */
enum { OP_NONE = 0, OP_ENROL = 1, OP_MATCH = 2, OP_DETECT = 3 };
enum { JOB_RESET = 1, JOB_ENROL_BEGIN, JOB_DELETE, JOB_WIPE_ALL, JOB_NOCATACOMB };

static LCK_GRP_DECLARE(kfpcd_grp, "sweet_fpcd");
static LCK_MTX_DECLARE(ta_mx, &kfpcd_grp);
static LCK_MTX_DECLARE(st_mx, &kfpcd_grp);

static int g_qsee_kernel = 1;       /* kern.sweet_qsee_kernel (default 1; boot-arg sweetqseekernel=0 pins off) */
static int g_qsee_pinned;
static int g_running, g_stop, g_attached, g_threads_alive;
static uint32_t g_appid;
static int g_ta_resident, g_sensor_ok;

static struct {
	int op, running;
	uint32_t gen, evseq, gid;
	int finger_on, wakedet, fdet, prematch, prematched, pm_have, extend;
	uint32_t up_seq, pm_up;
	int held_image;
	uint64_t held_at;
	uint32_t ids[5], nids;
	uint32_t pre_ids[5], pre_n;
	int ids_valid;
	uint64_t dbid;
	int dbid_valid;
	uint32_t captures, good_images, matches, nomatches, withheld;
	struct fpcd_event last_match;
	int have_last_match;
	uint32_t enrol_samples, enrol_rem;
	int enrol_ready, enrol_auth_err;
} S;

#define JQ_N 16
struct kjob { int kind; uint32_t arg, gen; };
static struct kjob jq[JQ_N];
static unsigned jq_head, jq_tail;

static struct qsee_vfs g_cat_vfs;
static int g_cat_vfs_ready;
static uint8_t *g_cat_out;
static uint32_t g_cat_out_len;
static uint8_t *g_cat_in;
static uint32_t g_cat_in_total, g_cat_in_have;

static uint64_t g_auth_challenge;

static int
file_exists(const char *path)
{
	vnode_t vp = NULLVP;
	vfs_context_t ctx = vfs_context_kernel();
	if (vnode_open(path, FREAD, 0, 0, &vp, ctx) == 0) {
		vnode_close(vp, FREAD, ctx);
		return 1;
	}
	return 0;
}

static void
ev_send2(unsigned code, int32_t status, uint32_t fid, int32_t score, uint32_t remaining, uint32_t samples,
    uint32_t flags, uint32_t op, uint32_t pct, int32_t hat_st)
{
	struct fpcd_event ev;
	bzero(&ev, sizeof(ev));
	ev.magic = FPCD_EV_MAGIC;
	ev.version = FPCD_ABI_VERSION;
	ev.code = (uint16_t)code;
	lck_mtx_lock(&st_mx);
	ev.evseq = ++S.evseq;
	ev.op_gen = S.gen;
	if (code == FPCD_EV_TEMPLATES) {
		ev.n = S.nids;
		memcpy(ev.ids, S.ids, sizeof(ev.ids));
	}
	lck_mtx_unlock(&st_mx);
	ev.status = status;
	ev.fid = fid;
	ev.score = score;
	ev.remaining = remaining;
	ev.samples = samples;
	ev.flags = flags;
	ev.op = op;
	ev.percent = pct;
	ev.hat_status = hat_st;
	(void)sweet_mesa_kbackend_event(fpcd_ev_subtype(code), (const uint8_t *)&ev, sizeof(ev));
}

static void
ev_send(unsigned code, int32_t status, uint32_t fid, int32_t score, uint32_t remaining, uint32_t samples, uint32_t flags)
{
	lck_mtx_lock(&st_mx);
	uint32_t op = (uint32_t)S.op;
	lck_mtx_unlock(&st_mx);
	ev_send2(code, status, fid, score, remaining, samples, flags, op, 0, 0);
}

/* ---- TA helpers (caller holds ta_mx) ---- */
static void
dbid_refresh(void)
{
	if (!g_appid) return;
	uint8_t d[FPC_SENSOR_LEN] = { 0 };
	int32_t st = 0;
	if (sweet_qsee_fpc_bio(g_appid, d, 10, &st) == 0 && st == 0) {
		uint64_t id = (uint64_t)rd_u32(d + 0x10) | ((uint64_t)rd_u32(d + 0x14) << 32);
		lck_mtx_lock(&st_mx);
		S.dbid = id;
		S.dbid_valid = 1;
		lck_mtx_unlock(&st_mx);
	}
}

static int
ids_refresh(void)
{
	if (!g_appid) return -1;
	uint32_t list[5] = { 0 }, n = 0;
	int32_t st = 0;
	if (sweet_qsee_fpc_get_ids(g_appid, list, &n, &st) != 0 || st != 0) return -1;
	lck_mtx_lock(&st_mx);
	S.nids = n;
	memcpy(S.ids, list, sizeof(S.ids));
	S.ids_valid = 1;
	lck_mtx_unlock(&st_mx);
	return 0;
}

static int
fid_listed(uint32_t fid)
{
	int found = 0;
	lck_mtx_lock(&st_mx);
	for (uint32_t i = 0; i < S.nids && i < 5; i++) {
		if (S.ids[i] == fid) { found = 1; break; }
	}
	lck_mtx_unlock(&st_mx);
	return found;
}

static int
ta_set_gid(uint32_t gid, int32_t *st)
{
	uint8_t d[FPC_SENSOR_LEN] = { 0 };
	put_u32(d + 0xc, gid);
	return sweet_qsee_fpc_bio(g_appid, d, 9, st);
}

static int
ta_load_empty_db(int32_t *st)
{
	uint8_t d[FPC_SENSOR_LEN] = { 0 };
	return sweet_qsee_fpc_bio(g_appid, d, 6, st);
}

static int
ta_sensor_init(void)
{
	uint8_t d[FPC_SENSOR_LEN] = { 0 };
	int32_t st = 0;
	int r = sweet_qsee_fpc_sensor_cmd(g_appid, d, 0, &st);
	if (r && r != 5) return r;
	bzero(d, sizeof(d));
	r = sweet_qsee_fpc_sensor_cmd(g_appid, d, 5, &st);
	if (r && r != 5) return r;
	g_sensor_ok = 1;
	return 0;
}

static void
auth_challenge_set(void)
{
	int32_t st = 0;
	read_random(&g_auth_challenge, sizeof(g_auth_challenge));
	if (!g_auth_challenge) g_auth_challenge = 1;
	(void)sweet_qsee_fpc_set_auth_challenge(g_appid, g_auth_challenge, &st);
}

static int32_t
fpcd_verify_hat(void)
{
	uint8_t hat[QSEE_HAT_LEN] = { 0 };
	int32_t st = 0;
	uint64_t ch = g_auth_challenge;
	g_auth_challenge = 0;
	if (sweet_qsee_fpc_get_auth_result(g_appid, hat, &st) != 0 || st != 0) {
		return FPCD_HAT_NONE;
	}
	struct qsee_hat_info hi;
	sweet_qsee_hat_parse(hat, &hi);
	bzero(hat, sizeof(hat));
	if (hi.version != 0 || hi.authenticator_type != 2 || hi.challenge != ch) {
		return FPCD_HAT_BAD;
	}
	/* Same policy as sweetfpcd built-in "none" verifier (kern.sweet_mesa_match=2 accepts unverified HAT) */
	return FPCD_HAT_NO_VERIFIER;
}

static int
match_deliver_as(unsigned code, int32_t ta_st, uint32_t fid, int32_t score, uint32_t attempts, int32_t hat)
{
	int listed = fid_listed(fid);
	int allow = file_exists(ALLOW_MATCH_PATH);
	if (!listed) {
		lck_mtx_lock(&st_mx); S.withheld++; lck_mtx_unlock(&st_mx);
		ev_send2(FPCD_EV_MATCH_WITHHELD, ta_st, fid, score, 0, attempts, FPCD_MW_UNKNOWN_FID, OP_MATCH, 0, hat);
		return 0;
	}
	if (!allow) {
		lck_mtx_lock(&st_mx); S.withheld++; lck_mtx_unlock(&st_mx);
		ev_send2(FPCD_EV_MATCH_WITHHELD, ta_st, fid, score, 0, attempts, FPCD_MW_NO_ALLOW_FILE, OP_MATCH, 0, hat);
		return 0;
	}
	uint32_t mflags = (hat == FPCD_HAT_VERIFIED) ? FPCD_MF_HAT_VERIFIED : 0;
	lck_mtx_lock(&st_mx);
	S.matches++;
	bzero(&S.last_match, sizeof(S.last_match));
	S.last_match.magic = FPCD_EV_MAGIC;
	S.last_match.version = FPCD_ABI_VERSION;
	S.last_match.code = (uint16_t)code;
	S.last_match.op_gen = S.gen;
	S.last_match.status = ta_st;
	S.last_match.fid = fid;
	S.last_match.score = score;
	S.last_match.samples = attempts;
	S.last_match.flags = mflags;
	S.last_match.op = OP_MATCH;
	S.last_match.hat_status = hat;
	S.have_last_match = 1;
	lck_mtx_unlock(&st_mx);
	ev_send2(code, ta_st, fid, score, 0, attempts, mflags, OP_MATCH, 0, hat);
	return 1;
}

/* ---- Capture callbacks & ops ---- */
struct capctx { uint32_t gen; };

static int
cancelled(uint32_t gen)
{
	lck_mtx_lock(&st_mx);
	int c = g_stop || S.gen != gen || S.op == OP_NONE;
	lck_mtx_unlock(&st_mx);
	return c;
}

static void
finger_set(int on)
{
	lck_mtx_lock(&st_mx);
	int prev = S.finger_on;
	S.finger_on = on;
	if (!on && prev) {
		S.up_seq++;
	}
	lck_mtx_unlock(&st_mx);
	if (on != prev) {
		ev_send(on ? FPCD_EV_FINGER_DOWN : FPCD_EV_FINGER_UP, 0, 0, 0, 0, 0, 0);
	}
}

static int cap_stop(void *c) { return cancelled(((struct capctx *)c)->gen); }
static void cap_lock(void *c) { (void)c; lck_mtx_lock(&ta_mx); }
static void cap_unlock(void *c) { (void)c; lck_mtx_unlock(&ta_mx); }
static void cap_wake(void *c, long ms) { (void)c; if (ms > FPC_EARLY_WAKE_MS) finger_set(1); }
static int cap_idle(void *c, long ms, int in_cmd2)
{
	(void)c;
	long thresh = in_cmd2 ? FPC_EARLY_WAKE_MS : 150;
	if (ms >= thresh) {
		finger_set(0);
	}
	lck_mtx_lock(&st_mx);
	int on = S.finger_on;
	lck_mtx_unlock(&st_mx);
	return on;
}
static void cap_retry(void *c, int32_t st4) {
	(void)c;
	lck_mtx_lock(&st_mx);
	int on = S.finger_on;
	lck_mtx_unlock(&st_mx);
	if (st4 == 2 || (st4 == 3 && on)) {
		ev_send(FPCD_EV_IMAGE, st4, 0, 0, 0, 0, 0);
	}
}

static int
capture_once(uint32_t gen, int32_t *st4, long deadline_ms)
{
	struct capctx ctx = { .gen = gen };
	struct fpc_hal_cb cb;
	bzero(&cb, sizeof(cb));
	cb.ctx = &ctx;
	cb.slice_ms = 50;
	cb.cap3_ms = 0;
	lck_mtx_lock(&st_mx);
	if (S.wakedet && S.op == OP_DETECT && S.gen == gen) {
		cb.edge_ms = 2000;
	} else {
		cb.edge_ms = 500;
	}
	lck_mtx_unlock(&st_mx);
	cb.stop = cap_stop;
	cb.wake = cap_wake;
	cb.idle = cap_idle;
	cb.retry = cap_retry;
	cb.lock = cap_lock;
	cb.unlock = cap_unlock;

	int rounds = 0;
	lck_mtx_lock(&st_mx); S.captures++; lck_mtx_unlock(&st_mx);
	int r = sweet_qsee_fpc_capture_hal(g_appid, deadline_ms, &cb, st4, &rounds);
	if (r == FPC_HAL_GOOD) {
		lck_mtx_lock(&st_mx); S.good_images++; lck_mtx_unlock(&st_mx);
		finger_set(1);
	}
	return r;
}

static int
bio_update_template(void)
{
	uint8_t d[FPC_SENSOR_LEN] = { 0 };
	int32_t st = 0;
	int r = sweet_qsee_fpc_bio(g_appid, d, 4, &st);
	if (!r && !st && rd_u32(d + 0xc) != 0) {
		ids_refresh();
		dbid_refresh();
		return 1;
	}
	return 0;
}

static void
run_enrol(uint32_t gen)
{
	/* Wait up to 5 s for JOB_ENROL_BEGIN to finish */
	uint64_t t0 = now_ms();
	while (!cancelled(gen)) {
		lck_mtx_lock(&st_mx);
		int ready = S.enrol_ready, err = S.enrol_auth_err;
		lck_mtx_unlock(&st_mx);
		if (ready) break;
		if (err || now_ms() - t0 > 5000) {
			ev_send(FPCD_EV_ENROL_FAILED, err ? FPCD_E_NOTAUTH : FPCD_E_IO, 0, 0, 0, 0,
			    err ? FPCD_EF_END_UNAUTH : 0);
			return;
		}
		sleep_ms(20);
	}
	uint32_t samples = 0;
	while (!cancelled(gen)) {
		int32_t st4 = 0;
		int cr = capture_once(gen, &st4, 120000);
		if (cr == FPC_HAL_CANCEL) return;
		if (cr == FPC_HAL_TIMEOUT) { ev_send(FPCD_EV_OP_TIMEOUT, 0, 0, 0, 0, samples, 0); return; }
		if (cr != FPC_HAL_GOOD) { ev_send(FPCD_EV_ERROR, st4, 0, 0, 0, samples, 0); return; }

		uint8_t d[FPC_SENSOR_LEN] = { 0 };
		int32_t est = 0;
		lck_mtx_lock(&ta_mx);
		int r = sweet_qsee_fpc_bio(g_appid, d, 1, &est);
		lck_mtx_unlock(&ta_mx);
		if (r) { ev_send(FPCD_EV_ERROR, r, 0, 0, 0, samples, 0); return; }

		uint32_t rem = rd_u32(d + 0xc);
		if (est == 0 || est == 1) samples++;
		uint32_t pct = (est == 0) ? 100 : (samples + rem ? (samples * 100) / (samples + rem) : 0);
		if (pct > 100) pct = 100;
		FSAY("enrol: est=%d rem=%u samples=%u pct=%u", est, rem, samples, pct);
		if (est == 0) {
			ev_send2(FPCD_EV_ENROL_PROGRESS, 0, 0, 0, 0, samples, 0, OP_ENROL, 100, 0);
			uint8_t ed[FPC_SENSOR_LEN] = { 0 };
			int32_t endst = 0;
			lck_mtx_lock(&ta_mx);
			int er = sweet_qsee_fpc_bio(g_appid, ed, 2, &endst);
			uint32_t fid = rd_u32(ed + 0xc);
			ids_refresh();
			dbid_refresh();
			if (er || endst) {
				/* Remove any stray unauthorised template left behind by the TA */
				uint32_t stray[5] = { 0 }, ns = 0;
				lck_mtx_lock(&st_mx);
				for (uint32_t i = 0; i < S.nids && i < 5; i++) {
					int old = 0;
					for (uint32_t j = 0; j < S.pre_n && j < 5; j++) {
						if (S.pre_ids[j] == S.ids[i]) old = 1;
					}
					if (!old) stray[ns++] = S.ids[i];
				}
				lck_mtx_unlock(&st_mx);
				for (uint32_t i = 0; i < ns; i++) {
					(void)sweet_qsee_fpc_delete(g_appid, stray[i]);
				}
				if (ns) {
					ids_refresh();
					dbid_refresh();
				}
			}
			lck_mtx_unlock(&ta_mx);
			if (er || endst || !fid) {
				ev_send(FPCD_EV_ENROL_FAILED, endst == -1 ? FPCD_E_NOTAUTH : (endst ? endst : FPCD_E_IO),
				    0, 0, 0, samples, endst == -1 ? FPCD_EF_END_UNAUTH : 0);
				ev_send(FPCD_EV_TEMPLATES, 0, 0, 0, 0, 0, 0);
			} else {
				ev_send2(FPCD_EV_ENROL_DONE, 0, fid, 0, 0, samples, 0, OP_ENROL, 100, 0);
				ev_send(FPCD_EV_TEMPLATES, 0, fid, 0, 0, 0, 0);
			}
			return;
		}
		if (est == 1 || est == 4 || est == 5 || est == 6) {
			ev_send2(FPCD_EV_ENROL_PROGRESS, est, 0, 0, rem, samples, 0, OP_ENROL, pct, 0);
		} else {
			ev_send(FPCD_EV_ENROL_FAILED, est, 0, 0, rem, samples, 0);
			return;
		}
	}
}

static void
run_match(uint32_t gen)
{
	uint32_t attempts = 0, last_up = 0, io_touch = 0;
	int have_last = 0, io_retries = 0;

	lck_mtx_lock(&st_mx);
	int ext = S.extend;
	int use_held = (!ext && S.held_image && now_ms() - S.held_at <= 1500);
	S.held_image = 0;
	int pm = S.prematched && !ext;
	if (pm) {
		have_last = 1;
		last_up = S.pm_up;
		use_held = 0;
	}
	S.prematched = 0;
	lck_mtx_unlock(&st_mx);

	while (!cancelled(gen)) {
		if (use_held) {
			use_held = 0;
			finger_set(1);
		} else {
			int32_t st4 = 0;
			int cr = capture_once(gen, &st4, 120000);
			if (cr == FPC_HAL_CANCEL) return;
			if (cr == FPC_HAL_TIMEOUT) { ev_send(FPCD_EV_OP_TIMEOUT, 0, 0, 0, 0, attempts, 0); return; }
			if (cr != FPC_HAL_GOOD) { ev_send(FPCD_EV_ERROR, st4, 0, 0, 0, attempts, 0); return; }
		}

		lck_mtx_lock(&st_mx);
		uint32_t up_now = S.up_seq;
		int same_touch = have_last && up_now == last_up;
		lck_mtx_unlock(&st_mx);
		if (up_now != io_touch) {
			io_touch = up_now;
			io_retries = 0;
		}
		if (same_touch) {
			FSAY("match: same_touch drop (up=%u ext=%d)", up_now, ext);
			continue;
		}

		int reident_left = 1;
		for (;;) {
			uint8_t d[FPC_SENSOR_LEN] = { 0 };
			int32_t ist = 0;
			lck_mtx_lock(&ta_mx);
			auth_challenge_set();
			int r = sweet_qsee_fpc_bio(g_appid, d, 3, &ist);
			uint32_t fid = rd_u32(d + 0xc);
			uint32_t tres = rd_u32(d + 0x1c);
			int32_t score = (int32_t)rd_u32(d + 0x20);
			int is_match = (!r && ist == 0 && (tres != 0 || fid != 0));
			int32_t hat = is_match ? fpcd_verify_hat() : FPCD_HAT_NONE;
			g_auth_challenge = 0;
			lck_mtx_unlock(&ta_mx);

			if (r) { ev_send(FPCD_EV_ERROR, r, 0, 0, 0, attempts, 0); return; }
			FSAY("identify: ist=%d fid=%#x score=%d cov=%u qual=%u tres=%u ext=%d",
			    ist, fid, score, rd_u32(d + 0x10), rd_u32(d + 0x14), tres, ext);
			if (ist == -6 && reident_left > 0 && !cancelled(gen)) {
				reident_left--;
				continue;
			}
			if (ist == -6 && io_retries < 2 && !cancelled(gen)) {
				io_retries++;
				sleep_ms(80);
				break; /* re-capture without counting as a failed attempt */
			}
			attempts++;
			if (ist == 0 && tres == 0 && fid == 0) {
				/* TA no-match (status 0, result 0, fid 0): keep MatchMode running for next touch after lift */
				lck_mtx_lock(&st_mx);
				S.nomatches++;
				last_up = S.up_seq;
				lck_mtx_unlock(&st_mx);
				have_last = 1;
				ev_send2(FPCD_EV_NOMATCH, 0, 0, score, 0, attempts, 0, OP_MATCH, 0, 0);
				lck_mtx_lock(&ta_mx);
				int tpl_upd = bio_update_template();
				lck_mtx_unlock(&ta_mx);
				if (tpl_upd) ev_send(FPCD_EV_TEMPLATES, 0, 0, 0, 0, 0, 0);
				break;
			}
			if (ist == 0) {
				match_deliver_as(FPCD_EV_MATCH, 0, fid, score, attempts, hat);
				/* Update template AFTER delivering match so unlock latency is not delayed */
				lck_mtx_lock(&ta_mx);
				int tpl_upd = bio_update_template();
				lck_mtx_unlock(&ta_mx);
				if (tpl_upd) ev_send(FPCD_EV_TEMPLATES, 0, fid, 0, 0, 0, 0);
				if (!ext) return;
				/* Extend-enrolment (Settings phase 2): keep matching one result per touch until Cancel */
				lck_mtx_lock(&st_mx);
				last_up = S.up_seq;
				lck_mtx_unlock(&st_mx);
				have_last = 1;
				break;
			}
			lck_mtx_lock(&st_mx);
			S.nomatches++;
			last_up = S.up_seq;
			lck_mtx_unlock(&st_mx);
			have_last = 1;
			ev_send2(FPCD_EV_NOMATCH, ist, fid, score, 0, attempts, 0, OP_MATCH, 0, 0);
			if (ist > 0) {
				lck_mtx_lock(&ta_mx);
				int tpl_upd = bio_update_template();
				lck_mtx_unlock(&ta_mx);
				if (tpl_upd) ev_send(FPCD_EV_TEMPLATES, 0, 0, 0, 0, 0, 0);
			}
			break;
		}
	}
}

static void
prematch_attempt(uint32_t gen)
{
	lck_mtx_lock(&st_mx);
	uint32_t up = S.up_seq;
	int same = S.pm_have && S.pm_up == up;
	lck_mtx_unlock(&st_mx);
	if (same) {
		sleep_ms(40);
		return;
	}
	for (int pass = 0; pass < 2 && !cancelled(gen); pass++) {
		uint8_t d[FPC_SENSOR_LEN] = { 0 };
		int32_t ist = 0;
		lck_mtx_lock(&ta_mx);
		auth_challenge_set();
		int r = sweet_qsee_fpc_bio(g_appid, d, 3, &ist);
		uint32_t fid = rd_u32(d + 0xc);
		uint32_t cov = rd_u32(d + 0x10);
		uint32_t tres = rd_u32(d + 0x1c);
		int32_t score = (int32_t)rd_u32(d + 0x20);
		int is_match = (!r && ist == 0 && (tres != 0 || fid != 0));
		int32_t hat = is_match ? fpcd_verify_hat() : FPCD_HAT_NONE;
		g_auth_challenge = 0;
		lck_mtx_unlock(&ta_mx);
		if (r || cancelled(gen)) return;
		if (ist == -6 && pass == 0) {
			continue;
		}
		lck_mtx_lock(&st_mx);
		S.pm_have = 1;
		S.pm_up = up;
		lck_mtx_unlock(&st_mx);
		if (is_match) {
			match_deliver_as(FPCD_EV_PREMATCH, 0, fid, score, 1, hat);
		} else if (ist == 0 && cov >= 50) {
			lck_mtx_lock(&st_mx); S.nomatches++; lck_mtx_unlock(&st_mx);
			ev_send2(FPCD_EV_PREMATCH_NOMATCH, 0, 0, score, 0, cov, 0, OP_DETECT, 0, 0);
		}
		if (ist >= 0) {
			lck_mtx_lock(&ta_mx);
			int tpl_upd = bio_update_template();
			lck_mtx_unlock(&ta_mx);
			if (tpl_upd) ev_send(FPCD_EV_TEMPLATES, 0, fid, 0, 0, 0, 0);
		}
		break;
	}
}

static void
run_detect(uint32_t gen)
{
	while (!cancelled(gen)) {
		int32_t st4 = 0;
		lck_mtx_lock(&st_mx);
		int wd0 = S.wakedet;
		lck_mtx_unlock(&st_mx);
		int cr = capture_once(gen, &st4, 0);
		if (cr == FPC_HAL_CANCEL) return;
		if (cr == FPC_HAL_GOOD) {
			lck_mtx_lock(&st_mx);
			int pmode = wd0 && S.prematch;
			int hold = !pmode && wd0;
			if (hold) {
				S.held_image = 1;
				S.held_at = now_ms();
			}
			lck_mtx_unlock(&st_mx);
			if (pmode) {
				prematch_attempt(gen);
			} else if (hold) {
				/* Keep wake image in TA up to 1500 ms for the upcoming MatchMode */
				uint64_t t0 = now_ms();
				while (!cancelled(gen) && now_ms() - t0 < 1500) {
					lck_mtx_lock(&st_mx);
					int still = S.held_image;
					lck_mtx_unlock(&st_mx);
					if (!still) break;
					sleep_ms(30);
				}
			}
		} else if (cr != FPC_HAL_TIMEOUT) {
			sleep_ms(100);
		}
	}
}

static void
kfpcd_capture_thread(__unused void *arg, __unused wait_result_t wr)
{
	for (;;) {
		lck_mtx_lock(&st_mx);
		while (!g_stop && S.op == OP_NONE) {
			if (S.wakedet) {
				S.op = OP_DETECT;
				S.gen++;
				break;
			}
			(void)msleep(&S.op, &st_mx, PZERO, "kfpcd_cap", NULL);
		}
		if (g_stop) {
			lck_mtx_unlock(&st_mx);
			break;
		}
		int op = S.op;
		uint32_t gen = S.gen;
		S.running = 1;
		lck_mtx_unlock(&st_mx);

		if (op == OP_ENROL) run_enrol(gen);
		else if (op == OP_MATCH) run_match(gen);
		else if (op == OP_DETECT) run_detect(gen);

		lck_mtx_lock(&st_mx);
		S.running = 0;
		if (S.gen == gen) S.op = OP_NONE;
		wakeup(&S.running);
		lck_mtx_unlock(&st_mx);
	}
	lck_mtx_lock(&st_mx);
	if (g_threads_alive > 0 && --g_threads_alive == 0) wakeup(&g_threads_alive);
	lck_mtx_unlock(&st_mx);
}

static void
op_set_nowait(int op)
{
	lck_mtx_lock(&st_mx);
	S.op = op;
	S.gen++;
	wakeup(&S.op);
	lck_mtx_unlock(&st_mx);
	(void)sweet_fpc_wait_edge_kern(0); /* kick edge waiter immediately */
}

static int
job_post(int kind, uint32_t arg)
{
	lck_mtx_lock(&st_mx);
	unsigned nxt = (jq_tail + 1) % JQ_N;
	if (nxt == jq_head) {
		lck_mtx_unlock(&st_mx);
		return -1;
	}
	jq[jq_tail].kind = kind;
	jq[jq_tail].arg = arg;
	jq[jq_tail].gen = S.gen;
	jq_tail = nxt;
	wakeup(&jq_head);
	lck_mtx_unlock(&st_mx);
	return 0;
}

static void
jobs_drain(void)
{
	for (int i = 0; i < 300; i++) {
		lck_mtx_lock(&st_mx);
		int empty = (jq_head == jq_tail);
		lck_mtx_unlock(&st_mx);
		if (empty) break;
		sleep_ms(10);
	}
	lck_mtx_lock(&ta_mx);
	lck_mtx_unlock(&ta_mx);
}

static void
kfpcd_worker_thread(__unused void *arg, __unused wait_result_t wr)
{
	for (;;) {
		lck_mtx_lock(&st_mx);
		while (!g_stop && jq_head == jq_tail) {
			(void)msleep(&jq_head, &st_mx, PZERO, "kfpcd_wrk", NULL);
		}
		if (g_stop) {
			lck_mtx_unlock(&st_mx);
			break;
		}
		struct kjob j = jq[jq_head];
		jq_head = (jq_head + 1) % JQ_N;
		lck_mtx_unlock(&st_mx);

		int32_t st = 0;
		lck_mtx_lock(&ta_mx);
		switch (j.kind) {
		case JOB_RESET:
			(void)ta_sensor_init();
			break;
		case JOB_ENROL_BEGIN: {
			lck_mtx_lock(&st_mx);
			int stale = (S.gen != j.gen || S.op != OP_ENROL);
			lck_mtx_unlock(&st_mx);
			if (stale) break;
			int ar = sweet_qsee_fpc_authorize_enrol(g_appid, &st);
			if (ar == 0) {
				(void)ta_set_gid(j.arg, &st);
				uint8_t d[FPC_SENSOR_LEN] = { 0 };
				int br = sweet_qsee_fpc_bio(g_appid, d, 0, &st);
				lck_mtx_lock(&st_mx);
				if (S.gen == j.gen && S.op == OP_ENROL) {
					S.enrol_ready = (!br && !st);
					S.enrol_auth_err = (!S.enrol_ready);
				}
				lck_mtx_unlock(&st_mx);
			} else {
				FSAY("enrol authorize failed step=%d st=%d", ar, st);
				lck_mtx_lock(&st_mx);
				if (S.gen == j.gen && S.op == OP_ENROL) {
					S.enrol_auth_err = 1;
				}
				lck_mtx_unlock(&st_mx);
			}
			break;
		}
		case JOB_DELETE:
			if (j.arg == FPCD_FID_ALL) {
				uint32_t list[5] = { 0 }, n = 0;
				if (sweet_qsee_fpc_get_ids(g_appid, list, &n, &st) == 0 && st == 0) {
					for (uint32_t i = 0; i < n; i++) (void)sweet_qsee_fpc_delete(g_appid, list[i]);
				}
			} else {
				(void)sweet_qsee_fpc_delete(g_appid, j.arg);
			}
			ids_refresh();
			dbid_refresh();
			lck_mtx_unlock(&ta_mx);
			ev_send(FPCD_EV_TEMPLATES, 0, 0, 0, 0, 0, 0);
			continue;
		case JOB_WIPE_ALL: {
			uint32_t list[5] = { 0 }, n = 0;
			if (sweet_qsee_fpc_get_ids(g_appid, list, &n, &st) == 0 && st == 0) {
				for (uint32_t i = 0; i < n; i++) (void)sweet_qsee_fpc_delete(g_appid, list[i]);
			}
			ids_refresh();
			dbid_refresh();
			lck_mtx_unlock(&ta_mx);
			ev_send(FPCD_EV_TEMPLATES, 0, 0, 0, 0, 0, 0);
			continue;
		}
		case JOB_NOCATACOMB:
			(void)ta_load_empty_db(&st);
			(void)ta_set_gid(0, &st);
			ids_refresh();
			dbid_refresh();
			break;
		}
		lck_mtx_unlock(&ta_mx);
	}
	lck_mtx_lock(&st_mx);
	if (g_threads_alive > 0 && --g_threads_alive == 0) wakeup(&g_threads_alive);
	lck_mtx_unlock(&st_mx);
}

/* ---- Catacomb (SWCT v1, identical to sweetfpcd.c) ---- */
static void
cat_vfs_setup(void)
{
	if (!g_cat_vfs_ready) {
		sweet_qsee_vfs_init(&g_cat_vfs, CAT_DIR, FPCD_CAT_MAX - 4096);
		g_cat_vfs_ready = 1;
	}
}

static void
cat_free(uint8_t **b, uint32_t *len)
{
	if (*b && *len) {
		bzero(*b, *len);
		kfree_data(*b, *len);
	}
	*b = NULL;
	*len = 0;
}

static int
h_cat_prepare(const uint8_t *in, uint32_t in_len, uint8_t *out, uint32_t *out_len)
{
	uint32_t user = in_len >= 4 ? rd_u32(in) : 0;
	int32_t st = 0;
	if (!g_appid) return FPCD_E_NOTREADY;
	cat_vfs_setup();
	cat_free(&g_cat_out, &g_cat_out_len);
	lck_mtx_lock(&ta_mx);
	int r = sweet_qsee_fpc_db_cmd(g_appid, QSEE_FPC_DB_STORE, CAT_DIR "/" CAT_DB ".bak", &g_cat_vfs, &st);
	if (!r && !st && sweet_qsee_vfs_get(&g_cat_vfs, CAT_DB ".bak")) {
		sweet_qsee_vfs_rename(&g_cat_vfs, CAT_DB ".bak", CAT_DB);
	}
	ids_refresh();
	dbid_refresh();
	lck_mtx_unlock(&ta_mx);
	if (r || st) {
		put_u32(out, (uint32_t)st); *out_len = 4;
		return FPCD_E_IO;
	}
	struct swct_hdr h;
	bzero(&h, sizeof(h));
	h.magic = SWCT_MAGIC; h.version = SWCT_VERSION; h.hdr_size = sizeof(h); h.user = user;
	snprintf(h.ta, sizeof(h.ta), "fingerprint");
	lck_mtx_lock(&st_mx);
	h.gid = S.gid; h.dbid = S.dbid_valid ? S.dbid : 0; h.nfids = S.ids_valid ? S.nids : 0;
	memcpy(h.fids, S.ids, sizeof(h.fids));
	lck_mtx_unlock(&st_mx);
	uint64_t total = sizeof(h);
	for (int i = 0; i < QSEE_VFS_FILES; i++) {
		if (g_cat_vfs.f[i].name[0]) {
			h.nfiles++;
			total += 8 + strlen(g_cat_vfs.f[i].name) + g_cat_vfs.f[i].len;
		}
	}
	if (!sweet_qsee_vfs_get(&g_cat_vfs, CAT_DB) || total > FPCD_CAT_MAX) return FPCD_E_IO;
	uint8_t *b = (uint8_t *)kalloc_data((size_t)total, Z_WAITOK | Z_ZERO);
	if (!b) return FPCD_E_IO;
	size_t o = sizeof(h);
	for (int i = 0; i < QSEE_VFS_FILES; i++) {
		struct qsee_vfile *f = &g_cat_vfs.f[i];
		if (!f->name[0]) continue;
		uint32_t nl = (uint32_t)strlen(f->name);
		put_u32(b + o, nl); put_u32(b + o + 4, f->len);
		memcpy(b + o + 8, f->name, nl);
		if (f->len) memcpy(b + o + 8 + nl, f->data, f->len);
		o += 8 + nl + f->len;
	}
	h.total = (uint32_t)total;
	memcpy(b, &h, sizeof(h));
	h.crc = crc32_le(b + 16, (size_t)total - 16);
	memcpy(b, &h, sizeof(h));
	g_cat_out = b; g_cat_out_len = (uint32_t)total;
	put_u32(out, g_cat_out_len); *out_len = 4;
	FSAY("catacomb stored user=%u blob=%u B crc=%08x fids=%u", user, g_cat_out_len, h.crc, h.nfids);
	return FPCD_OK;
}

static int
h_cat_load(const uint8_t *in, uint32_t in_len, uint8_t *out, uint32_t *out_len)
{
	if (!g_appid) return FPCD_E_NOTREADY;
	if (in_len < 12 || rd_u32(in) != FPCD_CAT_LOAD_MAGIC) return FPCD_E_UNSUPPORTED;
	uint32_t total = rd_u32(in + 4);
	if (!g_cat_in || total != g_cat_in_total || g_cat_in_have != total || total < sizeof(struct swct_hdr)) {
		return FPCD_E_INVAL;
	}
	struct swct_hdr h;
	memcpy(&h, g_cat_in, sizeof(h));
	if (h.magic != SWCT_MAGIC || h.version != SWCT_VERSION || h.hdr_size != sizeof(h) ||
	    h.total != total || h.crc != crc32_le(g_cat_in + 16, total - 16) || h.nfiles == 0 || h.nfiles > QSEE_VFS_FILES) {
		return FPCD_E_INVAL;
	}
	cat_vfs_setup();
	sweet_qsee_vfs_clear(&g_cat_vfs);
	size_t o = sizeof(h);
	for (uint32_t i = 0; i < h.nfiles; i++) {
		if (o + 8 > total) { sweet_qsee_vfs_clear(&g_cat_vfs); return FPCD_E_INVAL; }
		uint32_t nl = rd_u32(g_cat_in + o), dl = rd_u32(g_cat_in + o + 4);
		o += 8;
		if (!nl || nl >= QSEE_VFS_NAME || o + nl + dl > total) { sweet_qsee_vfs_clear(&g_cat_vfs); return FPCD_E_INVAL; }
		char nm[QSEE_VFS_NAME];
		memcpy(nm, g_cat_in + o, nl); nm[nl] = 0;
		o += nl;
		if (sweet_qsee_vfs_put(&g_cat_vfs, nm, g_cat_in + o, dl) != 0) { sweet_qsee_vfs_clear(&g_cat_vfs); return FPCD_E_INVAL; }
		o += dl;
	}
	cat_free(&g_cat_in, &g_cat_in_total);
	g_cat_in_have = 0;

	op_set_nowait(OP_NONE);
	jobs_drain();
	int32_t st = 0, gst = 0;
	lck_mtx_lock(&ta_mx);
	int r = sweet_qsee_fpc_db_cmd(g_appid, QSEE_FPC_DB_LOAD, CAT_DIR "/" CAT_DB, &g_cat_vfs, &st);
	int gr = (!r && !st) ? ta_set_gid(h.gid, &gst) : 0;
	ids_refresh();
	dbid_refresh();
	lck_mtx_unlock(&ta_mx);
	if (r || st || gr || gst) {
		put_u32(out, (uint32_t)(st ? st : gst)); *out_len = 4;
		FSAY("catacomb load FAILED r=%d st=%d gr=%d gst=%d", r, st, gr, gst);
		return FPCD_E_IO;
	}
	lck_mtx_lock(&st_mx);
	S.gid = h.gid;
	uint32_t nids = S.nids;
	uint64_t dbid = S.dbid;
	lck_mtx_unlock(&st_mx);
	FSAY("catacomb LOADED user=%u fids=%u dbid=0x%llx", h.user, nids, (unsigned long long)dbid);
	return FPCD_OK;
}

/* ---- Command dispatcher ---- */
static int
dispatch_cmd(uint32_t cmd, const uint8_t *in, uint32_t in_len, uint8_t *out, uint32_t *out_len)
{
	*out_len = 0;
	switch (cmd) {
	case 1: put_u32(out, 2); *out_len = 4; return FPCD_OK;
	case 2: op_set_nowait(OP_NONE); (void)job_post(JOB_RESET, 0); return FPCD_OK;
	case 3: {
		if (!g_appid) return FPCD_E_NOTREADY;
		uint32_t gid = in_len >= 4 ? rd_u32(in) : 0;
		lck_mtx_lock(&st_mx);
		S.gid = gid; S.enrol_ready = 0; S.enrol_auth_err = 0;
		S.pre_n = S.ids_valid ? S.nids : 0;
		memcpy(S.pre_ids, S.ids, sizeof(S.pre_ids));
		lck_mtx_unlock(&st_mx);
		op_set_nowait(OP_ENROL);
		(void)job_post(JOB_ENROL_BEGIN, gid);
		return FPCD_OK;
	}
	case 14: return FPCD_OK;
	case 4: {
		if (!g_appid) return FPCD_E_NOTREADY;
		uint32_t fl = in_len >= 4 ? rd_u32(in) : 0;
		lck_mtx_lock(&st_mx);
		S.extend = (fl & FPCD_MM_EXTEND) != 0;
		S.prematched = ((fl & FPCD_MM_PREMATCHED) != 0) && S.pm_have;
		S.pm_have = 0;
		lck_mtx_unlock(&st_mx);
		op_set_nowait(OP_MATCH);
		return FPCD_OK;
	}
	case 12: op_set_nowait(OP_NONE); return FPCD_OK;
	case 13: {
		if (!g_appid) return FPCD_E_NOTREADY;
		uint32_t fid = (in_len >= 12 && rd_u32(in + 4) == SMB_UUID_MAGIC) ? rd_u32(in + 8) :
		    (in_len >= 4 ? rd_u32(in) : 0);
		op_set_nowait(OP_NONE);
		(void)job_post(JOB_DELETE, fid);
		return FPCD_OK;
	}
	case 72: op_set_nowait(OP_NONE); (void)job_post(JOB_WIPE_ALL, 0); return FPCD_OK;
	case 66: {
		struct fpcd_ids ids;
		bzero(&ids, sizeof(ids));
		lck_mtx_lock(&st_mx);
		ids.count = S.ids_valid ? S.nids : 0;
		memcpy(ids.ids, S.ids, sizeof(ids.ids));
		lck_mtx_unlock(&st_mx);
		memcpy(out, &ids, sizeof(ids)); *out_len = sizeof(ids);
		return FPCD_OK;
	}
	case 65: {
		lck_mtx_lock(&st_mx);
		uint32_t n = S.ids_valid ? S.nids : 0;
		lck_mtx_unlock(&st_mx);
		put_u32(out, n < 5 ? 5 - n : 0); *out_len = 4;
		return FPCD_OK;
	}
	case 15: put_u32(out, 5); *out_len = 4; return FPCD_OK;
	case 56: {
		lck_mtx_lock(&st_mx);
		uint64_t db = S.dbid_valid ? S.dbid : 0;
		lck_mtx_unlock(&st_mx);
		put_u64(out, db); *out_len = 8;
		return FPCD_OK;
	}
	case 38:
	case 69: {
		uint32_t en = in_len >= 4 ? rd_u32(in) : 1;
		lck_mtx_lock(&st_mx);
		int op = S.op, wd = S.wakedet;
		S.fdet = en != 0;
		lck_mtx_unlock(&st_mx);
		if (!en) {
			if (op == OP_DETECT && !wd) op_set_nowait(OP_NONE);
		} else if (op == OP_NONE) {
			op_set_nowait(OP_DETECT);
		}
		return FPCD_OK;
	}
	case 83: put_u32(out, (g_appid && g_sensor_ok) ? 1 : 0); *out_len = 4; return FPCD_OK;
	case 49: {
		uint32_t user = in_len >= 4 ? rd_u32(in) : 0;
		if (user == 0xffffffffu) return FPCD_OK; /* master component */
		op_set_nowait(OP_NONE);
		(void)job_post(JOB_NOCATACOMB, 0);
		return FPCD_OK;
	}
	case 78:
		lck_mtx_lock(&st_mx);
		if (S.have_last_match) {
			memcpy(out, &S.last_match, sizeof(S.last_match));
			*out_len = sizeof(S.last_match);
		}
		lck_mtx_unlock(&st_mx);
		return FPCD_OK;
	case 61: return h_cat_prepare(in, in_len, out, out_len);
	case 63: cat_free(&g_cat_out, &g_cat_out_len); return FPCD_OK;
	case 64: return h_cat_load(in, in_len, out, out_len);
	case FPCD_CMD_CAT_GET: {
		if (in_len < 8 || !g_cat_out) return FPCD_E_INVAL;
		uint32_t off = rd_u32(in), mx = rd_u32(in + 4);
		if (off >= g_cat_out_len) return FPCD_E_INVAL;
		uint32_t n = g_cat_out_len - off;
		if (n > mx) n = mx;
		if (n > SMB_SMALL_MAX - SMB_REQ_HDR) n = SMB_SMALL_MAX - SMB_REQ_HDR;
		memcpy(out, g_cat_out + off, n); *out_len = n;
		return FPCD_OK;
	}
	case FPCD_CMD_CAT_PUT: {
		if (in_len < 8) return FPCD_E_INVAL;
		uint32_t tot = rd_u32(in), off = rd_u32(in + 4), dlen = in_len - 8;
		if (!tot || tot > FPCD_CAT_MAX || off > tot || dlen > tot - off) return FPCD_E_INVAL;
		if (off == 0) {
			cat_free(&g_cat_in, &g_cat_in_total);
			g_cat_in = (uint8_t *)kalloc_data(tot, Z_WAITOK | Z_ZERO);
			if (!g_cat_in) return FPCD_E_IO;
			g_cat_in_total = tot; g_cat_in_have = 0;
		}
		if (!g_cat_in || tot != g_cat_in_total) return FPCD_E_INVAL;
		if (dlen) memcpy(g_cat_in + off, in + 8, dlen);
		if (off + dlen > g_cat_in_have) g_cat_in_have = off + dlen;
		return FPCD_OK;
	}
	case FPCD_CMD_WAKEDET: {
		uint32_t on = in_len >= 4 ? rd_u32(in) : 0;
		uint32_t fl = in_len >= 8 ? rd_u32(in + 4) : 0;
		lck_mtx_lock(&st_mx);
		uint32_t n = S.ids_valid ? S.nids : 0;
		S.wakedet = (on && n > 0);
		S.prematch = S.wakedet && ((fl & FPCD_WD_PREMATCH) != 0);
		if (!S.wakedet) S.pm_have = 0;
		int wd = S.wakedet, fd = S.fdet, cur = S.op;
		lck_mtx_unlock(&st_mx);
		if (wd && cur == OP_NONE) op_set_nowait(OP_DETECT);
		else if (!wd && cur == OP_DETECT && !fd) op_set_nowait(OP_NONE);
		return FPCD_OK;
	}
	case FPCD_CMD_STATUS: {
		struct fpcd_status st;
		bzero(&st, sizeof(st));
		uint32_t allow = (uint32_t)file_exists(ALLOW_MATCH_PATH);
		lck_mtx_lock(&st_mx);
		st.abi = FPCD_ABI_VERSION; st.appid = g_appid; st.op = (uint32_t)S.op; st.op_gen = S.gen;
		st.finger_on = (uint32_t)S.finger_on; st.allow_match = allow;
		st.captures = S.captures; st.good_images = S.good_images; st.matches = S.matches;
		st.nomatches = S.nomatches; st.withheld = S.withheld;
		st.ids.count = S.nids; memcpy(st.ids.ids, S.ids, sizeof(st.ids.ids));
		lck_mtx_unlock(&st_mx);
		memcpy(out, &st, sizeof(st)); *out_len = sizeof(st);
		return FPCD_OK;
	}
	case FPCD_CMD_WIPE_ALL: op_set_nowait(OP_NONE); (void)job_post(JOB_WIPE_ALL, 0); return FPCD_OK;
	case FPCD_CMD_PING: {
		static const char pstr[] = "kfpcd 2";
		memcpy(out, pstr, sizeof(pstr)); *out_len = sizeof(pstr);
		return FPCD_OK;
	}
	default:
		return FPCD_E_UNSUPPORTED;
	}
}

/* ---- Bridge thread (owns TA startup + SweetMesa wait/reply loop) ---- */
static void
kfpcd_bridge_thread(__unused void *arg, __unused wait_result_t wr)
{
	/* Wait up to 45 s for /var/local/fpc/ta to mount (or already-loaded TA) */
	int lr = 1;
	uint32_t id = 0;
	for (int tries = 0; tries < 180 && !g_stop; tries++) {
		lr = sweet_qsee_lookup(TA_FILE, &id);
		if (lr == 0) {
			g_ta_resident = 1;
			break;
		}
		lr = sweet_qsee_load_ta(TA_DIR, TA_FILE, &id);
		if (lr == 0) {
			g_ta_resident = 0;
			break;
		}
		sleep_ms(250);
	}
	if (lr != 0 || id == 0) {
		FSAY("TA load failed after wait (lr=%d); in-kernel backend not attached", lr);
		lck_mtx_lock(&st_mx);
		g_stop = 1;
		wakeup(&S.op);
		wakeup(&jq_head);
		if (g_threads_alive > 0 && --g_threads_alive == 0) wakeup(&g_threads_alive);
		g_running = 0;
		lck_mtx_unlock(&st_mx);
		return;
	}
	g_appid = id;
	lck_mtx_lock(&ta_mx);
	(void)ta_sensor_init();
	(void)ids_refresh();
	dbid_refresh();
	lck_mtx_unlock(&ta_mx);

	sweet_mesa_kbackend_attach();
	g_attached = 1;
	FSAY("online: appid=%u resident=%d ids=%u", g_appid, g_ta_resident, S.nids);
	if (!g_ta_resident) {
		ev_send(FPCD_EV_TA_FRESH, 0, 0, 0, 0, 0, 0);
	}

	uint8_t *req_buf = (uint8_t *)kalloc_data(SMB_DATA_MAX, Z_WAITOK);
	uint8_t *rep_buf = (uint8_t *)kalloc_data(SMB_DATA_MAX, Z_WAITOK);
	if (req_buf && rep_buf) {
		while (!g_stop) {
			uint32_t seq = 0, cmd = 0, rlen = 0, olen = 0;
			int err = sweet_mesa_kbackend_wait(&seq, &cmd, req_buf, &rlen, SMB_DATA_MAX, 30000);
			if (err == ETIMEDOUT || err == EINTR) continue;
			if (err != 0) { sleep_ms(50); continue; }
			int st = dispatch_cmd(cmd, req_buf, rlen, rep_buf, &olen);
			(void)sweet_mesa_kbackend_reply(seq, st, rep_buf, olen);
		}
	}
	if (req_buf) kfree_data(req_buf, SMB_DATA_MAX);
	if (rep_buf) kfree_data(rep_buf, SMB_DATA_MAX);

	sweet_mesa_kbackend_detach();
	cat_free(&g_cat_out, &g_cat_out_len);
	cat_free(&g_cat_in, &g_cat_in_total);
	g_cat_in_have = 0;
	if (g_cat_vfs_ready) {
		sweet_qsee_vfs_clear(&g_cat_vfs);
	}
	lck_mtx_lock(&st_mx);
	g_attached = 0;
	if (g_threads_alive > 0 && --g_threads_alive == 0) wakeup(&g_threads_alive);
	g_running = 0;
	lck_mtx_unlock(&st_mx);
	FSAY("stopped");
}

static int
kfpcd_start(void)
{
	lck_mtx_lock(&st_mx);
	if (g_running || g_threads_alive > 0) {
		lck_mtx_unlock(&st_mx);
		return g_running ? 0 : EBUSY;
	}
	g_stop = 0;
	g_running = 1;
	g_threads_alive = 3;
	lck_mtx_unlock(&st_mx);
	thread_t t1 = NULL, t2 = NULL, t3 = NULL;
	if (kernel_thread_start(kfpcd_worker_thread, NULL, &t1) != KERN_SUCCESS ||
	    kernel_thread_start(kfpcd_capture_thread, NULL, &t2) != KERN_SUCCESS ||
	    kernel_thread_start(kfpcd_bridge_thread, NULL, &t3) != KERN_SUCCESS) {
		int started = (t1 != NULL) + (t2 != NULL) + (t3 != NULL);
		lck_mtx_lock(&st_mx);
		g_stop = 1;
		g_running = 0;
		g_threads_alive = started;
		wakeup(&S.op);
		wakeup(&jq_head);
		lck_mtx_unlock(&st_mx);
		if (t1) thread_deallocate(t1);
		if (t2) thread_deallocate(t2);
		if (t3) thread_deallocate(t3);
		return ENOMEM;
	}
	thread_deallocate(t1);
	thread_deallocate(t2);
	thread_deallocate(t3);
	return 0;
}

int
sweet_fpcd_is_active(void)
{
	return g_qsee_kernel != 0;
}

void
sweet_fpcd_boot_start(void)
{
	int v = 1;
	if (PE_parse_boot_argn("sweetqseekernel", &v, sizeof(v))) {
		g_qsee_kernel = v != 0;
		if (!g_qsee_kernel) g_qsee_pinned = 1;
	}
	if (g_qsee_kernel) {
		(void)kfpcd_start();
	}
}

static int
sysctl_sweet_qsee_kernel SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int v = g_qsee_kernel, changed = 0;
	int err = sysctl_io_number(req, v, sizeof(v), &v, &changed);
	if (err || !changed) return err;
	if (g_qsee_pinned) return EPERM;
	g_qsee_kernel = v != 0;
	if (g_qsee_kernel && !g_running) {
		return kfpcd_start();
	}
	if (!g_qsee_kernel && g_running) {
		lck_mtx_lock(&st_mx);
		g_stop = 1;
		lck_mtx_unlock(&st_mx);
		op_set_nowait(OP_NONE);
		sweet_mesa_kbackend_wake();
		lck_mtx_lock(&st_mx);
		wakeup(&S.op);
		wakeup(&jq_head);
		struct timespec ts = { .tv_sec = 5, .tv_nsec = 0 };
		while (g_threads_alive > 0) {
			if (msleep(&g_threads_alive, &st_mx, PZERO, "kfpcd_stop", &ts) == EWOULDBLOCK) {
				break;
			}
		}
		lck_mtx_unlock(&st_mx);
	}
	return 0;
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_qsee_kernel, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0,
    sysctl_sweet_qsee_kernel, "I", "KMV-02: in-kernel QSEECOM + FPC backend (1 on, 0 off/fallback to sweetfpcd)");

static int
sysctl_sweet_qsee_state SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	uint32_t smcs = 0, lsnr = 0, errs = 0;
	sweet_qsee_get_stats(&smcs, &lsnr, &errs);
	lck_mtx_lock(&st_mx);
	int running = g_running, attached = g_attached, op = S.op;
	uint32_t gen = S.gen, nids = S.nids, cap = S.captures, good = S.good_images;
	uint32_t match = S.matches, nomatch = S.nomatches;
	lck_mtx_unlock(&st_mx);
	char b[256];
	snprintf(b, sizeof(b),
	    "on=%d running=%d attached=%d appid=%u resident=%d sensor=%d op=%d gen=%u ids=%u "
	    "cap=%u good=%u match=%u nomatch=%u smcs=%u lsnr=%u errs=%u",
	    g_qsee_kernel, running, attached, g_appid, g_ta_resident, g_sensor_ok, op, gen,
	    nids, cap, good, match, nomatch, smcs, lsnr, errs);
	return SYSCTL_OUT(req, b, strlen(b) + 1);
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_qsee_state, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0,
    sysctl_sweet_qsee_state, "A", "KMV-02: in-kernel QSEECOM + FPC backend status and counters");

#endif /* ARM64_BOARD_CONFIG_SWEET */
