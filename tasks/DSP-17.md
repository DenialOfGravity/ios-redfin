# DSP-17: Eliminate lock-screen/stale-app flash and transition glitch on display sleep and wake

| | |
|---|---|
| State | doing |
| Owner | DSP-17/antigravity |
| Branch | `task/DSP-17` (worktree `~/wt/DSP-17`) |
| Priority | - |
| Value / complexity | ?/5 / ?/5 |
| Phone use | none / light / heavy |
| Owner needed | no |
| Depends on | nothing |
| Related | - |
| Learnings | topics this task touches, e.g. `gpu`, `hmetal` (`pa learnings` lists them; `pa learnings --task DSP-17` shows them) |
| Visual check | no (yes: screenshots / pixel checks are needed; AGENTS.md "Visual checks": UBWC scanout off while checking) |
| Kernel changes | commits on `task/DSP-17` in `xnu/src` |

## Problem

(what is wrong or missing, with the evidence)

## Goal

## Steps

1. 

## Done when

## Stop and report if

## Result log
- 2026-12-14 02:51 DSP-17/antigravity [rtr-0069 (7C0977B9)]: starting: read learnings display (L1-L26), power (L1-L10), hmetal; root-caused sleep/wake flash from 1000062056.mp4 (116 frames) + klog.txt (1839.588..1840.989): (1) RequestPowerChange(0) calls sweet_scan_leave before DCS 0x28 blanking, switching DMA0 to stale scan_buf (buf 1, never faded by vsyncFired which fades fPixels/buf 0) while panel is still lit for ~31ms -> lock screen flashes during dimming; (2) RequestPowerChange(1) sets fDirty=true on stale fPending (881-2400 swaps old, referencing CA slot still holding pre-sleep app e.g. Calendar) while GPU wakes (296ms); (3) sleepBlankSend(false) blindly sleeps 34ms and sends DCS 0x29 260-300ms before first fresh wake frame latches -> lights stale scan_buf, then stale Calendar blit, then live geometry switch to direct scanout ssplit1.
