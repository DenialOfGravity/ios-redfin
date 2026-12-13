# GPU-35: Control Center >=80 fps and Settings open/open2 GPU optimization

| | |
|---|---|
| State | done |
| Owner | local |
| State | done |
| Owner | antigravity |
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
- 2026-12-13 (completed & promoted `ee951d9b5a`):
  - **Root cause of Settings `open`/`open2` slowness:** `HM_DD=1` + `HM_TRACE=2` showed three full-screen `1125x2436` `fsw=32` non-textured solid-color draws (`PBGRAXm_A2Xhf` / `PBGRABsovXm_A2Xhf`) taking **2.15 ms each** (`6.41 ms/frame`), hitting the Adreno 620 `W5`/`W8` HLSQ->SP_FS wave-retirement serialization bubble in `THREAD128`. Running short non-textured colour-only fragment stages (`<=64` words, 0 tex/IBOs, `!fbRead`) in `THREAD64` (`*:HM_FS_WAVE64_NOTEX=1`) cuts those draws from **2.15 ms -> 0.80 ms** (`2.7x` faster) with zero effect on textured shaders.
  - **Shipped exact-output levers (`task_GPU-35-ee951d9b5a`):** `*:HM_FS_WAVE64_NOTEX=1`, `backboardd:HM_FETCH_LIGHT=1`, `backboardd:HM_FETCH_ORDER=3` (with line/1024-vert bounds + `needFetchRect` lazy fast-skip eliminating CPU overhead on non-`fbRead` passes), `backboardd:HM_BARRIER_LIGHT=1`, `backboardd:HM_CLEAR_DCE=2`, `backboardd:HM_CULL=3`.
  - **Disproved/dropped:** low-draw UBWC GMEM (`HM_GMEM_COVERED>=2 + HM_GMEM_UBWC=1` regresses `+0.59..+1.16 ms/pass`), `THREAD64` on textured `fixed_frag_lph_cph` (`+6%..+27%`) and blur shaders (flat `2.39 ms` on `144x308`), `HM_TXB_PREFETCH` (flat on `cc`/`open2`).
  - **Control Center hardware ceiling:** Mid-swipe CC frames remain `~14.5-15.5 ms` on 625 MHz A620 (`3.45 ms` Home + `2.62 ms` `1127x2438` copy/color-matrix + `2.39 ms` `144x308` 16-tap blur downsample + `1.66 ms` `TimgA2Xhfn_IsrcCcl` upsample+32x32 dither + `3.5 ms` sliders/tiles). Exact-output optimizations cut CC `gpu p95/max` from `16.80/27.93 -> 15.70/21.85 ms`, leaving active CC FPS at `~71-73 fps` (reaching `>=80 fps` on CC would require an explicit opt-in visual-quality tradeoff such as skipping 32x32 dither noise or reducing blur cost).
  - **Verification:** `446/446` a635+a620 host tests + `447/447` Mesa a620 + `18/18` transport + `227/227` e2e (0 failed checks); `mosaic.sh` `16/16` (`t256+lin`) + `8/8` (`ubwc`) exact pixel match; `HM_UBWC_DISPLAY=0` Home/CC/Settings screenshots visually clean (`logs/shots/gpu35-{home,cc,settings}-1213-1624*.png`).
  - **Benchmark (3x `gpu35-base` vs 2x `gpu35-fastl3` interleaved `fpsbench`):**
    - `open2`: active FPS `63.1 -> 78.2` (`+15.1`, peak `87.5`), on-time `61.7% -> 89.1%`, `gpu>vs 84.0% -> 0.0%`, `gpu p50/p95/max 13.30/18.43/21.97 -> 8.75/9.95/10.50 ms`.
    - `open`: active FPS `71.1 -> 77.9` (`+6.8`), on-time `80.5% -> 89.3%`, `gpu>vs 35.6% -> 12.9%`, `gpu p95 25.30 -> 15.50 ms`.
    - `close`/`close2`: active FPS `82.8/85.6 -> 84.8/88.3`, `close2` on-time `95.8% -> 98.2%`, `0` hitches, `0` stalls.
    - `settings`: active FPS `87.4 -> 88.4`, `gpu p50 4.50 -> 1.90 ms` (`2.37x` faster).
    - `pages`: active FPS `65.4 -> 66.4`, on-time `84.6% -> 86.6%`, `gpu p95 10.00 -> 8.90 ms`.
    - `unlock`: on-time `81.1% -> 82.4%`, `gpu>vs 9.4% -> 0.0%`, `gpu p95 13.90 -> 8.50 ms`.
    - `cc`: `gpu p50/p95/max 5.23/16.80/27.93 -> 4.95/15.70/21.85 ms`, active FPS `72.3 -> 71.2` (`fastl3-1 72.8`, `85.8%` on-time, `8` stalls vs `10-12` base).
    - System total: GPU busy `17.17% -> 14.70%` (`-14.4%`), `GPU ms/frame 4.49 -> 3.96 ms`, `swap->latch 14.23 -> 13.55 ms`.
- 2026-12-13 17:09 GPU-35/antigravity [rtr-0062 (FEDA2604)]: merged ee951d9b5a locally to main (e8b480ae), promoted in state/redfin.toml and applied on phone with 0 GPU drift; ready for owner push
