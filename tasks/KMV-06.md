# KMV-06: Camera sensor control and 3A timing in the kernel

| | |
|---|---|
| State | todo |
| Owner | unassigned |
| Branch | `task/KMV-06` (worktree `~/wt/KMV-06`) |
| Priority | tier 3 of 4 (2026-11-26 ranking) |
| Category | Userland -> kernel |
| Value / complexity | 3/5 / 4/5 |
| Estimate | 4-6 agent-days |
| Phone use | heavy |
| Owner needed | no |
| Depends on | nothing |
| Overlaps (coordinate) | MED-04a/b, MED-05, KMV-05 |
| Kernel changes | commits on `task/KMV-06` in `xnu/src` (no patch numbers any more); old reserved range 1690-1699 |

## Read
- claude/redfin-status-2026-11-19-camera.md
- claude/redfin-camera-plan-2026-11-18.md

## Where it stands (2026-11-26; verify on the phone before relying on it)
The camera plug-in (userland, in mediaserverd) runs AE/AWB/AF and writes exposure/gain/focus to the sensors through our camera device; timing vs frame boundaries is best effort. On an iPhone the ISP firmware runs 3A and applies sensor settings at frame boundaries (no userland timing). Private kernel line (IFE work) only.

## Goal
The kernel applies sensor exposure/gain/focus at the right frame boundary (from IFE SOF/EPOCH IRQs, with the sensor's own group-hold), from a per-frame request queue the plug-in fills; AE/AWB statistics come from the IFE stats buses if available, else the current path.

## Steps
1. Map the current control path (plug-in -> device -> I2C/CCI writes) and its timing.
2. Request queue + IRQ-time apply with group hold; frame metadata (exposure/gain actually used) returned per frame.
3. Check: no exposure flicker during AE convergence, Live Photo/video timestamps unchanged, tap-to-focus responsive.

## Done when
Stable AE convergence in video (owner glance) and per-frame metadata correct.

## Out of scope
Full 3A in firmware.

## Result log
