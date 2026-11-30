# SYS-06: Give iOS all 8 GB of RAM

| | |
|---|---|
| State | todo |
| Owner | unassigned |
| Branch | `task/SYS-06` (worktree `~/wt/SYS-06`) |
| Priority | tier 3 of 4 (2026-11-26 ranking) |
| Category | Implemented, not finished/validated |
| Value / complexity | 3/5 / 4/5 |
| Estimate | 3-5 agent-days |
| Phone use | heavy (boots) |
| Owner needed | no |
| Depends on | nothing |
| Overlaps (coordinate) | Gemini (GPU pool, ui90 item 2: the 920 MB GPU pool and kernel_map changes) |
| Kernel changes | commits on `task/SYS-06` in `xnu/src` (no patch numbers any more); old reserved range 1420-1429 |

## Read
- claude/redfin-ram-and-gpu-memory-2026-11-16.md
- claude/redfin-status-2026-11-26-ui90-mem.md

## Where it stands (2026-11-26; verify on the phone before relying on it)
iOS sees ~6.3 of 8 GB. Owner wants all usable hardware RAM. Losses: firmware carve-outs (modem, ADSP, Venus/pil_video, camera ICP, TZ), the GPU pool (Gemini's), and the low-bank / xram windows (xram=15 guard around pil_video, 2 MB TZ granularity).

## Goal
An exact memory map (every carve-out: base, size, owner, needed or not) and patches that hand back every region that isn't needed, without touching the GPU pool sizing.

## Steps
1. Build the map from the ADT/boot-args (xram, highmem), the stock devicetree reserved-memory nodes (PF/Stock), and the kernel's own pmap/vm bootstrap. Compare with what iOS reports (hw.memsize, vm_stat).
2. Classify each region: required by running firmware; reserved for firmware we don't run (e.g. CDSP/NPU, SLPI if unused, spss, splash); slack/alignment.
3. Return unneeded regions one by one, each behind a boot-arg bit, booting after each. Watch Venus (2 MB TZ blocks: see the xram=15 root cause) and modem first.
4. GPU pool size is Gemini's: report the number, don't change it.

## Done when
hw.memsize up by a measured amount with modem/Wi-Fi/Venus/camera/audio still working on a quick check.

## Stop and report if
Any region whose owner you can't identify: leave it. Any reset at boot after returning a region: revert that bit and record it.

## Out of scope
GPU pool, LLCC.

## Result log
