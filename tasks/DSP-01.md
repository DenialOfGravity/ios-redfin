# DSP-01: Display-plane composition: CoreAnimation's multi-layer swaps on MDP pipes, and the wallpaper as its own layer

| | |
|---|---|
| State | todo |
| Owner | unassigned |
| Branch | `task/DSP-01` (worktree `~/wt/DSP-01`) |
| Priority | tier 2 of 4 (research first: two feasibility gates) |
| Value / complexity | 5/5 if the gates pass / 5/5 |
| Phone use | heavy (display engine work, scanout tests, v4 bench) |
| Owner needed | no |
| Depends on | nothing |
| Related | GPU-03 (the driver-side alternative for the wallpaper), GPU-01 (profile), GPU-02 (bench v4) |
| Kernel changes | yes: `xnu/src` (`iokit/Kernel/arm/SweetFramebuffer.cpp`, the MDP/scanout path), on `task/DSP-01` |

## Problem

On this phone Android runs the home screen at a stable 90 Hz on the same GPU because the GPU does not draw the
wallpaper in each frame: the wallpaper is a surface of its own, redrawn only when it changes, and SurfaceFlinger with
the Hardware Composer has the display processor (the MDP/DPU's overlay pipes) blend it under the launcher's mostly
transparent layer during scanout, at no GPU cost. On our port CoreAnimation hands the display one finished frame, so
every heavy home-screen frame redraws the CollectionsPoster wallpaper stack on the GPU: 9-11.5 ms of an 11-14 ms main
pass (GPU-01 profile, `tasks/GPU-01.md`), against an 11.1 ms budget at 90 Hz.

What the port has today (xnu `iokit/Kernel/arm/SweetFramebuffer.cpp`):
- IOMFB's swap record carries up to 4 layers (`SWEET_FB_LAYERS`; per layer the surface id at 0x54 + 4l, source and
  destination rectangles at 0x64 + 16l / 0xc4 + 16l, flags at 0xa4 / 0xb4 + 4l, the layer mask at 0x104: the layout
  Asahi's DCP driver documents as `struct dcp_swap`).
- CoreAnimation (QuartzCore 16.7) already sends **multi-layer swaps** for some content: Photos' All Photos (layer 0 =
  Photos' own grid surfaces, layer 1 = backboardd's frame with transparent holes over it; mask 0x7 when both change,
  0x2 while only layer 1 does) and Camera (1261/1262 notes).
- Such frames are composited **by the GPU in the kernel** (`kern.sweet_present_layers` 7: `sweet_gpu_present_layers`,
  layer 0 copied, the ones above blended source-over, scaled to their destination rectangles), then shown through the
  panel buffer. Single-layer frames go straight to the display engine (direct scanout, xnu 0948/1111): the
  1125x2436 surface (UBWC when HakiosMetal draws it compressed) split across **VIG0 and VIG1**, one per layer mixer
  (LM0/LM1, 540 px each, DSC), each scaled by its QSEED3LITE scaler to 540x2340.
- The display engine (lito, SM7250): VIG0/VIG1 (UBWC, scalers), DMA0-2 (no scaler), LM0/1, CTL0-3, PP0/1, DSC0/1,
  INTF1 (`p mdp dump`).

## Goal

Composite CoreAnimation's layers on the display engine instead of the GPU wherever CoreAnimation already separates
them, and find out, without changing any Apple binary, whether the home-screen wallpaper can be one of those layers
(the Android model: drawn once when it changes, blended by the display hardware every frame).

## Feasibility gates (answer both before building anything large)

**Gate 1, the hardware: can two full-screen layers be scanned out?** Every full-width layer needs one pipe per layer
mixer (2 pipes), and only the VIGs scale, while CA's surfaces (1125x2436) need scaling to the panel (1080x2340). Two
scaled full-screen layers therefore need 4 scaling pipes and the chip has 2. Work out (Linux `msm` DPU catalog for
SM7250 and its `lito-sde.dtsi`, our `p mdp dump`) which of these is possible:
  a. the bottom layer (wallpaper / Photos' grid) through VIG0/VIG1 scaled, and the top layer through DMA pipes, which
     needs the top layer at panel resolution: a one-off GPU downscale when that layer changes (cheap only if it rarely
     changes: true for a wallpaper, not for backboardd's per-frame UI layer);
  b. the reverse: a rarely changing layer pre-scaled once by the GPU into a 1080x2340 buffer and fetched by DMA pipes
     unscaled, the per-frame layer on the VIGs (this is the natural fit for a wallpaper under the UI);
  c. VIG/DMA multirect (two rectangles per pipe), source split, or a single-LM topology if DSC allows, to free pipes;
  d. none: then this task ends at Gate 1 with the numbers, and GPU-03 carries the wallpaper.
  Also: LM blend stages for premultiplied source-over (CA's layers are premultiplied), UBWC fetch on the pipes used,
  the rounded panel corners (`fCornerRadius`), and bandwidth (two full-screen fetches at 90 Hz).

**Gate 2, CoreAnimation: when does it put content on its own hardware layer, and can the wallpaper qualify?**
CoreAnimation decides this from what the display advertises and from the layer tree; we may only change what our
framebuffer driver advertises and how it behaves (never QuartzCore, SpringBoard or PosterBoard).
  - Record and decode every multi-layer swap CoreAnimation sends today (Photos, Camera, video playback, the lock screen,
    the home screen, the app switcher): which layers, their flags, rectangles and surface owners, and how often each
    layer changes.
  - Read what QuartzCore 16.7 reads from the IOMFB service when it decides on hardware layers (the properties and
    selectors it queries at display setup: layer count, formats, scaling and blending capabilities, per-layer limits);
    compare with what our `SweetFramebuffer` answers and with what an iPhone's IOMFB advertises (from the Apple
    references in the project folder (`$P/apple-ref/16.7`, never committed) and public DCP documentation).
  - Find whether any advertised capability makes CoreAnimation detach the home-screen wallpaper (PosterBoard's
    content) onto its own layer, and if so what it then sends. If CoreAnimation can only detach single IOSurface-backed
    layers and the wallpaper is a layer tree (it is today: fills + Head/Body.HEIC + shadows), say so: Gate 2 fails for
    the wallpaper but may still pass for video/Photos.

## Steps

1. Gate 1 study (no phone): the pipe/LM/DSC topology, which of a-d works, what each costs. Write it into this file.
2. Gate 2 study: swap logging (`kern.sweet_*` trace bit for the full layer records of each swap, rate-limited), the
   capture across the listed scenes, then the QuartzCore/IOMFB capability survey. Write it into this file.
3. **Deliverable independent of the wallpaper**: multi-layer swaps CoreAnimation already sends (Photos, Camera, video)
   scanned out on the display engine instead of `sweet_gpu_present_layers`, where Gate 1 allows (a `kern.sweet_*`
   switch, default off until verified). Measure the GPU time saved (GPU busy, the present path's GPU composite time) and
   the v4 bench where applicable; visual check of every layer combination seen in step 2.
4. If both gates pass for the wallpaper: implement what the driver must advertise and do, keep the wallpaper layer's
   buffer until it changes, verify with the v4 bench (home pages, CC, app open/close) and pixel comparisons against
   the GPU-composited result.
5. Stop at any failed gate with the evidence, and say whether GPU-03 should carry the wallpaper instead.

## Done when

- Both gates answered in this file with evidence (pass or fail, and why).
- If Gate 1 passes: CoreAnimation's existing multi-layer swaps scanned out by the display engine with no visual
  difference, GPU present-composite time removed, smoke test passed, switch default on, merged.
- If both gates pass for the wallpaper: v4 bench home pages >= 85% on time and GPU-bound share under 10%, CC and warm
  open better than GPU-01's result, pixel-identical against the GPU composite, smoke test passed, merged.

## Stop and report if

- Any step would need a change to QuartzCore, SpringBoard, PosterBoard or another Apple binary.
- The display engine shows corruption, underruns or tearing that cannot be removed, or panel/DSC timing changes.
- Gate 1 or Gate 2 fails (that is a result, not a blocker: report it with the evidence).

## Result log

