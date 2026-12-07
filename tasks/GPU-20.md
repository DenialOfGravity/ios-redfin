# GPU-20: Integer framebuffer fetch (Rive PLS) in GMEM with binning and memoryless scratch, gated on profiling

| | |
|---|---|
| State | todo |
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

