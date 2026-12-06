# TEL-12: Eliminate in-kernel CommCenter binary patches (real ABM boot + native data-capable)

| | |
|---|---|
| State | done |
| Owner | TEL-12/antigravity |
| Branch | `task/TEL-12` (worktree `~/wt/TEL-12`) |
| Priority | P1 |
| Value / complexity | 4/5 / 3/5 |
| Phone use | heavy (CommCenter restarts + RAM-boots) |
| Owner needed | yes (SIM PIN unlock after RAM-boots; final call/SMS/data smoke confirmation if needed) |
| Depends on | nothing |
| Related | TEL-01, TEL-02, TEL-03, TEL-11, KMV-04 |
| Kernel changes | commits on `task/TEL-12` in `xnu/src` |

## Problem

XNU currently performs two live copy-on-write binary patches inside Apple's `CommCenter` process from `shared_region_check_np()` (`xnu/src/bsd/vm/vm_unix.c:2163-2165` -> `xnu/src/bsd/dev/sweet_abp.c`), calling `cs_allow_invalid(p)` (`CS_DEBUGGED`) on `CommCenter` on every launch:

1. **Fake-boot patch (`sweet_abp_dyld_hook`, `sweetabp & 2`, active on current bootargs `sweetabp=15 sweetbb=31`)**:
   - COW-patches `capabilities::bb::abm::shouldBoot()` in the dyld shared cache (`0x1ae1df4a8`, iOS 16.7 20H392) from `mov w0, #1` (`0x52800020`) to `mov w0, #0` (`0x52800000`) so ABM takes its "Faking bootup" path instead of pushing Mav17 firmware.
   - Kernel patch 1071 (`SBB_REALBOOT`, `sweetbb & 0x40`) already implemented emulated BHI (`pbl`, index 0) and Sahara (`sahara`, index 1) pipes in `SweetABP.cpp` + `sweet_abp.c` + `sweet_bb.c` so unmodified `CommCenter` runs real `performBootup`, but it was never tested on the phone or enabled in the bootargs/defaults (and depends on unpacked Mav17 firmware in the Preboot personalized folder / `MSUDataAccessor` check R-B1).
2. **Data-capable patch (`sweet_cc_datacap_hook`, `kern.sweet_cc_datacap=1`, active by default since patch 1157)**:
   - COW-patches `CommCenter`'s main Mach-O at hardcoded file offset `0x3cb48c` from `mov w0, #0` (`0x52800000`) to `mov w0, #1` (`0x52800020`).
   - Breaks code-signing validity (`CS_DEBUGGED`), is brittle to any iOS binary update, and violates the port rule: never patch Apple binaries around a port bug — make the kernel/DT/IOKit/QMI layer behave like Apple's hardware.

## Goal

Run 100% unmodified Apple `CommCenter` with **zero** in-kernel binary/COW patching (`cs_allow_invalid` never invoked on `CommCenter`, `CS_VALID` preserved):

1. Enable and validate real ABM baseband boot (`SBB_REALBOOT`, `sweetbb & 0x40`) so `sweet_abp_dyld_hook` is no longer needed (keep behind opt-in fallback or retire cleanly once verified).
2. Reverse-engineer the exact caller and condition gated by `0x3cb48c` (`sweet_cc_datacap`) in `CommCenter`, and satisfy it natively via XNU (IODeviceTree / IOKit properties / QMI responses / MobileGestalt-free kernel state) — or prove whether it is even still needed after `TEL-02` / `data_ark.plist` — so `kern.sweet_cc_datacap` defaults to `0` (or is retired) with cellular data working natively.

## Steps

1. Inspect live phone state, `CommCenter` binary hash/version, `CS_FLAGS`, Preboot Mav17 firmware presence, and current cellular/data status.
2. Offline RE + live A/B of `0x3cb48c` (`sweet_cc_datacap`): verify exact vtable/caller on the live `CommCenter` binary (note: in `research/cc/CommCenter.bin` `0x1003cb48c` sits at `DataAPNSettings` primary vtable `+0x460`, while `ActivationStatus` `vf438` is `0x100b3a82c`). Test `kern.sweet_cc_datacap=0` live with a `CommCenter` restart under `oslog` to observe the exact failure (if any) and trace the root cause.
3. Stage/verify Preboot Mav17 firmware (checking R-B1 `MSUDataAccessor` path on our rootfs) and test `SBB_REALBOOT` (`sweetbb & 0x40`) on a RAM-booted kernel image; fix any BHI/Sahara/timing/MSU issues found in `SweetABP.cpp` / `sweet_abp.c` / `sweet_bb.c`.
4. Implement the native kernel fix for `sweet_cc_datacap` (no binary patching), make `SBB_REALBOOT` default-on (or update boot defaults/cmdline cleanly) and `sweet_cc_datacap` default `0` (preserving `kern.sweet_*` A/B fallback switches where appropriate).
5. Build, RAM-boot, and verify:
   - `CommCenter` launches with zero `SWEET ABP: fake boot` and zero `SWEET CC: data-capable` patches (`CS_VALID`, no `CS_DEBUGGED`).
   - Real ABM boot completes (`BHI` + `Sahara` -> `alive` `0xe3ff8001`).
   - Cellular registration, signal bars, and mobile data (`pdp_ip0` + IPA stage 2 + traffic) come up cleanly; no panics or new CRASH lines over a 10-min smoke check.
   - Owner verification for SIM PIN / call / SMS if required.
6. Update `devices/redfin/device.conf` (+ `docs-gen.py`), `state/redfin.toml` (if any manifest/boot default changes), checkpoint, and merge `task/TEL-12` into `main`.

## Done when

- `CommCenter` runs unmodified with **0** in-kernel COW patches (`shouldBoot` left alone, `0x3cb48c` left alone, `cs_allow_invalid` not called on `CommCenter`).
- Real ABM boot succeeds on cold boot; cellular registration, bars, and cellular data work; 10-min smoke test passes with no panics/CRASHes.
- `state diff` reports `no drift` (or only documented expected manifest changes); `task/TEL-12` merged into `main`.

## Stop and report if

- `MSUDataAccessor` refuses to locate the Preboot personalized firmware folder on our non-APFS/single-volume layout in a way that cannot be solved cleanly in kernel/rootfs mount metadata.
- The `0x3cb48c` gate turns out to be an Apple-signed cryptographic/activation attestation check that cannot be satisfied without Apple factory keys (in which case document the exact disassembly proof and ask the owner before deciding how to proceed).

## Result log
- 2026-12-04 22:49 TEL-12/antigravity [rgpu10a (E2610C69)]: starting: created worktree ~/wt/TEL-12; next: claim phone, check live CommCenter binary & Preboot fw, test sweet_cc_datacap=0 & trace 0x3cb48c
- 2026-12-04 22:59 TEL-12/antigravity [rgpu10a (E2610C69)]: unpacked Mav17.Release.bbfw to Preboot (MSUDataAccessor verified ret=0); proved 0x3cb48c is uncalled DataAPNSettings +0x460 (not vf438); committed kernel defaults (SBB_REALBOOT=1, sweet_cc_datacap=0) on task/TEL-12; next: pa cycle rtel12a
- 2026-12-04 23:04 TEL-12/antigravity [rtel12a (8F6A22D5)]: rtel12a verified CS_VALID=1 CS_DEBUGGED=0 on CommCenter (pid 100); caught missing AppleBasebandPCIInterface::matchPropertyTable() causing pbl match to open sahara (sel 5 -> kIOReturnUnsupported); fixed in SweetABP.cpp; next: pa cycle rtel12b
- 2026-12-04 23:12 TEL-12/antigravity [rtel12b (40EBCF7A)]: rtel12b real ABM boot (BHI+Sahara) succeeded ('Baseband bootup succeeded', CommCenter CS_VALID=1 CS_DEBUGGED=0), then rfs.mod.client timed out opening missing 'refs' pipe (RemoteFSSyncError 10s loop); added idle refs pipe (index 3) in SweetABP.cpp; next: pa cycle rtel12c
- 2026-12-04 23:19 TEL-12/antigravity [rtel12c (B66C5FF6)]: rtel12c eliminated 10s RemoteFSSyncError; caught 35s AP-triggered HardReset ('locationd PDS - wrong tracking state') caused by static PDS 0x0020 INACTIVE reply when loc.on is absent; fixed in sweet_loc.c + sweet_qmux.c; next: pa cycle rtel12d
- 2026-12-04 23:23 TEL-12/antigravity [rtel12d (8B44402C)]: OWNER ACTION: rtel12d (task/TEL-12 837d3ca1, kern.uuid 8B44402C-39D3-37DA-B171-588113F54FFB) is booted verified with ZERO CommCenter binary patches (CommCenter[100] CS_VALID=1 CS_DEBUGGED=0; real ABM BHI+Sahara boot complete 1, resets 0, odd 0, bbresets 0, 33 ms). Please unlock the phone and enter the SIM PIN so we can verify carrier registration, signal bars, cellular data (pdp_ip0 / IPA stage 2) with zero sweet_cc_datacap patch, and (optionally) a quick call/SMS test before updating state/redfin.toml and merging.
- 2026-12-04 23:32 TEL-12/antigravity [rtel12d (8B44402C)]: merged (aa8a5ffd): task/TEL-12 (8d5981bb, 78ca99ba, 433f5e7a, 837d3ca1, f51628fc) into main. Switches/defaults: SBB_REALBOOT (0x40) on by default when SBB_QMUX is active (kern.sweet_bb=95; sweetrealboot=0 restores fake-boot patch); sweet_cc_datacap defaults 0 (sweetccdatacap=1 / kern.sweet_cc_datacap=1 opt-in); AppleBasebandPCIInterface::matchPropertyTable() + idle refs pipe (index 3); stateful PDS replies/indications without loc.on (preserves kern.sweet_qmux_pds=1 relay). Verified on rtel12d (builds/xnu/task_TEL-12-837d3ca1b4, kern.uuid 8B44402C-39D3-37DA-B171-588113F54FFB): CommCenter[100] CS_VALID=1 CS_DEBUGGED=0 (csflags=0x26000001), shouldBoot patch state 3, fakeboot calls 0, cs_invalid_page 0; real ABM BHI+Sahara boot complete 1 resets 0 odd 0 in 33 ms (refs opens 1, bbresets 0, PDS 0/73/0/0); native SIM PIN unlock, LTE registered (4 bars), dp stage 2 (ip 10.29.67.115), cellular_connect_ok=1 to 1.1.1.1:80, metal all on hm, wlan_kernel=1; 10-min smoke passed (uptime 608.9s, temp max 49.8 C, thermal 0, cpu 1.3%, panic 0). Phone state: Preboot Mav17/ unpacked from stock /usr/standalone/update/Mav17.Release.bbfw (outside git); /var/local/sweet-sysctl.conf updated (removed kern.sweet_cc_datacap 1); state diff: DRIFT 1 item(s): hash 1 (only pre-existing unrelated /var/local/appleid-construct, plus flashed rstr07c, retired 2, temp RedwoodAudio; zero TEL-12 drift).
