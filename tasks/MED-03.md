# MED-03: Video: decode plug-in update, zero-copy decode, HEVC/CBR properties

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/MED-03` (worktree `~/wt/MED-03`) |
| Priority | tier 2 of 4 (2026-11-26 ranking) |
| Category | Implemented, not finished/validated |
| Value / complexity | 3/5 / 3/5 |
| Estimate | 2-3 agent-days |
| Phone use | light |
| Owner needed | no |
| Depends on | nothing |
| Overlaps (coordinate) | KMV-01 |
| Kernel changes | commits on `task/MED-03` in `xnu/src` (no patch numbers any more) |

## Read
- claude/redfin-status-2026-11-21-venus-baseline.md (Open issues 5, 6)

## Where it stands (2026-11-26; verify on the phone before relying on it)
vtvenus.dylib (decode plug-in) in the manifest is old (ws-video-p0d); decode into app IOSurfaces still copies once (~1.3 ms at 1080p). HEVC QP range properties not mapped; CBR and mid-session bitrate changes untested.

## Goal
Current decode plug-in in the manifest, zero-copy decode into the app's IOSurfaces via /dev/vmmu, HEVC QP/CBR/bitrate-change properties mapped and tested.

## Steps
1. Rebuild vtvenus from the current Venus line; check Safari/Photos/TV playback of H.264 and HEVC files (keep test files local, small).
2. Zero-copy: map the app's IOSurface into the Venus IOMMU like the encoder does.
3. Encoder properties: test with vtenc_test flags; map kVTCompressionPropertyKey_MinAllowedFrameQP/MaxAllowedFrameQP, DataRateLimits.

## Done when
Playback in Safari/Photos with no copy; property tests pass.

## Result log

- 2026-11-30 00:00 migration: report is in tasks/MED-01.md (joint report)
