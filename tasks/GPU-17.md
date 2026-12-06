# GPU-17: Apple-GPU assumptions audit: half precision, preamble, pushed constants, framebuffer fetch, ballot width, robustness

| | |
|---|---|
| State | done |
| Owner | antigravity |
| Branch | `task/GPU-17` (worktree `~/wt/GPU-17`) |
| Priority | tier 3 of 4 |
| Value / complexity | 3/5 (finds where Apple-tuned shaders lose occupancy or reload per-draw values on the A620) / 2/5 |
| Phone use | light (step 4 only; steps 0-3, 5, 6 are WSL host-only) |
| Owner needed | no |
| Depends on | GPU-09 (ir3sweep), GPU-14 (framebuffer-fetch pipelines) |
| Related | `docs/redfin/gpu-perf-guide.md`, `tools/agent/prof/ir3sweep.sh`, `phone/hmetal/mesa/air/air_intrinsics.c`, `phone/hmetal/upstream/src/compiler.cpp` |
| Kernel changes | none expected (audit; fixes become HakiosMetal commits on `task/GPU-17` or follow-up tasks) |

## Problem

Apple-authored Metal shaders (QuartzCore, CoreImage, UIKit, app libraries) are tuned for Apple's GPU. Public
reverse-engineering work (dougallj applegpu ISA docs; Asahi Mesa `src/asahi`; Rosenzweig's "Dissecting the Apple M1
GPU" I-V, GL 3.1 / GL 4.6 / VK 1.3 posts) shows what that tuning assumes:

- **Register budget**: full occupancy (1024 threads per threadgroup) up to 104 16-bit registers (about 52 32-bit), with a
  gradual drop above that, and no spilling below 256. `half` is how Apple's shaders stay inside it (16-bit values take
  half a register).
- **Preamble / uniform registers**: Apple's compiler hoists uniform work into a once-per-draw preamble (Asahi cost model:
  buffer/UBO load 10, texture sample 20, descriptor handle 2.5, `rsqrt` 8; 480 16-bit uniform slots, 32 texture + 16
  sampler state registers). Shaders leave per-draw maths inline and expect it hoisted.
- **Blending and framebuffer reads are nearly free**: blending is done in the shader against on-chip tile memory, so
  `[[color(n)]]` reads and memoryless attachments cost almost nothing.
- **SIMD-group is 32 lanes**; we run 64 (`air_intrinsics.c` "SIMD groups and quads"). Ballots narrowed to 32 bits
  would drop lanes 32-63.
- **No buffer robustness in Metal** (Rosenzweig GL 4.6: "the vendor's proprietary API omits buffer robustness").

What we have on our side: ir3's preamble pass runs on A620 (`ir3_compiler.c:202` `has_preamble = true` for every a6xx;
`ir3_nir.c:1155`; the README's "no early preamble" is a different hardware feature). Metal `constant` buffers become
`load_ubo` (`air_to_nir.c:944`) and ir3 pushes UBO ranges into the const file; HakiosMetal refuses a shader with more
pushed ranges than the Kernel holds (`compiler.cpp:1369`). A620 is a6xx gen1: `reg_size_vec4` 96, max 16 waves.

None of this has been measured against the Apple shader corpus.

## Goal

Measure, on the Apple shader corpus compiled for A620, where those assumptions do not hold on our path, and turn each gap
into a scoped fix or a recorded non-issue. This task is an audit: fixes larger than a few lines get their own task.

## Steps

Outputs derived from Apple's shaders (TSVs, NIR/ir3 listings, shader names with stats) stay in `$P/research/gpu17/`
and never go into git; the task file quotes counts and conclusions only.

0. **Corpus**: write the list of input metallibs to `$P/research/gpu17/corpus.txt`:
   `$P/research/ca-metallib/default.metallib`, the shared-cache metallibs behind the 10,242-module survey quoted in
   `air_intrinsics.c` (find them under `$P/research/dsc` / `$P/apple-ref`), and app libraries from the phone's
   saved-library directory if it still exists. Baseline:
   `tools/agent/prof/ir3sweep.sh --tsv $(cat corpus.txt) > base.tsv`.
1. **Half precision reaches ir3.** For each shader, check whether its NIR has 16-bit ALU ops (`air2nir` dump), then
   cross that with `half_regs` in `base.tsv`. List shaders with `max_waves` < 16 and their `full_regs`/`half_regs`;
   rank them by how often they are drawn (`tools/agent/prof/drawcost.py`, or `mtl-keys.log` counts).
   Pass: every shader with 16-bit maths has `half_regs > 0`. Any that does not is widened somewhere in
   AIR -> NIR -> ir3; find where.
2. **What the preamble is worth.** Second sweep with `IR3_SHADER_DEBUG=nopreamble` (first confirm the variable reaches
   ir3 in the forked compiles: at least one shader's `instrs` must change), then
   `ir3sweep-diff.py base.tsv nopre.tsv` (instrs, alu, constlen). If ir3 hoists little from CA shaders, compare
   `ir3_nir_opt_preamble.c`'s cost model with Asahi's `agx_nir_opt_preamble.c` (above) on the shaders where hoisting
   fails, and write down why.
3. **Pushed constant ranges.** Count "pushed constant ranges" refusals in the sweep's `why` column and in klog
   (`pa klog` / netlog grep). List shaders whose `constlen` is within 10% of the stage limit (preamble storage and
   pushed UBO ranges share the const file). Pass: zero refusals.
4. **Framebuffer-fetch cost (phone).** From `mtl-keys.log`, take the pipelines that read `air.render_target`
   (GPU-14's Rive set plus any others). Measure their passes with `tools/agent/prof/perfrun.sh` / `drawcost.py` with
   `HM_GMEM` on and off (`state set ... --temp`, then `state revert`). Pass: framebuffer-fetch passes run in GMEM, or
   the per-draw cost is measured and a fix is scoped.
5. **Ballot narrowed to 32 bits.** Run `air2nir` over the corpus, collect the `air.simd_ballot` / vote / `simd_*`
   notes it emits, and read each calling function for `trunc i64 -> i32` of a ballot, `lane < 32`, or `1u << lane`
   patterns. Pass: none. A hit is fixed in the translation (never in the app) and recorded with `pa learn gpu`.
6. **No robustness overhead.** Check `compiler.cpp` and the ir3 options for robust/bounds-check settings
   (`robust_modes`, `robust_buffer_access*`). Pass: no bounds checks emitted for Metal buffers.

## Done when

Each of steps 1-6 has a checkpoint with its numbers (corpus size, shaders checked, failures) and a verdict: closed,
fixed on `task/GPU-17` (with `ir3sweep-diff.py` before/after and host tests green), or a follow-up task ID.

## Stop and report if

- `IR3_SHADER_DEBUG` does not reach the compiles (step 2 cannot be measured that way).
- A fix would touch ir3's register allocator or the preamble cost model beyond a small patch: scope it as its own task.
- Step 4 needs the owner's eyes (visual regressions under `HM_GMEM` changes).

## Result log

- 2026-12-06 GPU-17/antigravity [rtr-0004 (F989CF96)]: Complete audit across Steps 0–6 (outputs kept locally in `$P/research/gpu17/`, never committed to git; zero `phone/hmetal/` code changes needed).
  - **Step 0 (Corpus) — done**: Built `$P/research/gpu17/corpus.txt` from QuartzCore `default.metallib` + iOS 16.7 `apple-ref` shared-cache metallibs (`139` `.metallib` found -> `133` unique by sha256 -> `132` readable by `air2nir`, `16,719` modules -> `105` valid `MTLB` containers with entry points; `9` binary-only non-`MTLB` archives excluded). Baseline A620 (`0x06020000`) `ir3sweep` (`base.tsv`): **`10,282` shaders** (`1,056` vs, `1,736` fs, `7,490` cs): **`8,566` ok / `1,716` fail**, `3,324` spilling, `1,565` with `max_waves < 16`. QuartzCore `default.metallib`: `135/141` ok (`2` unspecialized uber fragment shaders require runtime function constants; `4` Apple4 imageblock tile shaders unused on Apple2/Apple3).
  - **Step 1 (Half precision reaches ir3) — CLOSED (pass, zero unintended widening)**:
    - *Important `ir3sweep` accounting finding*: on A620 (`v->mergedregs = true`), `ir3.c:99-105` folds `IR3_REG_HALF` into `v->info.max_reg` (`max >> 3`, two half-regs per full-reg slot), leaving `v->info.max_half_reg == -1` (`half_regs = 0` in `base.tsv` for all `8,566/8,566` shaders).
    - Direct AIR→NIR vs assembled ir3 ISA (`hr*`) audit across all `8,566` compiled shaders: **`3,269`** have 16-bit NIR ALU math; **`3,268/3,268` (`100.0%`)** with live 16-bit math reach ir3 in native `hr*` half-precision registers (`3,267` with `hr*` in instruction body + `1` lowering entirely to a `@tex(hr*.x)` sampler prefetch; the 1 remaining shader constant-folded its sole 16-bit undef/const op). QuartzCore: **`55/55` (`100%`)** reach ir3 as `hr*`, halving register footprint and doubling wave occupancy on half-precision vs float-precision pairs (e.g. `24->12` full regs / `4->8` waves; `16->8` / `6->12`; `12->6` / `8->16`).
    - Occupancy ranking (`max_waves < 16`): `1,565/8,566` (`18.3%`) corpus shaders (`19/135` in QuartzCore). Across `63` live `.hmt` UI traces (`3,754,514` FS draws), `94.6%` (`3,553,305` draws) are specialized main-compositor fragment variants; among unspecialized QuartzCore `max_waves < 16` shaders actually drawn in live UI, only `4` blur/downsample shaders appear (`27,880` draws @ `10` waves; `20,934` @ `12` waves; `14,408` @ `12` waves; `79` @ `8` waves).
    - Documented deliberate narrow/widen boundaries verified: `widenHalfVarying` (`compiler.cpp:855`, 32-bit VPC), `lowerHalfDerivative` (`compiler.cpp:978`, 32-bit `ddx`/`ddy`), and A620 (`a6xx_gen1`) lacking `storage_16bit` SSBO descriptors (`ir3_nir.c:987`).
  - **Step 2 (Preamble value) — CLOSED (pass, strong net win)**:
    - Verified `IR3_SHADER_DEBUG=nopreamble` reaches forked compiles (`44` QuartzCore shaders and `6,173` corpus shaders changed).
    - Full corpus (`8,565` ok in both): **`6,173/8,565` (`72.1%`)** changed; preamble reduced `instrs` on `5,246` vs increased on `464`, saving **`+142,894` ir3 instructions** (`+90,995` ALU) for `+30,120` constlen; improved `max_waves` on **`470`** shaders vs worse on **`29`**; reduced spills on **`97`** vs worse on **`1`**; prevented `1` compiler abort.
    - QuartzCore (`135` ok): **`55/135` (`40.7%`)** changed (`32` helped, `7` hurt), net **`+152` instrs** (`+116` ALU, `+220` constlen), `1` wave gain (`10->12`), `0` regressions.
    - Cost-model comparison vs Asahi (`ir3_nir_opt_preamble.c`): ir3 intentionally prices constant-offset `load_ubo` at `0` (Asahi `10`) because `ir3_nir_analyze_ubo_ranges` pushes constant UBOs via `CP_LOAD_STATE6` instead of the preamble — explaining why float QuartzCore blurs hoist nothing (weights already pushed) while half-precision blurs hoist all packed-half `cov.u32u16`/`cov.f16f32` unpacking out of the per-pixel loop. Other weights: `cat4=4` (Asahi `8`), `tex=8` (Asahi `20`), 16-bit preamble outputs widened to 32-bit in const file. Note: `compiler.cpp:3073` (`preferWithoutPreamble`) only retries on `pvtmemSize > 0`, leaving `29` non-spilling wave regressions (acceptable vs `470` wave wins; no rework warranted).
  - **Step 3 (Pushed constant ranges) — CLOSED (pass, zero refusals)**:
    - `"pushed constant ranges"` refusals: **`0/1,716`** corpus compile failures, **`0`** in live phone klog, **`0`** in `/var/local/hmetal/log/*.log`, **`0`** in host logs.
    - Stage `constlen` vs A620 limits (`ir3_compiler.c:22-34`: VS/FS `512`, CS `256`): VS (`558` ok, p50 `12`, p99 `44`, max `80`) -> **`0`** within 10%; FS (`1,453` ok, p50 `4`, p99 `48`, max `368`) -> **`0`** within 10%; CS (`6,555` ok, p50 `20`, p99 `68`, max `256`) -> **`1`** shader within 10% (watch-face companion bundle compute kernel at `256/256`, `wave=16`, compiles ok).
  - **Step 4 (Framebuffer-fetch cost on phone) — CLOSED (measured on A620; scoped follow-up candidate)**:
    - Corpus: `111` modules reference `air.render_target` (`107` `translate=ok`); live apps include Rive Metal PLS (`112+` integer+float fb-fetch pipelines in `Spotify`, 0 refusals post-GPU-14).
    - On-device A620 benchmark (`gpu17_fbb` in `/var/local/scratch` using MIT `tri_fb_fs` and `tri_fb_uint_fs`, verified `rtr-0004`, bit-exact `ok=1` on all modes, zero `backboardd` restart):
      - **Float fb-fetch (`BGRA8Unorm`, 1 attachment)**: SYSMEM (`HM_GMEM=0`) `360x640` `4/16/32` draws = `1.01/2.39/4.50 ms` (`141 us/draw` @ 32d); `1080x2340` = `7.73/26.75/52.14 ms` (marginal **`1.59 ms/draw`**, ~12.7 GB/s). `HM_GMEM=auto` and `auto,128` matched SYSMEM (`4.56–4.65 ms` / `51.73–52.58 ms` — auto-tuner measured GMEM slower and chose SYSMEM). Forced GMEM (`HM_GMEM=2,128`) was **1.76–2.20x slower** (`360x640`: `1.59–1.79/5.13–5.47/9.92–10.38 ms`; `1080x2340`: `12.97–13.35/46.76–46.81/91.61–91.86 ms`, marginal **`2.81 ms/draw`**) due to `FLUSH_PER_OVERLAP` per-tile serialization on A620's single CCU.
      - **Integer Rive PLS fb-fetch (`BGRA8Unorm` + `R32Uint`, 2 attachments)**: `gmemPlan` (`render.cpp:2888`) unconditionally refuses `f.element != kElemFloat`, keeping all modes (`HM_GMEM=0/auto/auto,128/2,128`) in SYSMEM: `360x640` `4/16/32` draws = `1.40–1.49/4.03–4.35/7.58–7.85 ms` (`~240 us/draw`); `1080x2340` = `15.47–16.25/55.66–56.70/109.3–114.0 ms` (marginal **`3.39 ms/draw`**, ~11.9 GB/s).
    - *Follow-up candidate (only if Rive/PLS app profiling shows sysmem fb-fetch bottlenecks)*: add integer-format GMEM support (`kElemUint`/`kElemSint` in `gmemPlan`) paired with `HM_GMEM_BINNING` + memoryless `DontCare` attachments for sparse vector PLS passes (do not force GMEM on overlapping full-screen float fb-fetch).
  - **Step 5 (Ballot narrowed to 32 bits) — CLOSED (pass on ballot narrowing; 32-lane SIMD-width caveat logged via `pa learn gpu`)**:
    - Audited all `16,719` modules (`132` metallibs) via `air2nir --report` + LLVM AIR (`--ll`) inspection: **`0`** callers of `air.simd_ballot`, `air.simd_all`, or `air.simd_any` (`1` caller of `air.quad_active_threads_mask`, already refused as unsupported intrinsic); **`0`** ballot-narrowing (`trunc i64 -> i32`, `1u << lane`) hits.
    - All **`388`** `translate=ok` non-helper SIMD callers are compute kernels (`0` VS/FS), so A620 lacking `a6xx_gen4` `has_getfiberid` (`ir3_nir.c:844`, `subgroup_size=1` in VS/FS) impacts `0` translated Apple graphics shaders.
    - *Adjacent finding*: a small number of non-UI Apple compute kernels hardcode Apple's 32-lane SIMD width without ballots (`2` kernels using 5-step `simd_shuffle_xor(1..16)` + `simd_is_first`, `2` checking `lane == 31`, `4` indexing `[32 x float]` shared arrays by `thread_index_in_simdgroup`), already flagged by `air_note` in `air_intrinsics.c`; A620 hardware minimum wave size is 64 lanes, so this cannot be fixed via a small `air_intrinsics.c` tweak. Recorded via `pa learn gpu`.
  - **Step 6 (No robustness overhead) — CLOSED (pass)**:
    - Audited `phone/hmetal/upstream/src/compiler.cpp`, `phone/hmetal/mesa/air/`, and Mesa 25.0.7 `src/freedreno/ir3/`: `ir3_shader_nir_options::robust_modes` is `0` everywhere (`compiler.cpp:1272`, zero-allocated `t.shader`/`v`), `nir_lower_robust_access` is never invoked, and `ir3_nir.c:383` runs `nir_opt_load_store_vectorize` with `robust_modes=0` (full vectorization, zero software bounds checks emitted for Metal buffers).
- 2026-12-06 15:16 GPU-17/antigravity [rtr-0007 (3B9F4BAA)]: merged: task/GPU-17 (18e95deb) into main; Steps 0-6 complete on A620 (10,282 shaders, 16,719 modules): half-reg 100% hr*, preamble +142,894 instrs, 0 pushed-const refusals, fb-fetch GMEM 1.76-2.20x slower measured on-device, 0 ballot callers, robust_modes=0; gpu learnings L14-L16 recorded
