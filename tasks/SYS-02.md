# SYS-02: Root-cause the spontaneous resets

| | |
|---|---|
| State | done |
| Owner | mcp |
| Branch | `task/SYS-02` (worktree `~/wt/SYS-02`) |
| Priority | tier 2 of 4 (2026-11-26 ranking) |
| Category | Implemented, not finished/validated |
| Value / complexity | 5/5 / 4/5 |
| Estimate | 3-10 (waits for resets) agent-days |
| Phone use | light |
| Owner needed | no |
| Depends on | SYS-01 (helps, not required) |
| Overlaps (coordinate) | SYS-01 |
| Earlier work | in main (xnu/src): patch 1410 |
| Kernel changes | commits on `task/SYS-02` in `xnu/src` |

## Read
- claude/redfin-status-2026-11-25-phase2-env.md
- claude/redfin-status-2026-11-26-ui90-mem.md (silent freeze at ~598 s)

## Where it stands (2026-11-26; verify on the phone before relying on it)
Resets into fastboot without panic text at random uptimes (63 s to 10236 s), both instant and progressive shapes. Hypothesis: a CPU stuck in an MMIO access to an unclocked/unpowered block, others pile up, APSS WDT bites. 1311 stall detector (heartbeats + per-CPU MMIO breadcrumbs), 1312 WDT bark at 20 s, 1313 netlog are in place. Collector: tools-claude/netlog-rx.py -> PF/logs/netlog-*.txt and logs/netlog-stall.txt. Owner decision: find it by analysis, no soak tests.

## Goal
Name the block/driver whose access hangs (or rule the hypothesis out) and land a fix or a guard.

## Steps
1. Check the collector is running (logs/netlog-rx.out). If not, restart it with the command in the status doc.
2. Go through every reset captured since 2026-11-25 (netlog files whose last line is not a planned reboot; logs/netlog-stall.txt). For each: last line host time, overdue heartbeat, per-CPU breadcrumbs, which CPUs didn't answer the IPI ping, bark dump if any.
3. Cross-check with the breadcrumb coverage: list MMIO paths that are NOT breadcrumbed (e.g. UFS, IPA, QUP/SPI for the fingerprint sensor, display DSI, camera, Venus) and add breadcrumbs for the likely ones.
4. If GPU (a6_rd/wr) or GPU-dcvs is implicated, follow it into the GPU code.
5. Don't run soaks. Use the phone normally for other briefs and let resets come; check the logs when they do.

## Done when
A reset explained by a breadcrumb/bark dump with a fix or guard on task/SYS-02, or a report with the evidence gathered and the next instrumentation added.

## Stop and report if
Don't run long soak tests (owner decision). Don't compare against old kernels (raud28).


## Result log

- 2026-11-29 21:22 migration: the report below moved here from agent/briefs/2026-11-26/results/SYS-02.md; state paused: in progress when the session ended; two real panics symbolized, see the report

### Report


- **Outcome**: in progress — analyzed all post-11-25 `netlog-*.txt` captures, found and symbolized **two real kernel panics** (including a live `rint1129` `pmap_assert_free` panic on a low-bank `xram` page at `21:10:49` today), and added remaining MMIO stall breadcrumbs on `wq/SYS-02` (patch `1410`).

#### Captured Reset Analysis (`netlog-*.txt` & `logs/crashes/`)
- Collector `netlog-rx.py` is running (`UDP 6666`, `logs/netlog-rx.out`).
- **2026-11-29 21:10:49 (`netlog-20261129-204125.txt`, `rint1129`, uptime `1818.281 s`):**
  - Caught cleanly by `1327` panic netlog (`SWEET NETLOG: panic flush`, no stall/WDT bark — direct kernel panic):
  - `panic(cpu 7 caller 0xfffffe00075223a4): pmap_assert_free: Found at least one mapping to 0xb8784000. First PTEP (0xfffffdf00d46a780) is a Kernel CPU mapping (pmap: 0xfffffe0007dca730) @pmap.c:2812`
  - Panicked task: `pid 65 backboardd` (`tid 12063`).
  - Symbolized backtrace: `_pmap_assert_free+0x1b4` ← `_vm_page_grab_options+0x438` ← `_vm_page_alloc+0x30` ← `_vm_fault_internal+0x2174` ← `_copyout+0x70` ← `_vm_map_copyout_kernel_buffer+0x16c` ← `_ipc_kmsg_copyout+0x654`.
  - **Significance:** `0xb8784000` is a low-bank `xram` page (`0xb8654000+`) returned to XNU's VM free list while still mapped in `kernel_pmap` (`0xfffffe0007dca730`). Likely GPU/IOSurface/display `ml_io_map`/kernel mapping not unmapped before page release.
- **2026-11-27 10:55:13 (`netlog-20261127-105502.txt`, uptime `1179.157 s`):**
  - `panic(cpu 4 caller 0xfffffe000742a920): thread already waiting on 0xfffffe3da5124bd8 @waitq.c:1350` immediately after `SWEET NFC: com.apple.uart.stockholm: CLOSE (nfcd, unit 1)`.
- **2026-11-26 / 2026-11-27 silent resets (`netlog-20261126-231458.txt` @ `1812 s`, `netlog-20261126-234612.txt` @ `1970 s`, `fastboot-1027` @ `25206 s`):**
  - All occurred **before** `1327` (`panic` netlog flush) and `1400` (`WARM_RESET` LASTLOG survival), so no panic/bark text survived; `netlog-stall.txt` shows 0 stall dumps prior to `1327`.

#### Breadcrumb Coverage & Changes
- Already breadcrumbed by `1311`/`1327`: `sweet_usb`, `sweet_wlan`, `sweet_ipa`, `sweet_ufs`, `sweet_bb` (IPCC/TCSR), `SweetFramebuffer` (DSI), `sweet_cpufreq`, `sweet_gpu`, `sweet_spmi`, `sweet_thermal`.
- Added on branch `wq/SYS-02` (local only, based on `int-1129` @ `69451a29d4`):
  - Patch: `xnu/patches/1410-redfin-mmio-breadcrumbs-cam-fpc-rpmh-vmmu.patch` (dry-run verified against XNU; bundled to `agent/stage/wq-SYS-02.bundle`).
  - Covers `sweet_cam.c` (`cam_rd`/`cam_wr`), `sweet_fpc.c` (`fpc_rd`/`fpc_wr`), `sweet_rpmh.c` (`rpmh_rd`/`rpmh_wr`), and `sweet_vmmu.c` (`vmmu_tlb`).

#### Open Issues / Handoffs
- **`NEEDS GEMINI`:** Investigate `pmap_assert_free` on low-bank `xram` page `0xb8784000` (`kernel_pmap`, `pid 65 backboardd`, `netlog-20261129-204125.txt` L46769–46847) — a kernel CPU mapping survived after the physical page was freed back to the VM free list (check GPU/IOSurface/display `xram` mapping teardown).
- **NFC waitq panic:** `sweet_nfc.c` close path triggered `thread already waiting @waitq.c:1350` on `2026-11-27 10:55:13` — audit `sweet_nfc.c` wakeup/sleep channel use when `nfcd` closes `com.apple.uart.stockholm`.
- **No soak tests run** (per brief). With `1327` panic netlog + `1400` WARM_RESET LASTLOG + `1410` breadcrumbs, any future spontaneous reset will leave both a live netlog and a surviving `alt_ramoops` record.
- 2026-12-01 00:48 mcp [rint01 (11CF56F3)]: Root-caused both open panics: (1) 2026-11-29 pmap_assert_free on 0xb8784000 (UUID 89361010) was sweet_pmem.c:pm_io() caching a 2 MB VM_WIMG_IO window (0xb8600000..0xb8800000) across the non-2MB-aligned alt_ramoops/xram edge at 0xb8654000, leaving kernel_pmap PTEs in pv_head_table for VM-managed low-bank xram pages; (2) 2026-11-27 waitq.c:1350 panic (UUID D125F92F) symbolized to _link_thread -> _sweet_ipcc_drain -> _lck_mtx_lock_contended, already fixed in main by 7a475085 (1328). Fixed on task/SYS-02 (7dea260e, ~/wt/SYS-02): clip pm_io() windows at managed RAM boundaries (pmap_has_managed_page/pmap_valid_address) and drop v1 fMaps before md->complete() in SweetAccelerator.cpp. Built builds/xnu/task_SYS-02-7dea260ea1 (ISA check ok, sha256 e88b5d1c1208dfac, 11 s). Next: RAM-boot, verify lastlog.sh /dev/pmem read + 10 min smoke test, then merge task/SYS-02 into main.
- 2026-12-01 01:04 mcp [rsys02 (E44DB69C)]: Smoke test passed on rsys02 (builds/xnu/task_SYS-02-7dea260ea1, kern.uuid E44DB69C-5270-39E1-9038-88BAA2C1D64B, verified): uptime 622.9 s (>10 min), panic 0, 0 new CRASH lines (only baseline driverkitd[76] sig 9 at 47.420 s), temp max 43.8 C, cpu 2.5%, thermal 0. Verified /dev/pmem boundary reads across alt_ramoops/xram (lastlog.sh --current 902378 B + 4 KB reads at 0xb863f000, 0xb8650000, 0xb8654000), display/touch (pa wake ok, frames 226 -> 431 -> 1974), Wi-Fi (nettest dns 41 ms, tcp :80 31 ms, https HTTP 200 300 ms), BT ready 1, sensors 6/6, loc kernel 1, modem up 2, no new Metal fallbacks. Phone lease released (pa end). Merge of task/SYS-02 (7dea260e) into main deferred because ~/ios-redfin has unrelated staged deletions (tools/agent/phone-agent.sh.mon, tools/agent/state-agent-patch.py, tools/state.py) and local edits; ready to merge once ~/ios-redfin is clean.
- 2026-12-08 17:16 SYS-02/mcp [rsv05c (68A93C14)]: Cherry-picked 7dea260e onto main as 430db0f1 (clean apply on sweet_pmem.c + SweetAccelerator.cpp). Verified all 117 December netlogs (2026-12-01..08) and netlog-stall.txt: zero unexplained spontaneous resets or WDT barks/bites, 29 multi-hour runs (up to 17.5 h) ending cleanly. Closing per owner.
