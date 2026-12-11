# GPU-26: HDR10 video colours and native YCbCr sampling: tonemap input, CA format 500, P010

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/GPU-26` (worktree `~/wt/GPU-26`) |
| Priority | tier 2 of 4 |
| Value / complexity | 4/5 (HDR10 video looks right; no decode copy for every video frame and its 96 MB cache) / 4/5 |
| Phone use | heavy (HDR playback, surface dumps, A/B benches) |
| Owner needed | One look at HDR10 and SDR video colours and UI brightness during HDR (Files/QuickLook, Photos, Safari) |
| Depends on | GPU-23 (done) |
| Related | GPU-23, DSP-12, DSP-13, DSP-14, MED-03, MED-08, RES-01, `docs/learnings/iosurface.md` |
| Kernel changes | mostly `phone/hmetal/`; `xnu/src` only if the decoder attachments or VIG CSC need it |

## Problem

The open points GPU-23 left (its result log has the evidence):

1. **HDR10 video is dark and orange-tinted.** On the phone it looks crushed next to a reference.
   - The Venus decode is correct: P010 `x420`, MSB-aligned, median 53 nits.
   - CoreAnimation's HDR pass (`hdr10_packed420_cif10`) produces the 'w30r' "CA Forward DM" frame (BGR10_XR: 0.0=384,
     1.0=894). Its output is mostly **below black**: mean linear -0.50 at 1 nit, -0.11 at 54, -0.02 at 113.
   - The result is the same with `HM_YCBCR=cpu`. That points at the format-543 hand-over: HakiosMetal samples P010
     through an RGBA16Unorm copy, and its scale, bit alignment or channel order is not what the shader expects.
   - The decoder also attaches no `MasteringDisplayColorVolume` / `ContentLightLevelInfo`.
   - Tools in `~/redfin-scratch/gpu23/` (not in git; copy what's needed into the repo):
     - `hdrgrab.sh` dumps the w30r frame;
     - `w30r2png.py` and `dmcurve.py` turn it into a PNG and an input/output curve;
     - `surfdump.m`, `playstat.sh`.
2. **CoreAnimation's video format 500 (YCbCr8_420_2P) is still decoded to RGBA by a GPU pass, plus a copy.**
   - On Apple hardware the texture unit converts YCbCr to RGB.
   - Here the YCbCr-to-RGB conversion must be lowered into the compiled shader, with per-texture pipeline variants.
   - GPU-23 only did format 540 (raw planes, VideoToolbox/posters): `Texture::wrapSurface540`, `HM_YCBCR_TP=1`,
     bit-identical to the decode path.
3. **P010 (`x420`/`xf20`) is not sampled natively** (two plane views plus shader maths).
4. **Phone checks GPU-23 never ran:**
   - Photos, Safari and Camera viewfinder video;
   - the memory-pressure run (GPU-23 step l / RES-01 step 4);
   - the owner's look at colours and at UI brightness while HDR plays (`kern.sweet_edr`).

## Goal

- HDR10 playback matches the reference: no crushed blacks or orange cast, with the UI at SDR brightness.
- NV12/500 and P010 sampled in place by default.
- The 96 MB decoded-copy LRU is gone; `HM_YCBCR=decode` stays as the fallback switch.

## Steps

1. **Tonemap input.** Rebuild `p010_decode` / the format-543 path with variants: LSB-aligned values, other channel
   orders, other scales.
   - Find the variant where the HDR pass output becomes positive and sane, comparing curves with `dmcurve.py`.
   - Optionally attach mastering-display and content-light metadata in the decoder.
   - Owner glance.
2. **Format 500 in place.** Wrap the surface as `FMT6_R8_G8B8_2PLANE_420_UNORM` (UBWC when the producer wrote it
   compressed).
   - Emit the YCbCr-to-RGB conversion at every sample site: the matrix from the attachments, video or full range,
     chroma siting.
   - Model it on Mesa's `nir_lower_tex` external-YUV options.
   - Add the lowering to the pipeline specialization key.
3. **P010 in place:** R16 luma + RG16 chroma views, converted in the shader. Shares step 1's channel and scale findings.
4. **Tests.**
   - Host tests: known NV12 and P010 patterns against the decode path, max error 1-2 LSB.
   - Mosaic gate.
   - `ir3sweep` over CoreAnimation's video shaders.
5. **Phone checks.**
   - Photos 1080p/4K, Safari video, Camera viewfinder and HDR10 in QuickLook: GPU ms per frame and drops against main,
     pool memory.
   - The memory-pressure run.
   - A 10-minute smoke test.
   - Owner glance.

## Done when

- The owner confirms HDR10 and SDR colours, and UI brightness during HDR.
- 500 and P010 are sampled in place by default; the LRU is removed; fps the same or better.
- Merged with the switches defaulted on.

## Stop and report if

- A tonemap fix needs patching Apple's shaders or binaries (not allowed): find the hardware behaviour to emulate instead.
- Colour or chroma-siting differences against the decode path that the owner can see.
- UBWC-compressed Venus output can't be sampled natively: keep decode for it and report.
- New backboardd, SpringBoard or mediaserverd crashes in CoreAnimation or `IOSurfaceClient*`.

## Result log
- 2026-12-10 14:43 GPU-26/pi [rtr-0057 (C0D7BE00)]: task/GPU-26 @ a2829bea (HakiosMetal.bundle built cleanly, sha256 0ddf8ea9..., 0 undef syms): Part 1 HDR10 root cause found & live-verified on rtr-0057 (missing xrRedirectCompute for compute image writes into w30r BGR10_XR_sRGB; dmcurve.py mean out(lin) -0.50/-0.11/-0.02 -> +0.037/+0.245/+0.244 at 1.6/53.5/115.8 nits, 0.0% neg pixels, R/G=1.096 B/G=0.809, logs/gpu26/w30r-p1.png clean). Parts 2+3 implemented & host-verified: native in-place format 500 (NV12 FMT6_R8_G8B8_2PLANE_420_UNORM + chroma siting + lowerYcbcrTex BT.601/709/2020 video/full) + P010 (543 raw / 505 RGB via R16Unorm+RG16Unorm plane views + NIR lowering), HAKIOS_METAL_CACHE_FORMAT 6->7, idle YCbCr decoded-copy pool dropped (HM_YCBCR=decode fallback kept). Host tests green A635+A620 (437/437 upstream incl. 2 new GPU-26 tests <=1 LSB math parity, 18/18 transport, 221/221 e2e); ir3sweep CA default.metallib 135/141 (0 regressions). BLOCKED on phone reset: phone is hung in PWR-09 Mode 2 PSCI cluster sleep (needs physical Power+Vol-Down fastboot reset) before running remaining live phone checks (mosaic 16/16, QuickLook HDR10 + Photos 1080p/4K + Safari + Camera viewfinder native 500/P010 metrics & pool drop, memory-pressure run, fpsbench v4, overlay drop, state/redfin.toml bump, and owner visual glance).
- 2026-12-10 15:32 WAVE2-INT/antigravity [rtr-0057 (C0D7BE00)]: merged: task/GPU-26 (a2829bea) into main (ac54ca74), signed HakiosMetal.bundle built (main-ac54ca74c3, sha256 6689314c...) and updated in state/redfin.toml (b487a228); Part 1 HDR10 live-verified on rtr-0057 and Parts 2+3 host/ir3sweep verified (437/437+18/18+221/221 A635/A620, 135/141); post-reset live phone checks and owner visual glance spun off to RES-03
- 2026-12-11 16:36 local [rtr-0060 (A58D607E)]: closed on behalf of GPU-26/pi (owner asked): overlay GPU-26 (pre-merge bench HakiosMetal 3c79a3e3 from ~/wt/GPU-26, mounted 12-10 12:50Z) dropped; the drop restored an older .st-base (6198a31c), so main's HakiosMetal.bundle (main-ac54ca74c3: HakiosMetal 6689314c, CodeResources 65a35f5d) was installed from state/redfin.toml and backboardd restarted; stale temp override for the same file (value = manifest) cleared; old 10 MB HakiosMetal.st-prev moved to /var/local/scratch/gpu26-close/. state diff: bundle binary + signature match main (only old dSYM leftovers); metal all on hm, UI awake, frames moving, 0 new crashes, backboardd 10% CPU after settling. Live checks and owner glance stay with RES-03.
