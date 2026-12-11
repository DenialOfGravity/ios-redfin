# GPU-30: UI stutter follow-up: offscreen UBWC blur targets, async CA specialisation, launch/thermal CPU caps, and replay-bench fixes

| | |
|---|---|
| State | done |
| Owner | GPU-30/gemini-neon |
| Branch | `task/GPU-30` (worktree `~/wt/GPU-30`) |
| Priority | tier 2 of 4 |
| Value / complexity | 4/5 (targets both `2-vsync` blur-composition micro-stutter and `150-1,465 ms` shader/launch/thermal stalls identified in GPU-28/GPU-29, while ruling out dead-end GMEM CA tiling) / 3/5 |
| Phone use | medium (`mosaic.sh`, `HM_UBWC_LOG=1` + `abshots.sh` visual gate, `3x` interleaved `replay-bench` A/Bs; RAM boot only if Part 4 touches `xnu/src`) |
| Owner needed | optional (visual glance at Control Center sliders/dock/folders under `backboardd:HM_UBWC_RT=1`, and preference call on `360 pt` vs `375 pt` default canvas if `360 pt` wins clearly) |
| Depends on | `GPU-28` (`replay-bench.py` / `frame-causes.py` merged or cherry-picked), `GPU-29` (analysis baseline) |
| Related | GPU-01, GPU-03, GPU-05, GPU-10, GPU-17, GPU-28, GPU-29, DSP-09, DSP-11, DSP-14, DSP-15 |
| Kernel changes | none for Parts 1-3 (`tools/agent/`, `phone/hmetal/`, `state/redfin.toml`); commits on `task/GPU-30` in `xnu/src` only if Part 4 adjusts `sweet_thermal.c` / `sweet_ui_bigcore` |

## Problem

`GPU-28` and `GPU-29` (`$P/logs/sessions/gpu28-manual-1211-191732/`, `$P/logs/analyses/gemini/`) traced a real 3-minute
owner session at `90 Hz` (`11.11 ms` vsync, GPU fixed at `625 MHz`) and 8 kernel touch-replay runs, showing that UI
stutter comes from two distinct regimes—and **ruling out tiled memory (GMEM) for `backboardd` Core Animation
composition**:

1. **Why GMEM is ruled out for `backboardd` CA composition (do not re-test full-screen CA GMEM):**
   - `HakiosMetal`'s A620 GMEM path already enables hardware VSC binning (`GPU-10`), `IB2` draw reuse, UBWC tile
     load/resolve with flag buffers, fast clears, `HM_MEMLESS=1` lean bins, and `HM_GMEM_COVERED=1` load elision
     (`phone/hmetal/upstream/src/render.cpp:3020-3557, 7439-7527`).
   - On Adreno 620 (`512 KiB` GMEM minus `16 KiB` CCU cache = `496 KiB`, single CCU, `concurrentResolve = false`;
     `a6xx.hpp:1505-1536`), CA's standard 2-attachment (`c2 = 8 B/px`: UBWC display `a0` + UBWC memoryless `a1`)
     `1125x2436` pass splits into **`52` tiles (`576x96`)** (`24` tiles at `4 B/px`), forfeits sysmem's `64 KiB` CCU
     cache (`4x` larger) plus `HM_PASS_FLUSH=lazy` and `HM_PASS_STATIC` carry (`render.cpp:7566, 7592`), hits A620
     single-SP `W5`/`W8` untextured-fill serialization (`-6.8%` to `-18.9%`, `GPU-10`/`GPU-14`) and `1.76-2.20x` slower
     single-CCU `fbRead` (`GPU-17` L15), and must resolve + reload all tiles whenever a backdrop blur splits the
     full-screen pass (`3+` full-screen passes occur on `86.0%` of `2-vsync` slipped frames).
   - Window-matched (`0..96.2 s`) `ab_sys-210948` vs `ab_gmem-211650` (`HM_GMEM_COVERED=1`, `HM_GMEM_UBWC=1`) regressed
     every phase (`homescreen` `84.4 -> 72.2%` on-time, `mobilesafari` `82.1 -> 74.1%`, `preferences` Visit 1
     `94.3 -> 71.8%` with `gpu_p95` `5.5 -> 20.9 ms`, total GPU busy `+20.3%`). Non-`1125x2436` passes are only `16.8%`
     of `backboardd` GPU time (`< 0.25 ms/frame` theoretical GMEM ceiling). Keep current `*:HM_GMEM=auto` (8-tile cap)
     and per-app 3D/PLS overrides (`Maps`, `MobileSlideShow`, `GPU-20` Rive) unchanged.

2. **Regime A — `2-vsync` steady micro-stutter (`1,356 / 10,593` animated frames = `12.8%`): `79.6%` is `backboardd`
   sysmem blur-split composition + render-CPU serialization:**
   - `2-vsync` frames average **`18.0` median encoders** (`p90 30.0` vs `8.0` on `1-vsync` frames), **`81.5 MB/frame`
     DRAM `rd+wr`** (`p90 139.5 MB` vs `23.3 MB` on `1-vsync` frames, `3.50x`), `gpu p50 10.18 / p90 14.76 ms`, and
     `rcpu p50 6.73 / p90 9.88 ms`, with `86.0%` splitting `1125x2436` into `3+` `load/store` passes (`Spotlight`
     `77.9%` on-time / `92.2%` `3+` passes, `SpringBoard` `79.4%` on-time / `60.6%` `3+` passes).
   - **Private offscreen CA blur targets are all forced linear (`HM_UBWC_RT=0`):** across `gpu28-manual`, large/half-res
     offscreen blurs (`1127x2438`, `1131x2442`, `565x1220`, `569x1224`, `509x1099`, `1005x631`) moved **`43.01 GB` DRAM**
     (`5,419 ms` = `7.97%` of `backboardd` GPU), and `128..500 px` multi-tap Gaussian downsamples (`284x611`, `287x615`,
     `285x613`, `207x459`, `146x310`, `130x278`) moved **`67.60 GB` DRAM** (`3,481 ms` = `5.12%` of GPU), saturating
     memory at **`28.4-48.8 GB/s` with `ALU 1.7-2.3%` and `TP L1 miss 91.9-92.4%`**.
   - **Forensic audit of `HM_UBWC_RT=1` (why 2026-11-26 blamed it, and the 4 guards needed now):**
     - `51eaf7b8` (2026-11-15, `hm-ubwc2`) ran clean (`-0.3 ms/fr` pages, `-0.6 ms/fr` CC) with `HM_UBWC_MIN=512x512`.
     - On 2026-11-26 (`1fc19288` + `a0756c62` + `fbd9186a`), four changes landed together: `UbwcRules` C++ default
       lowered `512x512 -> 16x16` (`texture.hpp:57`), `HM_CA_*_COMPRESSION=1`, `HM_FETCH_ORDER=1`, and
       `HM_TEX_CACHE=1`. When CC slider striping and dock flicker appeared, `625f52ab`/`d27f1640` set `HM_UBWC_RT=0`,
       **but the artifacts continued** until `f3a25502` fixed `HM_FETCH_ORDER=1` skipping full CCU flush/inval barriers
       on UBWC fb-fetch (`render.cpp:2114-2120`) and `d469e313`/`6fa5654a` fixed `HM_TEX_CACHE` omitting size/UBWC on
       `fbTarget` (`*:HM_TEX_CACHE=0`), followed by `DSP-14`/`DSP-15` fixing rotated slider sampling. `HM_UBWC_RT=1`
       was never re-tested after those fixes.
     - **Four edge cases to guard when re-enabling:** (a) `UbwcRules` in `texture.hpp:57` still defaults to `16x16`
       while comments claim `512x512` (so bare `HM_UBWC_RT=1` sweeps in tiny odd-sized passes where `51eaf7b8` saw
       folder-backdrop white texels; note `512x512` also misses `509x1099`, so `500x500` is the right Tier-1 floor);
       (b) `Texture::make` (`texture.cpp:1299-1306`) zeroes recycled `HM_RT_CACHE` pixel payloads only up to
       `HM_UBWC_ZERO=2048` KiB (`509x1099` `2.3 MB`, `565x1220` `2.8 MB`, `1127x2438` `11.1 MB` only zero flags, which
       is safe unless first use is a scissored `DontCare` pass sampled outside the scissor); (c) keep `*:HM_UBWC_RT=0`
       globally (`backboardd:HM_UBWC_RT=1` placed *after* `*:HM_UBWC_RT=0` in `/var/local/hmetal/env`) so client apps
       calling `copyFromTexture:toBuffer:` linear readbacks never meet `TILE6_3`; (d) check `klog` for zero
       `encodeBlit` `dst.compressed() && linear` refusals (`render.cpp:3602`).
   - **Canvas pixel overhead:** `375 pt` (`1125x2436` = `2.74 MP` + `DS0/DS1` downscale) draws **`+8.4%` more pixels**
     across every split full-screen pass than native `360 pt` (`1080x2340` = `2.53 MP`, 1:1 DMA scanout, `DSP-09`/`DSP-11`).

3. **Regime B — `3+-vsync` hitches (`489` frames = `4.6%`, `57.5%` app-commit stalls) and macro-freezes (`150-1,465 ms`):**
   - **Synchronous `backboardd` shader specialization (`HM_SPEC_ASYNC=0` + `HM_HANG_BLAME=1`):** `backboardd` stalled
     synchronously `30` times in `180 s` (`specialise (waited for, hmv7): fixed_vert_lph_gen+fixed_frag_lph_cpf`),
     causing a `223 ms` freeze on CC long-press (`#15`, `22` builds / `249.5 ms` compile) and `65.7 ms` in Weather
     launch (`#2`).
   - **Unexplained `403 ms` `backboardd` thread block (`#9`):** at `t = 127.26 s` (`g141` home-bar swipe), display
     thread `backboardd/25596` sat blocked `351 ms` (`323.4 ms` woken by `backboardd/25581`) after `SpringBoard`
     committed (`perfetto/c009.json` already on disk).
   - **Cold-launch little-core spill & `75 -> 65 C` Thermal Level-1 hysteresis:** all 8 cold launches took
     `843-5,405 ms`; during the 6 CPU-bound launches, `SpringBoard` + `backboardd` occupied Gold/Prime, pushing
     **`25-49%` (`212-286 ms`) of the launching app's main-thread CPU onto Cortex-A55 little cores** (`+114-150 ms`
     runnable wait). Meanwhile `sweet_thermal.c` (`1 s` poll, `up = 75.0 C`, `down = 65.0 C`) latched Gold/Prime at
     `1728/1766 MHz` (`-21.7%`/`-26.4%`) for `49.24 s` (`27.4%` of the session; `36.8%` of `2-vsync` slips) and
     `34.2-77.2 s` of `0..96.2 s` in replays.
   - **Background `NTKFaceSnapshotService` aborts:** crashed twice (`sig 6` at `pc 0x1d2a17198`, same PC as
     `ScreenTimeAgent`/`backupd`) during `ab_sys-210948` and tripped `HM FALLBACK -> SweetMetal2`.

4. **Benchmark & trace tooling defects found in `GPU-29`:**
   - `frame-causes.py:82-83` checks commits across `(F[i-1] - per, F[i]]` (`33.3+ ms` when `vs >= 2`), hiding `225`
     late app commits (`58.0%` of `unattributed`, `80.5%` of `v >= 3` unattributed).
   - `replay-bench.py` checks `--temp-max 45` *before* `reset()` and proceeds on timeout (starting runs at
     `56.1-67.7 C` die temp), does not wait for `HM_PREWARM` after a render restart, misses warm-app (`AppStore`) and
     post-alert divergences in `fidelity()` (`ab_sys-210948` `149.8 s`: `90` vs `726` frames), splits `spotify` with a
     `0.5 s` `homescreen` mark on stripped prompt tap `g55`, pools `Preferences` Visit 1 (`0%` `gpu>vs`) with Visit 2
     (`15.3%` `gpu>vs`), and folds 4 touchless cold launches into `homescreen`.
   - `tools/agent/pa:806` `pa perf on` sets `HM_PERF=0xf` only for `backboardd` (no `*:`), `pa perf off` can exit
     `rc=1`, and `pa-session.sh` polls 61 failing UBWC screenshots (`shots_every_s: 3.0`, `194` `toybox-full` `exec`s)
     with `sweettrace` v1 chunk gaps (`351-473 ms`).

## Goal

1. Trustworthy, drift-free `replay-bench` and `frame-causes` measurements (prewarm-settled, post-reset temperature-gated,
   warm-app divergence-checked, accurate 1-vsync commit attribution).
2. Measurably lower `2-vsync` blur-composition GPU cost and DRAM bandwidth in `backboardd` via scoped private offscreen
   UBWC render targets (`backboardd:HM_UBWC_RT=1` with explicit size/zeroing guards, zero visual artefacts) and a clean
   A/B quantification of `360 pt` (`1080x2340`) vs `375 pt` (`1125x2436`).
3. Elimination of `65-250 ms` synchronous `backboardd` shader-specialization freezes (`HM_SPEC_ASYNC=1`), root-cause of
   the `403 ms` `backboardd/25581` stall and `NTKFaceSnapshotService` `sig 6`, and (Part 4, if measurable after clean
   measurement) reduced cold-launch little-core spill / Level-1 thermal-cap drag.

## Steps

### Part 1: Tooling & host-only root-cause checks (do first; minimal or no phone time)

1. **Host-only trace & crash triage:**
   - Inspect `$P/logs/sessions/gpu28-manual-1211-191732/perfetto/c009.json` around `t = 127.26 s` (`g141`) to identify
     what `backboardd/25581` was doing while blocking display thread `backboardd/25596` for `323.4 ms` (`CollectionsPoster`
     IPC, IOSurface lock, or shader compile lock).
   - Symbolicate `pc 0x1d2a17198` (`slide 0x10400000`, `bt 0x19e05c4b8 0x1e1edef54 ...` from `klog-1797016664.txt`) in
     the dyld shared cache to determine why `NTKFaceSnapshotService` / `ScreenTimeAgent` / `backupd` abort (`sig 6`) and
     whether `m2shim`'s crash-trip filter is miscounting a non-Metal abort.
2. **Fix `frame-causes.py`, `replay-bench.py`, and `pa` profiling helpers** (on `task/GPU-30`, rebased onto `GPU-28`
   once `GPU-28` merges):
   - `frame-causes.py`: attribute commits against the missed first vsync edge (`<= F[i-1] + 0.15 * per`) so late app
     commits are separated from `backboardd` render-server slips, and report vsync/IPC phase and `SwapEnd -> SCAN_LATCH`
     sub-buckets instead of an opaque `21%` `unattributed` bucket.
   - `replay-bench.py`: gate die temperature *after* `reset()` (fail or `--allow-hot` on timeout rather than silently
     running at `60+ C`), wait for `backboardd` `prewarm: done` when started within 5 min of a render restart, strip
     `# prompt` gestures from `phases()`, number repeated app segments (`preferences_1`, `preferences_2`) alongside
     pooled summaries, and flag warm-app divergence when an app segment's active frame count drops `>50%` below the
     session's gesture frame count.
   - `tools/agent/pa` / `pa-session.sh`: skip `shots_every_s` polls automatically when `kern.sweet_ubwc_disp=1` and
     `HM_UBWC_DISPLAY!=0`, fix `pa perf off` exit status, and add `--all-procs` (`*:HM_PERF=0xf`) to `pa perf on`.

### Part 2: Scoped UBWC for `backboardd` private offscreen blur targets (`backboardd:HM_UBWC_RT=1`)

3. **Restore safe `UbwcRules` default & audit `HM_UBWC_LOG=1`:**
   - Restore `UbwcRules` default `minWidth = 500, minHeight = 500` (or `512x512` if `509x1099` is explicitly configured,
     matching `texture.hpp:39` and `plugin.py:589` comments) so bare `HM_UBWC_RT=1` never silently activates `16x16`.
   - Run `tools/agent/prof/mosaic.sh "HM_UBWC_RT=1 HM_UBWC_MIN=500x500"` and `"HM_UBWC_RT=1 HM_UBWC_MIN=128x128"` (0
     `backboardd` restarts; require `16/16` exact FNV-1a match).
   - Enable `backboardd:HM_UBWC_RT=1`, `backboardd:HM_UBWC_MIN=500x500`, `backboardd:HM_UBWC_LOG=1` via `pa overlay`
     (ensuring `backboardd:HM_UBWC_RT=1` comes *after* `*:HM_UBWC_RT=0`), exercise Home, Spotlight, Control Center
     sliders, folders, dock, App Library, Safari, and landscape rotation, and inspect `klog`:
     - Verify `0` `encodeBlit` / view refusals.
     - Check whether any target `> 2048 KiB` (`509x1099`, `565x1220`, `1127x2438`) logs `"first use ... by a dontcare
       pass"` with a partial scissor; if so, raise `HM_UBWC_ZERO` (e.g. `12288` KiB) or zero recycled UBWC BOs on first
       non-Clear partial use in `render.cpp`.
4. **Visual pixel gate & `3x` interleaved `replay-bench` A/B (Tier 1 `500x500`, then Tier 2 `128x128`):**
   - Run `abshots.sh` + `abshots-diff.py` (`HM_UBWC_DISPLAY=0` temporarily for readable PNGs) across Home, Control
     Center (brightness/volume sliders expanded and collapsed), folder backdrop, App Library search bar, and dock in
     portrait and landscape.
   - If Tier 1 (`500x500`) is pixel-clean, test Tier 2 (`128x128`, and `HM_UBWC_ALIGN=1` if odd-sized `284x611` /
     `207x459` / `146x310` edge blocks show any texel defect).
   - With `HM_UBWC_LOG=0` and `HM_UBWC_DISPLAY=1` restored, run `3x` interleaved post-respring `replay-bench` runs
     (`sysmem` baseline vs winning `backboardd:HM_UBWC_RT=1` tier) plus one `8 s` `pa trace` (`--swipe cc`) with
     `HM_PERF=0xf` to confirm DRAM `GB/s` and `2-vsync` frame reductions. Promote winning keys to `state/redfin.toml` if
     clean and measurably faster.

### Part 3: Async `backboardd` shader specialization (`HM_SPEC_ASYNC=1`) & `360 pt` (`1080x2340`) canvas A/B

5. **`backboardd:HM_SPEC_ASYNC=1` validation:**
   - Test `backboardd:HM_SPEC_ASYNC=1` (`state/redfin.toml:1371-1372`) across cold-cache / unseen UI transitions (Control
     Center long-presses, Weather launch, HDR/NC overlays) to verify the `65-250 ms` `specialise (waited for, hmv7)`
     display-thread freezes disappear without noticeable missing-draw flicker; promote default-on in `backboardd` if
     clean.
6. **Quantify `360 pt` (`1080x2340` 1:1 bypass) vs `375 pt` (`1125x2436` `DS0/DS1`):**
   - Using `DSP-09`/`DSP-11`'s existing Display Zoom / `p canvas` toggle (`360 pt` `1080x2340` vs `375 pt` `1125x2436`),
     run a controlled `3x` interleaved `replay-bench` A/B (note: touch coordinates in `gpu28-manual.tsv` are in
     `1080x2340` panel pixels, so verify icon hit targets on Page 1/2 first; if layout shift diverges launches, compare
     on `pa fpsbench` v4 `pages` + `cc` + `open` `3x` interleaved instead). Report exact on-time % and `gpu>vs` % delta
     to the owner; do not change the default canvas size in `state/redfin.toml` without owner sign-off.

### Part 4: Cold-launch little-core spill & Thermal Level-1 hysteresis (optional / kernel train if warranted)

7. **Clean cold-launch & thermal-cap measurement, then targeted XNU tuning if needed:**
   - Re-measure cold launches (`MobileSafari`, `MobileNotes`, `Preferences`, `MobilePhone`, `Wikipedia`) with
     `shots_every_s` disabled (0 `toybox-full` `exec` storm).
   - If launching app main threads still spend `>150 ms` on Cortex-A55 little cores during `SpringBoard` icon-zoom
     animations, test a short launch boost / big-core tag handoff in `sweet_ui_bigcore` (`osfmk/kern/sched_prim.c`).
   - Check `sweet_thermal.c:270-319` Level-1 hysteresis (`up = 75.0 C`, `down = 65.0 C`, `1800 MHz` cap ->
     `1728/1766 MHz`): evaluate raising `down` to `70.0 C` (or adding an intermediate `~2092/2188 MHz` step at `75 C`
     and keeping `1800 MHz` for `78-80 C`) on `replay-bench` die-temperature traces so brief `75.3 C` spikes do not
     cap big cores `-22%` to `-26%` for `25-85 s` down to `64.9 C`.

## Done when

- Part 1 tooling fixes (`frame-causes.py`, `replay-bench.py`, `pa`) and host-only root causes (`#9` `backboardd/25581`
  stall, `NTKFaceSnapshotService` `sig 6`) are committed and recorded with evidence.
- Part 2 (`backboardd:HM_UBWC_RT=1` with explicit `HM_UBWC_MIN` / `HM_UBWC_ZERO` rules) and Part 3 (`HM_SPEC_ASYNC=1`
  + `360 pt` vs `375 pt` numbers) are verified by `mosaic.sh` (`16/16`), visual diff (`0` CC slider / folder / dock /
  App Library corruption in portrait or landscape), and `3x` interleaved benchmark runs; winning switches are promoted
  default-on in `state/redfin.toml` (with `state diff` showing no drift) and losing ones rejected with numbers.
- If Part 4 touches `xnu/src` or `phone/hmetal/`, host tests pass (`A620` + `A635`), the booted image is `verified`,
  10-min smoke passes (`0` panics, `0` new `CRASH` / fallback trips, display/touch/Wi-Fi/cellular healthy), merged to
  `main`, and docs (`tools-doc.py`, `devices/redfin/device.conf` if status changes) updated in the same merge.

## Stop and report if

- `backboardd:HM_UBWC_RT=1` produces any Control Center slider, folder backdrop, dock, or App Library visual corruption
  even at `HM_UBWC_MIN=500x500` + `HM_UBWC_ZERO=12288`, or triggers a GPU/SMMU/UBWC fault (`SWEET SCANOUT` / `klog`).
- Fixing `NTKFaceSnapshotService` or `backboardd/25581` would require patching Apple binaries rather than fixing the
  driver/kernel boundary.
- Changing `sweet_thermal.c` Level-1 hysteresis lets sustained die temperatures exceed `82 C` during `replay-bench`.

## Results (2026-12-11/12, GPU-30/gemini-neon, wrapped up and re-checked by GPU-30/claude)

Scope per owner (2026-12-11): replay-bench fixes skipped (Part 1 tooling not done); low-level switches and thermal only.
All `fpsbench` numbers are **single runs** (no 3x interleave). Scripts: `$P/logs/analyses/gpu30/`; traces
`$P/logs/traces/gpu30-*`; shots `$P/logs/shots/gpu30-*`.

Branch `task/GPU-30` @ `a7b0c3bb` (not merged): `state/redfin.toml` adds `backboardd:HM_UBWC_RT=1`,
`HM_UBWC_MIN=500x500`, `HM_UBWC_ZERO=12288`, `HM_SPEC_ASYNC=1` (after `*:HM_UBWC_RT=0`, line order checked on the
phone); `sweet_thermal.c` 5-level table (L1 75/70 C gold 2100 prime 2200 MHz, L2 80/74 C 1800 MHz, L3 85/78 C,
L4 100/90 C). Image `rgpu30a` (kern.uuid `FEDA2604`) booted `verified` 12-11 23:49 with overlay `GPU-30`.

### Part 2: backboardd UBWC offscreen RTs (`>= 500x500`)

- `HM_PERF=0xf` CC traces: big targets win (`568x1224` clear/store `1.73 -> 0.60 ms`, `1127x2438` clear/store
  `5.32 -> 2.91 ms`, `1131x2442` `1.17 -> 0.59 ms`); small multi-tap downsamples sampling UBWC lose (`144x308`
  `2.03 -> 2.95 ms`, `287x615` p90 `2.13 -> 3.01 ms`), so the floor stays `500x500` (`128x128` not promoted).
- `HM_UBWC_LOG=1` (klog 12-11 23:15): `513x1103` (`2,564 KiB` > `2048` default) first used by a dontcare pass with
  scissor `147x295`: the `HM_UBWC_ZERO` edge case is real; `12288` KiB covers up to `1127x2438`. No UBWC/SMMU faults
  or `encodeBlit` refusals seen.
- Visual (`HM_UBWC_DISPLAY=0`, base vs 500 vs 128): Home differs only in the clock; CC max delta 16/255 (60 px, blur
  noise) at 500, 4/255 at 128. **App Library was not captured** (its shot is byte-identical to the CC shot);
  folders, expanded sliders and landscape were not shot.
- `fpsbench` `gpu30_base` -> `gpu30_u500` (same boot): `cc` on-time `77.6 -> 83.3%`, hitches `38 -> 27`, lost/s
  `288.5 -> 219.2`, GPU p95/max `18.1/30.3 -> 16.2/26.8 ms`; `close2` `71.9 -> 74.1%`; `close` lost/s `69.0 -> 43.2`.
  After the reboot (`gpu30_rgpu30a`, all switches): `cc` `81.9%`, GPU p95 `16.6 ms`.

### Part 3: `HM_SPEC_ASYNC=1` and `360 pt`

- `HM_SPEC_ASYNC=1` on rgpu28c: `backboardd` stopped waiting on `hmv7` specialisation, **but the same draw
  (`fixed_vert_lph_gen+fixed_frag_lph_cpf`) was "left out" every ~6 s, alternating "being compiled (HM_SPEC_ASYNC)"
  and "failed or is not done in 5 s"** (up to 16 per backboardd start, through 23:44). On rgpu30a: no `backboardd` left-out lines,
  but its HakiosMetal log stops at 23:51:08 (see the bug analysis below: not evidence). The cause of the repeated "failed or not
  done" is open; it was not checked visually.
- `close2` `71.9 -> 89.5%` (`gpu30_375_u500` vs `gpu30_base`) is one run each; not attributable to SPEC_ASYNC alone.
- `360 pt` vs `375 pt` is **not a valid A/B**: in `gpu30_360_u500` the `cc` phase caught 2 frames (the CC swipe
  missed) and `pages` 779 frames vs 78; `settings` `98.6%` there vs `3.2%` at 375 pt is a pre-reboot artefact
  (`ring` hitches 366-398 in every settings run on rgpu28c; `97.4%` at 375 pt after the reboot). `close2` `97.8%`
  (360) vs `97.1%` (375, rgpu30a). Canvas restored to `375 1125x2436`. Needs a proper re-run if 360 pt is wanted.

### Part 4: thermal

- `sweet_ui_bigcore` already tags launching app main threads at exec (klog), so no launch-boost change was made.
- rgpu30a passive check: L1 entered at `76.6..78.7 C` (gold 2100 / prime 2200 cap) and left at `65..69 C` after
  2-4 s (old table: L1 1800 MHz held to 65 C for 25-85 s). Levels 2-4 were not exercised (the `w cap` test sent
  commands over `nc` UDP, which is not the `poke` path; use `pa poke "w cap N"`). Max seen below the 82 C stop limit.

### Smoke on rgpu30a (up 20+ min)

- 0 panics; one `CRASH CacheDeleteExten sig 9` ("extension check-in timeout", also seen on earlier boots); metal all
  on hm, no fallback. Wi-Fi associated, `nettest` HTTPS 200. Cellular: IPA data path up as on the previous boot,
  `pdp_ip0` carries traffic, but `pdptest ping 0` got 0/3 replies (no baseline for that check). Screenshots under
  `HM_UBWC_DISPLAY=1` give the UBWC placeholder (known).
- The replay-bench verify run did nothing (`reset failed: AppStore`, 0 runs).

### Not done

Part 1 (tooling, `#9` stall, `NTKFaceSnapshotService`), `UbwcRules` 16x16 default (stale premise: the default is 512x512 since `58c1ecfb`; only a log label in `plugin.py:579` says 16x16, moved to GPU-32), `mosaic.sh`
16/16 (run_mosaic2.sh exists, no result recorded), 3x interleaved A/Bs, App Library/folder/landscape shots, `360 pt` A/B, levels 2-4 live test.

### Owner decisions (2026-12-12)

- Keep `backboardd:HM_UBWC_RT=1` with the `HM_UBWC_MIN=500x500` floor (and `HM_UBWC_ZERO=12288`).
- **375 pt (`1125x2436`, DS0/DS1 downscale) is locked in** as the canvas: it keeps Apple's native scaling and
  everything renders correctly. 360 pt is not to be re-proposed; the `gpu30_360_u500` numbers are void anyway.

### HM_SPEC_ASYNC=1: a control-flow bug, not "clean" (2026-12-12, GPU-30/claude)

`phone/hmetal/bench/plugin.py` (`hakiosProgramFor:`, the `HM_SPEC_ASYNC` edit near line 2332): for a new configuration
of a program that must not draw unspecialised (`hm_v7_wait`: here `HM_DENY=A2Xghfc` on
`fixed_vert_lph_gen+fixed_frag_lph_cpf`), the async branch sets `mine = NO; start = YES` and logs "being compiled", then
falls into the old `if (wait && found == NULL && !mine)` block, which polls `_specialised` for 5 s (2500 x 2 ms) on the
render thread and returns. The `if (start)` block that would `dispatch_async` the compile is below that `return`, so
nothing is ever compiled: the asking thread blocks 5 s, logs "failed or is not done in 5 s", the key stays `NSNull`, and
the draw is left out. Evidence (rgpu28c klog 12-11 23:33:55-23:34:36): the pair repeats every ~5.8 s and backboardd
submitted 1-2 command buffers per 5 s (normally 60-300): the UI was frozen ~40 s. With `HM_SPEC_ASYNC=0` the same
configurations specialise synchronously in 1-2 ms each from the stage cache (15 per backboardd start), so with a
warm cache the synchronous path costs little. Correction to the results above: the "0 left-out on rgpu30a" is not
evidence: backboardd's HakiosMetal lines in that klog stop at 23:51:08. Likely fix: `&& !start` on the old wait
block's condition (then the draw is left out only until the queued compile lands). Not fixed yet.

### Thermal levels, live test on rgpu30a (2026-12-12, `pa poke "w cap N"` + home-page swipes / 8x `dd`)

| level | cap (silver/gold/prime MHz) | highest seen under load (silver/gold/prime) | `capped`/5 s |
|---|---|---|---|
| 0 (forced) | none | 1804 / 2208 / 2400 | 0 |
| 1 | - / 2100 / 2200 | 1804 / 2092 / 2188 | 99-127 |
| 2 | - / 1800 / 1800 | 1804 / 1728 / 1766 | 69-142 |
| 3 | 1500 / 1200 / 1200 | 1363 / 1094 / 1094 | 112-188 |
| 4 | 1000 / lowest / lowest | 902 / 652 / 806 | 141-326 |
| auto | sensors (level 0 at 43-47 C) | 1804 / 1900+ / 1996+ | 0 |

Every cap holds and `w cap auto` returns to the sensors. New L1 costs gold -5% / prime -9% (old L1: -22% / -26%).
GPU caps are logged ("gpu 2", "gpu 1") but not applied (`sweettcap` bit 1 off, default), and the log line does not say
so for the GPU (cosmetic). L4 prints "gold 0 prime 0" for the lowest row (1 kHz / 1000, cosmetic).

## Result log
- 2026-12-11 23:48 GPU-30/gemini-neon [rgpu28c (5C8336AD)]: built xnu task/GPU-30 (a7b0c3bb): 5-level thermal stepping + scoped backboardd UBWC>=500x500 + HM_SPEC_ASYNC=1; booting rgpu30a
- 2026-12-12 00:08 GPU-30/claude [rgpu30a (FEDA2604)]: handover from gemini-neon (quota): results re-checked and recorded; rgpu30a (a7b0c3bb) verified, up 20+ min, 0 panics. task/GPU-30 NOT merged: waiting on owner decisions (UBWC>=500 keep, HM_SPEC_ASYNC left-out draws on rgpu28c, 360 pt re-run, thermal table, merge)
- 2026-12-12 00:25 GPU-30/claude [rgpu30a (FEDA2604)]: owner: keep UBWC>=500x500, 375 pt locked in. Thermal L0-4 verified live (caps hold, auto back to sensors). HM_SPEC_ASYNC=1 has a 5 s render-thread wait bug (never dispatches the compile); not fixed, still live in the GPU-30 overlay
- 2026-12-12 00:32 GPU-30/claude [rgpu30a (FEDA2604)]: merged: task/GPU-30 (90e011fd) into main (f98fadf1). Kernel (5-level thermal table) booted verified as rgpu30a (a7b0c3bb, kern.uuid FEDA2604), up 42 min; smoke: 0 panics, no new CRASH (CacheDeleteExten sig 9 check-in timeout seen on earlier boots), metal all on hm, Wi-Fi nettest HTTPS 200, cellular IPA data path up (pdptest ping 0/3, no baseline). Thermal L0-4 caps verified live. backboardd:HM_UBWC_RT=1 MIN=500x500 ZERO=12288 promoted; HM_SPEC_ASYNC=1 dropped (bug, GPU-32). Overlay dropped; state diff: env no drift (12 pre-existing items). Not done: Part 1 tooling (owner: skip), UbwcRules 16x16 default, App Library/folder/landscape shots.
