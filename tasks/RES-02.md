# RES-02: Owner hands-on eyeball validation for DSP-07 + GPU-18 (Maps, Photos, NV12, Night Shift, Safari >360p policy)

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/RES-02` (worktree `~/wt/RES-02`, or close directly on `main` once validated) |
| Priority | tier 1 of 4 |
| Category | Implemented, not finished/validated |
| Value / complexity | 4/5 (closes human visual sign-off on merged DSP-07 + GPU-18 changes and decides Safari >360p policy) / 1/5 |
| Phone use | light (interactive eyeball only, ~2–3 minutes; no builds or reboots) |
| Owner needed | yes (owner hands-on visual check on the phone + policy call on Safari YouTube >360p) |
| Depends on | DSP-07 (merged `e3fb5cec`, `rtr-0007` / `3B9F4BAA`), GPU-18 (merged `5b3c2dee`, `task_GPU-18-7492924496`) |
| Related | DSP-07, GPU-18, GPU-16, DSP-06, RES-01 |
| Kernel changes | none expected (validation only; any visual regression spawns a scoped follow-up task) |

## Problem

`DSP-07` (`e3fb5cec`, kernel `rtr-0007` `3B9F4BAA` + DMA `pmemsnap`) and `GPU-18` (`5b3c2dee`, `HakiosMetal.bundle` `task_GPU-18-7492924496`) passed all automated host, pixel (`mosaic 16/16` exact vs `GPU-16`), and multi-app phone checks (`0` refusals, `0` panics, `0` watchdogs) and were merged into `main` on 2026-12-06 while the owner was away from the phone. Human eyeball confirmation and one policy decision remain deferred to this task.

## Goal

Record a one-line pass/fail verdict for each visual item below once the owner has hands on the phone, plus record the owner's policy decision on Safari YouTube >360p. Spawn a scoped follow-up task only if an item fails or if the owner chooses to pursue Safari MSE workarounds.

## Steps

1. **Google Maps (`GPU-18`, `c084586f` — A620 20-slot `ST6_UBO` compaction + `MTLVertexStepFunctionConstant`):**
   - Open Google Maps (`com.google.Maps`).
   - Pan and zoom across a dense city area; confirm vector tiles, roads, buildings, labels, and pins render cleanly (no blank beige canvas, no missing roads, no visual corruption).
2. **Photos grid scrolling (`GPU-18`, `74929244` — deferred CPU-staged UBWC freshen, GMEM mid-split `DontCare` depth/stencil store, per-buffer `bufferWriteMask`):**
   - Open Photos (`com.apple.mobileslideshow`) and scroll briskly up and down through the library grid.
   - Confirm thumbnails load/pop in cleanly with **no flash, blanking, or glitching**.
3. **Photos `1080p` & `4K` video playback + NV12 color (`DSP-07` `54e2915c` + `GPU-18`):**
   - Tap Play on a `1080p` video (`IMG_0308.MOV`) and a `4K` video (`IMG_0309.MOV`) inside Photos, both with and without the UI scrubber/chrome overlay visible.
   - Confirm playback starts promptly, audio and video stay smooth, and BT.601 / BT.709 colors look accurate (no green/purple tint, washed-out gamma, or black video frames).
4. **Night Shift & True Tone under `DS0/DS1` (`DSP-07`):**
   - Toggle Night Shift and True Tone (Control Center brightness long-press or Settings → Display & Brightness).
   - Confirm visible warm color shift with no seam, flicker, or stuck `CTL0` flush.
5. **Policy decision on Safari YouTube >360p (`GPU-18` stop condition):**
   - Background proven in `GPU-18`: Safari `<video>` hardware decode (`SweetVenus`) already works (`640×360`), YouTube `m.youtube.com` sends no HLS manifest for VOD, and stock iOS 16.7 `-[AVStreamDataParser init]` (`AVFCore`, `0x19592b4e0`) explicitly hard-gates MSE on `MGCopyAnswer("DeviceClass") == "iPad"` (even with `WebKitExperimentalMediaSourceEnabled=1`; Apple only shipped iPhone `ManagedMediaSource` in iOS 17.1).
   - Owner decision:
     - **(A) Accept stock iOS 16.7 iPhone behavior** (close with no further work — keeps zero Apple binary patches and zero site-specific JS hacks), OR
     - **(B) File a dedicated follow-up task** if the owner wants to explore an explicit policy exception (e.g., iPad-class reporting / user-agent / external player).

## Done when

- All four eyeball checks (Steps 1–4) have an owner pass/fail verdict in the Result log.
- Step 5 policy decision is recorded (and a follow-up task created only if option B or a visual regression is found).

## Stop and report if

Any item shows visual corruption, color inversion, dropped video frames, or a display hang — capture a quick `pa klog` / `pa oslog` snippet and file a targeted follow-up task rather than trying to patch inside `RES-02`.

## Result log
- 2026-12-06 15:46 coordinator/antigravity [rtr-0007 (3B9F4BAA)]: Created on owner request when accepting the DSP-07 + GPU-18 merge away from the phone.
- 2026-12-08 16:43 RES-02/antigravity [rsv05c (68A93C14)]: Owner hands-on eyeball validation complete; DSP-07 (e3fb5cec) and GPU-18 (5b3c2dee) merges approved. Verdicts: (1) Google Maps: FAIL — map tiles still not displayed -> split out to GPU-21; (2) Photos grid scrolling & thumbnail flicker: PASS (gone); (3) Video playback: PASS (1080p60 plays fine in YouTube app); (4) Night Shift & True Tone: PASS (working fine); (5) Safari YouTube >360p policy: Decision (A) — accept stock iOS 16.7 360p browser behavior (ignore).
