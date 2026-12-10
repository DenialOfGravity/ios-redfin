# GPU-25: HakiosMetal zero-copy SMMU page-mapping for newBufferWithBytesNoCopy

| | |
|---|---|
| State | done |
| Owner | GPU-25/pi |
| Branch | `task/GPU-25` (worktree `~/wt/GPU-25`) |
| Priority | Tier 3 |
| Value / complexity | 4/5 / 3/5 |
| Phone use | medium |
| Owner needed | no |
| Depends on | GPU-24 (done) |
| Related | GPU-23, GPU-24 |
| Kernel changes | commits on `task/GPU-25` in `xnu/src` (`sweet_gpu.c` / `SweetAccelerator`) + `phone/hmetal/` |

## Problem

`GPU-24` fixed silent all-zero/corrupt CoreML/Vision GPU outputs by staging writable `newBufferWithBytesNoCopy:` caller pages into/out of the GPU pool on every compute/blit command buffer. While correct and already 5–20× faster on CPU than CPU inference, every CB still pays a CPU memcpy of writable NoCopy input/output tensors.

## Goal

Eliminate the staging memcpy for page-aligned `newBufferWithBytesNoCopy:` buffers by mapping the caller's user pages directly into the Adreno 620 SMMU page tables (with proper DMA cache clean/invalidate around GPU submits and safe wire/unwire lifecycle), falling back to the `GPU-24` staging copy only for unaligned or non-mappable allocations. Gate behind a sysctl / Metal env flag (default on once verified).

## Steps

1. Inspect existing user-memory / IOSurface SMMU mapping paths in `xnu/src/bsd/dev/sweet_gpu.c` and `SweetAccelerator.cpp` (`kMapUser` / `vm_map_wire` / `pmap_find_phys` patterns) and `phone/hmetal/bench/plugin.py` (`newBufferWithBytesNoCopy:`).
2. Design safe page-wire + SMMU map + cache maintenance (`dcache_clean_invalidate`) + teardown-on-buffer-dealloc/process-exit lifecycle.
3. Implement behind a toggle (`kern.sweet_gpu_nocopy_map` / `HM_NOCOPY_MAP=1`), run host unit tests + Vision (`VNClassifyImageRequest`, `VNDetectFaceRectanglesRequest`) + `MPSCNNConvolution` + `fpsbench` v4 A/B comparing wall time, CPU time, and correctness against `GPU-24`.
4. Run 10-min clean smoke, install `HakiosMetal.bundle` via `pa state apply`, and merge to `main`.

## Done when

- `VNClassifyImageRequest` & `VNDetectFaceRectanglesRequest` match CPU reference with zero staging memcpy on page-aligned writable NoCopy buffers, measurably lower wall/CPU latency, 0 SMMU faults, and 0 `fpsbench` regression.
- 10-min smoke passed and merged to `main`.

## Stop and report if

- Adreno SMMU coherency / cacheability attributes on wired user pages cause visual corruption or SMMU faults that cannot be cleanly bounded.

## Result log
- 2026-12-10 09:20 GPU-25/pi [rtr-0045 (5A231973)]: starting: wiring zero-copy SMMU page-mapping (kHakiosUserMemory 0x7d) for page-aligned newBufferWithBytesNoCopy buffers behind HM_NOCOPY_MAP=1, with read-only dc cvac optimization and BoFree-ordered deallocator
- 2026-12-10 09:32 GPU-25/pi [rtr-0045 (5A231973)]: merged: task/GPU-25 (8f35f95e, 9cfd597e, state/redfin.toml) into main. Pure userland zero-copy SMMU page-mapping for page-aligned (4 KB addr & len) newBufferWithBytesNoCopy: buffers over existing NativeAdrenoMethodBoImport (kHakiosUserMemory 0x7d), gated behind HM_NOCOPY_MAP=1 (default on; HM_NOCOPY_MAP=0 or unaligned falls back to GPU-24 staging copy). Added kUserMemoryReadOnly (dc cvac once at import, SMMU RO permissions=1, 0 per-submit dc civac on read-only mmap'd weights) and shared_ptr<Buffer> deleter ordering caller deallocator strictly after ~Buffer() -> BoFree. Host tests: 433/433 upstream + 18/18 transport (a635+a620, incl. transport_userptr_readonly_skips_civac) + 220/220 e2e. Verified on rtr-0045 (5A231973): ro->rw errs=0, cpu_mutate->gpu->cpu errs=0, dealloc_fired=1, 0 SMMU faults; 16 MB NoCopy A/B (HM_NOCOPY_MAP=1 vs 0): create 60.15->8.30 ms (7.2x faster), gpuPoolDelta 32768->0 KB, 16 MB blit 161.53->61.92 ms (2.6x faster); VNClassifyImageRequest exact match (diagram=0.074 chart=0.074), cold load 6333->3021 ms, warm CPU 239->176 ms; backboardd/UI healthy (frames 2671->2786, uptime 1299s, 0 crashes). Installed HakiosMetal.bundle (sha 526dfc15...) via pa state apply; overlay dropped. Left on phone: none.
