# GPU-14: Integer framebuffer fetch (Spotify/Rive PLS), optional unbound buffer tolerance (`HM_ZERO_UNBOUND`), and A620 `W5`/`W8` colour-shader root cause

| | |
|---|---|
| State | done |
| Owner | antigravity |
| Branch | `task/GPU-14` (merged to local `main`) |
| Priority | tier 3 of 4 |
| Value / complexity | 4/5 / 3/5 |
| Phone use | medium |
| Owner needed | no (remaining `GPU-03` `HM_PREFIX_CACHE` owner decision moved to `tasks/GPU-15.md`) |
| Depends on | GPU-13 |
| Related | GPU-03, GPU-04, GPU-05, GPU-13, GPU-15 |
| Kernel changes | none |

## Summary of Work Completed

### 1. Integer `air.render_target` framebuffer fetch (`Spotify` / `RiveRuntime.framework` Metal PLS)
- **Root cause**: `Spotify.app/Frameworks/RiveRuntime.framework` compiles Metal Pixel Local Storage (PLS) fragment pipelines (`EC + HB`) that read `uint [[color(1..3)]]` (`R32Uint`, format `53`) alongside `half4 [[color(0)]]` (`BGRA8Unorm`/`RGBA8Unorm`). `air_to_nir.c` previously refused all non-float `air.render_target` inputs, and Mesa's `nir_lower_fb_read` hardcodes `tex->dest_type = nir_type_float32`.
- **Fix**:
  - `phone/hmetal/mesa/air/air_to_nir.c`: allow `AIR_TYPE_INT` (`8`/`16`/`32`-bit: `uint`/`int`/`ushort`/`short`/`uchar`/`char` and vectors) alongside float (`16`/`32`-bit) for `air.render_target` inputs, setting `nir_load_output` `.dest_type` to `nir_type_uint32` (`tn[0] == 'u'`), `nir_type_int32`, or `nir_type_float32` and narrowing 16-/8-bit integer results with `nir_u2u16`/`nir_i2i16`/`nir_u2u8`/`nir_i2i8`.
  - `phone/hmetal/upstream/src/compiler.cpp`: record each render target's `dest_type` in `lowerFbRead` before `nir_lower_fb_read` runs, preserve it on the lowered 2D `nir_texop_txf` instruction, track `Translation::fbElems[slot]`, and store `kt.element = t.fbElems[i]` (zero change to `struct Stage` or cache format; all 59 committed float fixtures stay bit-for-bit identical).
  - Added hand-written MIT test kernel `phone/hmetal/upstream/tools/kernels/tri_fb_uint_fs.ll` and `TEST(compiler_int_fbfetch)` in `compiler_test.cpp` verifying `fbTarget == 2`, `element == kElemUint`, and `(u32)` `isam` emission.
- **Verification on phone (`Spotify` live launch)**:
  - `air.render_target input of type uint` refusals: **`128+ -> 0`** (**0** total refused lines across the entire launch).
  - **`112` Rive PLS `EC+HB` pipelines** compiled and linked `ok` for pixel formats `70` and `80`.

### 2. Optional unbound buffer tolerance (`HM_ZERO_UNBOUND`, `Measure` / `SceneKit` & `mediaanalysisd-service` / `CoreML`)
- **Root cause**: `SceneKit`'s `commonprofile_vert`/`commonprofile_frag` (e.g. `Measure`, 14–38 refusals) and `CoreML`'s `cnnConvArray_8xIn_8xOut_1_1` (`mediaanalysisd-service`, 80 refusals) declare optional constant/device buffer bindings that are dynamically guarded and left unbound when unused.
- **Fix**:
  - Added `HM_ZERO_UNBOUND` (default `0` in core C++ so all upstream core tests remain strict; enabled globally on-device via `*:HM_ZERO_UNBOUND=1` in `/var/local/hmetal/env`).
  - `phone/hmetal/upstream/src/render.cpp`: under `HM_ZERO_UNBOUND=1`, unbound pushed constant ranges push zero words (logged once via `zero-unbound:`), unbound highest UBO emits `{0, 0}`, and unbound highest SSBO emits Turnip's all-zero null descriptor. Vertex attribute buffers remain strictly refused.
  - `phone/hmetal/upstream/src/compute.cpp`: under `HM_ZERO_UNBOUND=1`, unbound highest UBO emits `{0, 0}`, unbound AIR compute SSBOs bind the table's zeroed mapped scratch hole (`bufferIbo(table + kTableHoleAt, 1)`), and unbound pushed constant ranges push zero words.
  - Added `TEST(c_api_zero_unbound)` in `c_api_test.cpp` verifying strict refusal by default and clean completion for both render and compute under `HM_ZERO_UNBOUND=1`.
- **Verification on phone (`Measure` live launch)**:
  - `no buffer bound at index` refusals: **`14–38 -> 0`** (`12` `zero-unbound` notices across `commonprofile_vert` buffers 1/3 and `commonprofile_frag` buffer 0).
  - `supportsSampleCount:` refusals: **`0`** (from GPU-13).
  - Residual non-buffer observation noted in `Measure.log` (9 lines): `a pass that only clears: depth store action 2: DontCare (0) and Store (1) are served` (`MTLStoreActionMultisampleResolve` on a depth-only clear pass) — tracked in `tasks/GPU-15.md`.

### 3. Root-cause of `GPU-04`/`GPU-05` colour-only shader (`W5`/`W8`) slowness on A620
- **Hardware counter proof** (`hmbench` + `perfrun.sh` on A620, `HM_GMEM=0`, all at identical 275 MHz screen-off clock, `197.8 k` 2X-waves per window; all `W5`/`W8`/`W9`/`W10`/`W12` already run `THREAD128`, confirming `ir3_should_double_threadsize` is NOT selecting `THREAD64`):
  - **`W10`/`W12` (textured opaque, `tri_tex_fs` / `tri_texb_fs`)**: `6.39–6.40 ms` (`30.4` GPU cyc/wave), **`13.2–13.6` concurrent waves** (`SP_WAVE_CONTEXTS / SP_WAVE_CONTEXT_CYCLES`), `HLSQ_STALL_CYCLES_SP_FS_STAGE = 7.4 k` (`0.2%`), `SP_STARVE_CYCLES_HLSQ = 136 k` (`2%`), `16.0` GPU cyc/wave SP = **8 px/cycle (A620 peak rate)**.
  - **`W5` (vertex-colour opaque, `tri_color_fs`, 2 instrs) & `W8` (constant-colour opaque, `tri_cflat_fs`, 5 instrs)**: `20.04 ms` (`83.4` cyc/wave) and `15.10 ms` (`62.6` cyc/wave), **`1.04` / `1.57` concurrent waves**, `SP_FS_STAGE_WAVE_CYCLES = 0`, **`HLSQ_STALL_CYCLES_SP_FS_STAGE = 75–82%` of `HLSQ_BUSY`**, **`SP_STARVE_CYCLES_HLSQ = 100.0%` of `SP_BUSY`**.
  - **Smoking gun (`W8` vs `W9`)**: `W8` (opaque) and `W9` (blended) use the **exact same `tri_cflat_fs` shader, vertices, constants, `SP_FS_CTRL_REG0`, `HLSQ`, and `VPC` state** — only `SP_BLEND_CNTL`/`RB_BLEND_CNTL`/`RB_MRT_CONTROL` differ — yet **enabling blending makes it 1.65× faster (`15.10 -> 9.13 ms`, `12.4M -> 9.1M` cycles)** because RB backpressure (`SP_STALL_CYCLES_RB: 0 -> 2,137 k`) lifts concurrency from **`1.57` to `8.77` waves** and cuts `HLSQ_STALL_CYCLES_SP_FS_STAGE` by 43% and `SP_STARVE_CYCLES_HLSQ` by 69%.
  - **Conclusion**: All A620 registers in `a6xx.hpp` / `render.cpp` match Mesa 25.0.7 Turnip/Freedreno bit-for-bit (`GPUId(620)`). The `W5`/`W8` slowdown is an **Adreno 620 (`a6xx_gen1`) HLSQ→SP_FS wave-retirement serialization bubble** on ultra-short non-textured opaque shaders; any texture op (`W10`/`W12`) or RB blend (`W9`) breaks it, and `HM_FILL2D` (`CP_BLIT`) already exists for opaque constant fills. Closes the `GPU-04`/`GPU-05` open question with no driver hack needed.

## Verification
- **Build & Host Tests** (`hmesa` `9285f666` + `hmetal-mesa` `e8ad0d55c3`):
  - `gen-fixtures`: `59/59` a620 & a635 fixtures identical, `0` refused.
  - `a635`: `412/412` unit, `16/16` transport, `216/216` e2e (`0` failed).
  - `a620`: `412/412` unit, `16/16` transport, `216/216` e2e (`0` failed).
- **Deployed on phone** (`state apply`, `HakiosMetal.bundle` `e8ad0d55c3`, sha `7174ee09592c6e29`, `*:HM_ZERO_UNBOUND=1` in `/var/local/hmetal/env`):
  - `mosaic.sh`: `PASS [HM_ZERO_UNBOUND=1] 16/16 cells exact pixel match vs baseline`.
  - `backboardd` prewarm: `6,858 manifests, 5,444 present, 1,414 made, 0 failed, 0 unreadable`.
  - `Spotify`: `0` `air.render_target` refusals, `0` total refusals, `112` Rive PLS `EC+HB` pipelines `ok`.
  - `Measure`: `0` unbound-buffer refusals (`12` `zero-unbound` notices), `0` `supportsSampleCount:` refusals.
  - `fpsbench gpu14-warm` (3×, post-prewarm): `fps pages 38.7`, `fps cc 38.6`, `GPU ms/frame 5.30 ms`, `swap->latch p50 14.46 ms`, `settings 97.8%` (`gpu p50/p95 4.4/4.8 ms`, matching `gpu13`), `pages gpu p50 4.6 ms` (matching `gpu12-slumber`/`gpu13`), `cc gpu p95 17.9 ms` (matching `gpu12-slumber`/`gpu13`). Zero GPU-14 code executes in `backboardd` (`0` `zero-unbound` hits).
  - Smoke: `metal: all on hm`, `0` `cs_invalid_page`, `0` panics, `nettest` HTTPS `200`, `0` GPU state drift.

## Open Follow-ups
- Moved the owner decision on `GPU-03` `HM_PREFIX_CACHE` (plus the small `Measure` depth clear `storeAction=2` observation) to `tasks/GPU-15.md`.

## Result log
- 2026-12-05 GPU-14/antigravity [rtel12d (8B44402C)]: Done. `task/GPU-14` (`e8ad0d55c3`, `HakiosMetal.bundle` sha `7174ee09592c6e29`, `*:HM_ZERO_UNBOUND=1`): integer `air.render_target` fb-fetch (`Spotify` Rive PLS `128+ -> 0` refusals, `112` `EC+HB` pipelines `ok`), `HM_ZERO_UNBOUND` (`Measure` `14–38 -> 0` unbound-buffer refusals), A620 `W5`/`W8` root-caused via `perfrun.sh` hardware counters (HLSQ→SP_FS wave-launch serialization bubble, `1.04–1.57` waves vs `8.77` blended `W9` / `13.6` textured `W12`). Host `412/412+16/16+216/216` A635/A620, `mosaic 16/16`, `prewarm 6858/0 failed`, `fpsbench gpu14-warm` verified. Owner decision on `GPU-03` `HM_PREFIX_CACHE` filed in `tasks/GPU-15.md`.
- 2026-12-05 11:35 GPU-14/owner [rtel12d (8B44402C)]: merged (790d79af): HakiosMetal.bundle e8ad0d55c3 (sha 7174ee09592c6e29) + *:HM_ZERO_UNBOUND=1; integer fb-fetch (Spotify Rive PLS 128+->0 refusals, 112 EC+HB ok), HM_ZERO_UNBOUND (Measure 14-38->0), A620 W5/W8 root-caused (HLSQ->SP_FS wave-serialization); host 412/412+16/16+216/216 A635/A620, mosaic 16/16, prewarm 6858/0 failed; GPU-03 HM_PREFIX_CACHE owner decision -> GPU-15
