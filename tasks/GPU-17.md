# GPU-17: Apple-GPU assumptions audit: half precision, preamble, pushed constants, framebuffer fetch, ballot width, robustness

| | |
|---|---|
| State | todo |
| Owner | unassigned |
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

