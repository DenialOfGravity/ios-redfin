# SEN-03: Night Shift: validate the hardware matrix path

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/SEN-03` (worktree `~/wt/SEN-03`) |
| Priority | tier 1 of 4 (2026-11-26 ranking) |
| Category | Implemented, not finished/validated |
| Value / complexity | 3/5 / 2/5 |
| Estimate | 1 agent-days |
| Phone use | light |
| Owner needed | Owner eyeballs the colour change. |
| Depends on | nothing |
| Overlaps (coordinate) | display/scanout code (used by every app: A/B switch for timing changes) |
| Kernel changes | commits on `task/SEN-03` in `xnu/src` |

## Read
- claude/redfin-settings-and-nightshift-2026-11-16.md

## Where it stands (2026-11-26; verify on the phone before relying on it)
Night Shift doesn't work yet; a hardware colour-matrix path (display PCC/DSPP) was built but never tested.

## Goal
Night Shift (scheduled and manual) warms the screen through the display engine's matrix with zero GPU cost.

## Steps
1. Find where the matrix path lives and its switch (`ctx sysctl night`/`pcc`).
2. Toggle Night Shift in Control Centre; check iOS calls our framebuffer's colour-matrix method (klog) and the DSPP registers change.
3. If iOS never calls it, find the IOMobileFramebuffer method iOS uses for this (gamma/colour matrix) and wire it.

## Done when
Visible warm shift on toggle, off again on toggle, owner-confirmed.

## Stop and report if
A fix needs present/scanout timing changes: put them behind an A/B switch.

## Result log
- 2026-12-08 16:45 SEN-03/antigravity [rsv05c (68A93C14)]: Closed: hardware DSPP0/1 PCC colour-matrix path (kern.sweet_cm=1) was verified under DS0/DS1 in DSP-07 (e3fb5cec, rtr-0007: DSPP0/1 PCC en 1/1) and owner hands-on eyeball validation in RES-02 (2026-12-08) confirmed Night Shift and True Tone work cleanly.
