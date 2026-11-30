# MED-05: Camera: ultra-wide, flash and anti-banding validation

| | |
|---|---|
| State | todo |
| Owner | unassigned |
| Branch | `task/MED-05` (worktree `~/wt/MED-05`) |
| Priority | tier 2 of 4 (2026-11-26 ranking) |
| Category | Implemented, not finished/validated |
| Value / complexity | 3/5 / 2/5 |
| Estimate | 1-2 agent-days |
| Phone use | heavy |
| Owner needed | Owner: one bright-light anti-banding check and a flash photo in a dim room. |
| Depends on | nothing |
| Overlaps (coordinate) | MED-02 |
| Kernel changes | commits on `task/MED-05` in `xnu/src` (no patch numbers any more); old reserved range none (no kernel patches expected; ask the coordinator if you need one) |

## Read
- claude/redfin-status-2026-11-19-camera.md
- claude-docs/redfin-status-2026-11-19-camera-addendum2.md (on disk)

## Where it stands (2026-11-26; verify on the phone before relying on it)
Back IMX363 and front IMX355 work through the IFE (preview ~25 fps, 4032x3024 stills). 10-30 priorities were the ultra-wide (IMX481) and the flash being detected by iOS: current status unknown. Flash photo not tested (automation can't drive the flash UI). 50 Hz anti-banding A/B pending in bright light.

## Goal
Know and fix: does iOS offer the 0.5x lens and use it; does the flash fire for a flash photo with correct exposure; no banding under 50 Hz lights.

## Steps
1. Check the Camera UI for the 0.5x control; if missing, find how the iPhone X model (no ultra-wide) limits it and whether our device can advertise a second back camera without patching apps (it may simply be impossible on the D22 identity: report).
2. Flash: camera-flashae2 flag exists; owner flash photo test.
3. Anti-banding: owner checks with the camera-antiband 50 flag on/off.

## Done when
Result table + fixes for what's fixable in the plug-in.

## Result log
