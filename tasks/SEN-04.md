# SEN-04: Torch: UI state sync + shared SPMI lock

| | |
|---|---|
| State | todo |
| Owner | unassigned |
| Branch | `task/SEN-04` (worktree `~/wt/SEN-04`) |
| Priority | tier 3 of 4 (2026-11-26 ranking) |
| Category | Implemented, not finished/validated |
| Value / complexity | 2/5 / 2/5 |
| Estimate | 1 agent-days |
| Phone use | light |
| Owner needed | no |
| Depends on | nothing |
| Overlaps (coordinate) | none |
| Kernel changes | commits on `task/SEN-04` in `xnu/src` (no patch numbers any more); old reserved range 1540-1549 |

## Read
- claude/redfin-later-list.md (Torch entries)

## Where it stands (2026-11-26; verify on the phone before relying on it)
(1) When the kernel's torch auto-off fires (timer/thermal/30-min cap) the Control Centre still shows the torch on: nothing reports torch-off back to CMCapture/AVFlashlight. (2) Boot race: sweet_torch and sweet keys read the PM8150L over SPMI at the same moment and get each other's values (fake volume presses, torch ENXIO for the boot). A '1062 SPMI/torch race fix' landed 11-09: check whether it added a shared lock for ALL sweet SPMI users.

## Goal
One SPMI lock for every sweet driver; torch state changes from the kernel reach iOS.

## Steps
1. `ctx grep spmi` across bsd/dev/sweet_*: list SPMI users and their locking.
2. Single shared lock (or the existing one used everywhere).
3. Torch-off notification: the camera plug-in (RedwoodAudio.driver camera part? check `ctx find TorchLevel`) pushes TorchLevel=0 / torch-active=false when the kernel turns it off.

## Done when
Torch auto-off updates the Control Centre button; 3 boots without fake key presses.

## Result log
