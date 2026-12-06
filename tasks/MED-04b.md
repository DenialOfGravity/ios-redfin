# MED-04b: Camera back end M1: ICP alive

| | |
|---|---|
| State | doing |
| Owner | MED-04b/gemini |
| Branch | `task/MED-04b` (worktree `~/wt/MED-04b`) |
| Priority | tier 3 of 4 (2026-11-26 ranking) |
| Category | Not implemented |
| Value / complexity | 4/5 / 5/5 |
| Estimate | 5-7 agent-days |
| Phone use | heavy |
| Owner needed | no |
| Depends on | MED-04a |
| Overlaps (coordinate) | SYS-06 (ICP carve-out) |
| Kernel changes | commits on `task/MED-04b` in `xnu/src` |

## Read
- claude/redfin-camera-hw-isp-research-2026-11-18.md
- MED-04a result

## Where it stands (2026-11-26; verify on the phone before relying on it)
See MED-04a. Private kernel line only.

## Goal
The ICP (A5) firmware boots under our kernel and answers HFI SYS_INIT + PING; then one IPE handle created.

## Steps
1. Load CAMERA_ICP.elf (from the phone's firmware partition copy on the PC, not git) into its carve-out, set up the ICP CSR/HFI queues per the public camera-kernel layout.
2. PING round trip; then IPEBPS_CREATE_HANDLE.
3. Keep it behind kern.sweet_icp (risky: ICP faults can reset the phone); default it on once verified.

## Done when
PING reply logged; handle created.

## Stop and report if
Any secure-boot/TZ authentication failure on firmware load: stop and report (don't try to bypass TZ).

## Out of scope
M2/M3.

## Result log
- 2026-12-06 01:45 MED-04b/gemini [rdsp06h (C2481E92)]: starting (desk research, no phone lease): auditing M1 icpctl, XNU sweet_vmmu/sweet_cam/sweet_venus, carve-outs/SYS-06 overlap, and designing kern.sweet_icp kernel driver architecture
