# DSP-01: Display-plane composition: CoreAnimation's 2-layer swaps on MDP pipes (Source Split + MDP SMMU)

| | |
|---|---|
| State | done |
| Owner | DSP-01/gemini |
| Branch | `task/DSP-01` (worktree `~/wt/DSP-01`) |
| Priority | tier 2 of 4 |
| Value / complexity | 4/5 (zero-copy Photos/Camera/Video 2-layer scanout + MDP SMMU) / 4/5 |
| Phone use | heavy (display engine work, SMMU bank 2, scanout tests, visual diff) |
| Owner needed | no |
| Depends on | nothing |
| Related | GPU-03 (carries the home-screen wallpaper stack), GPU-01 (profile), MED-03 (Venus SMMU pattern) |
| Kernel changes | yes: `xnu/src` (`iokit/Kernel/arm/SweetFramebuffer.cpp`, `bsd/dev/sweet_vmmu.c`, `bsd/dev/sweet_gpu.c`), on `task/DSP-01` |

## Problem

CoreAnimation (QuartzCore 16.7) sends 2-layer swaps for detached `IOSurface` content (e.g. Photos' All Photos: `l0` = `1125x2436` linear BGRA photo grid in scattered >4 GB XNU RAM, `l1` = `1125x2436` UBWC BGRA backboardd UI with transparent holes). Today those frames drop out of direct scanout (`nonslot`) and fall back to `sweet_gpu_present_layers` (`kern.sweet_present_layers=7`), costing **3.3-3.5 ms GPU time per frame** on every Photos frame.

## Feasibility Gate Verdicts (2026-12-01)

### Gate 1 (SM7250 MDP Hardware): **PASS via Option (c) — Source Split + MDP SMMU Bank-2 Stage-1**

Verified from `lito-sde.dtsi`, `dsi-panel-s6e3hc2-dsc-1080p-cmd.dtsi`, Qualcomm SDE (`sde_crtc.c`, `sde_hw_lm.c`, `sde_hw_ctl.c`, `sde_hw_sspp.c`, `sde_plane.c`, `sde_rm.c`), and live phone dumps (`rsys02`: `p mdp dump`, `p mdp smmu`, `pmem r 0x0af020c8 2`):

- **Pipe & LM topology:** SM7250 has 2 VIG pipes (`VIG0` `+0x5000`, `VIG1` `+0x7000`, QSEED3LITE max scaled linewidth **2560 px**) and 3 DMA pipes (`DMA0-2`, no scaler). `LM0`/`LM1` (540x2340 each, 9 blend stages) are **already paired in Source Split mode by ABL** (`lm1 +0x00 = 0x80000000`, `SPLIT_LEFT_RIGHT`).
- **Source Split frees `VIG1`:** A single VIG pipe (`SRC_SIZE = 1125x2436 <= 2560`, `OUT_SIZE = 1080x2340`, `OUT_XY = 0,0`) staged in both `CTL_LAYER(LM0)` and `CTL_LAYER(LM1)` automatically feeds columns `0..539` to `LM0` and `540..1079` to `LM1` on ABL's unchanged `2 LM / 2 DSC` topology (zero DSC/PP/panel timing changes). Thus **`VIG0` = layer 0 (full-screen scaled)** and **`VIG1` = layer 1 (full-screen scaled + alpha + premultiplied source-over `LM_BLEND1_OP = 0x600`, `CONST_ALPHA = 0xff0000`)**.
- **MDP clock headroom:** Live `disp_cc_mdss_mdp_clk_src` (`0x0af020cc`) = `0x00100105` (`DISP_CC_PLL0 / 3` = **345 MHz**, `PLL0 L=0x35`), well above the ~250-270 MHz needed for a single VIG pipe at `1125x2436 -> 1080x2340 @ 90 Hz`.
- **Bandwidth:** Two full-screen 90 Hz layers = ~1.90 GB/s linear (~1.0-1.2 GB/s with UBWC on `l1`) vs 8.6 GB/s chip max (5.8 GB/s with camera concurrency, 4.7 GB/s per pipe).
- **MDP SMMU Bank-2 Stage-1 (eliminates the 4 GB / contiguous-slot wall):** Live `p mdp smmu` shows `SMR3 0x84020b40 (0xb40/0x402) -> S2CR 0x2 (bank 2)`, `CBA2R = 0x1` (AArch64), `CBAR = 0x1f000`, `SCTLR = 0xe0 (M = 0)`. Because `SSPP_SRC0_ADDR` is 32-bit and XNU RAM starts at 4 GB, non-backboardd surfaces (`l0` in Photos/Camera/Video) are invisible to MDP while `M = 0`. Following the proven `sweet_vmmu.c` (MED-03) pattern on `apps_smmu` (`0x15000000`), bank 2 enables stage-1 translation (`M = 1`) with 2 MB identity blocks over `0x80000000..0xffffffff` (keeping live splash/panel/GPU-pool addresses valid) plus a 16-slot × 16 MB cached 4 KB page-table range (`0x10000000..0x1fffffff`) to map arbitrary scattered >4 GB IOSurfaces zero-copy.
- **Closed / rejected Gate 1 routes:**
  - *DMA prescale workaround (Options a/b):* unnecessary with Source Split; rejected.
  - *1-LM / 1-DSC topology:* unnecessary and touches DSC/panel timing; rejected.
  - *Destination Scaler (`DS0/1`):* hardware is upscale-only (`lm_width <= hdisplay`, `lm_height <= vdisplay`); unusable for downscaling.
  - *Multirect (`smart_dma_v2p5`):* bypasses the scaler (`sde_plane.c`); cannot scale.

### Gate 2 (QuartzCore 16.7 / IOMFB): **FAIL for home-screen wallpaper; PASS for existing 2-layer swaps**

Disassembled from `PF/apple-ref/16.7/ipsw/extract/QuartzCore` (iOS 16.7.16, 20H392):

- **Home-screen wallpaper detachment is impossible without modifying Apple binaries (route closed -> `GPU-03`):**
  1. `CA::OGL::detach_contents` (`0x1883df32c`) has a **single** call site in QuartzCore: `CA::OGL::render_contents_background` (`0x1882ef868`), gated on leaf `contents` type `0x35` (`CA::Render::Surface` / IOSurface) at `0x1882ef178`. CoreAnimation never detaches a multi-layer subtree (`CollectionsPoster` is ~14 draws: 4 fills + Head/Body.HEIC + shadows).
  2. `detach_string_coreanimation` (`0x1d5b37c80`) code `[20] kCADetachReasonCodeUnderBackdrop` blocks detaching any surface underneath a `CABackdropLayer` (Dock, folders, widgets, Spotlight, CC blurs), and code `[22]` (`clear_above_and_black_below`) requires transparent-only pixels above and black/nothing below.
  3. `CA::WindowServer::IOMFBDisplay::detach_layer` (`0x18830efd0`) stores a single detached layer pointer (`[this + 0x4a8]`), supporting at most 2 active hardware layers (`l0` detached IOSurface + `l1` backboardd UI).
  - **Decision (owner-approved 2026-12-01):** Fail Gate 2 for the wallpaper, close the wallpaper route here, and let **`GPU-03`** carry the wallpaper stack in HakiosMetal.
- **Existing CA 2-layer swaps (live baseline on `rsys02`):**
  - Photos (All Photos): `l0` = `1125x2436` linear BGRA (`slot 0`, scattered >4 GB), `l1` = `1125x2436` UBWC BGRA (`slot 2/4`, backboardd), `mask 0x7 / 0x3` -> `sweet_gpu_present_layers` (`164 frames, gpu 3501 us/fr`).
  - Camera steady viewfinder & Home screen: 1-layer direct scanout (transitions briefly emit 2-layer swaps).

## Goal

1. Enable **MDP SMMU Bank-2 stage-1** (`sweet_mdpmmu`) so the display engine can fetch arbitrary scattered >4 GB IOSurfaces zero-copy (and keep identity access to `0x80000000..0xffffffff`).
2. Scan out CoreAnimation's 2-layer swaps directly on the display engine using **Source Split (`VIG0` = `l0`, `VIG1` = `l1`)**, eliminating `sweet_gpu_present_layers` GPU composite time (3.3-3.5 ms/frame in Photos) with zero visual difference.

## Steps

1. **MDP SMMU Bank-2 stage-1 (`bsd/dev/sweet_vmmu.c`):** 2 MB identity window `0x80000000..0xffffffff` + 16×16 MB LRU-cached 4 KB IOSurface IOVA slots (`0x10000000..0x1fffffff`), clean enable/disable (`p mdp mmu 0|1|status`), fault logging (`FSR/FAR/FSYNR0`).
2. **Source Split + 2-layer MDP scanout (`iokit/Kernel/arm/SweetFramebuffer.cpp`):**
   - `p mdp ssplit [SECS]` poke to validate single-pipe `VIG0` spanning `LM0 + LM1` at 90 Hz.
   - `kern.sweet_mdp_layers` sysctl (default 0 until verified, then default 1): 2-layer direct scanout (`VIG0` = `l0` at `STAGE_0` opaque over black border, `VIG1` = `l1` at `STAGE_1` premultiplied source-over `LM_BLEND1_OP = 0x600`, per-pipe linear/UBWC format + QSEED3LITE scaling + alpha scaling, full-panel or clipped rects, surface retention + SMMU slot refcounting until post-latch, clean fallback to `sweet_gpu_present_layers` for unsupported formats or >2 layers).
3. **Live verification on phone:** Test `p mdp ssplit`, `p mdp mmu 1`, and `kern.sweet_mdp_layers=1` across Photos (All Photos scrolling + single photo), Camera, Home, App Switcher, display sleep/wake; compare visuals against `kern.sweet_mdp_layers=0` (`pa shot` / `mdp-layers.py`) and measure GPU composite time removed.
4. **Default on, smoke test (10 min, 0 panics, 0 new CRASH lines), update docs, merge `task/DSP-01` into `main`.**

## Done when

- Both gates answered with evidence (done above).
- MDP SMMU bank-2 stage-1 enabled with 0 faults (`FSR == 0`).
- CoreAnimation's 2-layer swaps (Photos, transitions, etc.) scanned out directly on `VIG0` + `VIG1` via Source Split with no visual difference vs GPU composite, GPU present-composite time (`sweet_gpu_present_layers`) eliminated, smoke test passed, `kern.sweet_mdp_layers` default on, merged into `main`.

## Result log

- 2026-12-01 (DSP-01/gemini): Gate 1 PASS (Source Split + MDP SMMU bank 2; `MDP_CLK` verified 345 MHz live; `lm1` `SPLIT_LEFT_RIGHT` already on), Gate 2 FAIL for wallpaper (QuartzCore 16.7 disassembly; `GPU-03` carries wallpaper) / PASS for existing 2-layer swaps (Photos baseline: 3.3-3.5 ms GPU composite/fr). Owner approved implementing Source Split + MDP SMMU + 2-layer MDP scanout and closing wallpaper / DMA-prescale / 1-LM routes.
- 2026-12-01 (DSP-01/gemini): Implemented MDP SMMU Bank-2 stage-1 (`sweet_mdpmmu_*` in `xnu/src/bsd/dev/sweet_vmmu.c`: 2 MB identity blocks over `0x80000000..0xffffffff` + 16×16 MB LRU-cached 4 KB IOSurface slots at `0x10000000..0x1fffffff`) and 2-layer Source Split MDP scanout (`kern.sweet_mdp_layers` in `SweetFramebuffer.cpp` / `sweet_gpu.c`).
- 2026-12-01 (DSP-01/gemini): Verified progressively on RAM-booted `rdsp01a` (`kern.uuid 741B71C5-BF35-366C-A2BE-66916383C207`):
  - `p mdp ssplit`: single `VIG0` scaled UBWC `1125x2436 -> 1080x2340` across `LM0 + LM1` (`CTL0 0x1000002/0x1000002`, `flush 0x200c1` latched in 8.3 ms, clean restore in 2.3 ms).
  - `p mdp mmu 1`: CB2 stage-1 enabled live (`SCTLR 0xe0 -> 0x127`), 0 faults, 98.9% slot hit rate (`hits 655, misses 7, evicts 0`), cleanly reaps to `0/16` slots on display sleep.
  - Photos All Photos A/B on `rdsp01a`: GPU composite (`kern.sweet_mdp_layers=0`) = `3,638-3,667 us/fr` GPU composite, `p50 12.5 ms / p95 16.2 ms`, `buf3 107` -> MDP 2-layer (`kern.sweet_mdp_layers=1`) = **`0 us` GPU composite (`composited 0`)**, **locked 90 Hz (`p50 11.1 ms / p95 11.5 ms`, 151/157 1-vsync latches, `jitter 752 us`)**, `fail 0`, `0` UBWC errors, `pa shot` confirmed `vig0` stage-1 linear opaque + `vig1` stage-2 UBWC premultiplied source-over.
- 2026-12-01 (DSP-01/gemini): Fixed per-flip MDSS UBWC setup log spam via per-pipe `pipe_ubwc[2]` tracking, defaulted `kern.sweet_mdp_layers = 1`, RAM-booted `rdsp01b` (`kern.uuid 0944DF45-DAEC-3CE0-B582-E5E38424D443`, `metal: all on hm`), and passed >11 min smoke test (`688 s` uptime, 0 panics, 0 new app/display crashes, 623 two-layer MDP frames `fail 0`, SMMU CB2 `hits 618 misses 6 evicts 0 faults 0`, display/touch/Photos/Camera/Home/sleep-wake/Wi-Fi/cellular verified). Merged `task/DSP-01` into `main`.
- 2026-12-01 18:38 mcp [rdsp01a (0944DF45)]: merged: task/DSP-01 into main (5c3586f1, merge 21dee3e9). MDP SMMU CB2 stage-1 + 2-layer Source Split MDP scanout (kern.sweet_mdp_layers=1 default); Photos GPU composite 3.65 ms/fr -> 0 us (locked 90 Hz), 0 SMMU faults, >11 min rdsp01b smoke test passed. Wallpaper route closed (-> GPU-03).
