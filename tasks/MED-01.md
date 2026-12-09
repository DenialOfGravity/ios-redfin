# MED-01: Camera: 4K30 recording runs at ~14 fps

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/MED-01` (worktree `~/wt/MED-01`) |
| Priority | tier 3 of 4 (2026-11-26 ranking) |
| Category | Implemented, not finished/validated |
| Value / complexity | 2/5 / 3/5 |
| Estimate | 2-3 agent-days |
| Phone use | heavy |
| Owner needed | no |
| Depends on | nothing |
| Overlaps (coordinate) | MED-03, KMV-01 |
| Kernel changes | commits on `task/MED-01` in `xnu/src` |

## Read
- claude/redfin-status-2026-11-21-venus-baseline.md (Open issues 1, 3)

## Where it stands (2026-11-26; verify on the phone before relying on it)
The encoder does 4K30 at 31 fps; the camera's 4K path delivers ~14 fps. One unexplained hang after a 4K run (8 CPUs at 100%, ~85 C, QMUX WDS-profile flood), not reproduced.

## Goal
4K30 recording at ≥28 fps, or the bottleneck named.

## Steps
1. Profile one 20 s 4K recording: IFE frame rate (camera kernel counters), plug-in CPU per frame, mediaserverd threads, Venus input rate.
2. Fix in our camera plug-in / IFE config (e.g. sensor mode, IFE clock for 4K, avoiding a CPU copy). GPU-side costs are in scope too.
3. Keep runs short (heat); stop if >75 C.

## Done when
≥28 fps for 20 s.

## Result log

- 2026-11-27 13:47 migration: the report below moved here from agent/briefs/2026-11-26/results/MED-01-02-03.md (joint report for MED-01, MED-02, MED-03); state paused: 1080p30 fixed; 4K30 still slow (the brief's point), see the report

### Report


- **Outcome**: MED-01 done for 1080p (4K open), MED-03 done (VT hardware decode wired), MED-02 partial (cause located, not fixed). Plus a camera crash fix (give()/frames() SIGBUS).
- **Branch**: `wq/MED-u` 1296c39d (local; on wq/KMV-05-u 7c2f8bb1 = default userland), bundle `agent/stage/wq-MED-u.bundle`, build `builds/userland/wq_MED-u-1296c39dd6`. No kernel change. Manifest privr-pm: only a new managed root `/System/Library/VideoDecoders/ExampleIPB.videodecoder` (commit after 68a79f82).

#### MED-01: camera video size/rate
- Cause: 5f8738eb (11-24 "fix") changed the IMX363 Video-60 format to 4032x2268. Format sizes are the keys of D22 AVCaptureSession.plist FigCaptureStreamFormats (Video-60: SensorWidth 4224 / SensorHeight 2376); without a match Camera lost its 16:9 video formats and recorded from the 4:3 photo format: HEVC 1504x1128 at ~20 fps.
- Fix 3f697280: back to 4224x2376 with a comment explaining why.
- Result: Camera records H.264 1920x1080, nominal 30.0 fps (IMG_0269, IMG_0272, IMG_0273: ~306-328 frames / 10-11 s, ~19.7 MB per 10 s), Venus zero-copy, firmware VBR.
- The "12.9 fps" in vtvenc/venusd logs was a metric bug (span to invalidate, ~14 s after stop). Fixed in vtvenc 1296c39d (first to last frame out). venusd's close line still uses open→close.
- **4K30 open**: CAMUserPreferenceVideoConfiguration 3 and 4 both still gave 1920x1080 sessions (pref restored to 0). Either another value, or Camera hides 4K because our formats lack something D22's 4K needs. Next: read CameraUI's CAMVideoConfiguration values + what AVCaptureDeviceFormat 4K needs in the plist.

#### Camera crash fix (found on the way)
- 12:55 SIGBUS (redwood-camera thread, give() jumping to OBJC_CLASS_$___NSCFNumber) = the 11-21 one-off. Cause: at graph stop, `-[BWMultiStreamCameraSourceNode _unregisterStreamOutputHandlers]` sets PixelBufferHandler to a value that is NOT a block (NSNumber-like placeholder); camera_device.c kept it with CFRetain and the worker later called it as a block.
- Fix c53ade52 + 99dbfd76: keep the handler only if its isa is one of the three block classes, with _Block_copy/_Block_release; anything else = no handler (logged). (c53ade52 alone made it crash in _Block_copy: 13:20 SIGSEGV; 99dbfd76 fixes that.) No camera crash since in ~10 Camera open/record/stop/kill cycles.

#### MED-03: VideoToolbox hardware decode
- Cause: vtvenus.dylib was never loaded (manifest only had /var/local/lib/vtvenus.dylib). It belongs in VT's own slot /System/Library/VideoDecoders/ExampleIPB.videodecoder (in the 16.7 VT decoder table; VT dlopens it in every process). Installed there.
- hvc1: VT only offers HEVC to decoders listing the profile in `VTSupportedProfileArray`; added [1] (Main) (709d71be). Registration now also says VTIsHardwareAccelerated + VTRating 1000 (335c23ac).
- Size rule was <=1920 x <=1088 (refused Camera's 1504x1128): now <= 1080p's pixel area, long side <= 2048 (53ff6f82).
- Refusals now answer -12906 (no decoder) instead of -12910: with -12910 VT did not fall back and AVFoundation failed ("Cannot Decode"); with -12906 the software decoder takes over (checked).
- Results: vtdecode raw 1080p H.264 --hw require in-process 43.5 fps; IMG_0269 (H.264 1080p) and IMG_0266 (HEVC 1504x1128) "using hardware decoder: yes" with hardware required; AVPlayer (avplay) decodes in mediaserverd through vtvenus at playback rate, zero-copy credited surfaces. vtdecode FILE runs ~14 fps with hardware or software alike (tool limit, not the decoder). Also seen: mediaserverd uses it for a 1-frame thumbnail decode.
- Not done: sandboxed processes (Safari WebContent/GPU) can't reach venusd's socket, so they keep software decode (VTAllowSandboxedDecode not set). HEVC QP/CBR property mapping untested (Camera never sends them).

#### MED-02: time-lapse
- Reproduces: mediaserverd SIGABRT loop every 3-5 s in time-lapse mode. Uncaught `NSInvalidArgumentException: Output can't be nil` from `-[FigCaptureStillImageSinkPipeline _buildStillImageSinkPipelineWithConfiguration:...]+11548` (captureSession_buildGraphWithConfiguration). Crash reports: logs/fallback-msd/msd-133926-timelapse.ips.
- Our stream advertises PrimaryScaler/SecondaryScaler/StillImage for both formats, so the nil one is a source output CMCapture expects for this mode that we don't create. Next: disassemble the builder around +11548 (dsc in apple-ref/16.7/dsc) to name the selector whose result was nil; candidates: a stream format the plist maps time-lapse to that we don't offer (we offer only Photo + Video-60; D22 also has Video-120, Video-FES-60, Video-4by3-Low-Resolution, Video-4by3-1232x924).

#### Not done: venusd launchd PathState
Left as is: removing `PathState /var/local/venus.on` means regenerating the binary launchd.plist cache (tools/launchd-add-job.py) for no behavioural change (RunAtLoad + SuccessfulExit=false already start/restart venusd). Do it with the next launchd.plist change.

#### Phone now
rdef1127, temp overrides (pa put, .st-prev kept): ExampleIPB.videodecoder (new path), RedwoodAudio, /var/local/lib/vtvenc.dylib, /var/local/lib/vtvenus.dylib, all from wq_MED-u-1296c39dd6. camera-pace / camera-log moved aside (.st-reverted). CAMUserPreferenceVideoConfiguration back to 0. Camera roll: test files IMG_0261-0273; **IMG_0270.MOV (386 MB)** is an accidental ~3-min recording from a tap while the screen was dark (delete with owner OK).

#### Promotion (owner)
After a hand check (Photos video playback, a Camera video, Safari video), put the 4 files in the manifest (new [[file]] for ExampleIPB.videodecoder) and make wq/MED-u the userland base.
- 2026-12-09 19:39 MED-01/gemini [rtr-0014 (CD376B41)]: merged: 0bcf6a9d (builds/userland/task_MED-01-6378535559). Profiled 4K30 recording with camera-pace (baseline IMG_0330.MOV 17.86 fps, 181 frames / 10.135 s): IFE delivered 30.0 fps and Venus give was 0.2 ms, while scalar isp_render_from_nv12() took 38.5-43.3 ms/frame (SecondaryScaler 2016x1134 420v missed the 1:1 fast path and PrimaryScaler 3840x2160 420v ran scalar bilinear + /255 divisions). Replaced isp_render_from_nv12() in camera_isp.c with ARM64 NEON separable vertical blend + branchless horizontal lerp + NEON 420f->420v conversion and 1:1 420v NEON fast path; render dropped to 12.9-14.6 ms/frame. Verified 21 s 4K30 recording -> IMG_0332.MOV (119.1 MB, avc1 3840x2160, 632 frames / 21.067 s = 30.00 fps, 0 skipped frames, 61.1 C, plays via avplay, isp_hosttest 0 failures, metal: all on hm).
