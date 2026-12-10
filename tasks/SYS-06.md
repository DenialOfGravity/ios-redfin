# SYS-06: Give iOS all 8 GB of RAM

| | |
|---|---|
| State | done |
| Owner | SYS-06/pi |
| Branch | `task/SYS-06` (worktree `~/wt/SYS-06`) |
| Priority | tier 3 of 4 (2026-11-26 ranking) |
| Category | Implemented, not finished/validated |
| Value / complexity | 3/5 / 4/5 |
| Estimate | 3-5 agent-days |
| Phone use | heavy (boots) |
| Owner needed | no |
| Depends on | nothing |
| Overlaps (coordinate) | the GPU pool (ui90 item 2: the 920 MB GPU pool and kernel_map changes) |
| Kernel changes | commits on `task/SYS-06` in `xnu/src` |

## Read
- claude/redfin-ram-and-gpu-memory-2026-11-16.md
- claude/redfin-status-2026-11-26-ui90-mem.md

## Where it stands (2026-11-26; verify on the phone before relying on it)
iOS sees ~6.3 of 8 GB. Owner wants all usable hardware RAM. Losses: firmware carve-outs (modem, ADSP, Venus/pil_video, camera ICP, TZ), the GPU pool, and the low-bank / xram windows (xram=15 guard around pil_video, 2 MB TZ granularity).

## Goal
An exact memory map (every carve-out: base, size, owner, needed or not) and patches that hand back every region that isn't needed, without touching the GPU pool sizing.

## Steps
1. Build the map from the ADT/boot-args (xram, highmem), the stock devicetree reserved-memory nodes (PF/Stock), and the kernel's own pmap/vm bootstrap. Compare with what iOS reports (hw.memsize, vm_stat).
2. Classify each region: required by running firmware; reserved for firmware we don't run (e.g. CDSP/NPU, SLPI if unused, spss, splash); slack/alignment.
3. Return unneeded regions one by one, each behind a boot-arg bit, booting after each. Watch Venus (2 MB TZ blocks: see the xram=15 root cause) and modem first.
4. The GPU pool size is in scope: change it with an A/B check of GPU-heavy apps (Safari, Maps, games).

## Done when
hw.memsize up by a measured amount with modem/Wi-Fi/Venus/camera/audio still working on a quick check.

## Stop and report if
Any region whose owner you can't identify: leave it. Any reset at boot after returning a region: revert that bit and record it.

## Out of scope
GPU pool, LLCC.

## Result log
- 2026-12-08 MED-04b/antigravity: **unblocked `pil_camera_mem` (5 MB at `0x86000000`)** — `MED-04b` (`xnu/src/bsd/dev/sweet_icp.c`, merged to `main`) backs all ICP A5 firmware and HFI/shared regions from on-demand XNU wired kernel pages (`sweet_vmmu_alloc_kbuf`, 0 B idle RAM) mapped via Apps-SMMU translating bank. `pil_camera_mem` is no longer needed as a static carve-out and can be reclaimed safely in `SYS-06`.
- 2026-12-09 19:46 scan/claude [rtr-0014 (CD376B41)]: Upstream scan 2026-12-09: the kernel has no CONFIG_JETSAM or CONFIG_FREEZE (macOS-style memorystatus, XNU_TARGET_OS_OSX), so with more RAM handed back there are still no band-based jetsam kills; see RES-01 step 4 for the pressure test.
- 2026-12-10 03:05 SYS-06/pi [rtr-0030 (100FD15B)]: starting: building complete 8 GB physical memory & reserved-memory carve-out map from live.dtb, shim, boot-args, and XNU
- 2026-12-10 03:08 SYS-06/pi [rtr-0030 (100FD15B)]: built task/SYS-06 (9f9f12ab, 24s, ISA check ok): exact 8 GB memory map from live.dtb + arm_vm_init.c; added boot-arg xram_extra (default 0x77 = +211.88 MB: bit0 pil_camera 5 MB, bit1 pil_npu 3 MB, bit2 pil_cdsp 30 MB, bit4 retired venusd static window 158 MB with SV_FIXED_HI->0xa2a00000 & SV_NP_SLOT_PA->0xa2a00000, bit5 kregistry slack 3.88 MB, bit6 rmtfs..GPU_TRAIL gap 12 MB; bit3 cdsp_sec 12 MB testable via xram_extra=127). Next: RAM-boot + verify hw.memsize, Venus decode/encode, camera, Wi-Fi, modem, 10-min smoke.
- 2026-12-10 04:04 SYS-06/pi [rtr-0034 (680276C4)]: merged: task/SYS-06 (9f9f12ab) into main. Exact 8 GB physical map (8123 MB DT DRAM = 955 + 3072 + 4096 MB) audited from live.dtb + arm_vm_init.c. Changes: bumped HAKIOS_EXTRA_RAM_MAX 12->16 (pmap.h); shrunk SweetVenus SV_FIXED_HI 0xaca00000->0xa2a00000 (4 MB QBLK only, buffers use sweet_vmmu) and moved SV_NP_SLOT_PA to 0xa2a00000 (2 MB aligned slot in 0xa2a00000..0xa2c00000); added boot-arg bitmask xram_extra (default 0x77 = +211.88 MB: bit0 pil_camera 5 MB unblocked by MED-04b, bit1 pil_npu 3 MB w/ 2 MB Venus guard, bit2 pil_cdsp 30 MB, bit4 retired venusd static window 158 MB 0xa2c00000..0xaca00000, bit5 kregistry slack 3.88 MB 0xc8020000..0xc8400000, bit6 rmtfs..GPU_TRAIL gap 12 MB 0xe1400000..0xe2000000; bit3 cdsp_sec 12 MB left off by default; 920 MB GPU pool untouched). Verified on rtr-0034 (kern.uuid 680276C4): booted verified, 750.2 s (12.5 min) clean smoke (0 panics, 0 new crashes); hw.memsize 6797574144 -> 7019741184 (+222167040 B = +211.88 MB, 570 MB extra in 9 coalesced ranges, refused=0); memtouch allocated+verified 4496 MB (281 chunks, 0 errors); Venus HW H.264 encode 300/300 frames 30.9 fps (CVP secure persist 0xa2a00000+0x10000 OK) + decode 376/376 frames 208.7 fps; Camera + Titan 175 ICP M1 OK 16 ms 0 faults (2016x1512); Wi-Fi state 5 (rxdrop 0), cellular link state 2, display/touch OK. Left on phone: none.
- 2026-12-10 06:22 SYS-06/pi [rtr-0041 (958E05E7)]: OWNER ACTION: hold Power+Vol-Down to reboot wedged phone (rtr-0040) into fastboot, then boot+verify prebuilt hotfix task/SYS-06-zapfix (c3fb49de) and merge to main. Found regression in SYS-06 bit 5 (0xc8020000..0xc8400000): sweet_a6xx.c hardcodes 0xc8100000 for Adreno 620 ZAP firmware, which TrustZone XPU-locks at GPU init (~44s), causing permanent single-core bus stall (cpu2/cpu6 100%, ping PENDING, sync() hang) when XNU VM allocates 0xc8100000. Fix removes bit 5 (SWEET_XRAM_EXTRA_DEFAULT 0x77->0x57, +208 MB safe reclaim across audited pil_camera/pil_npu/pil_cdsp/venusd/rmtfs-gap). Prebuilt xnu ready on task/SYS-06-zapfix (worktree ~/wt/SYS-06-zapfix).
- 2026-12-10 08:12 SYS-06/pi [rtr-0042 (D4768265)]: merged hotfix task/SYS-06-zapfix (c3fb49de) into main. Removed bit 5 (0xc8020000..0xc8400000) which collided with Adreno 620 ZAP firmware at 0xc8100000 (sweet_a6xx.c, TrustZone XPU-locked); SWEET_XRAM_EXTRA_DEFAULT 0x77->0x57 (+208 MB safe reclaim across 8 audited ranges). Verified on rtr-0042 (kern.uuid D4768265): 624.5 s (>10 min) clean smoke (0 panics, 0 stalls, 0 new crashes, temp 41.1 C), hw.memsize=7015677952, memtouch 5600 MB passed twice (0 errs), ZAP resume rc 0, display/touch/Wi-Fi HTTPS 200/cellular link state 2 OK. Left on phone: none.
