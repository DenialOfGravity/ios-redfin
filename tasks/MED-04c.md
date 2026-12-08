# MED-04c: Camera back end M2: in-kernel IPE pass

| | |
|---|---|
| State | done |
| Owner | MED-04c/antigravity |
| Branch | `task/MED-04c` (worktree `~/wt/MED-04c`) |
| Priority | tier 2 of 4 |
| Category | Not implemented |
| Value / complexity | 4/5 / 4/5 |
| Estimate | 3-5 agent-days |
| Phone use | heavy |
| Owner needed | no |
| Depends on | MED-04a (done), MED-04b (done) |
| Related | MED-04d, MED-01, SYS-06 |
| Kernel changes | public HFI/SMMU IPE plumbing on `task/MED-04c` in `xnu/src`; vendor-derived IPE structs & striping generator in `private/camera/` |

## Read
- `tasks/MED-04a.md` (standalone C11/Python Titan 175 striping generator: 28/28 byte-exact vs vendor lib)
- `tasks/MED-04b.md` (in-kernel `xnu/src/bsd/dev/sweet_icp.c` M1 driver + `sweet_cam_common` refcount)
- `private/camera/regs/ICP_STRIPING.md`, `icp-iface.h`, `icp-stripe-gen.h`, `tools/icp_stripe_gen.c`, `tools/icp_ipe.c`

## Problem
`MED-04a` delivered the standalone byte-exact C11 Titan 175 striping generator (`private/camera/tools/icp_stripe_gen.c`) and `MED-04b` delivered the in-kernel ICP A5 driver (`sweet_icp.c`, `kern.sweet_icp=1` default on: `SYS_INIT`, `PING`, `IPE_NON_RT` handle, GIC SPI 463 IRQ, zero carve-outs). However, `sweet_icp.c` does not yet map IO-region image buffers, send `MEM_MAP` / `IPE_CONFIG_IO` / `IPE_FRAME_PROCESS`, or run an actual IPE pixel pass inside the kernel.

## Goal
M2: run a full hardware IPE pass (with IQ modules bypassed) entirely in-kernel from `sweet_icp.c` + a private kernel overlay (`private/camera/kernel/series/`, matching the `1257` / `sweet_cam_ife.h` public/private split), using `icp_stripe_gen.c` on-device to generate striping payloads on the fly (no vendor lib, no carve-outs):
1. 1080p linear NV12 -> 1080p DISPLAY linear NV12 copy pass (verify output matches input, accounting for `PIXEL_MSB_ALIGNED` packing).
2. 1080p linear NV12 -> 960x540 DISPLAY linear NV12 2x downscale pass (verify luma/chroma accuracy and frame latency).

## Steps
1. **Public plumbing (`xnu/src/bsd/dev/sweet_icp.c` on `task/MED-04c`):**
   - Extend `sweet_icp.c` SMMU table pool so IO-region (`0x10c00000+`) buffers and `SweetSurface` (`sweet_vmmu_pin_surface` / `sweet_vmmu_alloc_kbuf`) can be mapped and unmapped dynamically with cache sync (`flush_dcache64`).
   - Add public HFI helpers: `MEM_MAP` (`HFI_CMD_IPEBPS_ASYNC_DIRECT`, opcode `0xe`) for `IOVA_SHBUF` (`0x07800000`, 2 MB) so A5's own MMU maps command/striping buffers, plus generic `ASYNC_DIRECT` / `ASYNC_INDIRECT` submit + IRQ-driven ACK wait.
   - Expose a clean optional `#ifdef SWEET_ICP_IPE_PRIVATE` / header hook (same pattern as `sweet_cam_ife.h` in `1257`) so the public kernel builds and passes M1 cleanly without private files.
2. **Private overlay (`private/camera/kernel/series/` — local-only, never in public repo):**
   - Wire `icp-iface.h`, `icp-stripe-iface.h`, and `icp_stripe_gen.c` into the private kernel overlay (`sweet_icp_ipe.h`) to emit striping blobs + `IPE_CONFIG_IO` + `IPE_FRAME_PROCESS` (both empty-CDM and no-CDM paths) into `IOVA_SHBUF`.
   - Confirm 8-bit `pixel_packing` (`PIXEL_MSB_ALIGNED` vs LSB) so linear NV12 copy is 0-diff bit-exact (or document exact hardware rounding).
3. **Self-test & concurrency verification (`kern.sweet_icp_ipe` / `kern.sweet_icp`):**
   - Add an in-kernel M2 self-test trigger (e.g., `kern.sweet_icp=3` or `kern.sweet_icp_m2=1`) that allocates synthetic NV12 input/output wired buffers, runs 1080p copy + 1080p->540p 2x downscale, verifies pixel diffs, logs timing (ms/frame) & SMMU fault count (0), and tears down cleanly.
   - Verify M2 pass runs cleanly alongside live `/dev/redwood-camera` IFE streaming (refcounted `sweet_cam_common` + `sweet_cam_smmu_lock`).
   - Run 10-min smoke test and merge public plumbing to `main` (private patch committed in local `private/camera` only).

## Done when
- In-kernel M2 self-test runs 1080p NV12 copy and 1080p->960x540 2x downscale through hardware IPE using on-device `icp_stripe_gen.c` (no vendor lib, no carve-outs), with verified pixel output, measured frame time, and 0 SMMU faults.
- Public kernel builds cleanly both with and without the private overlay; concurrent IFE capture + IPE pass verified.

## Stop and report if
- Any unexpected A5 data abort / SFR watchdog / SMMU fault on IO-region or shbuf pages that cannot be explained by `MEM_MAP` or `pixel_packing` alignment.
- Any risk of leaking vendor-derived structs into the public repo (verify `secret-scan.py` and keep all DWARF/striping headers strictly in `private/camera/`).

## Result log
- 2026-12-08 01:41 MED-04c/antigravity [rmed04b (002FFAF1)]: starting: auditing private/camera M0 striping generator + M2 icp_ipe.c and designing public sweet_icp.c IO/HFI plumbing + private sweet_icp_ipe.h overlay
- 2026-12-08 01:59 MED-04c/antigravity [rmed04c (39D3B30B)]: merged: 498ce42b (task/MED-04c -> main; private overlay private/camera@ec7126b1a5 1700-redfin-icp-ipe-m2.patch). Boot rmed04c (xnu 854acbe792, kern.uuid 39D3B30B-AF10-3F58-B1B3-CAC21BCA80FD) verified; public-only build (XNU_PRIVATE_OVERLAY="") also clean. On-device MED-04a striping generator + hardware IPE M2 verified (0 carve-outs, 0 SMMU faults): 1080p copy 9-11 ms (18 stripes, 0/3110400 diff vs round(in/4), maxd=0, ab=0), 1080p->960x540 2x downscale 10 ms (18 stripes, sad=0.00, maxd=0, ab=0), dual 1080p DISPLAY + 540p VIDEO single pass 9-10 ms (0/3110400 diff, vid sad=0.00, ab=0/0); concurrent with live 12 MP /dev/redwood-camera IFE streaming (76 frames CB11 + IPE CB12, 0 faults). State diff: 0 MED-04c drift (3 pre-existing GPU-19/20 dSYM/trace items). 10.9 min smoke (655.8 s): 0 panics, 0 cs_invalid_page, 0 fallbacks, display/touch/Wi-Fi/cellular pdp_ip0 OK. Unblocks MED-04d (M3 hardware IQ & live camera pipeline).
