# DSP-17: Eliminate lock-screen/stale-app flash and transition glitch on display sleep and wake

| | |
|---|---|
| State | done |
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
- 2026-12-14 03:07 DSP-17/antigravity [rtr-0070 (8AB472D3)]: verified on rtr-0070 (task/DSP-17@a4bd31b6, kern.uuid 8AB472D3-1B5E-363F-8FA2-D29864989385): 8 live sleep/wake cycles (GPU-awake 0.5s sleep -> 133 ms latch + DCS 0x29 at level 9; GPU-slumber 1.2-3.5s sleep -> 328-339 ms latch + DCS 0x29; sleep_blank=3 DCS 0x10/0x11 -> 218 ms latch). Every sleep blanks (DCS 0x28 + 0x51 0) before restore-dma0 + zeroed buf 0; every wake has 0 stale fPending presents and holds DCS 0x29 until scanout ssplit1 latches + 1 INTF1 frame. 0 NO DMA DONE, 0 timeouts, 0 panics. Left rtr-0070 running awake for owner visual verification before merging task/DSP-17 to main.
- 2026-12-14 03:18 DSP-17/antigravity [rtr-0070 (8AB472D3)]: merged: task/DSP-17 (a4bd31b6) into main (b5b2dad3), not pushed; owner visually verified clean sleep/wake on rtr-0070 (17.9 min uptime, 0 panics, merge-check ok)
