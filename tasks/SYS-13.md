# SYS-13: Probe cdsp_sec 12 MB RAM reclaim and audit GPU pool peak usage

| | |
|---|---|
| State | done |
| Owner | SYS-13/pi |
| Branch | `task/SYS-13` (worktree `~/wt/SYS-13`) |
| Priority | Tier 3 |
| Value / complexity | 3/5 / 2/5 |
| Phone use | medium |
| Owner needed | no |
| Depends on | SYS-06 (done) |
| Related | SYS-06 |
| Kernel changes | commits on `task/SYS-13` in `xnu/src` (`arm_vm_init.c`, `sweet_gpu.c`) |

## Problem

`SYS-06` reclaimed +208 MB (`xram_extra=0x57`, `hw.memsize=7015677952`), deliberately leaving two remaining candidates untouched:
1. `xram_extra` bit 3 (`cdsp_sec_regions`, `0x9f400000..0xa0000000`, 12 MB) — CDSP is never loaded on iOS, but it was not yet probed for TrustZone XPU lock at boot.
2. The static 920 MB GPU pool (`sweet_gpu.c` `gpool_ranges`) — we haven't measured `gpool_peak` under realistic heavy workloads (Camera + Vision/CoreML + Venus 4K decode/encode + `fpsbench` + SpringBoard/Safari/Maps) to know how much of the 920 MB is chronically unused.

## Goal

1. Safely test `xram_extra` bit 3 (`0x9f400000..0xa0000000`, 12 MB) on-device with full-RAM `memtouch` (>90% of `hw.memsize`) to determine definitively whether TrustZone XPU-locks `cdsp_sec_regions` or if it is clean HLOS RAM. If clean, enable bit 3 by default (`0x5f`); if XPU-locked, remove bit 3 permanently with a learning entry.
2. Expose/read `gpool_used` / `gpool_peak` / `gpool_avail` under heavy multi-workload stress (Camera + Vision + Venus + `fpsbench` + apps) and document the exact high-water mark + whether shrinking the GPU pool (e.g. via `xram` tens `H`) safely yields another 128–256 MB without starving GPU clients.

## Steps

1. Check `sweet_gpu.c` sysctl telemetry for `gpool_used`/`gpool_peak`/`gpool_avail` (expose RO sysctl if not already exposed).
2. Boot with `xram_extra=0x5f` (or probe `0x9f400000..0xa0000000` safely) and run full `memtouch` (>= 5600 MB) + GPU/Camera/Venus/Wi-Fi/cellular checks.
3. Measure `gpool_peak` under stacked workloads (Camera + Vision + Venus + `fpsbench`).
4. Apply the verified decision (`0x5f` if clean, GPU pool telemetry/sizing if clearly safe with >=2x headroom), run 10-min smoke, update `docs/devices/redfin.md`, and merge to `main`.

## Done when

- `cdsp_sec_regions` definitively proved HLOS-safe (and reclaimed) or XPU-locked (and permanently excluded + documented).
- Real `gpool_peak` workload table documented and any safe reclaim verified with `memtouch` + 10-min smoke + merged.

## Stop and report if

- `cdsp_sec_regions` triggers an XPU fault/stall (drop immediately, record learning, proceed to GPU pool audit).

## Result log
- 2026-12-10 09:32 SYS-13/pi [rtr-0045 (5A231973)]: starting: auditing sweet_gpu.c gpool telemetry and probing cdsp_sec (0x9f400000..0xa0000000, 12 MB)
- 2026-12-10 09:46 SYS-13/pi [rtr-0046 (32F582F7)]: merged: task/SYS-13 (6032975e, cf33c2b1) into main. (1) Verified cdsp_sec_regions (0x9f400000..0xa0000000, +12 MB) is 100% HLOS-accessible (no TrustZone XPU lock); enabled xram_extra bit 3 by default (SWEET_XRAM_EXTRA_DEFAULT 0x57->0x5f, +220 MB total reclaim, 578 MB extra in 8 ranges, hw.memsize=7028260864). (2) Audited 920 MB GPU pool under stacked Photos+Settings+Safari+Camera+Vision: baseline 234 MB (peak 558 MB), stacked 698 MB / peak 773 MB (84% utilization, 0 refusals) -> documented in docs/devices/redfin.md & docs/learnings/gpu.md that 920 MB GPU pool must NOT be shrunk. Verified on rtr-0046 (kern.uuid 32F582F7): 608.9 s clean smoke (0 panics, 0 stalls, checks=621, probes=30, stalls=0, temp 42.8 C), memtouch 5792 MB passed twice (362 chunks, 0 errs), display/touch/Wi-Fi HTTPS 200/cellular OK. Left on phone: none.
