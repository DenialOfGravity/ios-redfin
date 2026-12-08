# MED-04b: Camera back end M1: ICP alive

| | |
|---|---|
| State | done |
| Owner | MED-04b/antigravity |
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

### Report: M1 Kernel Architecture & Pre-Implementation Audit (2026-12-06, desk-only)

Audited the proven M1 userland prototype (`~/wt/cam-icp/phone/icp/{icp.h,icp_hw.c}`, 2026-11-21) against live `main` XNU (`sweet_cam.c`, `sweet_vmmu.c`, `sweet_venus.c`, `arm_vm_init.c`, `pe_fiq.c`, `state/redfin.toml`, and the `private/camera/kernel/series` IFE overlay). Five key findings shape the `MED-04b` kernel implementation (`xnu/src/bsd/dev/sweet_icp.c`):

1. **Memory & `xram=15` / `SYS-06` compatibility (no carve-outs needed):**
   - `icpctl` hardcoded `pil_camera` (`0x86000000`, 5 MB), `pil_npu` (`0x86500000`, 5 MB), and `pil_cdsp` (`0x87400000`, 30 MB). Today's `state/redfin.toml` boots with **`xram=15`**, where `pil_npu` and `pil_cdsp` (`tier=2` in `arm_vm_init.c:403,406`) **already belong to XNU** — reusing those PAs would corrupt kernel RAM.
   - `CAMERA_ICP.elf` is unsigned (no TZ/PIL auth) and has zero hardcoded references to `0x86000000`; every A5/BPS/IPE access goes through the translating apps-SMMU bank (4 KB LPAE pages, 32-bit IOVAs).
   - **Design:** Allocate all ICP regions on demand from XNU wired kernel memory (`sweet_vmmu_alloc_kbuf` / `IOBufferMemoryDescriptor` 4 KB page walk, zero RAM used when idle) and map them into ICP's translating SMMU bank at the Linux IOVAs (`0x0` fw 5 MB, `0x07400000` HFI 1 MB, `0x07800000` shbuf 2 MB, `0x10a00000` secheap 1 MB, `0x10b00000` QDSS 1 MB). This works at **all `xram` tiers** and **unblocks `SYS-06`** to reclaim `pil_camera_mem` (5 MB). Keep an optional debug fallback (`kern.sweet_icp_pil_fw=1`) to map `0x86000000` for A/B isolation if needed during bring-up.

2. **Shared Titan clock / PLL0 / GDSC / TBU collision with `sweet_cam.c` (prerequisite refactor):**
   - `sweet_cam.c` and ICP share `mnoc_sf_0_tbu` (`0x17d054`), `CAMCC_GDSC_CLK` (`0xad0c1a0`), `TITAN_GDSCR` (`0xad0c1c4`), `GCC_CAMERA_{HF_AXI,SF_AXI,XO}` (`0x10b028/2c/3c`), **`CAMCC PLL0`** (`0xad00000`, identical 1200 MHz `L=0x3e, alpha=0x8000`), `slow_ahb` (`0x7058`, 80 MHz), `camnoc_axi` (`0xc12c`, 150 MHz), `cpas_ahb` (`0xc124`), and `camnoc_axi` branch (`0xc148`).
   - Currently `sweet_cam.c` tracks these with unrefcounted booleans, aborts with `give_up("PLL0 in use")` if PLL0 is already on, and powers down `TITAN_GDSCR` + `PLL0` on camera close (`sweet_cam.c:1594-1596`) — which would kill a running A5.
   - **Fix:** Add lock-protected, refcounted `sweet_cam_common_get()` / `sweet_cam_common_put()` in `sweet_cam.c` (sharing its `cm.gcc` and `cap.camcc` mappings so `CAMCC` is never double-mapped). Exclusive ICP-only domains (`PLL1` 600->300 MHz, `GDSC_BPS/IPE0/IPE1`, `fast_ahb` 100 MHz, `icp` 400 MHz, `core_ahb`, `camnoc_dcd_xo`, `bps`/`ipe` RCGs & branches) stay inside `sweet_icp.c`. Confirmed zero conflict with `1257-redfin-ife-pixel-path.patch` (which only owns `PLL3` + `IFE0`).

3. **Apps-SMMU translating bank & SMR allocation (`0x15000000`):**
   - Dynamically claim 1 unused CB (`!(used & bit) && !(SCTLR & 1) && CBAR == 0`, serialized against `sweet_cam.c`'s bypass CB scan) and 8 free SMR slots for the 8 ICP SID entries (`0x1042`, `0x11a0`, `0x1220`, `0x1300/m0x20`, `0x1180`, `0x1200`, `0x11e0`, `0x1260`; none overlap IFE `0x820..0xd40`, Venus CB5, or MDP CB2).
   - Build 4 KB LPAE `L1->L2->L3` page tables via `kmem_alloc_contig` (same `mdp_table()` / `MAIR0=0xf404ff44` / `TCR=0x00803519` / `TCR2=0x00038011` / `SCTLR=0x00001127` pattern as `sweet_vmmu.c`).
   - **Critical M1 rule:** Firmware pages (`IOVA 0..5 MB`) MUST set **`AP=00` (privileged-only, L3 PTE bit 6 cleared)**; `AP=01` implies `PXN` and faults on A5's first instruction fetch (`FSR 0x408, FSYNR0 0x63`). HFI/shared pages use attr 0 (NC) + explicit `clean_dcache`/`invalidate_dcache` around queue updates.

4. **GIC SPI 463 IRQ & HFI queue details:**
   - `xnu/src/pexpert/arm/pe_fiq.c` already exports `sweet_spi_attach(intid, edge, fn, arg)` with `SWEET_SPI_MAX = 1020`. ICP's IRQ is GIC SPI 463 (edge) -> `intid = 495`, `edge = true`. ISR clears `A5_SIERRA + 0x1c -> 0x18` and wakes `icp_msg_wait`. Keep polling fallback (1 ms) behind `kern.sweet_icp_irq` so a missed IRQ never hangs M1.
   - HFI queue header stride is **956 bytes (`0x3bc`)**, not 1020 (verified in M1 from firmware DWARF); enable `gcc_camera_xo` (`0x10b03c`) before booting A5 to avoid `"ICP SS WD Timeout"`; `gcc_camera_{hf,sf}_axi` must come up *after* `titan_top_gdsc`.

5. **Public vs private boundary & firmware path:**
   - All of `MED-04b` (A5 boot, clocks/GDSCs, SMMU, HFI `SYS_INIT`, `PING`, `SET_PROPERTY(UBWC_CFG=0x1073/0x101cf, DEBUG_CFG)`, `IPEBPS_CREATE_HANDLE(IPE_NON_RT)`, `DESTROY`, `PC_PREP`) uses public GPL `cam_icp`/`camcc-lito` facts only — `xnu/src/bsd/dev/sweet_icp.c` can live cleanly in `xnu/src` on `task/MED-04b` (`bsd/conf/files`, initialized in `sweet_ufs.c` beside `sweet_venus_init`/`sweet_cam_init`).
   - `CAMERA_ICP.elf` stays out of git on the phone at `/private/var/local/fw/CAMERA_ICP.elf` (loaded in XNU via `vnode_lookup`/`vn_rdwr`, as in `sweet_venus.c:1695`). Vendor-derived M2/M3 IPE/BPS structs & our `MED-04a` striping generator stay in `private/camera/`.
   - **Bring-up controls:** Gate behind `kern.sweet_icp` (RW int, default `0` until verified on phone, `1` = run M1 probe & keep alive or clean teardown; `kern.sweet_icp_state` RO string for diagnostics). Once verified + 10-min smoke test with Camera IFE active, flip default and merge.
- 2026-12-06 01:49 MED-04b/gemini [rdsp06h (C2481E92)]: research complete (desk-only, no phone lease): audited M1 icpctl vs live XNU (xram=15 carve-out conflict -> use XNU page-backed SMMU allocs unblocking SYS-06; sweet_cam.c PLL0/TITAN_GDSCR refcount prerequisite; apps-SMMU AP=00 fw PTEs + 8 SMRs; GIC SPI 463 INTID 495 via sweet_spi_attach; M1 100% public-safe in xnu/src/bsd/dev/sweet_icp.c). Full report in tasks/MED-04b.md. Next: implement sweet_cam_common refcount + sweet_icp.c on task/MED-04b and compile-verify offline.
- 2026-12-08 01:08 MED-04b/antigravity [rdsp14b (F2D7B5C1)]: resuming: creating task/MED-04b worktree to implement sweet_cam_common refcount + sweet_icp.c M1 driver and verify on phone
- 2026-12-08 01:39 MED-04b/antigravity [rmed04b (002FFAF1)]: merged: b0894c40 (task/MED-04b -> main). Boot rmed04b (xnu f9d11bd9a2, kern.uuid 002FFAF1-C0BC-3AEF-A2A3-B3DD2E6EDADE) verified; kern.sweet_icp=1 default on. Auto boot M1 probe: 35 ms (fw=0x1000100 hw=0x10010000 ping=ok handle=0x1c5660 irqs=4 cb=10 faults=0, 0 B idle RAM, zero carve-outs -> unblocks SYS-06 pil_camera_mem). Repeat runs 17-18 ms (IRQ + poll fallback); concurrent live ICP (kern.sweet_icp=2) + /dev/redwood-camera rear IMX363 capture verified via sweet_cam_common refcount & sweet_cam_smmu_lock. Phone file: /var/local/fw/CAMERA_ICP.elf (5f028d13..., recorded in state/redfin.toml). State diff: 0 MED-04b drift (3 pre-existing GPU-19/20 dSYM/trace items). 10.2 min smoke (614 s): 0 panics, 0 cs_invalid_page, 0 fallbacks, display/touch/Wi-Fi/cellular pdp_ip0 OK. Next: MED-04c (M2), MED-04d (M3), SYS-06.
