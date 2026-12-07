# GPU-19: Live triage of GPU-17 sweep: 30 compiler aborts, failing and spilling shaders that real apps reach

| | |
|---|---|
| State | todo |
| Owner | unassigned |
| Branch | `task/GPU-19` (worktree `~/wt/GPU-19`) |
| Priority | tier 3 of 4 |
| Value / complexity | 3/5 (turns GPU-17's 1,716 failures / 3,324 spills into the short list that real apps hit; finds compiler aborts) / 2/5 |
| Phone use | light (pull current HakiosMetal logs, cache entries and traces; optional klog greps while opening Maps / Notes / passcode UI) |
| Owner needed | no |
| Depends on | GPU-17 (sweep data in `$P/research/gpu17/`) |
| Related | GPU-20, `tools/agent/prof/ir3sweep.sh` (`-c IDX=VAL` function constants), `tools/agent/prof/stagedis.cpp`, `$P/research/gpu17/count_hmt_draws.py` |
| Kernel changes | none expected (HakiosMetal / AIR frontend fixes on `task/GPU-19`, larger ones as their own tasks) |

## Problem

GPU-17's A620 sweep of every iOS 16.7 shared-cache metallib (`$P/research/gpu17/base_with_lib.tsv`, 10,282 shaders)
left two populations unexamined:

- **1,716 compile failures.** Most are features we deliberately do not support: tessellation (419, mostly AvatarKit),
  depth/stencil aspect queries (205), argument-buffer pointer patterns the frontend cannot translate (~400, mostly MPS /
  Metal.framework compute), imageblock/tile shaders (150), vertex amplification / viewport index (77, CoreRE),
  second threadgroup buffer and sample+store on one texture (87). But:
  - **30 compiles aborted** (`aborted(sig=N)` in the `why` column): a crash, not a clean refusal, spread over
    VS/FS/CS and many frameworks (list in `base_with_lib.tsv`).
  - **VectorKit (Maps): 14 graphics failures** (13 `clipDistance` declared float but arriving as an array; 1 SSAO
    post-chain shader). Maps is a live app.
  - **LocalAuthenticationPrivateUI: 7 graphics failures** (passcode / Face ID UI).
- **3,324 spilling shaders.** 89% are ML compute (Espresso 1,444, MPS 1,090). Of 368 spilling graphics shaders, the
  user-facing ones are RenderBox (SwiftUI drawing/effects: 35 of 46 spill, median 9, max 143), VectorKit (91 of 306,
  median 2, max 45), PencilKit (12 of 19, max 24), HDRProcessing (58 of 71, max 3), QuartzCore (~4).

Both counts overstate what runs: the sweep compiled functions without function constants (uber shaders keep every
branch), and GPU-17 step 1 found 94.6% of live UI draws use specialized variants. Nobody has matched these lists against
the pipelines apps actually create.

## Goal

A short, ranked list of failing or spilling shaders that real use reaches, each with a verdict (fixed, refused on
purpose, or follow-up task), and no compiler abort reachable on the phone.

## Steps

Apple-derived outputs (shader names with stats, listings, TSVs) stay in `$P/research/gpu19/`; the task file quotes
counts and conclusions only.

1. **Aborts first.** Re-run the 30 aborting functions through `ir3sweep -f NAME` on the host build and get a backtrace
   for each (gdb on the forked child, or run it unforked). Group by root cause. For each cause, find out whether the
   same path runs inside an app process on the phone (does a pipeline compile in-process, and what does an abort there
   do to the app?). Fix each cause so it becomes a clean refusal or a successful compile.
   Pass: 0 aborts in a re-sweep of those libraries.
2. **What real use reaches.** Build the set of functions apps actually use from: the `.hmt` traces in `$P/logs/hmt`
   and `$P/logs/hmetal` (`count_hmt_draws.py`), the phone's `/var/local/hmetal/log/*.log` refusal lines, and the
   compiled-stage cache `/var/local/hmetal/cache` (`stagedis`). Refresh them with a short session covering Maps,
   Notes/markup (PencilKit), a SwiftUI-heavy app (Settings, Weather or Fitness) and the passcode screen.
   Intersect with GPU-17's failing and spilling lists.
3. **Failures that real use hits.** For each intersected failure (expected first: VectorKit `clipDistance` arrays,
   LocalAuthenticationPrivateUI), read the refusal, decide whether the frontend should support it, and fix small ones
   on `task/GPU-19` (host tests + `ir3sweep-diff.py` before/after). Anything larger gets its own task.
4. **Spills that survive specialization.** For each intersected spilling shader, recompile with the function constants
   it is really used with (`ir3sweep -c IDX=VAL`, values from the trace or the pipeline log) and record `spills`,
   `max_waves`, `pvtmem`. Rank what still spills by draws per frame. RenderBox first.
5. **Close out.** Record the final list with verdicts; any non-obvious cause gets `pa learn gpu`.

## Done when

The 30 aborts are gone or proven unreachable, and every failing or spilling shader that real use reaches has a verdict
with numbers (draws, spills, waves before/after).

## Stop and report if

- An abort is reachable on the phone and crashes an app: fix it first, before the rest.
- A fix needs a new frontend feature (tessellation, imageblocks, amplification): scope it as its own task.
- A spill fix needs changes to ir3's register allocator.

## Result log

