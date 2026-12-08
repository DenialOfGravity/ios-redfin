# GPU-20: Integer framebuffer fetch (Rive PLS) in GMEM with binning and memoryless scratch, gated on profiling

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/GPU-20` (worktree `~/wt/GPU-20`) |
| Priority | tier 4 of 4 (gated on step 1) |
| Value / complexity | 2/5 (only if Rive passes cost real frame time) / 3/5 |
| Phone use | medium (Spotify/Rive profiling, then A/B runs of the GMEM path) |
| Owner needed | no |
| Depends on | GPU-17 (step 4 measurements), GPU-14 (integer framebuffer fetch) |
| Related | GPU-19, `phone/hmetal/upstream/src/render.cpp` (`gmemPlan`), `HM_GMEM`, `HM_GMEM_BINNING`, memoryless attachments (GPU-12/GPU-13), `$P/research/gpu17/gpu17_fbb.m` |
| Kernel changes | none expected (HakiosMetal on `task/GPU-20`) |

## Problem

Rive (vector animation, used by Spotify) draws with pixel local storage: every fragment reads and rewrites per-pixel
state in its render targets through framebuffer fetch (a colour target plus an `R32Uint` coverage/clip target). On
Apple's GPU that state lives in on-chip tile memory and costs almost nothing.

On the A620 these passes always run in sysmem: `gmemPlan` refuses any non-float colour attachment
(`render.cpp:2978-2980`, "GMEM takes single-sampled 4- and 8-byte float formats"; the comment says these are the
formats the GMEM test draws, so this is untested, not known broken). GPU-17 step 4 measured, on the phone with a
synthetic full-screen test (`gpu17_fbb`):

- Integer fetch (`BGRA8Unorm` + `R32Uint`), sysmem in every mode: about **3.39 ms per full-screen draw** at 1080x2340
  (~240 us per draw at 360x640).
- Float fetch: forcing GMEM (`HM_GMEM=2,128`) was **1.76-2.20x slower** than sysmem for full-screen overlapping draws
  (per-overlap flushes serialize on the A620's single CCU); `HM_GMEM=auto` already picks sysmem there.

So GMEM is not a general win for framebuffer fetch. It can win where Rive is usually used: sparse passes whose paths
touch few tiles, with scratch attachments that never need to reach DRAM.

## Goal

If Rive passes cost real frame time: let integer pixel-local-storage passes use GMEM where it is faster, with binning
and memoryless `DontCare` scratch attachments, chosen per pass, and leave sysmem where it wins.

## Steps

1. **Gate: is it worth it?** Profile Spotify (and any other Rive app found in GPU-14's list) on the phone: per-pass GPU
   time of the Rive passes, screen area they cover, draws per pass, and the share of frame time. Record the numbers.
   If Rive passes are under ~10% of frame time in normal use, checkpoint the numbers and close the task as not needed.
2. **Formats.** Extend `gmemPlan` to `kElemUint` / `kElemSint` 4- and 8-byte formats. Add a host render test
   (`render_test.cpp`) for an integer framebuffer-fetch pass in GMEM, bit-exact against sysmem, and extend the phone's
   GMEM test draw (`mosaic.sh` must stay 16/16).
3. **Binning + memoryless.** Check that Rive's scratch attachments are (or can be treated as) memoryless /
   `DontCare` store, so GMEM never resolves them to DRAM, and that `HM_GMEM_BINNING` skips untouched tiles for these
   passes.
4. **Choice.** Make the per-pass choice (the auto-tuner, or a rule from step 1's area numbers) pick GMEM only for
   sparse integer passes. Full-screen overlapping float fetch stays in sysmem.
5. **Measure.** `gpu17_fbb` at sparse and full-screen coverage, plus Spotify on-time / GPU ms per frame, 3x A/B
   (`pa benchsum`) against the sysmem-only baseline. New behaviour defaults on only if it wins and `mosaic.sh` passes.

## Done when

Either step 1 shows Rive is not a bottleneck (numbers recorded, task closed), or integer framebuffer-fetch passes use
GMEM where measured faster, bit-exact, with A/B numbers recorded and merged per AGENTS.md.

## Stop and report if

- GMEM integer fetch is not bit-exact on the phone (hardware or format limitation): record it with `pa learn gpu`.
- Making Rive's attachments memoryless would mean changing app behaviour rather than our driver.
- The A/B shows no win at realistic coverage.

## Result log

- 2026-12-08 GPU-20/antigravity: Integer framebuffer fetch (Rive PLS) in GMEM with binning & memoryless scratch, plus `Gpu::~Gpu()` `clearPoolGpu` UAF fix (`f7c7c6a5`, `d338e4ab`, bundle `builds/hmetal-mesa/task_GPU-20-d338e4ab45/bench/HakiosMetal.bundle`).
  - **Step 1 (Gate PASSED):** Profiled live Spotify (`Spotify-3741.hmt` on `main`): the `420x420` Rive PLS pass (`13-15` draws/pass; `a0 BGRA8Unorm` linear + `a1 R32Uint` `MEMORYLESS` + `a2 BGRA8Unorm` `MEMORYLESS` + `a3 R32Uint` `MEMORYLESS`) took `45-48 ms` per pass and `79.8%-82.0%` of display-frame GPU time (~`25-29 fps`).
  - **Steps 2–4 (Implementation):**
    - `phone/hmetal/upstream/src/render.cpp`: extended `channelsOf`, `clearWords` (`R2D_INT32`/`INT16`/`INT8` via shared `intClearChannel` helper), `gmemClearWords`, and `gmemPlan` to accept single-sampled 4- and 8-byte `kElemUint` and `kElemInt` formats; passed `f.element != kElemFloat` as `sample0` to `rbBlitInfo` in `encodeGmem`; added sparse `intFbSmall` gate in `CommandBuffer::draw` so small/memoryless integer fb-fetch passes (`plan.tiles() <= 8 || memlessLift`, `last >= 2`) enter `preferGmem`, while keeping full-screen overlapping float fb-fetch in sysmem. Hardware binning (`HM_GMEM_BINNING`, on by default) + memoryless `DontCare` stores eliminate unused tile stores.
    - `phone/hmetal/upstream/src/fake_gpu.cpp` & `tests/render_test.cpp`: updated 2D int fill assertions and `PixelFormat::kR32Uint` `gmemPlan` expectation; added `TEST(gpu20_int_fbfetch_gmem_with_memless_and_binning)` covering 7-tile binning, 0 memoryless stores (`a1..a3` `DontCare`), all ten 4/8-byte int/uint clears, and `gmemAuto` selection.
    - `phone/hmetal/upstream/include/hakios-metal/gpu.hpp` & `src/gpu.cpp`: cleared `gPoolGpu` in `Gpu::~Gpu()` (`clearPoolGpu(this)`) to fix a pre-existing heap-use-after-free in `rt_cache_off_by_default_keeps_nothing` reading `perf13_bench`'s freed `Gpu`.
  - **Verification (Host & Synthetic On-Device):**
    - `pa build hmesa task/GPU-20` (`task_GPU-20-d338e4ab45`, `59/59` A635 fixtures identical) & `hmetal-mesa`: `425/425` A635, `425/425` A620, `17/17` transport (both), `219/219` e2e (`19 skipped`, both), `plugin.py`: `0 failures`.
    - `make -j8 asan`: `420/420` on both A635 and A620.
    - `mosaic.sh` (`360x640`, 16 cells vs `main` golden): `16/16` exact pixel match in `HM_GMEM=0`, `HM_GMEM=2`, and `HM_GMEM=auto`.
    - `gpu20_fbb` (`HM_FETCH_ORDER=1`, `HM_MEMLESS=1`): `ok=1` bit-exact across all 8 cases in `HM_GMEM=0/auto/2`; `FB_FLOAT_FULL 1080x2340` stays sysmem under `auto` (`39.385 ms` vs `103.651 ms`), while sparse `FB_UINT_ML_SP8 1080x2340` (`135x292`) drops `5.431 -> 4.310 ms` (`-20.6%`).
  - **Step 5 (Live Spotify 3x Interleaved A/B + Verdict = Default ON):**
    - `HM_MEMLESS_LOG=1` confirmed `420x420` runs in 7 binned GMEM tiles with `a0` `L2 S1` (`706 KB` stored) and `a1..a3` `MEMORYLESS` (`0` loads, `0` stores); `232x96` runs in 1 tile.
    - Paired 3x A/B (`A1..A3 HM_GMEM=0` vs `B1..B3 HM_GMEM=auto`, 16 s per trial, `HM_TRACE=2`, `HM_PROF=2`):
      - `420x420` Rive pass (`prof-an.py` mean/pass): `46.06 / 46.25 / 45.65` (mean `45.99 ms`) -> `15.36 / 15.82 / 15.70` (mean `15.63 ms`, **-66.0%**, **2.94x faster**).
      - `232x96` Rive pass: `1.22 / 1.36 / 1.37` (mean `1.32 ms`) -> `0.57 / 1.27 / 0.63` (mean `0.82 ms`).
      - Display-frame GPU (`prof-an.py`): p50 `51.8 / 52.0 / 50.4 ms` -> `20.8 / 18.9 / 18.8 ms` (`-62.1%`), p90 `75.8 / 76.0 / 77.1 ms` -> `31.3 / 25.0 / 25.9 ms` (`-64.1%`).
      - Steady `Spotify.log` final `2.0 s` `fps:`: `28.1 / 28.7 / 28.8 fps` (mean `28.5 fps`, commit->complete `57.0-59.9 ms`) -> `62.5 / 61.0 / 62.3 fps` (mean `61.9 fps`, **2.17x**, commit->complete `19.9-20.4 ms`).
- 2026-12-08 04:06 GPU-20/antigravity [rmed04d10 (3B75DBD1)]: merged: a7b2ffe0 (task/GPU-20 0dff22cd -> main; 425/425 A635+A620, ASAN 420/420, mosaic 16/16, Spotify 3x A/B 45.99->15.63 ms / 28.5->61.9 fps; HakiosMetal.bundle promoted)
