/*
 * KMV-02: In-kernel QSEECOM + Listeners + Keymaster/Gatekeeper + FPC TA transport for redfin (Pixel 5).
 * Replaces userland phone/qsee/{qsee_lib.c, qsee_lsnr.inc, qsee_gk.c, qsee_wl.c} and eliminates /dev/pmem usage.
 *
 * Safety guarantees preserved from qsee_wl.c / qsee_lsnr.inc:
 *  - Every SMC passes the hard whitelist (qsee_allowed(x0, x1)).
 *  - Keymaster allowlist: only 0x200 (GET_VERSION), 0x205 (GET_AUTH_TOKEN_KEY), 0x1002 (GK VERIFY uid 0x7e000001).
 *    DELETE_USER (0x1003), DELETE_ALL_USERS (0x1004 / 0x21004), and all CBOR 0x2xxxx commands are strictly refused.
 *  - RPMB writes are relayed ONLY during gk_verify, ONLY when kern.sweet_rpmb == 2, and ONLY on GK blocks 1642..1689.
 *  - File system listener (10) serves /persist/data read-only from /var/local/tz/persist/data; writes are allowed
 *    ONLY inside the in-memory qsee_vfs (FPC template DB /data/vendor_de/0/fpdata).
 */
#include <pexpert/arm64/board_config.h>

#if defined(ARM64_BOARD_CONFIG_SWEET)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/vnode.h>
#include <sys/vnode_internal.h>
#include <sys/kernel.h>
#include <sys/uio.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <vm/vm_kern.h>
#include <vm/pmap.h>
#include <machine/machine_routines.h>
#include <libkern/libkern.h>
#include <libkern/OSAtomic.h>
#include "sweet_qsee.h"

extern void sweet_smc(uint64_t x[8]);
extern void flush_dcache64(addr64_t addr, unsigned count, int phys);
extern ppnum_t pmap_find_phys(pmap_t pmap, addr64_t va);

extern int sweet_rpmb_mode_kern(void);
extern int sweet_rpmb_set_mode_kern(int mode);
extern int sweet_rpmb_info_kern(uint32_t *size_half, uint32_t *rw_size);
extern int sweet_rpmb_xfer_kern(uint32_t op, uint32_t nf, uint32_t rwc, const uint8_t *in_frames,
    uint8_t *out_frames, uint32_t *out_nframes, int32_t *err_out, uint32_t *scsi_status, uint8_t sense[18]);

extern uint32_t sweet_fpc_irq_count_kern(void);
extern int sweet_fpc_level_kern(void);
extern int sweet_fpc_wait_kern(int ms);
extern int sweet_fpc_wait_edge_kern(int ms);

#define QSAY(fmt, ...)  printf("SWEET QSEE: " fmt "\n", ##__VA_ARGS__)

/* ---- QSEE SMC definitions & hard whitelist (phone/qsee/qsee_wl.h) ---- */
#define SMC64                           (1ull << 30)
#define TZ_SMC_ID(own, svc, fn)         ((((uint64_t)(own) & 0x3f) << 24) | (((uint64_t)(svc) & 0xff) << 8) | ((uint64_t)(fn) & 0xff))
#define TZ_OWNER_SIP                    2
#define TZ_OWNER_TZ_APPS                48
#define TZ_OWNER_QSEE_OS                50
#define TZ_SVC_APP_MGR                  1
#define TZ_SVC_LISTENER                 2
#define TZ_SVC_APP_ID_PLACEHOLDER       0
#define TZ_SVC_INFO                     6
#define TZ_SVC_MEMORY_PROTECTION        12
#define TZ_ARGS(n)                      ((uint64_t)(n) & 0xf)
#define TZ_ARG(i, t)                    ((uint64_t)(t) << (4 + 2 * (i)))
#define TZ_VAL                          0
#define TZ_BUF_RW                       2

#define QSEE_SMC_FEAT_VERSION           (TZ_SMC_ID(TZ_OWNER_SIP, TZ_SVC_INFO, 0x03) | SMC64)
#define QSEE_SMC_APP_LOOKUP             (TZ_SMC_ID(TZ_OWNER_QSEE_OS, TZ_SVC_APP_MGR, 0x03) | SMC64)
#define QSEE_SMC_SHMB_CREATE            (TZ_SMC_ID(TZ_OWNER_SIP, TZ_SVC_MEMORY_PROTECTION, 0x1e) | SMC64)
#define QSEE_SMC_SHMB_DELETE            (TZ_SMC_ID(TZ_OWNER_SIP, TZ_SVC_MEMORY_PROTECTION, 0x1d) | SMC64)
#define QSEE_SMC_APP_START              (TZ_SMC_ID(TZ_OWNER_QSEE_OS, TZ_SVC_APP_MGR, 0x01) | SMC64)
#define QSEE_SMC_APP_SHUTDOWN           (TZ_SMC_ID(TZ_OWNER_QSEE_OS, TZ_SVC_APP_MGR, 0x02) | SMC64)
#define QSEE_SMC_LSTNR_REG              (TZ_SMC_ID(TZ_OWNER_QSEE_OS, TZ_SVC_LISTENER, 0x01) | SMC64)
#define QSEE_SMC_LSTNR_DEREG            (TZ_SMC_ID(TZ_OWNER_QSEE_OS, TZ_SVC_LISTENER, 0x02) | SMC64)
#define QSEE_SMC_LSTNR_RESP             (TZ_SMC_ID(TZ_OWNER_QSEE_OS, TZ_SVC_LISTENER, 0x03) | SMC64)
#define QSEE_SMC_CONT_BLOCKED           (TZ_SMC_ID(TZ_OWNER_QSEE_OS, TZ_SVC_LISTENER, 0x04) | SMC64)
#define QSEE_SMC_LSTNR_RESP_WL          (TZ_SMC_ID(TZ_OWNER_QSEE_OS, TZ_SVC_LISTENER, 0x05) | SMC64)
#define QSEE_SMC_LSTNR_REG_SI           (TZ_SMC_ID(TZ_OWNER_QSEE_OS, TZ_SVC_LISTENER, 0x06) | SMC64)
#define QSEE_SMC_CONT_BLOCKED_SI        (TZ_SMC_ID(TZ_OWNER_QSEE_OS, TZ_SVC_LISTENER, 0x07) | SMC64)
#define QSEE_SMC_SEND_DATA              (TZ_SMC_ID(TZ_OWNER_TZ_APPS, TZ_SVC_APP_ID_PLACEHOLDER, 0x01) | SMC64)
#define QSEE_SMC_SEND_DATA_WL           (TZ_SMC_ID(TZ_OWNER_TZ_APPS, TZ_SVC_APP_ID_PLACEHOLDER, 0x06) | SMC64)

#define QSEE_ARGS_FEAT_VERSION          (TZ_ARGS(1) | TZ_ARG(0, TZ_VAL))
#define QSEE_ARGS_APP_LOOKUP            (TZ_ARGS(2) | TZ_ARG(0, TZ_BUF_RW) | TZ_ARG(1, TZ_VAL))
#define QSEE_ARGS_SHMB_CREATE           TZ_ARGS(4)
#define QSEE_ARGS_SHMB_DELETE           TZ_ARGS(1)
#define QSEE_ARGS_APP_START             TZ_ARGS(3)
#define QSEE_ARGS_APP_SHUTDOWN          TZ_ARGS(1)
#define QSEE_ARGS_LSTNR_REG             (TZ_ARGS(3) | TZ_ARG(1, TZ_BUF_RW))
#define QSEE_ARGS_LSTNR_DEREG           TZ_ARGS(1)
#define QSEE_ARGS_LSTNR_RESP            TZ_ARGS(2)
#define QSEE_ARGS_LSTNR_RESP_WL         (TZ_ARGS(4) | TZ_ARG(2, TZ_BUF_RW))
#define QSEE_ARGS_CONT_BLOCKED          TZ_ARGS(1)
#define QSEE_ARGS_SEND_DATA             (TZ_ARGS(5) | TZ_ARG(1, TZ_BUF_RW) | TZ_ARG(3, TZ_BUF_RW))
#define QSEE_ARGS_SEND_DATA_WL          (TZ_ARGS(7) | TZ_ARG(1, TZ_BUF_RW) | TZ_ARG(3, TZ_BUF_RW) | TZ_ARG(5, TZ_BUF_RW))

#define QSEE_FEATURE_WHITELIST          15
#define QSEE_WHITELIST_V1               (1u << 22)
#define MAX_ION_FD                      4
#define SGLIST_SET(c, s, i)             ((uint32_t)((((c) & 1u) << 31) | (((s) & 1u) << 30) | ((i) & 0x3fffffffu)))
#define QSEOS_RESULT_SUCCESS            0u
#define QSEOS_RESULT_INCOMPLETE         1u
#define QSEOS_RESULT_BLOCKED            2u
#define QSEOS_RESULT_FAILURE            0xffffffffu
#define QSEOS_APP_ID                    0xee01u
#define SCM_V2_EBUSY                    (-12)
#define MAX_ABORTS                      6

#define RPMB_SERVICE                    0x2000u
#define FS_SERVICE                      10u
#define TIME_SERVICE                    11u
#define GPFS_SERVICE                    0x7000u
#define GPFS_SB                         0x20000u
#define GK_BLK_LO                       1642u
#define GK_BLK_HI                       1690u

#define LX_ENOENT                       2
#define LX_EIO                          5
#define LX_EBADF                        9
#define LX_EACCES                       13
#define LX_EEXIST                       17
#define LX_EINVAL                       22
#define LX_EFBIG                        27
#define LX_ENOSPC                       28
#define LX_EROFS                        30

struct qsee_wl_ent {
	uint64_t x0, arginfo;
	const char *name;
};

static const struct qsee_wl_ent qsee_wl[] = {
	{ QSEE_SMC_FEAT_VERSION,    QSEE_ARGS_FEAT_VERSION,   "TZ_INFO_GET_FEATURE_VERSION" },
	{ QSEE_SMC_APP_LOOKUP,      QSEE_ARGS_APP_LOOKUP,     "TZ_OS_APP_LOOKUP" },
	{ QSEE_SMC_SHMB_CREATE,     QSEE_ARGS_SHMB_CREATE,    "TZ_SHM_BRIDGE_CREATE" },
	{ QSEE_SMC_SHMB_DELETE,     QSEE_ARGS_SHMB_DELETE,    "TZ_SHM_BRIDGE_DELETE" },
	{ QSEE_SMC_APP_START,       QSEE_ARGS_APP_START,      "TZ_OS_APP_START" },
	{ QSEE_SMC_APP_SHUTDOWN,    QSEE_ARGS_APP_SHUTDOWN,   "TZ_OS_APP_SHUTDOWN" },
	{ QSEE_SMC_LSTNR_REG,       QSEE_ARGS_LSTNR_REG,      "TZ_OS_REGISTER_LISTENER" },
	{ QSEE_SMC_LSTNR_REG_SI,    QSEE_ARGS_LSTNR_REG,      "TZ_OS_REGISTER_LISTENER_SI" },
	{ QSEE_SMC_LSTNR_DEREG,     QSEE_ARGS_LSTNR_DEREG,    "TZ_OS_DEREGISTER_LISTENER" },
	{ QSEE_SMC_LSTNR_RESP,      QSEE_ARGS_LSTNR_RESP,     "TZ_OS_LISTENER_RESPONSE" },
	{ QSEE_SMC_LSTNR_RESP_WL,   QSEE_ARGS_LSTNR_RESP_WL,  "TZ_OS_LISTENER_RESPONSE_WL" },
	{ QSEE_SMC_CONT_BLOCKED,    QSEE_ARGS_CONT_BLOCKED,   "TZ_OS_CONTINUE_BLOCKED" },
	{ QSEE_SMC_CONT_BLOCKED_SI, QSEE_ARGS_CONT_BLOCKED,   "TZ_OS_CONTINUE_BLOCKED_SI" },
	{ QSEE_SMC_SEND_DATA,       QSEE_ARGS_SEND_DATA,      "TZ_APP_SEND_DATA" },
	{ QSEE_SMC_SEND_DATA_WL,    QSEE_ARGS_SEND_DATA_WL,   "TZ_APP_SEND_DATA_WL" },
};

static const struct qsee_wl_ent *
qsee_allowed(uint64_t x0, uint64_t x1)
{
	for (unsigned i = 0; i < sizeof(qsee_wl) / sizeof(qsee_wl[0]); i++) {
		if (qsee_wl[i].x0 == x0 && qsee_wl[i].arginfo == x1) {
			return &qsee_wl[i];
		}
	}
	return NULL;
}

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
	put_u32(p, (uint32_t)v);
	put_u32(p + 4, (uint32_t)(v >> 32));
}

static LCK_GRP_DECLARE(qsee_grp, "sweet_qsee");
static LCK_MTX_DECLARE(qsee_lock, &qsee_grp);
static uint32_t qsee_stat_smcs, qsee_stat_lsnr, qsee_stat_errs;

void
sweet_qsee_get_stats(uint32_t *smcs, uint32_t *lsnr_served, uint32_t *errors)
{
	if (smcs) *smcs = qsee_stat_smcs;
	if (lsnr_served) *lsnr_served = qsee_stat_lsnr;
	if (errors) *errors = qsee_stat_errs;
}

static int qsee_slp_chan;

static void
qsee_sleep_ms(uint32_t ms)
{
	uint64_t dl;
	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &dl);
	(void)assert_wait_deadline(&qsee_slp_chan, THREAD_UNINT, dl);
	(void)thread_block(THREAD_CONTINUE_NULL);
}

static uint64_t
qsee_now_ms(void)
{
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000000ULL;
}

/* ---- Physically contiguous DMA buffer ---- */
struct qbuf {
	vm_offset_t va;
	uint64_t pa;
	vm_size_t size;
};

static int
qbuf_alloc(struct qbuf *b, vm_size_t size, vm_offset_t align)
{
	bzero(b, sizeof(*b));
	if (size == 0) {
		size = PAGE_SIZE;
	}
	vm_size_t rsz = (size + PAGE_MASK) & ~(vm_size_t)PAGE_MASK;
	vm_offset_t mask = align > PAGE_SIZE ? (align - 1) : PAGE_MASK;
	kern_return_t kr = kmem_alloc_contig(kernel_map, &b->va, rsz, mask, 0, 0,
	    KMA_DATA | KMA_ZERO, VM_KERN_MEMORY_IOKIT);
	if (kr != KERN_SUCCESS && mask != PAGE_MASK) {
		kr = kmem_alloc_contig(kernel_map, &b->va, rsz, PAGE_MASK, 0, 0,
		    KMA_DATA | KMA_ZERO, VM_KERN_MEMORY_IOKIT);
	}
	if (kr != KERN_SUCCESS) {
		QSAY("kmem_alloc_contig %lu failed (kr=%d)", (unsigned long)rsz, kr);
		return ENOMEM;
	}
	ppnum_t pn = pmap_find_phys(kernel_pmap, (addr64_t)b->va);
	if (pn == 0) {
		kmem_free(kernel_map, b->va, rsz);
		bzero(b, sizeof(*b));
		return EIO;
	}
	b->pa = ((uint64_t)pn) << PAGE_SHIFT;
	b->size = rsz;
	flush_dcache64((addr64_t)b->pa, (unsigned)b->size, TRUE);
	return 0;
}

static void
qbuf_free(struct qbuf *b)
{
	if (b->va && b->size) {
		bzero((void *)b->va, b->size);
		flush_dcache64((addr64_t)b->pa, (unsigned)b->size, TRUE);
		kmem_free(kernel_map, b->va, b->size);
	}
	bzero(b, sizeof(*b));
}

static inline void
qbuf_sync_to_tz(const struct qbuf *b, size_t off, size_t len)
{
	if (len) {
		flush_dcache64((addr64_t)(b->pa + off), (unsigned)len, TRUE);
	}
}

static inline void
qbuf_sync_from_tz(const struct qbuf *b, size_t off, size_t len)
{
	if (len) {
		flush_dcache64((addr64_t)(b->pa + off), (unsigned)len, TRUE);
	}
}

static int64_t
qsmc(uint64_t x[8])
{
	const struct qsee_wl_ent *e = qsee_allowed(x[0], x[1]);
	if (!e) {
		QSAY("REFUSED smc x0 0x%llx x1 0x%llx (not on whitelist)",
		    (unsigned long long)x[0], (unsigned long long)x[1]);
		qsee_stat_errs++;
		return -EPERM;
	}
	x[6] = x[7] = 0;
	uint64_t in[8];
	memcpy(in, x, sizeof(in));
	for (int tries = 0;; tries++) {
		memcpy(x, in, sizeof(in));
		sweet_smc(x);
		qsee_stat_smcs++;
		if ((int64_t)x[0] != SCM_V2_EBUSY || tries >= 33) {
			break;
		}
		qsee_sleep_ms(30);
	}
	return (int64_t)x[0];
}

/* ---- Kernel VFS file reader ---- */
static int
read_file_internal(const char *path, uint8_t **buf_out, size_t *len_out, size_t max_len, int require_root_0600)
{
	vnode_t vp = NULLVP;
	vfs_context_t ctx = vfs_context_kernel();
	int err = vnode_open(path, FREAD, 0, 0, &vp, ctx);
	if (err) {
		return err;
	}
	struct vnode_attr va;
	VATTR_INIT(&va);
	VATTR_WANTED(&va, va_data_size);
	VATTR_WANTED(&va, va_type);
	if (require_root_0600) {
		VATTR_WANTED(&va, va_uid);
		VATTR_WANTED(&va, va_mode);
	}
	err = vnode_getattr(vp, &va, ctx);
	if (err || va.va_type != VREG || !VATTR_IS_SUPPORTED(&va, va_data_size) || va.va_data_size > max_len) {
		vnode_close(vp, FREAD, ctx);
		return err ? err : EINVAL;
	}
	if (require_root_0600 &&
	    (!VATTR_IS_SUPPORTED(&va, va_uid) || !VATTR_IS_SUPPORTED(&va, va_mode) ||
	    va.va_uid != 0 || (va.va_mode & 07777) != 0600)) {
		QSAY("refused %s: must be root-owned mode 0600 (uid %u mode %o)",
		    path, (unsigned)va.va_uid, (unsigned)(va.va_mode & 07777));
		vnode_close(vp, FREAD, ctx);
		return EPERM;
	}
	size_t sz = (size_t)va.va_data_size;
	if (sz == 0) {
		vnode_close(vp, FREAD, ctx);
		*buf_out = NULL;
		*len_out = 0;
		return 0;
	}
	uint8_t *buf = (uint8_t *)kalloc_data(sz, Z_WAITOK | Z_ZERO);
	if (!buf) {
		vnode_close(vp, FREAD, ctx);
		return ENOMEM;
	}
	int resid = 0;
	err = vn_rdwr(UIO_READ, vp, (caddr_t)buf, (int)sz, 0, UIO_SYSSPACE, 0,
	    vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
	vnode_close(vp, FREAD, ctx);
	if (err || resid != 0) {
		bzero(buf, sz);
		kfree_data(buf, sz);
		return err ? err : EIO;
	}
	*buf_out = buf;
	*len_out = sz;
	return 0;
}

int
sweet_qsee_read_file(const char *path, uint8_t **buf_out, size_t *len_out, size_t max_len)
{
	return read_file_internal(path, buf_out, len_out, max_len, 0);
}

/* ---- App lookup / load / unload (caller holds qsee_lock) ---- */
static void
abort_listeners(uint64_t x[8], uint32_t appid, const char *what, unsigned *n_seen)
{
	for (int n = 0; n < MAX_ABORTS && (int64_t)x[0] == 0; n++) {
		uint32_t res = (uint32_t)x[1], type = (uint32_t)x[2], data = (uint32_t)x[3];
		if (res == QSEOS_RESULT_INCOMPLETE) {
			if (n_seen) (*n_seen)++;
			QSAY("%s: aborting unexpected listener %#x", what, data);
			uint64_t y[8] = { QSEE_SMC_LSTNR_RESP, QSEE_ARGS_LSTNR_RESP, data, QSEOS_RESULT_FAILURE };
			qsmc(y);
			memcpy(x, y, 4 * sizeof(uint64_t));
		} else if (res == QSEOS_RESULT_BLOCKED) {
			if (n_seen) (*n_seen)++;
			uint64_t y[8] = { QSEE_SMC_CONT_BLOCKED_SI, QSEE_ARGS_CONT_BLOCKED, type };
			if (qsmc(y)) {
				uint64_t w[8] = { QSEE_SMC_CONT_BLOCKED, QSEE_ARGS_CONT_BLOCKED, appid };
				qsmc(w);
				memcpy(x, w, 4 * sizeof(uint64_t));
			} else {
				memcpy(x, y, 4 * sizeof(uint64_t));
			}
		} else {
			break;
		}
	}
}

static int
lookup_locked(const char *name, uint32_t *id_out)
{
	size_t len = strlen(name);
	if (len == 0 || len >= QSEE_APP_NAME_MAX) {
		return 2;
	}
	struct qbuf b;
	if (qbuf_alloc(&b, PAGE_SIZE, PAGE_SIZE) != 0) {
		return 2;
	}
	memcpy((void *)b.va, name, len);
	qbuf_sync_to_tz(&b, 0, QSEE_APP_NAME_MAX);
	uint64_t x[8] = { QSEE_SMC_APP_LOOKUP, QSEE_ARGS_APP_LOOKUP, b.pa, len };
	int64_t rc = qsmc(x);
	qbuf_free(&b);
	if (rc) {
		return 2;
	}
	uint32_t res = (uint32_t)x[1], type = (uint32_t)x[2], data = (uint32_t)x[3];
	if (res == QSEOS_RESULT_FAILURE) {
		return 1;
	}
	if (res == QSEOS_RESULT_SUCCESS && type == QSEOS_APP_ID) {
		if (id_out) *id_out = data;
		return 0;
	}
	return 2;
}

int
sweet_qsee_lookup(const char *name, uint32_t *appid_out)
{
	lck_mtx_lock(&qsee_lock);
	int r = lookup_locked(name, appid_out);
	lck_mtx_unlock(&qsee_lock);
	return r;
}

int
sweet_qsee_check_fpc_appid(uint32_t appid)
{
	lck_mtx_lock(&qsee_lock);
	uint32_t km = 0, fpc = 0;
	int r = -1;
	if (lookup_locked("keymaster64", &km) == 0 && km == appid) {
		QSAY("refused: app id %u is keymaster64", appid);
	} else if (lookup_locked("fpctzappfingerprint", &fpc) == 0 && fpc == appid) {
		r = 0;
	}
	lck_mtx_unlock(&qsee_lock);
	return r;
}

int
sweet_qsee_load_ta(const char *dir, const char *name, uint32_t *appid_out)
{
	if (!dir || !name || strlen(name) >= QSEE_APP_NAME_MAX) {
		return 2;
	}
	lck_mtx_lock(&qsee_lock);
	uint32_t id = 0;
	int lr = lookup_locked(name, &id);
	if (lr == 0) {
		if (appid_out) *appid_out = id;
		QSAY("load %s: already loaded as app id %u", name, id);
		lck_mtx_unlock(&qsee_lock);
		return 0;
	}
	if (lr >= 2) {
		lck_mtx_unlock(&qsee_lock);
		return lr;
	}
	char path[256];
	snprintf(path, sizeof(path), "%s/%s.mdt", dir, name);
	uint8_t *mdt = NULL;
	size_t mdt_len = 0;
	if (sweet_qsee_read_file(path, &mdt, &mdt_len, 256 * 1024) != 0) {
		lck_mtx_unlock(&qsee_lock);
		return 1; /* files not ready yet */
	}
	if (mdt_len < 0x40 || memcmp(mdt, "\177ELF", 4) != 0 || mdt[4] != 2) {
		kfree_data(mdt, mdt_len);
		lck_mtx_unlock(&qsee_lock);
		return 2;
	}
	unsigned phnum = (unsigned)(mdt[0x38] | ((unsigned)mdt[0x39] << 8));
	if (phnum == 0 || phnum > 32) {
		kfree_data(mdt, mdt_len);
		lck_mtx_unlock(&qsee_lock);
		return 2;
	}
	uint8_t *segs[32] = { 0 };
	size_t slens[32] = { 0 };
	size_t total = mdt_len;
	int ferr = 0;
	for (unsigned i = 0; i < phnum; i++) {
		snprintf(path, sizeof(path), "%s/%s.b%02u", dir, name, i);
		if (sweet_qsee_read_file(path, &segs[i], &slens[i], 4 * 1024 * 1024) != 0) {
			ferr = 1;
			break;
		}
		if (slens[i] > (16 * 1024 * 1024) - total) {
			ferr = 1;
			break;
		}
		total += slens[i];
	}
	struct qbuf img = { 0 };
	int rc = 2;
	if (!ferr && qbuf_alloc(&img, total, 0x100000) == 0) {
		uint8_t *dst = (uint8_t *)img.va;
		memcpy(dst, mdt, mdt_len);
		size_t off = mdt_len;
		for (unsigned i = 0; i < phnum; i++) {
			if (segs[i] && slens[i]) {
				memcpy(dst + off, segs[i], slens[i]);
				off += slens[i];
			}
		}
		qbuf_sync_to_tz(&img, 0, total);
		uint64_t x[8] = { QSEE_SMC_APP_START, QSEE_ARGS_APP_START, mdt_len, total, img.pa };
		qsmc(x);
		unsigned n_seen = 0;
		abort_listeners(x, 0, "load", &n_seen);
		qbuf_free(&img);
		if ((int64_t)x[0] == 0 && (uint32_t)x[1] == QSEOS_RESULT_SUCCESS && !n_seen) {
			id = (uint32_t)x[3];
			if (appid_out) *appid_out = id;
			QSAY("load %s: SUCCESS app id %u (%u segs, %zu bytes)", name, id, phnum, total);
			rc = 0;
		} else {
			QSAY("load %s: FAILED x0 %lld res 0x%x seen %u", name, (long long)x[0], (unsigned)x[1], n_seen);
			qsee_stat_errs++;
			if (n_seen && lookup_locked(name, &id) == 0) {
				uint64_t y[8] = { QSEE_SMC_APP_SHUTDOWN, QSEE_ARGS_APP_SHUTDOWN, id };
				qsmc(y);
				abort_listeners(y, id, "unload", NULL);
			}
			rc = n_seen ? 4 : 2;
		}
	}
	for (unsigned i = 0; i < phnum; i++) {
		if (segs[i]) kfree_data(segs[i], slens[i]);
	}
	kfree_data(mdt, mdt_len);
	lck_mtx_unlock(&qsee_lock);
	return rc;
}

int
sweet_qsee_unload_ta(uint32_t appid)
{
	lck_mtx_lock(&qsee_lock);
	uint64_t x[8] = { QSEE_SMC_APP_SHUTDOWN, QSEE_ARGS_APP_SHUTDOWN, appid };
	qsmc(x);
	abort_listeners(x, appid, "unload", NULL);
	int rc = ((int64_t)x[0] == 0 && (uint32_t)x[1] == QSEOS_RESULT_SUCCESS) ? 0 : 2;
	lck_mtx_unlock(&qsee_lock);
	return rc;
}

/* ---- In-memory VFS (FPC template DB /data/vendor_de/0/fpdata) ---- */
void
sweet_qsee_vfs_init(struct qsee_vfs *v, const char *prefix, uint32_t max_size)
{
	bzero(v, sizeof(*v));
	snprintf(v->prefix, sizeof(v->prefix), "%s", prefix);
	v->max_size = max_size;
}

void
sweet_qsee_vfs_clear(struct qsee_vfs *v)
{
	for (int i = 0; i < QSEE_VFS_FILES; i++) {
		struct qsee_vfile *f = &v->f[i];
		if (f->data && f->cap) {
			bzero(f->data, f->cap);
			kfree_data(f->data, f->cap);
		}
		bzero(f, sizeof(*f));
	}
}

struct qsee_vfile *
sweet_qsee_vfs_get(struct qsee_vfs *v, const char *name)
{
	for (int i = 0; i < QSEE_VFS_FILES; i++) {
		if (v->f[i].name[0] && strcmp(v->f[i].name, name) == 0) {
			return &v->f[i];
		}
	}
	return NULL;
}

int
sweet_qsee_vfs_put(struct qsee_vfs *v, const char *name, const uint8_t *d, uint32_t len)
{
	if (!name[0] || strlen(name) >= QSEE_VFS_NAME || strchr(name, '/') || len > v->max_size) {
		return -1;
	}
	struct qsee_vfile *f = sweet_qsee_vfs_get(v, name);
	for (int i = 0; !f && i < QSEE_VFS_FILES; i++) {
		if (!v->f[i].name[0]) f = &v->f[i];
	}
	if (!f) return -1;
	uint32_t cap = len ? len : 1;
	uint8_t *nd = (uint8_t *)kalloc_data(cap, Z_WAITOK | Z_ZERO);
	if (!nd) return -1;
	if (len) memcpy(nd, d, len);
	if (f->data && f->cap) {
		bzero(f->data, f->cap);
		kfree_data(f->data, f->cap);
	}
	snprintf(f->name, sizeof(f->name), "%s", name);
	f->data = nd; f->cap = cap; f->len = len;
	return 0;
}

int
sweet_qsee_vfs_rename(struct qsee_vfs *v, const char *from, const char *to)
{
	struct qsee_vfile *a = sweet_qsee_vfs_get(v, from);
	struct qsee_vfile *b = sweet_qsee_vfs_get(v, to);
	if (!a || strlen(to) >= QSEE_VFS_NAME || strchr(to, '/')) {
		return -1;
	}
	if (b && b != a) {
		if (b->data && b->cap) {
			bzero(b->data, b->cap);
			kfree_data(b->data, b->cap);
		}
		bzero(b, sizeof(*b));
	}
	snprintf(a->name, sizeof(a->name), "%s", to);
	return 0;
}

/* ---- Listeners (RPMB 0x2000, FS 10, TIME 11, GPFS 0x7000) — all under qsee_lock ---- */
struct qsee_lsnr {
	uint32_t id;
	uint32_t sb_len;
	const char *name;
	int optional;
	struct qbuf sb;
	int registered;
};

static struct qsee_lsnr g_lsnrs[] = {
	{ .id = RPMB_SERVICE, .sb_len = 0x6400, .name = "RPMB" },
	{ .id = FS_SERVICE,   .sb_len = 0x5000, .name = "FS" },
	{ .id = TIME_SERVICE, .sb_len = 0x5000, .name = "TIME" },
	{ .id = GPFS_SERVICE, .sb_len = GPFS_SB, .name = "GPFS", .optional = 1 },
};
#define N_LSNR (sizeof(g_lsnrs) / sizeof(g_lsnrs[0]))

static struct qbuf g_sgl;
static int g_gpfs_want;
static int g_gk_writes_allowed;
static uint32_t g_write_attempts;
static uint32_t g_rpmb_size_half, g_rpmb_rwc;
static struct qsee_vfs *g_vfs_active;
static int32_t g_fs_errno;

#define VFS_FD_BASE 1000
#define VFS_NFD 16
static struct { int used, file, wr; uint32_t pos; } g_vfd[VFS_NFD];

/* Read-only host persist vnode fds for FS listener */
#define RO_FD_BASE 100
#define RO_NFD 16
static struct { int used; vnode_t vp; off_t pos; } g_rofd[RO_NFD];

static void
rofd_close_all(void)
{
	vfs_context_t ctx = vfs_context_kernel();
	for (int i = 0; i < RO_NFD; i++) {
		if (g_rofd[i].used && g_rofd[i].vp) {
			vnode_close(g_rofd[i].vp, FREAD, ctx);
		}
		bzero(&g_rofd[i], sizeof(g_rofd[i]));
	}
}

static int
vfs_find(const char *rel)
{
	if (!g_vfs_active) return -1;
	for (int i = 0; i < QSEE_VFS_FILES; i++) {
		if (g_vfs_active->f[i].name[0] && strcmp(g_vfs_active->f[i].name, rel) == 0) return i;
	}
	return -1;
}

static int
vfs_create(const char *rel)
{
	if (!g_vfs_active || !rel[0] || strlen(rel) >= QSEE_VFS_NAME || strchr(rel, '/')) return -1;
	for (int i = 0; i < QSEE_VFS_FILES; i++) {
		if (!g_vfs_active->f[i].name[0]) {
			snprintf(g_vfs_active->f[i].name, QSEE_VFS_NAME, "%s", rel);
			return i;
		}
	}
	return -1;
}

static void
vfs_unlink_idx(int fi)
{
	if (!g_vfs_active || fi < 0 || fi >= QSEE_VFS_FILES) return;
	struct qsee_vfile *f = &g_vfs_active->f[fi];
	if (f->data && f->cap) {
		bzero(f->data, f->cap);
		kfree_data(f->data, f->cap);
	}
	bzero(f, sizeof(*f));
	g_vfs_active->unlinks++;
}

static const char *
vfs_rel(const char *p)
{
	if (!g_vfs_active) return NULL;
	size_t pl = strlen(g_vfs_active->prefix);
	if (strncmp(p, g_vfs_active->prefix, pl) != 0) return NULL;
	if (p[pl] == '\0') return "";
	if (p[pl] != '/') return NULL;
	const char *r = p + pl + 1;
	if (strnstr(r, "..", strlen(r)) || strchr(r, '/')) return NULL;
	return r;
}

static int
vfs_write_at(int i, uint32_t pos, const uint8_t *src, uint32_t cnt)
{
	struct qsee_vfile *f = &g_vfs_active->f[i];
	uint64_t end = (uint64_t)pos + cnt;
	if (end > g_vfs_active->max_size) return -1;
	if (end > f->cap) {
		uint32_t nc = f->cap ? f->cap : 0x10000;
		while (nc < end) nc *= 2;
		if (nc > g_vfs_active->max_size) nc = g_vfs_active->max_size;
		uint8_t *nd = (uint8_t *)kalloc_data(nc, Z_WAITOK | Z_ZERO);
		if (!nd) return -1;
		if (f->data && f->cap) {
			memcpy(nd, f->data, f->len);
			bzero(f->data, f->cap);
			kfree_data(f->data, f->cap);
		}
		f->data = nd; f->cap = nc;
	}
	if (pos > f->len) bzero(f->data + f->len, pos - f->len);
	if (cnt) memcpy(f->data + pos, src, cnt);
	if (end > f->len) f->len = (uint32_t)end;
	g_vfs_active->writes++;
	g_vfs_active->bytes_written += cnt;
	return 0;
}

static uint32_t
fs_ret(uint8_t *b, uint32_t cmd, int32_t r)
{
	put_u32(b, cmd);
	put_u32(b + 4, (uint32_t)r);
	return 8;
}

static int32_t
fs_fail(int32_t e)
{
	g_fs_errno = e;
	return -1;
}

static uint32_t
fs_stat_resp(uint8_t *b, uint32_t cmd, int dir, uint64_t sz)
{
	bzero(b + 4, 0x80);
	put_u32(b, cmd);
	/* Linux arm64 struct stat offsets matching libdrmfs */
	put_u32(b + 0x14, dir ? (0040000u | 0700u) : (0100000u | 0600u));
	put_u32(b + 0x18, 1);
	put_u64(b + 0x34, sz);
	put_u32(b + 0x3c, 4096);
	put_u64(b + 0x44, (sz + 511) / 512);
	put_u32(b + 0x84, 0);
	return 0x88;
}

static uint32_t
serve_rpmb(uint8_t *b, uint32_t sb_len)
{
	uint32_t cmd = rd_u32(b);
	if (cmd == 0x101) {
		uint32_t ver = rd_u32(b + 4);
		int32_t st = g_rpmb_size_half ? 0 : -1;
		bzero(b, 0x28);
		put_u32(b, cmd);
		if (ver == 0) {
			put_u32(b + 4, 1); put_u32(b + 8, 0xffffffffu);
			return 0x14;
		}
		put_u32(b + 4, ver == 1 ? 1 : 2);
		put_u32(b + 8, (uint32_t)st);
		put_u32(b + 0xc, g_rpmb_size_half);
		put_u32(b + 0x10, g_rpmb_rwc);
		if (ver == 1) return 0x14;
		put_u32(b + 0x14, 9); /* UFS */
		return 0x28;
	}
	if (cmd == 0x104) {
		bzero(b, 0x10);
		put_u32(b, 0x104); put_u32(b + 4, 0xffffffffu); put_u32(b + 0xc, 0x10);
		return 0x10;
	}
	if (cmd == 0x102 || cmd == 0x103) {
		uint32_t n = rd_u32(b + 4), off = rd_u32(b + 0xc), rwc = rd_u32(b + 0x14);
		int32_t st = -1;
		uint32_t rlen = 0;
		if (cmd == 0x103) {
			if (!g_gk_writes_allowed || sweet_rpmb_mode_kern() != 2) {
				QSAY("RPMB WRITE refused (allowed=%d mode=%d)", g_gk_writes_allowed, sweet_rpmb_mode_kern());
				g_write_attempts++;
				put_u32(b + 4, (uint32_t)-1); put_u32(b + 8, 0); put_u32(b + 0xc, 0x14);
				return 0x14;
			}
			if (!rwc) rwc = n;
			int bad = (n < 1 || n > 64 || rwc < 1 || rwc > 64 || (n % rwc) != 0 ||
			    (uint64_t)off + (uint64_t)n * 512 > sb_len);
			for (uint32_t i = 0; !bad && i < n; i++) {
				const uint8_t *f = b + off + i * 512;
				uint16_t ft = (uint16_t)((f[510] << 8) | f[511]);
				uint32_t addr = (uint32_t)((f[504] << 8) | f[505]);
				uint32_t cnt = (uint32_t)((f[506] << 8) | f[507]);
				if (ft != 3 || addr < GK_BLK_LO || addr + (cnt ? cnt : 1) > GK_BLK_HI) {
					QSAY("RPMB WRITE outside GK range: type 0x%x addr %u cnt %u", ft, addr, cnt);
					bad = 1;
				}
			}
			if (bad) {
				g_write_attempts++;
			} else {
				uint8_t res_frame[512] = { 0 };
				int err = 0;
				for (uint32_t c = 0; !err && c < n / rwc; c++) {
					uint32_t got = 0;
					int32_t xe = 0;
					err = sweet_rpmb_xfer_kern(2, rwc, rwc, b + off + c * rwc * 512,
					    res_frame, &got, &xe, NULL, NULL);
					if (!err && (xe || got != 1)) err = EIO;
				}
				if (!err) {
					memcpy(b + 0x14, res_frame, 512);
					st = 0;
					rlen = 512;
				}
			}
		} else if ((uint64_t)off + 512 <= sb_len && n >= 1 && n <= 64 &&
		    (uint64_t)0x14 + (uint64_t)n * 512 <= sb_len) {
			uint32_t per = g_rpmb_rwc ? g_rpmb_rwc : n;
			uint32_t chunks = (n + per - 1) / per;
			uint8_t *out = (uint8_t *)kalloc_data((size_t)n * 512, Z_WAITOK | Z_ZERO);
			int err = (out && (uint64_t)off + (uint64_t)chunks * 512 <= sb_len) ? 0 : ENOMEM;
			uint32_t left = n, got_tot = 0;
			for (uint32_t c = 0; !err && c < chunks; c++) {
				uint32_t k = left < per ? left : per;
				uint32_t got = 0;
				int32_t xe = 0;
				err = sweet_rpmb_xfer_kern(1, k, 0, b + off + c * 512,
				    out + (size_t)got_tot * 512, &got, &xe, NULL, NULL);
				if (!err && (xe || got != k)) err = EIO;
				got_tot += k;
				left -= k;
			}
			if (!err) {
				memcpy(b + 0x14, out, (size_t)n * 512);
				st = 0;
				rlen = n * 512;
			}
			if (out) kfree_data(out, (size_t)n * 512);
		}
		put_u32(b + 4, (uint32_t)st); put_u32(b + 8, rlen); put_u32(b + 0xc, 0x14);
		return 0x14 + rlen;
	}
	put_u32(b + 4, 0xfffffff9u); put_u32(b + 8, 0); put_u32(b + 0xc, 0x14);
	return 0x14;
}

static int
map_persist_path(const char *tz, char *out, size_t len)
{
	if (strnstr(tz, "..", strlen(tz))) return -1;
	if (strncmp(tz, "/persist/", 9) == 0) {
		snprintf(out, len, "/var/local/tz/persist/%s", tz + 9);
		return 0;
	}
	return -1;
}

static uint32_t
serve_fs(uint8_t *b, uint32_t sb_len)
{
	if (sb_len < 0x110) return 0;
	uint32_t cmd = rd_u32(b);
	char p[0x101];
	const char *rel;
	int k, fi;

	/* 1. Try in-memory VFS first (FPC template DB) */
	switch (cmd) {
	case 0x202:
	case 0x203: {
		uint32_t fl = rd_u32(b + (cmd == 0x202 ? 0x104 : 0x108));
		memcpy(p, b + (cmd == 0x202 ? 4 : 8), 0x100); p[0x100] = 0;
		if ((rel = vfs_rel(p)) != NULL) {
			fi = rel[0] ? vfs_find(rel) : -1;
			int existed = fi >= 0;
			if (fi < 0 && rel[0] && (fl & 0x40)) fi = vfs_create(rel);
			for (k = 0; k < VFS_NFD && g_vfd[k].used; k++) {}
			if (fi < 0 || k == VFS_NFD || ((fl & 0x80) && (fl & 0x40) && existed)) {
				if (fi >= 0 && !existed) vfs_unlink_idx(fi);
				return fs_ret(b, cmd, fs_fail(fi < 0 ? LX_ENOENT : LX_EEXIST));
			}
			if (fl & 0x200) g_vfs_active->f[fi].len = 0;
			g_vfd[k].used = 1; g_vfd[k].file = fi; g_vfd[k].wr = (fl & 3) != 0;
			g_vfd[k].pos = (fl & 0x400) ? g_vfs_active->f[fi].len : 0;
			g_vfs_active->opens++;
			return fs_ret(b, cmd, VFS_FD_BASE + k);
		}
		if (fl & (0x40 | 0x200 | 0x400 | 1 | 2)) {
			g_write_attempts++;
			return fs_ret(b, cmd, fs_fail(LX_EROFS));
		}
		char hp[300];
		if (map_persist_path(p, hp, sizeof(hp)) != 0) {
			return fs_ret(b, cmd, fs_fail(LX_ENOENT));
		}
		for (k = 0; k < RO_NFD && g_rofd[k].used; k++) {}
		if (k == RO_NFD) return fs_ret(b, cmd, fs_fail(24));
		vnode_t vp = NULLVP;
		if (vnode_open(hp, FREAD, 0, 0, &vp, vfs_context_kernel()) != 0) {
			return fs_ret(b, cmd, fs_fail(LX_ENOENT));
		}
		g_rofd[k].used = 1; g_rofd[k].vp = vp; g_rofd[k].pos = 0;
		return fs_ret(b, cmd, RO_FD_BASE + k);
	}
	case 0x206: {
		memcpy(p, b + 4, 0x100); p[0x100] = 0;
		if ((rel = vfs_rel(p)) != NULL) {
			fi = rel[0] ? vfs_find(rel) : -1;
			if (fi < 0 && rel[0]) fi = vfs_create(rel);
			for (k = 0; k < VFS_NFD && g_vfd[k].used; k++) {}
			if (fi < 0 || k == VFS_NFD) return fs_ret(b, cmd, fs_fail(LX_ENOSPC));
			g_vfs_active->f[fi].len = 0;
			g_vfd[k].used = 1; g_vfd[k].file = fi; g_vfd[k].wr = 1; g_vfd[k].pos = 0;
			g_vfs_active->opens++;
			return fs_ret(b, cmd, VFS_FD_BASE + k);
		}
		g_write_attempts++;
		return fs_ret(b, cmd, fs_fail(LX_EROFS));
	}
	case 0x207: {
		int fd = (int)rd_u32(b + 4);
		uint32_t cnt = rd_u32(b + 8);
		int32_t r = -1;
		if (fd >= VFS_FD_BASE && fd < VFS_FD_BASE + VFS_NFD && g_vfd[fd - VFS_FD_BASE].used && g_vfs_active) {
			k = fd - VFS_FD_BASE;
			struct qsee_vfile *f = &g_vfs_active->f[g_vfd[k].file];
			if (cnt <= 0x4e20 && 0x4e28 <= sb_len) {
				uint32_t avail = g_vfd[k].pos < f->len ? f->len - g_vfd[k].pos : 0;
				r = (int32_t)(cnt < avail ? cnt : avail);
				bzero(b + 4, 0x4e20);
				if (r > 0) memcpy(b + 4, f->data + g_vfd[k].pos, (size_t)r);
				g_vfd[k].pos += (uint32_t)r;
				g_vfs_active->reads++; g_vfs_active->bytes_read += (uint32_t)r;
			}
		} else if (fd >= RO_FD_BASE && fd < RO_FD_BASE + RO_NFD && g_rofd[fd - RO_FD_BASE].used) {
			k = fd - RO_FD_BASE;
			if (cnt <= 0x4e20 && 0x4e28 <= sb_len) {
				bzero(b + 4, 0x4e20);
				int resid = 0;
				vfs_context_t ctx = vfs_context_kernel();
				if (vn_rdwr(UIO_READ, g_rofd[k].vp, (caddr_t)(b + 4), (int)cnt, g_rofd[k].pos,
				    UIO_SYSSPACE, 0, vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx)) == 0) {
					r = (int32_t)cnt - resid;
					g_rofd[k].pos += r;
				}
			}
		}
		put_u32(b, cmd); put_u32(b + 0x4e24, (uint32_t)r);
		return 0x4e28;
	}
	case 0x208: {
		int fd = (int)rd_u32(b + 4);
		uint32_t cnt = sb_len >= 0x4e2c ? rd_u32(b + 0x4e28) : 0xffffffffu;
		if (fd >= VFS_FD_BASE && fd < VFS_FD_BASE + VFS_NFD && g_vfd[fd - VFS_FD_BASE].used && g_vfs_active) {
			k = fd - VFS_FD_BASE;
			if (g_vfd[k].wr && cnt <= 0x4e20 && vfs_write_at(g_vfd[k].file, g_vfd[k].pos, b + 8, cnt) == 0) {
				g_vfd[k].pos += cnt;
				return fs_ret(b, cmd, (int32_t)cnt);
			}
			return fs_ret(b, cmd, fs_fail(LX_EFBIG));
		}
		g_write_attempts++;
		return fs_ret(b, cmd, fs_fail(LX_EROFS));
	}
	case 0x209: {
		int fd = (int)rd_u32(b + 4);
		if (fd >= VFS_FD_BASE && fd < VFS_FD_BASE + VFS_NFD && g_vfd[fd - VFS_FD_BASE].used) {
			g_vfd[fd - VFS_FD_BASE].used = 0;
			return fs_ret(b, cmd, 0);
		}
		if (fd >= RO_FD_BASE && fd < RO_FD_BASE + RO_NFD && g_rofd[fd - RO_FD_BASE].used) {
			vnode_close(g_rofd[fd - RO_FD_BASE].vp, FREAD, vfs_context_kernel());
			g_rofd[fd - RO_FD_BASE].used = 0;
			g_rofd[fd - RO_FD_BASE].vp = NULLVP;
			return fs_ret(b, cmd, 0);
		}
		return fs_ret(b, cmd, fs_fail(LX_EBADF));
	}
	case 0x20a: { /* lseek */
		int fd = (int)rd_u32(b + 4);
		int32_t off = (int32_t)rd_u32(b + 8);
		uint32_t wh = rd_u32(b + 0xc);
		if (fd >= VFS_FD_BASE && fd < VFS_FD_BASE + VFS_NFD && g_vfd[fd - VFS_FD_BASE].used && g_vfs_active) {
			k = fd - VFS_FD_BASE;
			uint32_t len = g_vfs_active->f[g_vfd[k].file].len;
			int64_t np = wh == 0 ? off : wh == 1 ? (int64_t)g_vfd[k].pos + off : (int64_t)len + off;
			if (np < 0 || np > 0x7fffffffLL) return fs_ret(b, cmd, fs_fail(LX_EINVAL));
			g_vfd[k].pos = (uint32_t)np;
			return fs_ret(b, cmd, (int32_t)np);
		}
		if (fd >= RO_FD_BASE && fd < RO_FD_BASE + RO_NFD && g_rofd[fd - RO_FD_BASE].used) {
			k = fd - RO_FD_BASE;
			struct vnode_attr va;
			VATTR_INIT(&va); VATTR_WANTED(&va, va_data_size);
			if (vnode_getattr(g_rofd[k].vp, &va, vfs_context_kernel()) != 0) return fs_ret(b, cmd, fs_fail(LX_EIO));
			int64_t np = wh == 0 ? off : wh == 1 ? (int64_t)g_rofd[k].pos + off : (int64_t)va.va_data_size + off;
			if (np < 0 || np > 0x7fffffffLL) return fs_ret(b, cmd, fs_fail(LX_EINVAL));
			g_rofd[k].pos = (off_t)np;
			return fs_ret(b, cmd, (int32_t)np);
		}
		return fs_ret(b, cmd, fs_fail(LX_EBADF));
	}
	case 0x20c: { /* unlink */
		memcpy(p, b + 4, 0x100); p[0x100] = 0;
		if ((rel = vfs_rel(p)) != NULL && rel[0]) {
			fi = vfs_find(rel);
			if (fi >= 0) { vfs_unlink_idx(fi); return fs_ret(b, cmd, 0); }
			return fs_ret(b, cmd, fs_fail(LX_ENOENT));
		}
		g_write_attempts++;
		return fs_ret(b, cmd, fs_fail(LX_EROFS));
	}
	case 0x20e:
	case 0x20f:
	case 0x219: { /* fstat / lstat / stat */
		if (cmd == 0x20e) {
			int fd = (int)rd_u32(b + 4);
			if (fd >= VFS_FD_BASE && fd < VFS_FD_BASE + VFS_NFD && g_vfd[fd - VFS_FD_BASE].used && g_vfs_active) {
				return fs_stat_resp(b, cmd, 0, g_vfs_active->f[g_vfd[fd - VFS_FD_BASE].file].len);
			}
			if (fd >= RO_FD_BASE && fd < RO_FD_BASE + RO_NFD && g_rofd[fd - RO_FD_BASE].used) {
				struct vnode_attr va;
				VATTR_INIT(&va); VATTR_WANTED(&va, va_data_size);
				if (vnode_getattr(g_rofd[fd - RO_FD_BASE].vp, &va, vfs_context_kernel()) == 0) {
					return fs_stat_resp(b, cmd, 0, va.va_data_size);
				}
			}
		} else {
			memcpy(p, b + 4, 0x100); p[0x100] = 0;
			if ((rel = vfs_rel(p)) != NULL) {
				if (!rel[0]) return fs_stat_resp(b, cmd, 1, 4096);
				fi = vfs_find(rel);
				if (fi >= 0) return fs_stat_resp(b, cmd, 0, g_vfs_active->f[fi].len);
			}
		}
		put_u32(b, cmd); put_u32(b + 0x84, (uint32_t)fs_fail(LX_ENOENT));
		return 0x88;
	}
	case 0x214: { /* testdir */
		memcpy(p, b + 4, 0x100); p[0x100] = 0;
		if ((rel = vfs_rel(p)) != NULL && !rel[0]) return fs_ret(b, cmd, 0);
		return fs_ret(b, cmd, fs_fail(LX_ENOENT));
	}
	case 0x216: /* fsync */
		return fs_ret(b, cmd, 0);
	case 0x21e: /* errno */
		return fs_ret(b, cmd, g_fs_errno);
	default:
		return fs_ret(b, cmd, fs_fail(LX_EINVAL));
	}
}

static uint32_t
serve_gpfs(uint8_t *b, uint32_t sb_len)
{
	if (sb_len < 0x204) return 0;
	uint32_t cmd = rd_u32(b), op = cmd & 3, base = cmd >> 2;
	if (cmd == 12) {
		put_u32(b + 4, 2); put_u32(b + 8, 0);
		return 12;
	}
	if (cmd > 12) {
		put_u32(b + 4, LX_EINVAL); put_u32(b + 8, 0);
		return 12;
	}
	char p[0x101];
	memcpy(p, b + 4, 0x100); p[0x100] = 0;
	const char *rel = (base == 0) ? vfs_rel(p) : NULL;
	if (!rel || !rel[0]) {
		if (op != 0) g_write_attempts++;
		put_u32(b + 4, op == 0 ? LX_ENOENT : LX_EROFS);
		put_u32(b + 8, 0);
		return op <= 1 ? 12 : 8;
	}
	int fi = vfs_find(rel);
	int32_t off = (int32_t)rd_u32(b + 0x104);
	uint32_t len = rd_u32(b + 0x108), e = 0, cnt = 0;
	switch (op) {
	case 0:
		if (fi < 0) e = LX_ENOENT;
		else if (off < 0 || 0xc + (uint64_t)len > sb_len) e = LX_EINVAL;
		else {
			struct qsee_vfile *f = &g_vfs_active->f[fi];
			cnt = (uint32_t)off < f->len ? f->len - (uint32_t)off : 0;
			if (cnt > len) cnt = len;
			if (cnt) memcpy(b + 0xc, f->data + off, cnt);
			g_vfs_active->reads++; g_vfs_active->bytes_read += cnt;
		}
		put_u32(b + 4, e); put_u32(b + 8, cnt);
		return 0xc + cnt;
	case 1: {
		int created = 0;
		if (fi < 0 && (fi = vfs_create(rel)) >= 0) { created = 1; g_vfs_active->opens++; }
		if (fi < 0) e = LX_ENOSPC;
		else if (off < 0 || 0x110 + (uint64_t)len > sb_len) e = LX_EINVAL;
		else if (vfs_write_at(fi, (uint32_t)off, b + 0x110, len) != 0) e = LX_EFBIG;
		else cnt = len;
		if (e && created) vfs_unlink_idx(fi);
		put_u32(b + 4, e); put_u32(b + 8, cnt);
		return 12;
	}
	case 2:
		if (fi >= 0) vfs_unlink_idx(fi);
		else e = LX_ENOENT;
		put_u32(b + 4, e);
		return 8;
	default: {
		char q[0x101];
		memcpy(q, b + 0x104, 0x100); q[0x100] = 0;
		const char *r2 = vfs_rel(q);
		if (!r2 || !r2[0]) e = LX_EROFS;
		else if (fi < 0) e = LX_ENOENT;
		else if (strcmp(rel, r2) != 0 && sweet_qsee_vfs_rename(g_vfs_active, rel, r2) != 0) e = LX_ENOSPC;
		put_u32(b + 4, e);
		return 8;
	}
	}
}

static uint32_t
serve_time(uint8_t *b)
{
	uint32_t cmd = rd_u32(b);
	bzero(b, 0x10);
	put_u32(b, cmd); put_u32(b + 4, 0xffffffffu);
	return 0x10;
}

static void
lsnr_down_locked(void)
{
	rofd_close_all();
	for (unsigned i = 0; i < N_LSNR; i++) {
		struct qsee_lsnr *l = &g_lsnrs[i];
		if (!l->registered) continue;
		uint64_t x[8] = { QSEE_SMC_LSTNR_DEREG, QSEE_ARGS_LSTNR_DEREG, l->id };
		int64_t rc = qsmc(x);
		if (rc == 0 && (uint32_t)x[1] == 0) {
			l->registered = 0;
			qbuf_free(&l->sb);
		} else {
			QSAY("listener %#x dereg failed (x0 %lld res %#x); sb leaked", l->id, (long long)rc, (unsigned)x[1]);
		}
	}
	qbuf_free(&g_sgl);
}

static int
lsnr_up_locked(int want_gpfs)
{
	g_gpfs_want = want_gpfs;
	g_fs_errno = 0;
	(void)sweet_rpmb_info_kern(&g_rpmb_size_half, &g_rpmb_rwc);
	if (qbuf_alloc(&g_sgl, PAGE_SIZE, PAGE_SIZE) != 0) return -1;
	for (unsigned i = 0; i < N_LSNR; i++) {
		struct qsee_lsnr *l = &g_lsnrs[i];
		if (l->optional && !g_gpfs_want) continue;
		if (qbuf_alloc(&l->sb, l->sb_len, PAGE_SIZE) != 0) {
			if (l->optional) continue;
			lsnr_down_locked();
			return -1;
		}
		uint64_t x[8] = { QSEE_SMC_LSTNR_REG_SI, QSEE_ARGS_LSTNR_REG, l->id, l->sb.pa, (uint32_t)l->sb.size };
		int64_t rc = qsmc(x);
		if (rc) {
			uint64_t y[8] = { QSEE_SMC_LSTNR_REG, QSEE_ARGS_LSTNR_REG, l->id, l->sb.pa, (uint32_t)l->sb.size };
			rc = qsmc(y);
			memcpy(x, y, sizeof(x));
		}
		if (rc || (uint32_t)x[1]) {
			QSAY("listener %#x (%s) register failed x0 %lld res %#x", l->id, l->name, (long long)rc, (unsigned)x[1]);
			qbuf_free(&l->sb);
			if (l->optional) continue;
			lsnr_down_locked();
			return -1;
		}
		l->registered = 1;
	}
	return 0;
}

static void
serve_one_locked(uint64_t x[8], uint32_t id)
{
	struct qsee_lsnr *l = NULL;
	for (unsigned i = 0; i < N_LSNR; i++) {
		if (g_lsnrs[i].id == id && g_lsnrs[i].registered) { l = &g_lsnrs[i]; break; }
	}
	if (!l) {
		uint64_t y[8] = { QSEE_SMC_LSTNR_RESP, QSEE_ARGS_LSTNR_RESP, id, QSEOS_RESULT_FAILURE };
		qsmc(y);
		memcpy(x, y, 4 * sizeof(uint64_t));
		return;
	}
	qbuf_sync_from_tz(&l->sb, 0, l->sb.size);
	uint8_t *buf = (uint8_t *)l->sb.va;
	uint32_t n = id == RPMB_SERVICE ? serve_rpmb(buf, (uint32_t)l->sb.size) :
	    id == FS_SERVICE ? serve_fs(buf, (uint32_t)l->sb.size) :
	    id == GPFS_SERVICE ? serve_gpfs(buf, (uint32_t)l->sb.size) : serve_time(buf);
	qbuf_sync_to_tz(&l->sb, 0, n);
	qsee_stat_lsnr++;
	uint64_t y[8] = { QSEE_SMC_LSTNR_RESP_WL, QSEE_ARGS_LSTNR_RESP_WL, id, QSEOS_RESULT_SUCCESS, g_sgl.pa, 32 };
	qsmc(y);
	memcpy(x, y, 4 * sizeof(uint64_t));
}

static int
serve_loop_locked(uint64_t x[8], uint32_t appid)
{
	for (int round = 0; round < 4000; round++) {
		if ((int64_t)x[0]) return 0;
		uint32_t res = (uint32_t)x[1], type = (uint32_t)x[2], data = (uint32_t)x[3];
		if (res == QSEOS_RESULT_INCOMPLETE) {
			serve_one_locked(x, data);
			continue;
		}
		if (res == QSEOS_RESULT_BLOCKED) {
			uint64_t y[8] = { QSEE_SMC_CONT_BLOCKED_SI, QSEE_ARGS_CONT_BLOCKED, type };
			if (qsmc(y)) {
				uint64_t w[8] = { QSEE_SMC_CONT_BLOCKED, QSEE_ARGS_CONT_BLOCKED, appid };
				qsmc(w);
				memcpy(x, w, 4 * sizeof(uint64_t));
			} else {
				memcpy(x, y, 4 * sizeof(uint64_t));
			}
			continue;
		}
		return 0;
	}
	return 1;
}

/* ---- Persistent 3-page cache for fpc_send64 (zero per-call kmem_alloc_contig) ---- */
static struct qbuf g_fpc_sb, g_fpc_bulk, g_fpc_arg;

static int
fpc_send64_locked(uint32_t appid, uint8_t *data, size_t len, const char *what, int serve_lsnr)
{
	if (len > PAGE_SIZE) return 2;
	if (!g_fpc_sb.va && qbuf_alloc(&g_fpc_sb, PAGE_SIZE, PAGE_SIZE) != 0) return 2;
	if (!g_fpc_bulk.va && qbuf_alloc(&g_fpc_bulk, PAGE_SIZE, PAGE_SIZE) != 0) return 2;
	if (!g_fpc_arg.va && qbuf_alloc(&g_fpc_arg, PAGE_SIZE, PAGE_SIZE) != 0) return 2;

	uint8_t *sb = (uint8_t *)g_fpc_sb.va;
	uint8_t *bulk = (uint8_t *)g_fpc_bulk.va;
	uint8_t *arg = (uint8_t *)g_fpc_arg.va;
	bzero(sb, 0x80);
	bzero(arg, 0x100);
	memcpy(bulk, data, len);
	if (len < PAGE_SIZE) bzero(bulk + len, PAGE_SIZE - len);

	put_u32(sb + 0, (uint32_t)len);
	put_u64(sb + 4, g_fpc_bulk.pa);
	put_u64(arg + 0, g_fpc_sb.pa + 0x40);
	put_u64(arg + 8, 0x40);
	put_u64(arg + 16, g_fpc_arg.pa + 0x80);
	put_u64(arg + 24, 8 * MAX_ION_FD);
	put_u32(arg + 0x80, SGLIST_SET(1, 1, 4));
	put_u32(arg + 0x84, (uint32_t)g_fpc_bulk.size);

	qbuf_sync_to_tz(&g_fpc_bulk, 0, PAGE_SIZE);
	qbuf_sync_to_tz(&g_fpc_sb, 0, 0x80);
	qbuf_sync_to_tz(&g_fpc_arg, 0, 0x100);

	uint64_t x[8] = { QSEE_SMC_SEND_DATA_WL, QSEE_ARGS_SEND_DATA_WL, appid, g_fpc_sb.pa, 0x40, g_fpc_arg.pa };
	qsmc(x);
	if (serve_lsnr) {
		if (serve_loop_locked(x, appid)) return 4;
	} else {
		unsigned n_seen = 0;
		abort_listeners(x, appid, what, &n_seen);
		if (n_seen) return 4;
	}
	if ((int64_t)x[0] || (uint32_t)x[1] != QSEOS_RESULT_SUCCESS) {
		QSAY("%s: TZ err x0 %lld res %#x", what, (long long)x[0], (unsigned)x[1]);
		qsee_stat_errs++;
		return 3;
	}
	qbuf_sync_from_tz(&g_fpc_sb, 0, 0x80);
	qbuf_sync_from_tz(&g_fpc_bulk, 0, len);
	memcpy(data, bulk, len);
	return 0;
}

int
sweet_qsee_fpc_send64(uint32_t appid, uint8_t *data, size_t len, const char *what)
{
	lck_mtx_lock(&qsee_lock);
	int r = fpc_send64_locked(appid, data, len, what, 0);
	lck_mtx_unlock(&qsee_lock);
	return r;
}

int
sweet_qsee_fpc_sensor_cmd(uint32_t appid, uint8_t *d, uint32_t cmd, int32_t *status)
{
	static const uint32_t retry_ms[] = { 10, 20 };
	for (int t = 0;; t++) {
		put_u32(d + 0, 10); put_u32(d + 4, cmd); put_u32(d + 8, 0);
		int rc = sweet_qsee_fpc_send64(appid, d, FPC_SENSOR_LEN, "fpc/g10");
		if (rc) return rc;
		*status = (int32_t)rd_u32(d + 8);
		if (*status != FPC_TA_BUSY || t == 2) {
			return *status ? 5 : 0;
		}
		qsee_sleep_ms(retry_ms[t]);
	}
}

int
sweet_qsee_fpc_bio(uint32_t appid, uint8_t *d, uint32_t cmd, int32_t *status)
{
	put_u32(d + 0, 11); put_u32(d + 4, cmd); put_u32(d + 8, 0);
	int r = sweet_qsee_fpc_send64(appid, d, FPC_SENSOR_LEN, "fpc/g11");
	*status = (int32_t)rd_u32(d + 8);
	return r;
}

int
sweet_qsee_fpc_get_ids(uint32_t appid, uint32_t out[5], uint32_t *count, int32_t *status)
{
	uint8_t d[FPC_SENSOR_LEN] = { 0 };
	put_u32(d + 0xc, 5);
	int r = sweet_qsee_fpc_bio(appid, d, 7, status);
	if (r) return r;
	uint32_t n = rd_u32(d + 0xc);
	if (n > 5) n = 5;
	for (uint32_t i = 0; i < n; i++) out[i] = rd_u32(d + 0x10 + 4 * i);
	*count = n;
	return 0;
}

int
sweet_qsee_fpc_delete(uint32_t appid, uint32_t fid)
{
	uint8_t d[FPC_SENSOR_LEN] = { 0 };
	int32_t st = 0;
	put_u32(d + 0xc, fid);
	int r = sweet_qsee_fpc_bio(appid, d, 8, &st);
	return r ? r : st ? 5 : 0;
}

int
sweet_qsee_fpc_set_auth_challenge(uint32_t fpc_appid, uint64_t challenge, int32_t *ta_status)
{
	uint8_t d[FPC_SENSOR_LEN] = { 0 };
	put_u32(d, 3); put_u32(d + 4, 1); put_u64(d + 0x10, challenge);
	int r = sweet_qsee_fpc_send64(fpc_appid, d, FPC_SENSOR_LEN, "fpc/set_auth_ch");
	*ta_status = (int32_t)rd_u32(d + 8);
	return r;
}

int
sweet_qsee_fpc_get_auth_result(uint32_t fpc_appid, uint8_t hat[QSEE_HAT_LEN], int32_t *ta_status)
{
	uint8_t d[0x10 + QSEE_HAT_LEN] = { 0 };
	put_u32(d, 3); put_u32(d + 4, 4); put_u32(d + 0xc, QSEE_HAT_LEN);
	int r = sweet_qsee_fpc_send64(fpc_appid, d, sizeof(d), "fpc/get_auth_res");
	*ta_status = (int32_t)rd_u32(d + 8);
	if (!r && !*ta_status) memcpy(hat, d + 0x10, QSEE_HAT_LEN);
	bzero(d, sizeof(d));
	return r;
}

void
sweet_qsee_hat_parse(const uint8_t t[QSEE_HAT_LEN], struct qsee_hat_info *i)
{
	bzero(i, sizeof(*i));
	i->version = t[0];
	for (int k = 8; k >= 1; k--) i->challenge = (i->challenge << 8) | t[k];
	for (int k = 16; k >= 9; k--) i->user_id = (i->user_id << 8) | t[k];
	for (int k = 24; k >= 17; k--) i->authenticator_id = (i->authenticator_id << 8) | t[k];
	i->authenticator_type = ((uint32_t)t[25] << 24) | ((uint32_t)t[26] << 16) | ((uint32_t)t[27] << 8) | t[28];
	for (int k = 29; k <= 36; k++) i->timestamp = (i->timestamp << 8) | t[k];
}

/* ---- Keymaster + Gatekeeper (0x200 / 0x205 / 0x1002 uid 0x7e000001) ---- */
static int
km_send_locked(uint32_t km_id, const uint8_t *req, uint32_t req_len, uint32_t sb_len,
    uint32_t rsp_off, uint32_t tz_rsp_len, uint8_t *resp, uint32_t rsp_len, uint32_t uid)
{
	uint32_t cmd = rd_u32(req);
	if (!(cmd == 0x200 || cmd == 0x205 || (cmd == 0x1002 && uid == QSEE_GK_UID))) {
		QSAY("REFUSED km cmd %#x uid %#x", cmd, uid);
		return -2;
	}
	struct qbuf sb = { 0 }, arg = { 0 };
	if (qbuf_alloc(&sb, sb_len, PAGE_SIZE) != 0) return -1;
	if (qbuf_alloc(&arg, PAGE_SIZE, PAGE_SIZE) != 0) { qbuf_free(&sb); return -1; }

	memcpy((void *)sb.va, req, req_len);
	uint8_t *a = (uint8_t *)arg.va;
	put_u64(a + 0, sb.pa + rsp_off);
	put_u64(a + 8, tz_rsp_len);
	put_u64(a + 16, arg.pa + 0x80);
	put_u64(a + 24, 8 * MAX_ION_FD);
	qbuf_sync_to_tz(&sb, 0, sb_len);
	qbuf_sync_to_tz(&arg, 0, 0x100);

	uint64_t x[8] = { QSEE_SMC_SEND_DATA_WL, QSEE_ARGS_SEND_DATA_WL, km_id, sb.pa, req_len, arg.pa };
	qsmc(x);
	int rc = -1;
	if (serve_loop_locked(x, km_id) == 0 && (int64_t)x[0] == 0 && (uint32_t)x[1] == QSEOS_RESULT_SUCCESS) {
		qbuf_sync_from_tz(&sb, rsp_off, rsp_len);
		memcpy(resp, (const uint8_t *)sb.va + rsp_off, rsp_len);
		rc = 0;
	}
	qbuf_free(&arg);
	qbuf_free(&sb);
	return rc;
}

static int
gk_verify_locked(uint32_t km_id, uint64_t challenge, const char *pw, uint8_t hat[QSEE_HAT_LEN], uint32_t *hat_len)
{
	uint8_t *handle = NULL;
	size_t hl = 0;
	if (sweet_qsee_read_file(QSEE_GK_HANDLE_PATH, &handle, &hl, 512) != 0) {
		QSAY("gk VERIFY: cannot read %s", QSEE_GK_HANDLE_PATH);
		return -1;
	}
	uint32_t plen = (uint32_t)strlen(pw);
	uint32_t req_len = 0x20 + (uint32_t)hl + plen;
	uint32_t rsp_off = (req_len + 0x3f) & ~0x3fu;
	if (req_len > 0x400 || rsp_off + 0x100 > 0xa000) {
		bzero(handle, hl);
		kfree_data(handle, hl);
		return -1;
	}
	uint8_t *req = (uint8_t *)kalloc_data(0x400, Z_WAITOK | Z_ZERO);
	uint8_t rsp[0x100] = { 0 };
	if (!req) { bzero(handle, hl); kfree_data(handle, hl); return -1; }
	put_u32(req + 0, 0x1002);
	put_u32(req + 4, QSEE_GK_UID);
	put_u64(req + 8, challenge);
	put_u32(req + 0x10, 0x20);
	put_u32(req + 0x14, (uint32_t)hl);
	put_u32(req + 0x18, 0x20 + (uint32_t)hl);
	put_u32(req + 0x1c, plen);
	memcpy(req + 0x20, handle, hl);
	memcpy(req + 0x20 + hl, pw, plen);
	bzero(handle, hl);
	kfree_data(handle, hl);

	int prev_rpmb = sweet_rpmb_set_mode_kern(2);
	g_gk_writes_allowed = 1;
	int rc = km_send_locked(km_id, req, req_len, 0xa000, rsp_off, 0xa000 - rsp_off, rsp, sizeof(rsp), QSEE_GK_UID);
	g_gk_writes_allowed = 0;
	if (prev_rpmb >= 0) {
		(void)sweet_rpmb_set_mode_kern(prev_rpmb);
	}
	bzero(req, 0x400);
	kfree_data(req, 0x400);

	int32_t kst = (int32_t)rd_u32(rsp);
	uint32_t hoff = rd_u32(rsp + 4), hlen = rd_u32(rsp + 8);
	*hat_len = 0;
	if (!rc && !kst && hlen == QSEE_HAT_LEN && hoff + hlen <= sizeof(rsp)) {
		memcpy(hat, rsp + hoff, QSEE_HAT_LEN);
		*hat_len = QSEE_HAT_LEN;
	}
	bzero(rsp, sizeof(rsp));
	return rc ? -1 : kst;
}

int
sweet_qsee_fpc_authorize_enrol(uint32_t fpc_appid, int32_t *ta_status)
{
	uint8_t *pwbuf = NULL;
	size_t pwlen = 0;
	*ta_status = 0;
	if (read_file_internal(QSEE_GK_PW_PATH, &pwbuf, &pwlen, 128, 1) != 0) {
		QSAY("authorize_enrol: cannot read %s", QSEE_GK_PW_PATH);
		return 5;
	}
	char pw[80] = { 0 };
	size_t n = pwlen < sizeof(pw) - 1 ? pwlen : sizeof(pw) - 1;
	memcpy(pw, pwbuf, n);
	bzero(pwbuf, pwlen);
	kfree_data(pwbuf, pwlen);
	while (n > 0 && (pw[n - 1] == '\n' || pw[n - 1] == '\r')) pw[--n] = 0;
	if (n < 8 || n >= 64) { bzero(pw, sizeof(pw)); return 5; }

	lck_mtx_lock(&qsee_lock);
	uint32_t km = 0;
	int rc = 1;
	g_write_attempts = 0;
	if (lookup_locked("keymaster64", &km) != 0 || lsnr_up_locked(0) != 0) {
		lsnr_down_locked();
		lck_mtx_unlock(&qsee_lock);
		bzero(pw, sizeof(pw));
		return 1;
	}
	uint8_t req[0x40] = { 0 }, rsp[0x3c0] = { 0 }, d[0x400] = { 0 }, hat[QSEE_HAT_LEN] = { 0 };
	rc = 2;
	put_u32(req, 0x205); put_u32(req + 4, 2);
	int r = km_send_locked(km, req, 0x40, 0x1000, 0x40, 0x3c0, rsp, sizeof(rsp), 0);
	int32_t kst = (int32_t)rd_u32(rsp);
	uint32_t koff = rd_u32(rsp + 4), klen = rd_u32(rsp + 8);
	if (r || kst || !klen || klen > sizeof(d) - 0x10 || koff + klen > sizeof(rsp)) {
		*ta_status = r ? -1 : kst;
		goto out;
	}
	rc = 3;
	put_u32(d, 3); put_u32(d + 4, 5); put_u32(d + 0xc, klen);
	memcpy(d + 0x10, rsp + koff, klen);
	bzero(rsp, sizeof(rsp));
	r = fpc_send64_locked(fpc_appid, d, 0x10 + klen, "fpc/init_hw_auth", 1);
	*ta_status = (int32_t)rd_u32(d + 8);
	bzero(d, sizeof(d));
	if (r || *ta_status) goto out;

	rc = 4;
	put_u32(d, 3); put_u32(d + 4, 2);
	r = fpc_send64_locked(fpc_appid, d, FPC_SENSOR_LEN, "fpc/get_enrol_ch", 1);
	uint64_t ch = (uint64_t)rd_u32(d + 0x10) | ((uint64_t)rd_u32(d + 0x14) << 32);
	*ta_status = (int32_t)rd_u32(d + 8);
	if (r || *ta_status || !ch) goto out;

	rc = 5;
	uint32_t hl = 0;
	if (gk_verify_locked(km, ch, pw, hat, &hl) != 0 || hl != QSEE_HAT_LEN) goto out;

	rc = 6;
	bzero(d, sizeof(d));
	put_u32(d, 3); put_u32(d + 4, 3); put_u32(d + 0xc, QSEE_HAT_LEN);
	memcpy(d + 0x10, hat, QSEE_HAT_LEN);
	r = fpc_send64_locked(fpc_appid, d, 0x10 + QSEE_HAT_LEN, "fpc/authorize_enrol", 1);
	*ta_status = (int32_t)rd_u32(d + 8);
	if (!r && !*ta_status) rc = 0;
out:
	bzero(pw, sizeof(pw)); bzero(hat, sizeof(hat)); bzero(d, sizeof(d)); bzero(rsp, sizeof(rsp));
	g_gk_writes_allowed = 0;
	lsnr_down_locked();
	if (g_write_attempts) rc = 7;
	lck_mtx_unlock(&qsee_lock);
	return rc;
}

int
sweet_qsee_fpc_db_cmd(uint32_t fpc_appid, uint32_t id, const char *path, struct qsee_vfs *v, int32_t *ta_status)
{
	uint8_t d[0x200] = { 0 };
	size_t pl = strlen(path) + 1;
	*ta_status = 0;
	if ((id != QSEE_FPC_DB_LOAD && id != QSEE_FPC_DB_STORE) || pl > sizeof(d) - 0x10) return 1;
	lck_mtx_lock(&qsee_lock);
	g_write_attempts = 0;
	if (lsnr_up_locked(1) != 0) {
		lsnr_down_locked();
		lck_mtx_unlock(&qsee_lock);
		return 1;
	}
	g_vfs_active = v;
	bzero(g_vfd, sizeof(g_vfd));
	v->opens = v->reads = v->writes = v->unlinks = v->refused = 0;
	v->bytes_read = v->bytes_written = 0;
	put_u32(d, 2); put_u32(d + 4, id); put_u32(d + 0xc, (uint32_t)pl);
	memcpy(d + 0x10, path, pl);
	int r = fpc_send64_locked(fpc_appid, d, 0x10 + pl, id == QSEE_FPC_DB_STORE ? "fpc/db_store" : "fpc/db_load", 1);
	*ta_status = (int32_t)rd_u32(d + 8);
	g_vfs_active = NULL;
	bzero(g_vfd, sizeof(g_vfd));
	lsnr_down_locked();
	int wa = g_write_attempts;
	lck_mtx_unlock(&qsee_lock);
	return wa ? 7 : r;
}

/* ---- HAL capture loop (direct in-kernel GPIO112 wait, zero sysctl overhead) ---- */
static uint32_t g_storm_base = 0xffffffffu;
static uint64_t g_storm_t_ms;

static int
irq_storm(void)
{
	uint32_t v = sweet_fpc_irq_count_kern();
	uint64_t now = qsee_now_ms();
	if (g_storm_base == 0xffffffffu || now - g_storm_t_ms >= 1000) {
		g_storm_base = v;
		g_storm_t_ms = now;
		return 0;
	}
	if (v - g_storm_base > FPC_STORM_IRQS) {
		QSAY("IRQ storm: +%u in %llu ms", v - g_storm_base, (unsigned long long)(now - g_storm_t_ms));
		g_storm_base = v;
		g_storm_t_ms = now;
		return 1;
	}
	return 0;
}

/*
 * idle_mode:
 *   2 = cmd 2 (armed, idle waiting for finger): edge-wait + cb->idle(..., in_cmd2=1)
 *   1 = cmd 3 after early wake (no finger yet, idle): edge-wait + cb->idle(..., in_cmd2=0)
 *   0 = cmd 3 after real finger wake (actively capturing): level+irq 20 ms wait, NO cb->idle
 */
static int
hal_wait(const struct fpc_hal_cb *cb, uint64_t t0_ms, long deadline_ms, long cap_ms, uint64_t armed_ms, int idle_mode)
{
	uint64_t tw = qsee_now_ms();
	uint32_t c0 = sweet_fpc_irq_count_kern();
	for (;;) {
		if (irq_storm()) return -3;
		if (cb && cb->stop && cb->stop(cb->ctx)) {
			return sweet_fpc_level_kern() ? 1 : -2;
		}
		long left = deadline_ms ? (deadline_ms - (long)(qsee_now_ms() - t0_ms)) : 0x7fffffff;
		if (cap_ms > 0 && cap_ms - (long)(qsee_now_ms() - tw) < left) {
			left = cap_ms - (long)(qsee_now_ms() - tw);
		}
		if (left <= 0) {
			return sweet_fpc_level_kern() ? 1 : 0;
		}
		long since_pre = (long)(qsee_now_ms() - tw);
		int fast = 0;
		if (idle_mode && cb && cb->idle) {
			fast = cb->idle(cb->ctx, idle_mode == 2 ? (long)(qsee_now_ms() - armed_ms) : since_pre, idle_mode == 2);
		}
		int hit;
		long edge_sl = fast ? 30 : ((cb && cb->edge_ms > 0) ? cb->edge_ms : 500);
		if (idle_mode && since_pre >= FPC_EARLY_WAKE_MS) {
			hit = sweet_fpc_wait_edge_kern(left < edge_sl ? (int)left : (int)edge_sl);
			if (hit == 1 || hit == 2) return 1;
			hit = 0;
		} else {
			int sl = 20;
			hit = sweet_fpc_wait_kern(left < sl ? (int)left : sl);
		}
		if (hit) return hit;
		uint32_t c = sweet_fpc_irq_count_kern();
		long since = (long)(qsee_now_ms() - tw);
		if (since < FPC_EARLY_WAKE_MS) {
			c0 = c;
		} else if (c != c0) {
			return 1;
		}
		if (idle_mode && cb && cb->idle) {
			(void)cb->idle(cb->ctx, idle_mode == 2 ? (long)(qsee_now_ms() - armed_ms) : since, idle_mode == 2);
		}
	}
}

static int
hal_cmd(const struct fpc_hal_cb *cb, uint32_t appid, uint8_t *d, uint32_t cmd, int32_t *st)
{
	if (cb && cb->lock) cb->lock(cb->ctx);
	int r = sweet_qsee_fpc_sensor_cmd(appid, d, cmd, st);
	if (cb && cb->unlock) cb->unlock(cb->ctx);
	return r;
}

int
sweet_qsee_fpc_capture_hal(uint32_t appid, long deadline_ms, const struct fpc_hal_cb *cb, int32_t *st4, int *rounds)
{
	uint8_t d[FPC_SENSOR_LEN] = { 0 };
	int32_t st = 0, st5 = 0;
	uint64_t t0 = qsee_now_ms();
	*st4 = 0;
	for (int round = 1;; round++) {
		if (rounds) *rounds = round;
		bzero(d, sizeof(d));
		d[0xc] = 1;
		int r = hal_cmd(cb, appid, d, 2, &st);
		if (r) { *st4 = st; return FPC_HAL_ERR; }
		uint64_t ta = qsee_now_ms();
		int hit = hal_wait(cb, t0, deadline_ms, 0, ta, 2);
		long wake = (long)(qsee_now_ms() - ta);
		if (hit == -3) {
			if (sweet_fpc_level_kern()) hal_cmd(cb, appid, d, 1, &st);
			hal_cmd(cb, appid, d, 5, &st5);
			return FPC_HAL_STORM;
		}
		if (hit <= 0) {
			hal_cmd(cb, appid, d, 5, &st5);
			if (hit == -1) return FPC_HAL_ERR;
			return hit == -2 ? FPC_HAL_CANCEL : FPC_HAL_TIMEOUT;
		}
		r = hal_cmd(cb, appid, d, 1, &st);
		if (cb && cb->wake) cb->wake(cb->ctx, wake);
		if (r && r != 5) { *st4 = st; hal_cmd(cb, appid, d, 5, &st5); return FPC_HAL_ERR; }
		if (cb && cb->stop && cb->stop(cb->ctx)) { hal_cmd(cb, appid, d, 5, &st5); return FPC_HAL_CANCEL; }
		int early = (wake <= FPC_EARLY_WAKE_MS);
		int tries, why = 0;
		for (tries = 1; tries <= 4; tries++) {
			r = hal_cmd(cb, appid, d, 3, &st);
			if (r && r != 5) { why = 3; break; }
			hit = hal_wait(cb, t0, deadline_ms, cb ? cb->cap3_ms : 0, 0, (early && tries == 1) ? 1 : 0);
			if (hit <= 0) {
				why = hit == -3 ? 4 : hit == -2 ? 2 : hit == -1 ? 3 : 1;
				break;
			}
			int r4 = hal_cmd(cb, appid, d, 4, st4);
			if (r4 && r4 != 5) { why = 3; break; }
			if (cb && cb->wake) cb->wake(cb->ctx, (long)(qsee_now_ms() - ta));
			if (*st4 != 3 || (cb && cb->stop && cb->stop(cb->ctx))) break;
		}
		if (why != 2) {
			QSAY("capture r%d: wake=%ldms early=%d tries=%d why=%d st4=%d total=%ldms",
			    round, wake, early, tries > 4 ? 4 : tries, why, *st4, (long)(qsee_now_ms() - ta));
		}
		if (!why && *st4 == 0) return FPC_HAL_GOOD;
		if (why == 4 && sweet_fpc_level_kern()) hal_cmd(cb, appid, d, 4, &st5);
		hal_cmd(cb, appid, d, 5, &st5);
		if (why == 4) return FPC_HAL_STORM;
		if (why == 2) return FPC_HAL_CANCEL;
		if (why == 3) return FPC_HAL_ERR;
		if (!why && *st4 < 0) return FPC_HAL_FPCERR;
		if (cb && cb->retry) cb->retry(cb->ctx, why ? 3 : *st4);
		if (deadline_ms && (long)(qsee_now_ms() - t0) >= deadline_ms) return FPC_HAL_TIMEOUT;
	}
}
#endif /* ARM64_BOARD_CONFIG_SWEET */
