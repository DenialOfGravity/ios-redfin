# DSP-10: End-to-end 10-bit video and display: SweetVenus HEVC Main10 decode and S6E3HC2 10-bpc DSC

| | |
|---|---|
| State | done |
| Owner | DSP-10/antigravity |
| Branch | `task/DSP-10` (worktree `~/wt/DSP-10`) |
| Priority | tier 3 of 4 |
| Category | Display / Media / Kernel |
| Value / complexity | 4/5 (end-to-end 10-bit HEVC Main10 hardware decode into VIG0 P010 HDR scanout + audit/bring-up of true 10-bpc DSC panel output) / 4/5 |
| Phone use | heavy (RAM boots, live Venus Main10 decode tests, `vtdecode` / `avplay` / VideoToolbox 10-bit tests, DPU/DSI DSC register checks) |
| Owner needed | light (optional visual check of 10-bit gradient / HDR video banding & highlights) |
| Depends on | DSP-09 (merged `0ddcacd4`, `rdsp09a`) |
| Related | DSP-09, MED-03, KMV-01, GPU-08 |
| Kernel changes | commits on `task/DSP-10` in `xnu/src` (`sweet_venus.c`, `SweetFramebuffer.cpp`, and `vtvenus` userland plug-in if needed) |

## Problem

`DSP-09` wired SM7250 DPU `VIG0` to scan out 10-bit P010 (`'x420'`/`'xf20'`) surfaces with ITU-R BT.2020 `CSC_10BIT` and `SweetSurface` CICP/EDR metadata (`ColorPrimaries`, `TransferFunction`, `EDRFactor`), completing the display-plane half of 10-bit HDR video. Two halves remain to make the pipeline true 10-bit end-to-end:

1. **Part A — `SweetVenus` + `vtvenus` 10-bit HEVC Main10 hardware decode:**
   - `xnu/src/bsd/dev/sweet_venus.c` currently only configures 8-bit `SV_CF_NV12_UBWC` / `SV_CF_NV12` and refuses HEVC Main10 / 10-bit output (`BIT_DEPTH_10` / `HFI_COLOR_FORMAT_YUV420_TP10_UBWC` / `P010` linear or `TP10` -> `P010` conversion).
   - `vtvenus.dylib` (`ExampleIPB.videodecoder`) also needs to advertise / accept 10-bit HEVC Main10 (`'x420'`/`'xf20'` `kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange` / `FullRange`, `kVTDecompressionPropertyKey_PixelBufferPoolIsShared`, CICP BT.2020 / PQ / HLG attachments) so iOS `VideoToolbox` / `AVFoundation` / Photos / Safari can hand decoded 10-bit frames straight to `VIG0` (or `VIG0` `TP10_UBWC` direct scanout if `VIG0` supports `TP10` UBWC!).
   - Also check whether SM7250 DPU 6.2 `VIG0` supports direct `TP10_UBWC` (`P010_UBWC` / `TP10`) scanout — zero-copy from Venus directly to `VIG0` without CPU/GPU detiling if `IOSurface` / `QuartzCore` / `VideoToolbox` allows it, or linear P010 (`HFI_COLOR_FORMAT_P010` if SM7250 Venus 5.44 supports linear P010 output directly, or fast `TP10_UBWC -> P010` / Venus OPB split-mode linear P010 output!).
2. **Part B — `S6E3HC2` panel & SM7250 DPU 10-bpc DSC audit and bring-up (if hardware supports it):**
   - ABL currently initializes the `S6E3HC2` command-mode OLED panel and DPU `DSC0`/`DSC1` (`0x0ae81004 = 0x002880ca`) at **8 bpc / 8.0 bpp** DSC 1.1.
   - Audit the Pixel 5 Android device tree (`redfin` `dsi-panel-s6e3hc2` / Linux `msm` / `qcom,mdss-dsi-*`) and live DSI/DSC registers to determine whether the `S6E3HC2` panel actually supports 10-bpc DSC (`PPS` `bits_per_component = 10`) or 10-bit DSI input, and whether switching `DSC0`/`DSC1` + sending updated `PPS` / DSI commands live (or via panel init) works cleanly without blanking/tearing/corruption.
   - If the `S6E3HC2` panel only accepts 8-bpc DSC (or requires a full panel reset/mode sequence unsafe without full DSI PHY re-init), document the exact hardware/panel evidence and check whether DPU 6.2 `PP_DITHER` (`10-bit -> 8-bit` spatial dithering in PingPong/DSPP before 8-bpc DSC) is already enabled or should be enabled to eliminate 8-bit banding on 10-bit HDR gradients!

## Goal

1. Bring up hardware 10-bit HEVC Main10 decoding in `SweetVenus` (+ `vtvenus.dylib` if needed), delivering 10-bit `x420` (P010) surfaces (and BT.2020/PQ/HLG metadata) directly into `DSP-09`'s `VIG0` P010 scanout path with zero regressions on 8-bit H.264/HEVC decode & encode.
2. Audit `S6E3HC2` 10-bpc DSC support on Pixel 5; enable 10-bpc DSC if supported and safe on hardware, or enable/verify DPU 10-to-8-bit `PP_DITHER` and document the exact panel DSC limit if `S6E3HC2` is 8-bpc-only.

## Steps

1. **Research (host + read-only phone inspection):**
   - Inspect `xnu/src/bsd/dev/sweet_venus.c`, `phone/video/` (`vtvenus`, `vtdecode`), and Linux SM7250/sm8250 Venus 5.44 HFI reference (`HFI_COLOR_FORMAT_YUV420_TP10_UBWC`, `HFI_COLOR_FORMAT_P010`, `HFI_PROPERTY_PARAM_UNCOMPRESSED_FORMAT_SELECT`, `HFI_PROPERTY_PARAM_WORK_MODE`, OPB linear split mode, buffer size calculations, `BIT_DEPTH_10` / `PROFILE_HEVC_MAIN10`).
   - Inspect Pixel 5 panel DT (`s6e3hc2` PPS / `bits-per-component` / `dsc-slice-*`) and live DPU `DSC0`/`DSC1` + `PP0`/`PP1` dither registers (`0x0ae81000`, `0x0ae71000` / `PP_DITHER`) via `/dev/pmem` read-only.
2. **Part A — `SweetVenus` + `vtvenus` 10-bit HEVC Main10 decode:**
   - Wire HEVC Main10 (`profile_idc == 2` / `bit_depth == 10`) in `sweet_venus.c` (OPB linear `P010` if Venus 5.44 supports it, else `TP10_UBWC` -> `P010` or direct `TP10` scanout) and verify buffer geometry, SMMU mappings, and clean 8-bit/10-bit coexistence.
   - Update `vtvenus.dylib` (and `vtdecode` test harness if helpful) to negotiate `'x420'`/`'xf20'` `IOSurface` output + CICP HDR attachments for 10-bit HEVC Main10 streams.
   - Generate/push a short 10-bit HEVC Main10 (BT.2020 PQ) test bitstream and verify live HW decode -> `x420` `IOSurface` -> `VIG0` P010 `CSC_10BIT` scanout on the Pixel 5 (`0` SMMU faults, `0` drops, pixel-verified decoded output).
3. **Part B — `S6E3HC2` 10-bpc DSC or DPU `PP_DITHER`:**
   - Based on the DT & hardware audit, either implement and live-verify 10-bpc DSC (`DSC0`/`DSC1` + `PPS`) or enable/verify DPU 6.2 `PP_DITHER` (10-bit -> 8-bit spatial dithering before 8-bpc DSC) and document the hardware boundary.
4. **Regression & merge:**
   - Verify 8-bit H.264/HEVC decode (`vtdecode`), VideoToolbox encode, Camera, Photos playback, and 10-min smoke test with `0` regressions.
   - Update `devices/redfin/device.conf`, `docs/devices/redfin.md`, `state/redfin.toml`, and `docs/learnings/`, then merge `task/DSP-10` into `main`.

## Done when

- Hardware 10-bit HEVC Main10 stream decodes on `SweetVenus` into `'x420'` (P010) `IOSurface`s and scans out live via `VIG0` P010 + BT.2020 `CSC_10BIT` with `0` SMMU faults, `0` dropped frames, and pixel-verified luma/chroma values.
- 8-bit H.264/HEVC decode, encode, Photos, and Camera show zero regressions.
- `S6E3HC2` 10-bpc DSC capability is conclusively proven from DT + hardware; either 10-bpc DSC is live and verified or DPU `PP_DITHER` is verified/enabled with the 8-bpc panel limit documented.
- 10-min smoke test passes with no new crashes/panics and `task/DSP-10` is merged cleanly to `main`.

## Stop and report if

- SM7250 Venus firmware (`venus.mbn`) rejects 10-bit Main10 or `P010`/OPB format negotiation with an unrecoverable HFI error (document exact HFI response and confirm whether `TP10_UBWC` works instead).
- Changing `S6E3HC2` `PPS` / `DSC` to 10-bpc blanks or corrupts the panel and requires full DSI PHY/panel re-initialization beyond ABL handoff (stop on 10-bpc DSC, keep 8-bpc DSC + `PP_DITHER`, and document).

## Result log
- 2026-12-06 23:19 DSP-10/antigravity [rdsp09a (FC9F3A5D)]: starting: Part A (SweetVenus HEVC Main10 + vtvenus P010/TP10) and Part B (S6E3HC2 10-bpc DSC / PP_DITHER audit)
- 2026-12-06 23:47 DSP-10/antigravity [rdsp10a (3DDB106E)]: merged 8c776350 (rdsp10a 3DDB106E + vtvenus 3d67f4fe): Part A SweetVenus + vtvenus 10-bit HEVC Main10 hardware decode (TP10_UBWC 0xc002 DPB + linear P010 0x4003 OPB -> 'x420'/'xf20' IOSurfaces, kern.sweet_venus_hevc10=1, VTSupportedProfileArray [1,2]) bit-exact vs Apple SW on ITU-T FATE Main10 (DBLK_A 8/8, WPP_A 48/48) & 1280x720 HDR10+ (5481ddc6), 256/256 WP_A remote mediaserverd, live VIG0 P010 BT.2020 CSC_10BIT scanout, 0 SMMU faults/drops; 300/300 H.264 1080p encode + 30/30 8-bit HEVC 0 regressions; Part B S6E3HC2 confirmed 8-bpc-only DSC 1.1 from Pixel 5 DT + live DSC0/1 regs, SM7250 DPU 6.2 PP0/PP1 10->8-bit ordered 4x4 Bayer PP_DITHER (0x0ae740e0/0x0ae748e0, auto on P010 / p mdp dither / sweetdither) verified live; 12+ min smoke (738s) + state diff drift 0.
