/*
 * redfin 1315: the GPU pool (sweet_gpu.c gpool_ranges: HLOS RAM below 4 GB that XNU does not manage) with zeroing off
 * the allocation path and size-class placement (kern.sweet_gpu_pool_v2, default 1; 0 = the 0115/1097 sorted free list
 * with the caller's bzero, as before).
 *
 * Before: one address-sorted free list, best fit, and every v2 allocation (SweetAccelerator BoAlloc) mapped its block
 * write-combined and bzero'd all of it on the caller's thread: gem-new 0.85 ms mean, 17 ms max.
 *   - Free runs (sorted, merged) + a free bitmap of 16 KB units. Best fit as before (it keeps the big runs whole: a
 *     binary buddy was tried first and refused ~50% more in a saturation test of the same size mix), but placed by
 *     size class: >= 2 MB on a 2 MB boundary, >= 64 KB on a 64 KB one, where the run allows it without a gap bigger
 *     than the alignment (the GPU's 2 MB / 64 KB mappings of 1316; 42% / 75% aligned vs 1% / 26% in that test, the
 *     same refusals).
 *   - Zeroing: each unit remembers whether it is known zero and the process its last bytes were for. A v2 allocation
 *     (sweet_gpu_pool_alloc_owned, owner = the client's pid) zeroes only the units of another owner that are not
 *     known zero (the same process gets its own old bytes back, as SweetAccelerator's 0156 reuse cache already
 *     does), and prefers a fitting run that needs none. A low-priority kernel thread (soft bound to the little
 *     cores) zeroes freed memory in 2 MB pieces through one permanent write-combined map of the pool, so the
 *     allocation path normally finds it zeroed and does no bzero and no map at all.
 *   - Kernel users (sweet_gpu_pool_alloc: camera, audio, scanout slots; they zero what they need): no zeroing.
 * All under gb_lock; sweet_gpu.c's wrappers keep the use/peak/refusal accounting and the switch (list <-> v2, the free
 * blocks moved over live under both locks). (Internal names keep the gbud prefix of the first, buddy, version.)
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <machine/machine_routines.h>
#include <vm/pmap.h>
#include <pexpert/pexpert.h>

#define GB_SHIFT        14                      /* 16 KB units (GPOOL_UNIT) */
#define GB_UNIT         (1ULL << GB_SHIFT)
#define GB_MAXU         61440                   /* 960 MB */
#define GB_MAXRUN       4096                    /* free runs (GPOOL_FREE_MAX) */
#define GB_CHUNK        128                     /* the zeroing thread's pieces: 2 MB */
#define GB_MAXR         4
#define GB_NIL          0xffffffffu

/*
 * 1318: NOT ml_io_map_wcomb: that allocates KMA_PERMANENT in the 32 MB io_submap (osfmk/arm/io_map.c IO_MAP_SIZE) with
 * KMA_NOFAIL. 1315's 920 MB map of the whole pool panicked at the first pool allocation (AppleCLCD::start), and 1318's
 * per-piece maps used up the submap (and ml_io_unmap kmem_frees from kernel_map: the wrong map). ui90 never booted
 * with pool v2 on. ml_io_map_unmappable maps in kernel_map (KMA_DATA), which ml_io_unmap gives back.
 */
extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern void ml_io_unmap(vm_offset_t addr, vm_size_t sz);
extern kern_return_t kernel_thread_start_priority(thread_continue_t continuation, void *parameter, integer_t priority,
    thread_t *new_thread);
extern void thread_bind_cluster_type(thread_t, char cluster_type, bool soft_bind);

static LCK_GRP_DECLARE(gb_grp, "sweet_gpool");
static LCK_MTX_DECLARE(gb_lock, &gb_grp);

static struct { uint64_t pa, size; uint32_t u0, nu; vm_offset_t kva; } gb_r[GB_MAXR];
static uint32_t gb_nr, gb_nu;
static bool gb_ready;
static struct { uint32_t u, n; } gb_run[GB_MAXRUN];     /* free runs, sorted by unit, merged (never across ranges) */
static uint32_t gb_nrun;
static int32_t gb_owner[GB_MAXU];               /* whose bytes the unit holds: pid, -1 unknown, -2 the kernel's */
static uint64_t gb_freebm[GB_MAXU / 64], gb_zerobm[GB_MAXU / 64];
/*
 * 1318: units the pool has handed out since boot (or since the switch to v2). Only these are ever zeroed in the
 * background. The first v2 boot (ui90) died before USB networking with no lastlog: v2 then wrote zeros over every
 * free unit of all three ranges from boot on, through a permanent write-combined map of the whole pool (a Normal
 * alias the CPU may read speculatively, also over blocks drivers later hand to the modem/ADSP/WLAN), and placed
 * allocations at the top of a range. The old list never wrote memory it had not handed out, mapped only the blocks
 * it gave and allocated bottom-up; v2 now does the same (per-piece maps, touched units only, from the run's start).
 */
static uint64_t gb_touchbm[GB_MAXU / 64];
static bool gb_zthread, gb_zbusy;
static uint32_t gb_zchan;
int sweet_gbud_on = -1;                         /* kern.sweet_gpu_pool_v2 (sweet_gpu.c), -1 = not read yet */

static struct {
	uint64_t allocClean, allocDirty, allocKernel, syncZeroBytes, bgZeroBytes, bgChunks, refused, leaked;
	uint64_t big, bigAligned, mid, midAligned;
} gb_st;

static inline bool gb_bit(const uint64_t *bm, uint32_t u) { return (bm[u >> 6] >> (u & 63)) & 1; }
static inline void gb_set(uint64_t *bm, uint32_t u) { bm[u >> 6] |= 1ULL << (u & 63); }
static inline void gb_clr(uint64_t *bm, uint32_t u) { bm[u >> 6] &= ~(1ULL << (u & 63)); }

static void
gb_setrange(uint64_t *bm, uint32_t u, uint32_t n, bool on)
{
	for (uint32_t i = 0; i < n; i++) {
		if (on) {
			gb_set(bm, u + i);
		} else {
			gb_clr(bm, u + i);
		}
	}
}

static int
gb_range_of(uint32_t u)
{
	for (uint32_t r = 0; r < gb_nr; r++) {
		if (u >= gb_r[r].u0 && u < gb_r[r].u0 + gb_r[r].nu) {
			return (int)r;
		}
	}
	return -1;
}

static uint64_t
gb_pa(uint32_t u)
{
	int r = gb_range_of(u);
	return r < 0 ? 0 : gb_r[r].pa + ((uint64_t)(u - gb_r[r].u0) << GB_SHIFT);
}

static bool
gb_unit(uint64_t pa, uint32_t *u)
{
	for (uint32_t r = 0; r < gb_nr; r++) {
		if (pa >= gb_r[r].pa && pa < gb_r[r].pa + gb_r[r].size) {
			*u = gb_r[r].u0 + (uint32_t)((pa - gb_r[r].pa) >> GB_SHIFT);
			return true;
		}
	}
	return false;
}

/* the first run at or after unit u */
static uint32_t
gb_run_at(uint32_t u)
{
	uint32_t lo = 0, hi = gb_nrun;
	while (lo < hi) {
		uint32_t mid = (lo + hi) / 2;
		if (gb_run[mid].u < u) {
			lo = mid + 1;
		} else {
			hi = mid;
		}
	}
	return lo;
}

/* Units [u, u + n) free (zero bits as they are), merged with the runs next to them in the same range. */
static void
gb_release(uint32_t u, uint32_t n)
{
	if (n == 0) {
		return;
	}
	gb_setrange(gb_freebm, u, n, true);
	int r = gb_range_of(u);
	uint32_t i = gb_run_at(u);
	bool prev = i > 0 && gb_run[i - 1].u + gb_run[i - 1].n == u && gb_range_of(gb_run[i - 1].u) == r;
	bool next = i < gb_nrun && u + n == gb_run[i].u && gb_range_of(gb_run[i].u) == r;
	if (prev) {
		gb_run[i - 1].n += n;
		if (next) {
			gb_run[i - 1].n += gb_run[i].n;
			memmove(&gb_run[i], &gb_run[i + 1], (gb_nrun - i - 1) * sizeof(gb_run[0]));
			gb_nrun--;
		}
	} else if (next) {
		gb_run[i].u = u;
		gb_run[i].n += n;
	} else if (gb_nrun < GB_MAXRUN) {
		memmove(&gb_run[i + 1], &gb_run[i], (gb_nrun - i) * sizeof(gb_run[0]));
		gb_run[i].u = u;
		gb_run[i].n = n;
		gb_nrun++;
	} else {
		gb_setrange(gb_freebm, u, n, false);
		gb_st.leaked += (uint64_t)n << GB_SHIFT;
		printf("SWEET GPOOL: run list full, %u units at %llx leak\n", n, gb_pa(u));
	}
}

/* [at, at + n) out of run i (in use from now; what is left of the run stays) */
static void
gb_take(uint32_t i, uint32_t at, uint32_t n)
{
	uint32_t s = gb_run[i].u, e = s + gb_run[i].n;
	memmove(&gb_run[i], &gb_run[i + 1], (gb_nrun - i - 1) * sizeof(gb_run[0]));
	gb_nrun--;
	gb_setrange(gb_freebm, at, n, false);
	if (at > s) {
		gb_release(s, at - s);
	}
	if (at + n < e) {
		gb_release(at + n, e - (at + n));
	}
}

/*
 * Where in run i an allocation of n units goes: from the run's start, as the free list did (1318: no longer from its
 * end), aligned up when that leaves a gap smaller than the alignment (2 MB for >= 2 MB, 64 KB for >= 64 KB: the GPU's big mappings, 1316), else the run's start.
 */
static uint32_t
gb_place(uint32_t i, uint32_t n)
{
	uint32_t s = gb_run[i].u, e = s + gb_run[i].n;
	uint64_t A = n >= 128 ? (128 * GB_UNIT) : n >= 4 ? (4 * GB_UNIT) : GB_UNIT;
	uint64_t ps = gb_pa(s), pe = ps + ((uint64_t)(e - s) << GB_SHIFT);
	if ((ps & (A - 1)) == 0) {
		return s;
	}
	uint64_t a = (ps + A - 1) & ~(A - 1);
	if (a + ((uint64_t)n << GB_SHIFT) <= pe) {
		return s + (uint32_t)((a - ps) >> GB_SHIFT);
	}
	return s;
}

/* units of [u, u + n) a process other than owner left, not known zero */
static uint32_t
gb_dirty_for(uint32_t u, uint32_t n, int owner)
{
	uint32_t d = 0;
	for (uint32_t k = 0; k < n; k++) {
		if (!gb_bit(gb_zerobm, u + k) && gb_owner[u + k] != owner) {
			d++;
		}
	}
	return d;
}

/* [pa, pa + len) zeroed through a write-combined map made for it (the old allocation path's way). false: no map. */
static bool
gb_zero_pa(uint64_t pa, uint64_t len)
{
	vm_offset_t va = ml_io_map_unmappable((vm_offset_t)pa, (vm_size_t)len, VM_WIMG_WCOMB);
	if (va == 0) {
		return false;
	}
	bzero((void *)va, (size_t)len);
	__asm__ volatile ("dsb sy" ::: "memory");
	ml_io_unmap(va, (vm_size_t)len);
	return true;
}

/* ---- the API (sweet_gpu.c) ---- */

/* The ranges (once; each mapped write-combined for the zeroing). Every unit starts in use (gb_free_import adds). */
void sweet_gbud_init(const uint64_t *pa, const uint64_t *size, uint32_t n);
void
sweet_gbud_init(const uint64_t *pa, const uint64_t *size, uint32_t n)
{
	lck_mtx_lock(&gb_lock);
	if (!gb_ready) {
		for (uint32_t i = 0; i < n && gb_nr < GB_MAXR; i++) {
			uint32_t nu = (uint32_t)(size[i] >> GB_SHIFT);
			if (nu == 0 || gb_nu + nu > GB_MAXU || (pa[i] & (GB_UNIT - 1))) {
				printf("SWEET GPOOL: range %llx+%llx left out\n", pa[i], size[i]);
				continue;
			}
			gb_r[gb_nr].pa = pa[i];
			gb_r[gb_nr].size = (uint64_t)nu << GB_SHIFT;
			gb_r[gb_nr].u0 = gb_nu;
			gb_r[gb_nr].nu = nu;
			gb_r[gb_nr].kva = 0;    /* no permanent map: a Normal alias of the whole pool could be read speculatively */
			gb_nu += nu;
			gb_nr++;
		}
		for (uint32_t u = 0; u < gb_nu; u++) {
			gb_owner[u] = -1;
		}
		gb_ready = true;
	}
	lck_mtx_unlock(&gb_lock);
}

/* Every unit in use, no runs (the switch fills them from the list's free blocks). */
void sweet_gbud_reset(void);
void
sweet_gbud_reset(void)
{
	lck_mtx_lock(&gb_lock);
	while (gb_zbusy) {
		lck_mtx_sleep(&gb_lock, LCK_SLEEP_DEFAULT, (event_t)&gb_zbusy, THREAD_UNINT);
	}
	gb_nrun = 0;
	memset(gb_freebm, 0, sizeof(gb_freebm));
	lck_mtx_unlock(&gb_lock);
}

static void gb_kick(void);

/* A free range of unknown contents (the list's at the switch, the pool at boot) */
void sweet_gbud_free_import(uint64_t pa, uint64_t size);
void
sweet_gbud_free_import(uint64_t pa, uint64_t size)
{
	uint32_t u;
	lck_mtx_lock(&gb_lock);
	if (gb_unit(pa, &u) && size != 0) {
		uint32_t n = (uint32_t)(size >> GB_SHIFT);
		gb_setrange(gb_zerobm, u, n, false);
		gb_setrange(gb_touchbm, u, n, false);
		for (uint32_t i = 0; i < n; i++) {
			gb_owner[u + i] = -1;
		}
		gb_release(u, n);
	}
	lck_mtx_unlock(&gb_lock);
	gb_kick();
}

/* Every free run (address order) to cb, for the switch back to the list. The zeroing thread is let finish first. */
void sweet_gbud_export(void (*cb)(uint64_t pa, uint64_t size));
void
sweet_gbud_export(void (*cb)(uint64_t pa, uint64_t size))
{
	lck_mtx_lock(&gb_lock);
	while (gb_zbusy) {
		lck_mtx_sleep(&gb_lock, LCK_SLEEP_DEFAULT, (event_t)&gb_zbusy, THREAD_UNINT);
	}
	for (uint32_t i = 0; i < gb_nrun; i++) {
		cb(gb_pa(gb_run[i].u), (uint64_t)gb_run[i].n << GB_SHIFT);
	}
	lck_mtx_unlock(&gb_lock);
}

/*
 * bytes (a GB_UNIT multiple) for owner (a pid; -2 the kernel: no zeroing). 0 = ok, *pa set; *zeroed (may be NULL) =
 * the memory is zero or holds only owner's own old bytes. Best fit over the free runs (the smallest run that holds it,
 * the lowest on a tie), placed naturally aligned where that costs nothing (gb_place). For a process: when the best
 * run's place would need zeroing, the next fitting runs (up to 32) are tried for one that needs none.
 */
int sweet_gbud_alloc(uint64_t bytes, uint64_t *pa, int owner, int *zeroed);
int
sweet_gbud_alloc(uint64_t bytes, uint64_t *pa, int owner, int *zeroed)
{
	uint32_t n = (uint32_t)(bytes >> GB_SHIFT);
	bool kern = owner == -2;
	if (zeroed) {
		*zeroed = 0;
	}
	if (n == 0) {
		return -1;
	}
	lck_mtx_lock(&gb_lock);
	uint32_t best = GB_NIL;
	for (uint32_t i = 0; i < gb_nrun; i++) {
		if (gb_run[i].n >= n && (best == GB_NIL || gb_run[i].n < gb_run[best].n)) {
			best = i;
			if (gb_run[i].n == n) {
				break;
			}
		}
	}
	if (best == GB_NIL) {
		gb_st.refused++;
		lck_mtx_unlock(&gb_lock);
		return -1;
	}
	uint32_t at = gb_place(best, n);
	if (!kern && gb_dirty_for(at, n, owner) != 0) {
		uint32_t tries = 0, alt = GB_NIL, altat = 0;
		for (uint32_t i = 0; i < gb_nrun && tries < 32; i++) {
			if (i == best || gb_run[i].n < n || (alt != GB_NIL && gb_run[i].n >= gb_run[alt].n)) {
				continue;
			}
			tries++;
			uint32_t a = gb_place(i, n);
			if (gb_dirty_for(a, n, owner) == 0) {
				alt = i;
				altat = a;
			}
		}
		if (alt != GB_NIL) {
			best = alt;
			at = altat;
		}
	}
	uint64_t A = n >= 128 ? (128 * GB_UNIT) : (4 * GB_UNIT);
	if (n >= 4) {
		bool al = (gb_pa(at) & (A - 1)) == 0;
		if (n >= 128) {
			gb_st.big++;
			gb_st.bigAligned += al;
		} else {
			gb_st.mid++;
			gb_st.midAligned += al;
		}
	}
	gb_take(best, at, n);
	/* the units of another owner that are not known zero: zeroed below, outside the lock (the memory is ours) */
	uint32_t zs[16], zn[16], nz = 0;
	bool zall = false;
	for (uint32_t i = 0; i < n && !kern; i++) {
		if (gb_bit(gb_zerobm, at + i) || gb_owner[at + i] == owner) {
			continue;
		}
		if (nz > 0 && zs[nz - 1] + zn[nz - 1] == at + i) {
			zn[nz - 1]++;
		} else if (nz < 16) {
			zs[nz] = at + i;
			zn[nz++] = 1;
		} else {
			zall = true;
			break;
		}
	}
	gb_setrange(gb_zerobm, at, n, false);
	gb_setrange(gb_touchbm, at, n, true);
	for (uint32_t i = 0; i < n; i++) {
		gb_owner[at + i] = owner;
	}
	if (kern) {
		gb_st.allocKernel++;
	} else if (nz == 0 && !zall) {
		gb_st.allocClean++;
	} else {
		gb_st.allocDirty++;
	}
	*pa = gb_pa(at);
	uint64_t zpa[16];
	for (uint32_t i = 0; i < nz; i++) {
		zpa[i] = gb_pa(zs[i]);
	}
	lck_mtx_unlock(&gb_lock);
	if (kern) {
		return 0;       /* the kernel's own: the caller zeroes what it needs */
	}
	if (zall) {
		nz = 1;
		zpa[0] = *pa;
		zn[0] = n;
	}
	for (uint32_t i = 0; i < nz; i++) {
		if (!gb_zero_pa(zpa[i], (uint64_t)zn[i] << GB_SHIFT)) {
			return 0;       /* no map: *zeroed stays 0, the caller zeroes */
		}
		__atomic_fetch_add(&gb_st.syncZeroBytes, (uint64_t)zn[i] << GB_SHIFT, __ATOMIC_RELAXED);
	}
	if (zeroed) {
		*zeroed = 1;
	}
	return 0;
}

/*
 * GPU-16: non-contiguous scatter-gather fallback when the pool has enough total free units
 * but no single contiguous run holds `bytes`. Takes largest runs first (or best-fit for the
 * final remainder) up to max_segs segments. Marks taken units dirty/owned and lets the caller
 * zero through its WC mapping (*zeroed = 0). Returns 0 on success, -1 on failure (rolled back).
 */
int sweet_gbud_alloc_sg(uint64_t bytes, uint64_t *pas, uint64_t *lens, uint32_t max_segs, uint32_t *nseg_out, int owner, int *zeroed);
int
sweet_gbud_alloc_sg(uint64_t bytes, uint64_t *pas, uint64_t *lens, uint32_t max_segs, uint32_t *nseg_out, int owner, int *zeroed)
{
	uint32_t need = (uint32_t)(bytes >> GB_SHIFT);
	if (zeroed) {
		*zeroed = 0;
	}
	if (nseg_out) {
		*nseg_out = 0;
	}
	if (need == 0 || max_segs == 0) {
		return -1;
	}
	lck_mtx_lock(&gb_lock);
	uint64_t total_free = 0;
	for (uint32_t i = 0; i < gb_nrun; i++) {
		total_free += gb_run[i].n;
	}
	if (total_free < need) {
		lck_mtx_unlock(&gb_lock);
		return -1;
	}
	uint32_t rem = need, nseg = 0;
	uint32_t taken_u[64], taken_n[64];
	if (max_segs > 64) {
		max_segs = 64;
	}
	while (rem > 0 && nseg < max_segs && gb_nrun > 0) {
		uint32_t pick = GB_NIL;
		/* Prefer best-fit run that finishes the remaining bytes in one chunk */
		for (uint32_t i = 0; i < gb_nrun; i++) {
			if (gb_run[i].n >= rem && (pick == GB_NIL || gb_run[i].n < gb_run[pick].n)) {
				pick = i;
				if (gb_run[i].n == rem) {
					break;
				}
			}
		}
		if (pick == GB_NIL) {
			/* Otherwise take the largest available run to minimize segment count */
			for (uint32_t i = 0; i < gb_nrun; i++) {
				if (pick == GB_NIL || gb_run[i].n > gb_run[pick].n) {
					pick = i;
				}
			}
		}
		if (pick == GB_NIL) {
			break;
		}
		uint32_t take = gb_run[pick].n < rem ? gb_run[pick].n : rem;
		uint32_t at = gb_run[pick].u;
		gb_take(pick, at, take);
		taken_u[nseg] = at;
		taken_n[nseg] = take;
		pas[nseg] = gb_pa(at);
		lens[nseg] = (uint64_t)take << GB_SHIFT;
		nseg++;
		rem -= take;
	}
	if (rem != 0) {
		for (uint32_t i = 0; i < nseg; i++) {
			gb_release(taken_u[i], taken_n[i]);
		}
		lck_mtx_unlock(&gb_lock);
		return -1;
	}
	for (uint32_t s = 0; s < nseg; s++) {
		gb_setrange(gb_zerobm, taken_u[s], taken_n[s], false);
		gb_setrange(gb_touchbm, taken_u[s], taken_n[s], true);
		for (uint32_t k = 0; k < taken_n[s]; k++) {
			gb_owner[taken_u[s] + k] = owner;
		}
	}
	gb_st.allocDirty++;
	lck_mtx_unlock(&gb_lock);
	if (nseg_out) {
		*nseg_out = nseg;
	}
	return 0;
}

void sweet_gbud_free(uint64_t pa, uint64_t bytes);
void
sweet_gbud_free(uint64_t pa, uint64_t bytes)
{
	uint32_t u;
	lck_mtx_lock(&gb_lock);
	if (gb_unit(pa, &u)) {
		uint32_t n = (uint32_t)(bytes >> GB_SHIFT);
		gb_setrange(gb_zerobm, u, n, false);    /* dirty: the owner stays */
		gb_release(u, n);
	} else {
		printf("SWEET GPOOL: free of %llx (%llu bytes) outside the pool\n", pa, bytes);
	}
	lck_mtx_unlock(&gb_lock);
	gb_kick();
}

/* free bytes, the largest free run, runs; known-zero free bytes */
void sweet_gbud_stats(uint64_t *free_total, uint64_t *largest, uint32_t *nruns, uint64_t *zero_free);
void
sweet_gbud_stats(uint64_t *free_total, uint64_t *largest, uint32_t *nruns, uint64_t *zero_free)
{
	uint64_t f = 0, l = 0, z = 0;
	lck_mtx_lock(&gb_lock);
	for (uint32_t i = 0; i < gb_nrun; i++) {
		uint64_t len = (uint64_t)gb_run[i].n << GB_SHIFT;
		f += len;
		l = len > l ? len : l;
		if (zero_free) {
			for (uint32_t k = 0; k < gb_run[i].n; k++) {
				z += gb_bit(gb_zerobm, gb_run[i].u + k) ? GB_UNIT : 0;
			}
		}
	}
	*nruns = gb_nrun;
	lck_mtx_unlock(&gb_lock);
	*free_total = f;
	*largest = l;
	if (zero_free) {
		*zero_free = z;
	}
}

int sweet_gbud_info(char *buf, size_t len);
int
sweet_gbud_info(char *buf, size_t len)
{
	uint64_t f, l, z;
	uint32_t nr;
	sweet_gbud_stats(&f, &l, &nr, &z);
	return snprintf(buf, len, "v2 %d: free %llu MB (zeroed %llu MB) in %u runs, largest %llu KB | allocs zeroed %llu, zeroed "
	           "now %llu, kernel %llu, refused %llu | aligned 2M %llu/%llu 64K %llu/%llu | zeroing on the alloc path %llu MB, "
	           "background %llu MB in %llu pieces, leaked %llu KB",
	           sweet_gbud_on, f >> 20, z >> 20, nr, l >> 10, gb_st.allocClean, gb_st.allocDirty, gb_st.allocKernel,
	           gb_st.refused, gb_st.bigAligned, gb_st.big, gb_st.midAligned, gb_st.mid, gb_st.syncZeroBytes >> 20,
	           gb_st.bgZeroBytes >> 20, gb_st.bgChunks, gb_st.leaked >> 10);
}

/* ---- the zeroing thread ---- */

/* Lock held: the first free unit that is not known zero, or GB_NIL */
static uint32_t
gb_first_dirty(void)
{
	for (uint32_t w = 0; w < (gb_nu + 63) / 64; w++) {
		uint64_t d = gb_freebm[w] & gb_touchbm[w] & ~gb_zerobm[w];
		if (d != 0) {
			uint32_t u = w * 64 + (uint32_t)__builtin_ctzll(d);
			return u < gb_nu ? u : GB_NIL;
		}
	}
	return GB_NIL;
}

/* One 2 MB piece (at most) of free memory that is not known zero, zeroed. false: nothing to do. */
static bool
gb_zero_one(void)
{
	lck_mtx_lock(&gb_lock);
	uint32_t u = sweet_gbud_on == 1 ? gb_first_dirty() : GB_NIL;
	int rgn = u != GB_NIL ? gb_range_of(u) : -1;
	if (u == GB_NIL || rgn < 0) {
		assert_wait((event_t)&gb_zchan, THREAD_UNINT);
		lck_mtx_unlock(&gb_lock);
		return false;
	}
	/* up to the next 2 MB boundary, inside its run (2 MB-aligned pieces: what the placement aligns stays whole) */
	uint32_t i = gb_run_at(u + 1);
	i = i > 0 ? i - 1 : 0;          /* the run holding u */
	uint32_t s = u, e = gb_run[i].u + gb_run[i].n;
	uint64_t pend = (gb_pa(s) | (GB_CHUNK * GB_UNIT - 1)) + 1;
	uint32_t lim = s + (uint32_t)((pend - gb_pa(s)) >> GB_SHIFT);
	if (e > lim) {
		e = lim;
	}
	uint32_t n = e - s;
	gb_take(i, s, n);
	gb_zbusy = true;
	/* the units to zero, taken under the lock (the bitmaps' words are shared with other units) */
	static uint64_t want[GB_CHUNK / 64];
	for (uint32_t k = 0; k < GB_CHUNK / 64; k++) {
		want[k] = 0;
	}
	for (uint32_t k = 0; k < n; k++) {
		if (!gb_bit(gb_zerobm, s + k) && gb_bit(gb_touchbm, s + k)) {
			want[k >> 6] |= 1ULL << (k & 63);
		}
	}
	lck_mtx_unlock(&gb_lock);
	uint64_t done = 0;
	bool ok = true;
	for (uint32_t k = 0; k < n && ok;) {
		if (!gb_bit(want, k)) {
			k++;
			continue;
		}
		uint32_t k0 = k;
		while (k < n && gb_bit(want, k)) {
			k++;
		}
		ok = gb_zero_pa(gb_pa(s + k0), (uint64_t)(k - k0) << GB_SHIFT);
		done += ok ? (uint64_t)(k - k0) << GB_SHIFT : 0;
	}
	lck_mtx_lock(&gb_lock);
	for (uint32_t k = 0; k < n && ok; k++) {
		if (gb_bit(want, k)) {
			gb_set(gb_zerobm, s + k);
		}
	}
	gb_release(s, n);
	gb_zbusy = false;
	gb_st.bgZeroBytes += done;
	gb_st.bgChunks++;
	thread_wakeup((event_t)&gb_zbusy);
	lck_mtx_unlock(&gb_lock);
	return true;
}

static void
gb_zero_thread(void *arg __unused, wait_result_t wr __unused)
{
	thread_bind_cluster_type(current_thread(), 'E', true);  /* little cores, soft */
	for (;;) {
		if (!gb_zero_one()) {
			thread_block(THREAD_CONTINUE_NULL);     /* (assert_wait'ed under the lock) */
		}
	}
}

static void
gb_kick(void)
{
	if (!__atomic_load_n(&gb_zthread, __ATOMIC_ACQUIRE) && !__atomic_exchange_n(&gb_zthread, true, __ATOMIC_ACQ_REL)) {
		thread_t th;
		if (kernel_thread_start_priority(gb_zero_thread, NULL, 4 /* MAXPRI_THROTTLE */, &th) == KERN_SUCCESS) {
			thread_deallocate(th);
		} else {
			__atomic_store_n(&gb_zthread, false, __ATOMIC_RELEASE);
		}
	}
	thread_wakeup((event_t)&gb_zchan);
}
