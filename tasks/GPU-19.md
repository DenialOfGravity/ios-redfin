# GPU-19: Live triage of GPU-17 sweep: 30 compiler aborts, failing and spilling shaders that real apps reach

| | |
|---|---|
| State | done |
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

- 2026-12-08 GPU-19/antigravity: Live triage & 30-abort elimination (details and per-shader TSVs kept out of git in `$P/research/gpu19/`).
  - **Step 1 (30 GPU-17 aborts -> 0 aborts across all 1,551 functions of the 11 libraries):**
    - Compilation runs in-process inside callers of `HakiosMetal.framework`, so any `abort()`/`SIGSEGV` crashes the process if reached. None of the 30 GPU-17 aborts appear in the live phone cache (499 unique stage names, 13,931 `.stage` files) or live pipeline logs.
    - Root-caused and fixed 8 distinct causes across `phone/hmetal/mesa/air/` (`air_to_nir.c`, `air_intrinsics.c`) and two new ir3/NIR Mesa patches (`ir3-cf-conv-width.patch`, `ir3-phi-precision-width.patch`):
      1. `air_to_nir.c` `param_glsl_type` mapped 1-bit/8-bit returns to 32-bit `GLSL_TYPE_UINT` -> fixed with `GLSL_TYPE_BOOL` / `GLSL_TYPE_UINT8` (11 shaders).
      2. `air_to_nir.c` skipped `nir_lower_returns` in calleeless entrypoints -> moved unconditionally after `nir_lower_goto_ifs` (1 shader).
      3. `air_to_nir.c` `stage_in` / `vertex_input` / `fragment_input` in compute shaders -> cleanly refused before ir3 (9 shaders).
      4. `air_to_nir.c` `make_io_var` / `emit_return` width mismatch on `VARYING_SLOT_LAYER` / `VIEWPORT` and sub-32 integer outputs -> fixed integer widening (`b2iN`/`u2uN`) (1 shader).
      5. `air_to_nir.c` 9-element vector constants/ops (`air_nir_vec_valid`) -> cleanly refused before `nir_op_vec` asserts (1 shader).
      6. `air_intrinsics.c` sub-32 `ctz`/`popcount`/`clz` -> widened to/from 32-bit NIR ops (1 shader).
      7. `ir3_cf.c` (`ir3-cf-conv-width.patch`) `all_uses_safe_conv` -> require all `OPC_MOV` uses of `conv_src` to agree on `is_half` (2 shaders).
      8. `nir_opt_phi_precision.c` (`ir3-phi-precision-width.patch`) -> handle `bit_size == 8` with `nir_i2iN` instead of hardcoding `nir_i2i16` (3 shaders).
      (1 remaining `sig=11` from GPU-17 was already cleanly refused at head.)
    - Re-sweep result on all 30: **19 `ok`, 11 cleanly refused, 0 aborts** across all 1,551 shaders in those 11 libraries. Added 4 synthetic LLVM IR regression tests (`ctz_i16_id.ll`, `ret_jump_id.ll`, `cs_stagein_id.ll`, `vec9_const_id.ll`) to `compiler_test.cpp`. Host `make test MESA=1`: **424 tests, 0 failed checks** on both `a635` and `a620`.
  - **Step 2 & 3 (Live-hit intersection & failure verdicts):**
    - Collected 63 `.hmt` traces (3.75M QuartzCore FS draws across 15 FS names), live phone logs (`45,216` lines, 145 unique functions across backboardd, Maps, Notes, Settings, Fitness, mediaserverd, chronod), and all `13,931` phone `.stage` cache blobs (`499` unique stage names).
    - Intersection with GPU-17 failures found only **4** names failing in default-constant `ir3sweep`: 3 of the 4 already compile `ok` on phone when specialized with real function constants (`288`, `6`, `79` cached `.stage` variants respectively), leaving **1** camera compute/fragment shader hitting unsupported argument-buffer pointer indirection + **1** depth-effect compute shader addressing texture slot 18 (past A620's 16-slot bindful TP table) as intentional/scoped refusals. Maps' `clipDistance` array outputs (13 VS) and SSAO multi-sampler prefetch (1 FS) + passcode UI's 7 tessellation shaders were not hit in active phone pipelines and remain scoped to feature tasks (`clipDistance` / tessellation / >16 textures).
  - **Step 4 (Spills after specialization on real phone cache):**
    - On the phone (`HM_SCRATCH_FOLD=1` + `hakios_metal_program_specialize` `KnownBuffer` + `compileStageFresh` no-preamble fallback), **all RenderBox fragment shaders**, **all VectorKit fragment shaders**, **VideoToolbox fragment shaders**, and **QuartzCore fragment shaders have 0 spilling variants (`pvtmem = 0`)** in `/var/local/hmetal/cache` despite `512`-`1536` B `pvtmem` reported under unspecialized default constants in `ir3sweep`.
    - Only **25 of 499** cached stage names have `pvtmem = 512`, and ALL 25 have `max_freg <= 32` vec4s (well under A620's 48-vec4 register budget): inspecting disassembly (`disraw`) confirmed these `stp`/`ldp` instructions come from dynamically indexed `AIR_OP_ALLOCA` local scratch structs (e.g. RenderBox's main vertex shader and two small camera/poster vertex shaders), **not** ir3 register-allocator pressure spilling.


  - **Verification:** `pa build hmesa` (`task_GPU-19-a39d4ee862`: 59/59 A635 fixtures identical) and `hmetal-mesa` (host `424/424` A635 + `424/424` A620, `17/17` transport, `218/218` e2e with 19 skipped) passed. On phone (`HM_GMEM=0/2/auto`), `mosaic.sh` passed `16/16` against `main` golden and Settings, Maps, and Spotify launched with 0 crashes.
- 2026-12-08 03:10 GPU-19/antigravity [rmed04d3 (66D6A8E3)]: merged: 335b4422 (task/GPU-19 a961389b -> main; 0/30 aborts, live spill triage verified host 424/424 + phone mosaic 16/16)
