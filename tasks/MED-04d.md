# MED-04d: Camera back end M3: IPE hardware IQ & live camera pipeline

| | |
|---|---|
| State | doing |
| Owner | MED-04d/antigravity |
| Branch | `task/MED-04d` (worktree `~/wt/MED-04d`) |
| Priority | tier 3 of 4 |
| Category | Not implemented |
| Value / complexity | 4/5 / 5/5 |
| Estimate | 5-7 agent-days |
| Phone use | heavy |
| Owner needed | yes (visual photo/video quality A/B sign-off) |
| Depends on | MED-04c (done) |
| Related | MED-01, MED-02, MED-05, MED-07 |
| Kernel changes | public pipeline hook on `task/MED-04d` in `xnu/src`; vendor-derived IQ/CDM blobs in `private/camera/` |

## Read
- `tasks/MED-04a.md`, `tasks/MED-04b.md`, `tasks/MED-04c.md`
- `private/camera/SUMMARY.md` and `private/camera/regs/`

## Problem
Even with M2 (`MED-04c`) executing a bypass IPE pass, the live camera pipeline (`sweet_cam.c` / `sweet_cam_ife.h` -> `/dev/redwood-camera`) still stops at the IFE front end without Titan 175 hardware noise reduction (ANR/TF), sharpening (ASF), chromatic aberration / local tone mapping, or hardware multi-output scaling (DISPLAY + VIDEO dual outputs from one IPE pass).

## Goal
M3: feed live IFE output through the Titan 175 IPE back end with replayed/parameterized vendor IQ (ANR noise reduction, ASF sharpening, and baseline color/tone CDM programs derived solely from the owner's dumped binaries in `private/camera/`), delivering improved still and video quality (and dual DISPLAY+VIDEO hardware scaling) behind a `kern.sweet_icp_pipe` switch (default on once A/B verified).

## Steps
1. **IQ & CDM recovery (desk, `private/camera/` only):**
   - From the owner's `camera.lito.so` and chromatix/tuning bins (never leaked source), recover baseline IPE CDM register programs for ANR (spatial noise reduction), ASF (sharpening), and optional LTM/TF at key ISO bands (low/mid/high light).
   - Validate CDM program array submission in `IPE_FRAME_PROCESS` on synthetic frames first (extending `MED-04c`'s M2 self-test).
2. **Live IFE -> IPE pipeline integration:**
   - Connect `sweet_cam.c` IFE output buffers directly into `sweet_icp.c`'s IO-region SMMU mapping (zero-copy physical/wired pages) and queue `IPE_FRAME_PROCESS` per frame using `icp_stripe_gen.c` (single output for stills; dual DISPLAY+VIDEO outputs where beneficial for video/4K30 — coordinates with `MED-01`).
   - Keep behind `kern.sweet_icp_pipe` (0 = IFE-only fallback, 1 = IFE+IPE hardware backend) during A/B testing; ensure graceful fallback to IFE-only if ICP is unavailable or faults.
3. **A/B quality, latency, and thermal verification:**
   - Measure per-frame IPE latency, 1080p60 / 4K30 throughput, memory footprint, and thermal behavior.
   - Capture side-by-side low-light and daylight stills/video (`kern.sweet_icp_pipe=0` vs `1`) for owner visual sign-off; flip default on and merge once verified.

## Done when
- Live Camera stills and video run through IFE -> IPE hardware NR/sharpening with `0` SMMU faults, stable frame pacing, measurable noise/detail improvement confirmed by the owner, and 10-min smoke test clean.

## Stop and report if
- Per-frame IPE latency or thermal load regresses 1080p60 preview or video stability beyond budget.
- Any IQ module requires proprietary closed-source algo runtime not derivable from static CDM register dumps.

## Result log
- 2026-12-08 MED-04c/antigravity: **unblocked** — `MED-04c` merged (`498ce42b`). In-kernel IPE M2 passes run in 9–10 ms (1080p copy, 2x downscale, and dual 1080p DISPLAY + 540p VIDEO single pass, 0 SMMU faults, concurrent with 12 MP IFE streaming, `SweetSurface` SMMU mapping helper `icp_io_map_surface` ready). Confirmed IQ-bypassed 8-bit linear NV12 outputs `round(in/4)` (8-bit LSB into 10-bit pipeline -> top-8-bit out), so M3 step 1 starts by adding the 8<->10-bit CDM rescale/GLUT/round-clamp program plus ANR/ASF IQ CDM arrays.
- 2026-12-08 02:00 MED-04d/antigravity [rmed04c (39D3B30B)]: starting: auditing CAMERA_ICP.elf DWARF IQ/CDM structs, camera.lito.so IPE CDM programs, and live sweet_cam_ife.h NV12 handoff
