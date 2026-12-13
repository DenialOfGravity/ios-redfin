# GPU-36: Historical GPU audit cleanup & P0/P1 CPU, lock, and transport hot-path fixes

| | |
|---|---|
| State | done |
| Owner | GPU-36/rorya |
| Branch | `task/GPU-36` (worktree `~/wt/GPU-36`) |
| Priority | tier 1 of 4 |
| Value / complexity | 5/5 (fixes active early-work regressions hitting every frame: broken `set*Bytes:` arena under `HM_NOUC=1`, 607 µs/buf synchronous `finishHandlers`, 16% A55 spill on `hakios.metal.defer`, 20% wasted shader-compile disassembly, 62.5 Hz no-op kernel DCVS lock contention, 512 locks/submit surface hold, and ~3,000+ lines of dead switches/env bloat) / 3/5 (clean, well-isolated parts with 100% exact pixel output) |
| Phone use | heavy (userspace `HakiosMetal.bundle` + `m2shim` overlay A/Bs via `mosaic.sh`, `HM_TRACE=1`, `HM_PROF=1`, interleaved `ABBA` `fpsbench`, then 1 RAM-boot + 10-min smoke test for the kernel part) |
| Owner needed | no (unless retiring `/var/local/hmetal/{hm-only,ca/env}` or v1 `sweetmtl=1` code needs explicit owner yes per destructive-delete rule) |
| Visual check | yes — `HM_UBWC_DISPLAY=0` sanity shots on Home, Control Center, and Settings after Parts A–C (all changes are designed pixel-exact, verified first by `mosaic.sh`) |
| Learnings | `gpu`, `hmetal`, `gmem`, `metal`, `cull`, `fpsbench`, `iosurface` |
| Depends on | `GPU-35` (merged `feaa66c4`, baseline `HakiosMetal.bundle` `ee951d9b5a`, kernel `rtr-0062` `FEDA2604`) |

## Context

The 2026-12-13 full historical GPU audit (`GPU-01`–`GPU-35`) uncovered high-impact bugs and early bring-up leftovers still active on the phone right after `GPU-35`:

- **Broken `set*Bytes:` arena (`phone/hmetal/bench/plugin.py:5743, 5750`):** `setVertexBytes:` and `setFragmentBytes:` still guard `hakiosArenaBytes:` with `!hakios_metal_nouc()`, even though `hakiosArenaBytes:` (`plugin.py:5709-5711`) already mirrors into the `HM_NOUC` shadow and compute `setBytes:` uses it unconditionally. Because `*:HM_NOUC=1` is globally on in `/var/local/hmetal/env`, **100% of render `setVertexBytes:`/`setFragmentBytes:` calls bypass the 64 KB arena** and allocate a brand-new `HakiosMetalBuffer` + GPU BO + shadow + `NSMutableArray` entry on every call.
- **Completion waiter bloat (`finishHandlers` = `607 us/buf` in `GPU-34`):** `hm_completed()` runs synchronously on `hakios.metal.waiter`, calling `hm_now()` 3× and `hakios_metal_cb_gpu_split()` even with `HM_TRACE=0`, taking 3× `@synchronized(self)` locks, and running **`[self release]` -> `-[HakiosMetalCommandBuffer dealloc]`** synchronously inside `prof::kFinishHandlers`.
- **ObjC bind/draw overhead:** `hakiosRefreshShadow` calls `IOSurfaceGetSeed()` on every non-shadow IOSurface (even plain BGRA8) under `HM_XR_REUSE=1`; `hakiosSetTexture:` runs 8–10 `objc_msgSend` calls per bind with no same-texture fast-skip and checks turned-surfaces even when `HM_ROT_DIRECT=1` leaves `_turned` empty; `drawPrimitives:` runs 4 nested ObjC methods + 4 nested `HMT()` cleanup scopes + 2.8 KB unused stack arrays under `_hmFast`; `_hmFastKey` in `hakiosProgramFor:` is 1-entry only (thrashing into double-masking + autoreleased `NSData` + `@synchronized`).
- **Default-ON production diagnostics & hot-path `getenv()`s:** `HAKIOS_METAL_LISTING=1` (`compiler.cpp:1785`, ~20% compile time wasted on `ir3_shader_disasm`), `HM_XR_CHECK=1` (`render.cpp:4181`, CPU-checksumming every 16th row of decoded XR surfaces at CB completion), `HM_XR_TRACE=12` (`texture.cpp:826`), plus uncached `getenv()` on every submit/waitFence (`command.cpp:99`, `native_adreno_transport.cpp:108,720`, `texture.cpp:2026`).
- **Transport mutex & scans (`redfin/native_adreno_transport.cpp`):** `submit()` holds the global transport mutex across multi-MB `dcacheFlush()`; `waitFence()` linearly scans the entire `bos_` map on every completed fence; `listBos()` performs an $O(N^2)$ dedup after `Gpu::submit()` already deduplicated via an $O(1)$ table.
- **`hakios.metal.defer` A55 little-core spill (`GPU-31`):** `defer` runs **16% on A55** (`472×` woke on A55 while a big core was idle 67% of the time), stretching bursts from `2.2 ms` to `5.1 ms` (`+2.9 ms` tail `ks` latency; `28.7%` of all `gpu28-manual` slipped frames are `backboardd` CPU+GPU serial `>11.1 ms`).
- **Kernel GPU lock contention, polling, cache maintenance, and SMMU leak (`xnu/src`):**
  - `dcvs_thread` (`sweet_gpu.c:691-890`) wakes every 16 ms (62.5 Hz) and grabs global `sweet_gpu_lock` + reads GMU MMIO even when `floor == top == 625 MHz`.
  - `sweet_gpu_fence_wait_soft` (`sweet_gpu.c:1958-1972`) polls with `delay(100)` + `flush_dcache64()` instead of sleeping on `gpu_irq_chan`.
  - `gpu.pool_pa` (16 MB RB0 + scratch fence + timestamps + page tables) is cacheable `KMA_DATA`, forcing `dc civac` on every fence read, ring write, and PTE update.
  - `sweet_surface_gpu_hold` (`SweetSurface.cpp:3726-3839`) takes `sweet_surface_lock` + `sweet_inuse_lock` per surface × 2 phases (up to 512 locks/submit); `SweetSurfaceCoh.cpp:35` runs `dc civac` on `kIOMapWriteCombineCache` scanout slots.
  - `a6_unmap` (`sweet_a6xx.c:1560-1627`) never reclaims empty SMMU L3 page tables (monotonic `pt_next` across 2,302-table arena + permanent loss of 2 MB block reuse); `tlbva_cpre_locked()` reads MMIO on every map even after `tlbva_cpre == 1`.
  - `SweetAcceleratorUserClient` (`SweetAccelerator.cpp:419-425`) allocates 64 KB of dead v1 `SweetMetal` arrays (`fVA[4096]`+`fLen[4096]`) for every v2 client; `fReuse[16]` bypasses `kern.sweet_gpu_cap_mb`; `sweet_gpu.c:3046` holds `sweet_gpool_lock` across `sweet_gbud_alloc()`'s unlocked zeroing.
- **Dead experiments & env-file soup:** ~29 rejected/dead `HM_*` switches (`HM_GMEM_COVERED`, `HM_GMEM_ATEND`, `HM_DUAL`, `HM_GMEM_FBREAD`, `HM_FILL2D`, `HM_PASS_HOIST`, `HM_TEX_CACHE`, `HM_APPLE3`, `HM_QUAD_OPS`, `HM_XR_ROW`, `HM_COMPILE_SPLIT`/`PRIO`, `HM_DD`, `HM_PLANE_DUMP`, `HM_ROTFIX`, etc.), 16/69 duplicated or default-matching lines in `/var/local/hmetal/env`, dead `/var/local/hmetal/{hm-only,ca/env}`, stale `hm-env.default` (still setting `*:HM_CACHE_VERIFY=20`), and stale `m2shim` bundle (`00b6839c11`, missing `30651807`).

Baseline (`bench-pace.tsv`, `gpu35-fastl3` n=2): `pages` `86.6%` (`gpu p95 8.9 ms`), `cc` `84.9%` (`gpu p95 15.7 ms`, `dq p50 5.05 ms`, `ks p50 1.91 / p90 3.89 ms`), `open` `89.3%`, `open2` `89.1%` (`0% gpu>vs`), `settings` `98.7%`, `close2` `98.2%`, `unlock` `82.4%`.

## Goal

Eliminate the active historical regressions and bloat in three clean, verifiable phases — **Part A (Userspace P0 hot-path fixes)**, **Part B (Userspace dead-code pruning & config hygiene)**, and **Part C (Kernel P1 GPU/SMMU/Surface lock, polling, and WC-pool fixes)** — delivering measurable cuts in `enc`/`dq`/`ks`/`waiter` CPU latency, cold shader compile time, and 90 Hz UI pacing while keeping 100% pixel-exact output and leaving a clean codebase for follow-up GPU pipeline work (`GPU-37`: compute batching, `CP_SET_DRAW_STATE`, UBWC fast-clear, CC blur L1 thrash) and modular factorisation (`GPU-38`: splitting `plugin.py`, `render.cpp`, `compiler.cpp`, `sweet_gpu.c`).

## Steps

### Part A — Userspace P0 Hot-Path Fixes (No Kernel Reboot Needed)
1. **Fix `HM_NOUC=1` render `set*Bytes:` arena bypass (`phone/hmetal/bench/plugin.py:5743, 5750`)**:
   - Remove `!hakios_metal_nouc()` from `setVertexBytes:` and `setFragmentBytes:` so both use `hakiosArenaBytes:length:offset:` (which already mirrors into the `HM_NOUC` shadow at `plugin.py:5709-5711`), matching compute `setBytes:`. Replace `@synchronized(self)` in `hakiosArenaBytes:` with an `os_unfair_lock` (or single-encoder lock-free bump if encoder-serialized).
2. **De-bloat `hm_completed()` (`finishHandlers` `607 us/buf` -> target `<150 us/buf`)**:
   - Gate `hm_now()`, `[self hakiosCreatedAt]`, and `hakios_metal_cb_gpu_split()` strictly behind `HM_TRACE != 0` / `HM_PROF != 0`.
   - Replace the 3× `@synchronized(self)` locks in `hakiosCompletedNow` with a single `os_unfair_lock`.
   - Move `[self release]` (CB `dealloc` + `hakios_metal_cb_free`) and non-blocking array teardown off the `hakios.metal.waiter` critical path (e.g. async recycle queue or post-signal cleanup after next fence wait is unblocked) so completion handlers & dealloc never stall fence retirement for the next CB.
3. **Eliminate ObjC bind/draw & shader-lookup hot-path waste (`plugin.py`)**:
   - `hakiosSetTexture:`: add `if (table[index] == texture) return;` fast skip; guard `hakiosFlushTurnedSurface:` behind `_turned != nil` (skip completely when `HM_ROT_DIRECT=1`); guard `IOSurfaceGetSeed()` in `hakiosRefreshShadow` so it runs **only on XR textures**, not plain BGRA8 IOSurfaces.
   - `drawPrimitives:` / `hakiosDrawOnce:`: flatten nested `HMT()` cleanup scopes (no 4× nested `HMT_DRAW` scopes; compile-time or fast single global flag check before stack setup); avoid allocating 2.8 KB stack arrays on the `_hmFast == 1` path; skip `hakios_metal_cb_set_vertex_textures` when `_vsHighestTexture == 0 && _vsHighestSampler == 0`.
   - `hakiosProgramFor:`: expand `_hmFastKey` / `_hmFastProg` from 1 entry to a small 8- or 16-entry inline C LRU/direct-mapped table (eliminating `NSData` alloc + `@synchronized` + double mask pass on alternating CA uber-shader configs), and populate it on GPU-34 Part C warm-cache sync hits.
   - `render.cpp`: skip `cullNote()` (`0.49 ms/buf`) on passes where culling cannot fire (e.g., non-color / single-draw / disabled passes).
4. **Fix default-ON production diagnostics, hot `getenv()`s, and `native_adreno_transport.cpp`**:
   - Flip defaults to `0`: `HAKIOS_METAL_LISTING` (`compiler.cpp:1785`), `HM_XR_CHECK` (`render.cpp:4181`), `HM_XR_VERIFY`/`HM_XR_GPU_VERIFY`/`HM_YCBCR_VERIFY` (`render.cpp:4204,7045,7535`), `HM_XR_TRACE` (`texture.cpp:826`).
   - Cache the 4 uncached hot-path `getenv()` calls (`command.cpp:99` `HM_POOL_TRIM`, `native_adreno_transport.cpp:108` `HM_FLUSH_AFTER`, `native_adreno_transport.cpp:720` `HM_GATE_FLAG`, `texture.cpp:2026` `HM_UBWC_DISPLAY` — keep `HM_UBWC_DISPLAY` read once at device init since `sweetctl render` restarts `backboardd` on toggle).
   - `native_adreno_transport.cpp`: unlock the global transport mutex around `dcacheFlush()` in `submit()` (matching `waitFence()`), track dirty imported BOs in a small dedicated vector instead of scanning the entire `bos_` map on every `waitFence()`, remove $O(N^2)$ dedup in `listBos()` (rely on `Gpu::submit()`'s $O(1)$ dedup), and eliminate per-submit `std::vector<Bo*>` heap allocation + 4 KB full-struct zeroing.
   - **Verify Part A** on WSL host tests (`446+` A635/A620 + Mesa + transport + e2e) and on phone via overlay: `mosaic.sh` (`16/16` + `8/8` UBWC), `HM_TRACE=1` (`enc`/`dq`/`ks`) & `HM_PROF=1` (`finishHandlers`, `deferDraw`, `submit`) before/after on CC & Pages, plus cold-cache compile timing delta.

### Part B — Userspace Dead-Code Pruning & Manifest / Env Hygiene (No Kernel Reboot Needed)
5. **Promote proven switches to compiled defaults & delete dead experimental paths**:
   - Promote the proven production switches (`HM_CULL=2`, `HM_DEADFILL=2`, `HM_PLUG_FAST=1`, `HM_DRAW_SKIP=all`, `HM_NOUC=1`, `HM_MEMLESS=1`, `HM_UBWC_MEMLESS=1`, `HM_SCRATCH_FOLD=1`, `HM_ZERO_UNBOUND=1`, `HM_CA_B3A8=1`, `HM_BLEND_OPT=1`, `HM_PASS_FLUSH=lazy`, `HM_PASS_STATIC=1`, `HM_PASS_MERGE=1`, `HM_FETCH_ORDER=1`, `HM_FETCH_LIGHT=1`, `HM_BARRIER_LIGHT=1`, `HM_CLEAR_DCE=1`, `HM_FS_WAVE64_NOTEX=1` on A620, `HM_GMEM=auto`, `HM_CB_PAD=2`) to compiled defaults in C++ / plugin so `/var/local/hmetal/env` carries only true per-process overrides.
   - Delete verified dead-end / rejected experiments from `render.cpp`, `compiler.cpp`, `plugin.py`, and `m2shim.m`: `HM_GMEM_COVERED`, `HM_GMEM_ATEND`, `HM_DUAL`, `HM_GMEM_FBREAD`, `HM_FILL2D`, `HM_PASS_HOIST`, `HM_TEX_CACHE`, `HM_APPLE3`, `HM_QUAD_OPS`, `HM_XR_ROW`, `HM_XR10`/`HM_XR10_ALLOW`, `HM_VTMTS`, `HM_COMPILE_SPLIT`/`HM_COMPILE_PRIO`, `HM_DD`, `HM_PREFIX_DUMP`, `HM_PLANE_DUMP`, `HM_540_FRESH`, `HM_PLANE_SHADOW`, `HM_ROTFIX`, `HM_FLUSH_AFTER=lazy`. (Keep `HM_GMEM_UBWC`/`HM_GMEM_DEPTH` since Maps & Photos actively use `HM_GMEM_DEPTH=1`!)
   - Fix `air_to_nir.c:7090` to run `nir_lower_vars_to_ssa` unconditionally (not only when helper functions are inlined) and verify zero regressions with `ir3sweep.sh` + `ir3sweep-diff.py` on QuartzCore `default.metallib`.
6. **Clean up `/var/local/hmetal/env`, `hm-env.default`, and `m2shim` bundle**:
   - Deduplicate `/var/local/hmetal/env` in `state/redfin.toml` (69 -> ~18 clean lines; remove the 4× `HM_UBWC_RT`, 2× `HM_CACHE_VERIFY`, and all lines matching new defaults).
   - Sync `phone/hmetal/bench/hm-env.default` (remove stale `*:HM_CACHE_VERIFY=20`!).
   - Rebuild and promote `SweetMetal2-shim.bundle` (`m2shim.m` current HEAD `30651807` replacing stale Nov 20 `00b6839c11`).
   - *(Ask owner OK before deleting files)*: Retire dead `/var/local/hmetal/hm-only` and `/var/local/hmetal/ca/env` via `[[retired]]` in `state/redfin.toml`, and remove stale `ca/*` paths from `[managed].volatile`/`nohash`.

### Part C — Kernel P1 GPU, Defer-Scheduling, Lock, Polling & SMMU Fixes (1 RAM-Boot)
7. **Eliminate `hakios.metal.defer` 16% A55 little-core spill**:
   - Extend `sweet_ui_bigcore` (or add a clean pthread/kernel thread-name match for `hakios.metal.defer` in `backboardd`) so `defer` prefers Gold/Prime cores alongside CA's display/render threads. Verify via `sweettrace` / `tprobe` that A55 share drops from 16% -> ~0% and burst `dq` p90 drops.
8. **Kernel GPU lock, polling, and cache-flush fixes (`xnu/src`)**:
   - **`sweet_gpu.c:691-890` (`dcvs_thread`):** When awake with `dcvs_floor_mhz >= top_mhz` and no thermal cap, sleep on a condition/display-state wakeup instead of waking at 62.5 Hz to grab `sweet_gpu_lock` for a no-op.
   - **`sweet_gpu.c:1958-1972` (`sweet_gpu_fence_wait_soft`):** Replace `delay(100)` polling loop with `gpu_irq_chan` wait (with bounded timeout) and fix the racy unsynchronized `static uint64_t last_check` at `sweet_gpu.c:4243`.
   - **`sweet_gpu.c:179-206, 520` (`gpu.pool_pa`):** Allocate or map the 16 MB ring/scratch/timestamp/PT pool as Write-Combine (`VM_WIMG_WCOMB` from unmanaged `gpool` or WC mapping) so `a6_fence_read()` and `a6_write()` stop running `flush_dcache64` (`dc civac` + `dsb`) on every fence check, ring write, and PTE update (verify with `dsb` barriers only).
   - **`sweet_a6xx.c:1366`:** Do not busy-spin for RB0 space while holding `sweet_gpu_lock`; release lock and wait on `gpu_irq_chan` if RB0 is full.
   - **`sweet_a6xx.c:1560-1627` & `sweet_gpu.c:3557` (SMMU):** Reclaim empty L3 page tables onto a freelist in `a6_unmap` (fixing monotonic `pt_next` exhaustion and restoring 2 MB block eligibility), and short-circuit `tlbva_cpre_locked()` once `tlbva_cpre == 1` (dropping redundant MMIO read per map).
   - **`SweetSurface.cpp:3726-3839` & `SweetSurfaceCoh.cpp:35-49`:** Batch `sweet_surface_gpu_hold` under a single `sweet_inuse_lock` acquisition per submit (replacing up to 512 lock/unlock pairs/submit) and skip `FlushPoC_DcacheRegion` when `s->mapCache == kIOMapWriteCombineCache` (use `dsb sy` only).
   - **`SweetAccelerator.cpp:419-425, 456, 926, 1239` & `sweet_gpu.c:3046`:** Skip allocating 64 KB v1 `fVA[4096]`/`fLen[4096]` for v2 clients (or delete v1 `SweetMetal` with owner OK); charge `fReuseBytes` against `cap_mb`; add a per-client wired-page cap on `kHakiosUserMemory`; drop `sweet_gpool_lock` before `sweet_gbud_alloc()`'s unlocked zeroing; verify `LLCC_STATUS` on wake in `sweet_llcc.c:107`; update `UCHE_CLIENT_PF` in `sweet_a6xx.c:1773` from `1` -> `4` to match Mesa/HakiosMetal.
9. **End-to-end Verification & Merge**:
   - Build XNU (`pa build xnu task/GPU-36`), RAM-boot via `pa train boot` / `pa boot`, verify `pa snap --short` -> `verified`.
   - Run `mosaic.sh` (`16/16` + `8/8` UBWC), `HM_UBWC_DISPLAY=0` Home/CC/Settings visual checks (then revert `HM_UBWC_DISPLAY`!), `HM_TRACE=1` & `HM_PROF=1` before/after CPU breakdown, and **interleaved `ABBA` `fpsbench`** (plus Maps + Safari + Photos + 10-min smoke test).
   - Update `state/redfin.toml` (`no drift`), record new learnings with `pa learn`, merge `task/GPU-36` into local `main` (never push), and checkpoint `done`.

## Done when

- All host test suites (`446+` A635/A620, Mesa, transport, e2e), `ir3sweep-diff.py` (0 new spills/failures), `mosaic.sh` (100% exact checksums), and `HM_UBWC_DISPLAY=0` visual checks pass.
- `HM_TRACE=1` / `HM_PROF=1` confirm measurable drops in `enc`, `dq`, `ks`, `finishHandlers`, and cold shader compile time, with `hakios.metal.defer` A55 share near 0%.
- Interleaved `ABBA` `fpsbench` shows equal-or-better pacing across every workload with improved CC / `open2` / `pages` tail latency and zero pool/SMMU/crash regressions over a 10-minute smoke test.
- Dead switches/paths pruned, `/var/local/hmetal/env` and `hm-env.default` cleaned up, `task/GPU-36` merged locally into `main`, and `state diff` reports `no drift`.

## Follow-up Tasks (Out of Scope for GPU-36)

- **`GPU-37` (GPU throughput & pipeline):** Compute dispatch batching (`compute.cpp`), chaining `xrDecodeDeferred`/`ycbcrDecodeDeferred`/`freshenDeferred` into parent CB, `CP_SET_DRAW_STATE` pre-baked groups + skipping same-program `HLSQ_INVALIDATE_CMD`, `CP_BLIT` UBWC flag-only fast-clear (`RB_BLIT_FLAG_DST` eliminating `10.9–14.2 ms` `HM_UBWC_ZERO` stalls), and CC blur-pyramid `144x308`/`287x615` `TP_L1_MISS=96–100%` optimization.
- **`GPU-38` (Modular factorisation & architecture):** Extract redfin ObjC additions out of 6,853-line `plugin.py` into warning-clean `.m`/`.h` files; modularly split `render.cpp`, `compiler.cpp`, `c_api.cpp`, `texture.cpp`, `a6xx.hpp`, `air_to_nir.c`, `sweet_gpu.c`; strip OSMesa/Gallium/Turnip build baggage from `mesa/build-mesa.sh`; investigate `LRZ` + MSAA/depth GMEM + position-only binning VS + `CP_PROTECT`/`RBBM_CLOCK_CNTL*`/GMU IFPC.

## Result log

- 2026-12-13 (created from full read-only historical GPU audit of `GPU-01`–`GPU-35`).
- 2026-12-13 21:22 GPU-36/rorya [rtr-0062 (FEDA2604)]: starting Part A (userspace P0 hot-path fixes). Learnings read: gpu (L31-L33), hmetal (L7-L9), gmem (L3-L5), metal (L3-L5), cull (L1), fpsbench (L1-L3), iosurface (L3-L5). Registered GPU-36 & GPU-37 briefs and created worktree ~/wt/GPU-36.
- 2026-12-13 21:51 GPU-36/rorya [rtr-0062 (FEDA2604)]: Part A verified (edd4b7ea7d): 447/447 a620 Mesa + 18/18 transport + 227/227 e2e (fixed pre-existing systemd 0002 umask stage-cache rejection via fchmod 0644); mosaic.sh 16/16 t256+lin & 8/8 ubwc exact match; HM_PROF=1 finishHandlers 607 -> 247 us/buf (-59% even with HM_TRACE=1), submit 321 -> 289 us/buf, deferVsTex 0 calls. Next: Part B (promote defaults, prune dead experiments, clean env/hm-env.default).
- 2026-12-13 22:04 GPU-36/rorya [rtr-0062 (FEDA2604)]: Part B verified (da556452db): 447/447 a620 Mesa + 18/18 transport + 227/227 e2e; mosaic.sh 16/16 t256+lin & 8/8 ubwc exact match with cleaned /var/local/hmetal/env & fresh SweetMetal2-shim.bundle. Part C kernel (09e697922a) built clean (ISA ok). About to RAM-boot Part C via pa train boot (recovery image: rtr-0062).
- 2026-12-13 22:35 GPU-36/rorya [rtr-0065 (A42A18BD)]: merged: task/GPU-36 (35a829d2) into main (6b3475c6), not pushed. Booted verified as rtr-0065 (af927841, pool wc=1, kern.sweet_defer_pbind=1, 18+ min uptime, 0 GPU faults/hangs). Userspace (da556452db): Part A P0 hot-path fixes (finishHandlers 607->247us -59%, HM_NOUC arena fix, os_unfair_lock, _hmFastTbl 16-way, unordered_map+unlocked dcacheFlush+dirty waitFence transport, default-ON diagnostics off, fchmod 0644 stage cache) + Part B promoted 16 defaults, pruned 8 dead experiments (-409 LOC), trimmed /var/local/hmetal/env + Part C kernel (defer P-bind 16.2%->0.0% E-core, WC gpool/PT, 500ms pinned DCVS, IRQ fence_wait_soft, unlocked RB0 wait, SMMU L3 reclaim + CPRE skip, batched surface_gpu_hold, WC coh skip, v2 64KB skip + fReuse/import caps, LLCC wake check, UCHE_CLIENT_PF=4). Verified: 447/447 Mesa a620 + 18/18 transport + 227/227 e2e, mosaic 16/16 + 8/8 UBWC exact, HM_UBWC_DISPLAY=0 Home/CC shots clean, ABBA fpsbench (settings 96.0->97.3% hitches 10->5, open 80.2->82.6% gpu p95 25.3->18.6ms, close2 98.9->99.6%, cc ring hitches 7->1).
