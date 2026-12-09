# MED-02: Camera: Time-lapse crash loop

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/MED-02` (worktree `~/wt/MED-02`) |
| Priority | tier 3 of 4 (2026-11-26 ranking) |
| Category | Implemented, not finished/validated |
| Value / complexity | 2/5 / 3/5 |
| Estimate | 2 agent-days |
| Phone use | light |
| Owner needed | no |
| Depends on | nothing |
| Overlaps (coordinate) | MED-05 |
| Kernel changes | commits on `task/MED-02` in `xnu/src` |

## Read
- claude/redfin-status-2026-11-21-venus-baseline.md (Open issue 2)

## Where it stands (2026-11-26; verify on the phone before relying on it)
Time-lapse mode: mediaserverd crash loop while building the still-image pipeline (a camera-port issue); it also trips the Metal crash counter.

## Goal
Time-lapse records and plays.

## Steps
1. Reproduce once; get the crashing thread backtrace (crash report in /var/mobile/Library/Logs/CrashReporter).
2. Find which capability our camera device advertises wrongly for the time-lapse graph (formats, still-image settings) and fix the plug-in.
3. If the crash is in Metal code (HakiosMetal / SweetMetal2), fix it there.

## Done when
A 30 s time-lapse plays in Photos.

## Result log

- 2026-11-30 00:00 migration: report is in tasks/MED-01.md (joint report); state paused: cause located, not fixed, see the report in MED-01
- 2026-12-09 19:39 MED-02/gemini [rtr-0014 (CD376B41)]: merged: 0bcf6a9d (builds/userland/task_MED-01-6378535559). Fixed Time-lapse crash loop + capture stall + nebulad encode: (1) advertised ISPMotionDataEnabled in camera_device.c (fixes BWMotionAttachmentsNode motionAttachmentsSource=0 -> SIGABRT Output can't be nil); (2) marked isp_ae() stable when clamped at limits in camera_isp.c and echoed ManualFocusCommandID in frame metadata with FocusPosition=INT_MAX keep-current handling so CAMTimelapseController becomes ready; (3) exported ExampleIPBEncoderRegister in vtvenc.c installed at /System/Library/VideoEncoders/ExampleIPB.videoencoder so nebulad encodes via SweetVenus. Verified 32 s time-lapse -> IMG_0328.MOV (5.57 MB, avc1 1920x1080, 30.00 fps, 2.2 s, plays cleanly via avplay, 0 crashes, metal: all on hm).
