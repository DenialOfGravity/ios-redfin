/*
 * redfin 1314: kernel-owned CPU cache coherency for IOSurfaces the GPU uses (kern.sweet_surf_coh, bsd/dev/sweet_mem.c).
 *
 * The A620 does not snoop the CPU caches: the GPU reads and writes memory. Until 1314 hakios-metal did all the
 * maintenance itself (dc civac of every imported surface it named before a submission whose seed had moved, and of
 * every written import after each fence: 0.85-1.9 ms for the 11 MB display surface, also when no CPU ever reads it).
 * With 1314, as an IOSurface behaves on iOS (Apple GPUs are coherent, IOSurfaceLock syncs with the GPU):
 *   - a CPU write (IOSurfaceUnlock without kIOSurfaceLockReadOnly: the seed moves) marks the surface CPU-dirty; a
 *     surface starts CPU-dirty. The next flagged submission that names it cleans + invalidates it before the job runs.
 *   - a flagged submission that writes it stores its fence in the surface. The next IOSurfaceLock (any process) waits
 *     for that fence (at most 1 s) and invalidates the surface's CPU caches; a surface nobody locks costs nothing.
 * Flagged submissions: NativeAdrenoAbiSubmitKernelCoherent (SweetGPUABI.h), only for imports BoMap reported as
 * NativeAdrenoAbiMapKernelCoherent. Unflagged submissions (older userland): nothing here, as before.
 * Maintenance by VA through the surface's kernel view (its buffer's own mapping, or the write-combined map of a
 * physical surface): ARMv8 cache maintenance by VA acts on the physical line whatever the VA's attributes.
 */
#include <pexpert/arm64/board_config.h>
#if defined(SWEET)
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include "SweetSurface.h"

extern "C" {
void FlushPoC_DcacheRegion(vm_offset_t va, unsigned length);
bool sweet_gpu_fence_done(uint32_t fence);
int sweet_gpu_wait_fence_ns(uint32_t fence, uint64_t timeout_ns);
int sweet_surf_coh_stats(char *buf, size_t len);
}

static struct {
	volatile uint64_t cleans, cleanBytes, cleanSkips, marks, invals, invalBytes, lockWaits, lockLate, lockWaitNs, lockBusy;
} coh_st;

static void
coh_flush(SweetSurface *s, volatile uint64_t *nops, volatile uint64_t *nbytes)
{
	if (s->mapCache == kIOMapWriteCombineCache) {
		__asm__ volatile ("dsb sy" ::: "memory");
		return;
	}
	uintptr_t va = s->kernelAddress();
	uint64_t len = s->memory != NULL ? s->memory->getLength() : 0;
	if (va == 0 || len == 0) {
		return;
	}
	for (uint64_t off = 0; off < len;) {
		uint64_t n = len - off > (1ULL << 30) ? (1ULL << 30) : len - off;
		FlushPoC_DcacheRegion((vm_offset_t)(va + off), (unsigned)n);
		off += n;
	}
	__atomic_fetch_add(nops, 1, __ATOMIC_RELAXED);
	__atomic_fetch_add(nbytes, len, __ATOMIC_RELAXED);
}

void
sweet_surface_coh_before(const uint32_t *ids, const uint64_t *pas, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++) {
		SweetSurface *s = sweet_surface_copy(ids[i]);
		if (s == NULL) {
			continue;
		}
		if (s->pa0 == pas[i]) {
			if (__atomic_exchange_n(&s->cohClean, 1, __ATOMIC_ACQ_REL) == 0) {
				coh_flush(s, &coh_st.cleans, &coh_st.cleanBytes);
			} else {
				__atomic_fetch_add(&coh_st.cleanSkips, 1, __ATOMIC_RELAXED);
			}
		}
		s->release();
	}
}

void
sweet_surface_coh_after(const uint32_t *ids, const uint64_t *pas, const uint8_t *writes, uint32_t n, uint32_t fence)
{
	if (fence == 0 || fence == 0xffffffffu) {
		return;
	}
	for (uint32_t i = 0; i < n; i++) {
		if (!writes[i]) {
			continue;
		}
		SweetSurface *s = sweet_surface_copy(ids[i]);
		if (s == NULL) {
			continue;
		}
		if (s->pa0 == pas[i]) {
			/* one ring: the newest fence covers every older job */
			uint32_t old = __atomic_load_n(&s->cohWriteFence, __ATOMIC_RELAXED);
			while ((old == 0 || (int32_t)(fence - old) > 0) &&
			    !__atomic_compare_exchange_n(&s->cohWriteFence, &old, fence, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
			}
			/* GPU-16: bump IOSurface seed (+0xc) on GPU writes, matching Apple IOGPU/AGX and SweetM2Scaler
			 * so cross-process consumers (backboardd HM_XR_REUSE, HM_YCBCR, CoreAnimation) see fresh pixels */
			if (s->state != NULL) {
				volatile uint32_t *seed = (volatile uint32_t *)((uint8_t *)s->state->getBytesNoCopy() + 0xcu);
				__atomic_fetch_add(seed, 1u, __ATOMIC_RELEASE);
			}
			__atomic_fetch_add(&coh_st.marks, 1, __ATOMIC_RELAXED);
		}
		s->release();
	}
}

/*
 * 1318: who locks surfaces a flagged GPU job is still writing (the last 8: process, size, wait or skip). With
 * kern.sweet_surf_coh 1 (default) such a lock does not wait: it goes ahead as before 1314 (the CPU sees what memory
 * holds now) and the invalidate stays pending for the first lock after the job. 2: it waits for the job (<= 1 s) as
 * IOSurfaceLock does on iOS, unless the lock asks kIOSurfaceLockAvoidSync.
 */
#define kSweetLockAvoidSync     0x2u
static struct { char name[16]; uint32_t w, h, us, how; } coh_who[8];
static uint32_t coh_who_n;
extern "C" void proc_selfname(char *buf, int size);

static void
coh_note(SweetSurface *s, uint32_t us, uint32_t how)
{
	uint32_t i = __atomic_fetch_add(&coh_who_n, 1, __ATOMIC_RELAXED) & 7;
	proc_selfname(coh_who[i].name, sizeof(coh_who[i].name));
	coh_who[i].w = s->width;
	coh_who[i].h = s->height;
	coh_who[i].us = us;
	coh_who[i].how = how;
}

void
sweet_surface_coh_lock(SweetSurface *s, uint32_t options)
{
	uint32_t f = __atomic_load_n(&s->cohWriteFence, __ATOMIC_ACQUIRE);
	if (f == 0) {
		return;
	}
	if (!sweet_gpu_fence_done(f)) {
		if (sweet_surf_coh_get() != 2 || (options & kSweetLockAvoidSync) != 0) {
			__atomic_fetch_add(&coh_st.lockBusy, 1, __ATOMIC_RELAXED);
			coh_note(s, 0, (options & 1) ? 'r' : 'w');
			return;         /* the job is still running: no wait, the invalidate stays for a lock after it */
		}
		uint64_t t0 = mach_absolute_time(), ns = 0;
		bool late = sweet_gpu_wait_fence_ns(f, 1000000000ULL) != 0;
		absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
		__atomic_fetch_add(&coh_st.lockWaits, 1, __ATOMIC_RELAXED);
		__atomic_fetch_add(&coh_st.lockWaitNs, ns, __ATOMIC_RELAXED);
		if (late) {
			__atomic_fetch_add(&coh_st.lockLate, 1, __ATOMIC_RELAXED);
		}
		coh_note(s, (uint32_t)(ns / 1000), 'W');
	}
	/* cleared before the invalidate (unless a newer job that writes it was queued meanwhile: its fence stays) */
	(void)__atomic_compare_exchange_n(&s->cohWriteFence, &f, 0, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
	coh_flush(s, &coh_st.invals, &coh_st.invalBytes);
}

void
sweet_surface_coh_unlock(SweetSurface *s, bool readOnly)
{
	if (!readOnly) {
		__atomic_store_n(&s->cohClean, 0, __ATOMIC_RELEASE);
	}
}

int
sweet_surf_coh_stats(char *buf, size_t len)
{
	int n = snprintf(buf, len, "mode %d: cleans %llu (%llu MB) skipped %llu | write marks %llu | lock invalidates %llu (%llu MB), "
	    "waits %llu (%llu us, late %llu), locks of a running job not waited %llu | last (r/w no wait, W waited us):",
	    sweet_surf_coh_get(), coh_st.cleans, coh_st.cleanBytes >> 20, coh_st.cleanSkips, coh_st.marks, coh_st.invals,
	    coh_st.invalBytes >> 20, coh_st.lockWaits, coh_st.lockWaitNs / 1000, coh_st.lockLate, coh_st.lockBusy);
	uint32_t last = coh_who_n;
	for (uint32_t k = 0; k < 8 && k < last && n > 0 && (size_t)n < len; k++) {
		uint32_t i = (last - 1 - k) & 7;
		n += snprintf(buf + n, len - (size_t)n, " %.15s %ux%u %c%u", coh_who[i].name, coh_who[i].w, coh_who[i].h,
		    (char)coh_who[i].how, coh_who[i].us);
	}
	return n;
}
#endif /* SWEET */
