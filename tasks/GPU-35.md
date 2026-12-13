# GPU-35: Control Center >=80 fps and Settings open/open2 GPU optimization

| | |
|---|---|
| State | doing |
| Owner | local |
| Branch | `task/GPU-35` (worktree `~/wt/GPU-35`) |
| Priority | tier 2 of 4 |
| Value / complexity | 5/5 (push Control Center active-motion FPS from ~70 fps toward >=80 fps and cut Settings `open`/`open2` GPU overrun from 12.9-16.9 ms toward the 11.1 ms 90 Hz budget) / 4/5 |
| Phone use | heavy (`HM_TRACE=2` per-draw GPU timing, shader ir3 inspection, `mosaic.sh`, `HM_UBWC_DISPLAY=0` visual checks, interleaved `ABBA` `fpsbench`) |
| Owner needed | no |
| Depends on | GPU-34 (`3733e5b0`) |
| Related | GPU-34, GPU-33, GPU-31, GPU-30, GPU-28 |
| Learnings | `gpu`, `hmetal`, `fpsbench`, `gmem`, `cull` |
| Visual check | yes (any shader, blur, culling, or render-path change must be verified with `HM_UBWC_DISPLAY=0` screenshots on Home, CC, and Settings) |
| Kernel changes | none expected unless DT OPP or scanout-gate analysis proves a safe kernel lever |

## Problem

On current `main` (`3733e5b0`, 90 Hz panel = `11.11 ms` vsync):
- **Control Center (`cc`):** `69.5–70.0 fps` active (`59.5 fps` mid-swipe, `84.9%` on-time, `19.1% gpu>vs`, `gpu p50 9.1 ms` / `p90 17.8 ms` during active pull, `~256` draws/frame).
- **Settings `open2` (warm zoom-blur):** `67.2 fps` in-motion / `62.0 fps` full (`83.7% gpu>vs`, `gpu p50 13.3 ms` / `p95 20.5 ms`), driven by three `1125x2436` passes (`4.37 + 2.56 + 3.19 = 10.12 ms`) + blur pyramid (`1.43 ms`).
- **Settings `open` (cold launch):** `53.6 fps` in-motion / `67.9 fps` full (`gpu p50 16.9 ms` + initial `sb_r 63 ms` spawn).

## Goal

Profile the exact per-draw GPU costs and compiled `ir3` shaders inside Control Center and Settings `open`/`open2` via `HM_TRACE=2`, identify the highest-ROI GPU/shader/culling/encode wins, implement and verify them (`444+18+226` A620 tests, `mosaic.sh 16/16`, `HM_UBWC_DISPLAY=0` visual checks, interleaved `ABBA` `fpsbench`), targeting **>=80 fps active CC movement** and a measurable speedup in **`open`/`open2`**.

## Steps

1. Capture `HM_TRACE=2` per-draw GPU timestamps on Control Center pull/dismiss and Settings `open`/`open2`, and inspect the top shaders' `ir3` disassembly, register counts, wave sizes, spills, and draw/cull patterns.
2. Check hardware/compiler/culling levers:
   - Top shaders in `1125x2436` (`fixed_frag_lph_cpf` / `single_pass_blur_3` / backdrop composite) and blur pyramid (`downsample_8`, `downsample_4`, `narrow_blur_*`) — check `ir3` scheduling, wave size, precision, preamble, UBO/sampler fetch batching, and `HM_CULL`/`HM_DEADFILL` coverage.
   - Check why CC swipe-start hits `gate = 16.9 ms` and whether `deferEncode` / `RegShadow` / `blur` optimizations stack.
3. Implement and A/B test each promising lever on the phone; keep only verified wins that pass pixel-exact (`mosaic.sh`) and visual (`HM_UBWC_DISPLAY=0`) checks.
4. Run final interleaved `ABBA` `fpsbench`, promote winners in `state/redfin.toml`, merge locally into `main` (never push), record learnings, and checkpoint `done`.

## Done when

- Exact per-draw GPU & `ir3` shader profile of CC and `open2` recorded.
- Verified optimizations improve CC active FPS (targeting >=80 fps) and/or `open`/`open2` GPU time & pacing in interleaved `ABBA` `fpsbench`, with zero visual regressions and clean `main` merge.

## Result log

- 2026-12-13 (created from user request to push CC >=80 fps and optimize app opening).
- 2026-12-13 13:40 local [rtr-0062 (FEDA2604)]: Started GPU-35 (worktree ~/wt/GPU-35 on task/GPU-35). Learnings read: gpu (L21-L33), hmetal (L1-L7), fpsbench (L1-L3), gmem (L1-L4), cull (L1). Confirmed redfin A620 DT max OPP is 625 MHz NOM (already active). Next: capture HM_TRACE=2 per-draw GPU timing and ir3 shader breakdown on CC and Settings open2.
