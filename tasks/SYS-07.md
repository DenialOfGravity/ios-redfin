# SYS-07: Research & design: Hardware-backed AppleKeyStore (SEP replacement) via QSEE / Titan M

| | |
|---|---|
| State | doing |
| Owner | SYS-07/gemini |
| Branch | `task/SYS-07` (worktree `~/wt/SYS-07`) |
| Priority | tier 4 of 4 |
| Value / complexity | 3/5 (real hardware-sealed Keychain / Data Protection keys instead of stub keystore) / 5/5 |
| Phone use | none for Phase 1 (research & security design); heavy for Phase 2 (QSEE/Titan M integration + boot/lock tests) |
| Owner needed | yes (sign-off on any key-wrapping / data-protection migration before touching persisted keychain data) |
| Depends on | KMV-02 (kernel QSEECOM path makes QSEE Keymaster/Gatekeeper access much cleaner; helpful, not required for Phase 1) |
| Related | KMV-02, STR-01, STR-02 |
| Kernel changes | none in Phase 1; commits on `task/SYS-07` in `xnu/src` if Phase 2 proceeds |

## Problem

In `docs/devices/redfin.md`, **keychain** is the **only subsystem still listed as `missing` (1 of 25)**:
- `xnu/src/iokit/Kernel/arm/SweetKeyStore.cpp` is currently a software stub (`SweetKeyStore`): its system keybag is always loaded and unlocked, and passcode support (`sweet_passcode.c`, patch 1195) acts only as an authentication gate — `aks_wrap_key` / `aks_unwrap_key` (selectors 10/11) ignore the passcode and do not bind keys to hardware-backed silicon secrets.
- Without hardware-backed key wrapping, iOS Keychain items, saved credentials, and Data Protection classes lack real hardware-bound encryption at rest.

Meanwhile, Pixel 5 has **two real hardware roots of trust** on board:
1. **Qualcomm QSEE / TrustZone** (already proven usable on redfin via `qsee_lib` for the FPC Touch ID TA, and moving into the kernel in `KMV-02`), which hosts Qualcomm's `keymaster` / `gatekeeper` TAs and RPMB-backed monotonic storage.
2. **Google Titan M** (discrete SPI security chip on redfin), which Android uses for StrongBox Keymaster and Weaver passcode rate-limiting.

*(Note: FairPlay DRM and Apple Pay remain permanently out of scope because they require Apple-factory-provisioned cryptographic keys signed by Apple's CA.)*

## Goal

Research and design a safe, recoverable **hardware-backed `AppleKeyStore` architecture** on redfin using **QSEE (`keymaster` / `gatekeeper` TA)** and/or **Titan M**, documenting exact `AppleKeyStore` selector semantics, keybag lifecycle, passcode/biometric key derivation, and failure/recovery guarantees — before writing any code that could lock out userdata.

## Steps

### Phase 1 — Research & Security Architecture (desk work, no phone needed)

1. **Audit `SweetKeyStore.cpp` and `AppleKeyStore` (`libaks` / `keybagd` / `securityd`)**:
   - Review all implemented and unimplemented selectors in `xnu/src/iokit/Kernel/arm/SweetKeyStore.cpp` (`aks_wrap_key` / `aks_unwrap_key`, class keys `A`/`B`/`C`/`D`, keybag create/load/unlock/lock, biometric/ACM token integration).
   - Inspect `keybagd`, `securityd`, and `AppleKeyStore.framework` in the iOS 16.7 dyld shared cache to identify which selectors and keybag metadata fields are required for real hardware-wrapped Keychain items (`securityd` `keychain-2.db`) without breaking userspace reboot or OTA/boot-slot switching.
2. **Evaluate hardware backends on Pixel 5**:
   - **Option A — Qualcomm QSEE (`keymaster` / `gatekeeper` TA + RPMB)**:
     - Inventory the stock QSEE TAs present in redfin's firmware (`fw-redfin/`) and check whether Qualcomm's `keymaster` TA accepts an unlocked-bootloader device (verified-boot state / `ROTP` / KM4 hardware-backed AES-GCM / HKDF key wrapping) without rejecting calls on our RAM-booted XNU image.
     - Check coordination with `KMV-02` (in-kernel QSEECOM + RPMB/SFS listener) so Touch ID and `AppleKeyStore` share QSEECOM cleanly.
   - **Option B — Google Titan M (discrete SPI / `citadel`)**:
     - Inspect redfin's stock DT + open-source AOSP `citadel` / `nos` protocol (`StrongBox` / `Weaver`) to assess whether Titan M can be driven directly over SPI from XNU and whether ABL leaves Titan M in a usable state when booting our shim.
     - Compare complexity, availability across reboots, and bricking/lockout risk vs QSEE.
3. **Design the key-hierarchy & safety/recovery model**:
   - Define how Class A/B/C/D keys are wrapped by the hardware root key + passcode/Touch ID auth token, how `securityd` migrates cleanly from stub-wrapped items, and **how a RAM-booted test kernel avoids corrupting or locking out the flashed baseline (`rint01`)** (separate keybag namespace or explicit migration gate).
4. **Write the Phase 1 Go/No-Go architecture doc** in `tasks/SYS-07.md`.

### Phase 2 — Prototype & Validation (gated on Phase 1 Go + owner sign-off)

5. Implement hardware-backed wrap/unwrap in `SweetKeyStore.cpp` behind `kern.sweet_aks_hw` (default `0` until validated, isolated test keybag first).
6. Verify Keychain persistence across reboots, lock/unlock class enforcement (Class A inaccessible while locked, Class C accessible after first unlock), Touch ID unlock (`KMV-02`), and safe rollback to baseline.

## Done when

- **Phase 1 complete**: `AppleKeyStore` selector audit, QSEE vs Titan M feasibility & bootloader-state check, key hierarchy + rollback safety design, and Go/No-Go report committed to `tasks/SYS-07.md`.
- **Phase 2 complete** *(only with owner sign-off)*: Hardware-backed `AppleKeyStore` passing Keychain, passcode, Touch ID, and reboot persistence tests without endangering persisted userdata.

## Stop and report if

- Phase 1 finishes — **stop at the Go/No-Go gate** and get explicit owner approval before writing code that touches RPMB, Titan M NV slots, or persisted Keychain databases.
- Neither QSEE `keymaster` nor Titan M permits key operations under an unlocked-bootloader / non-Android boot chain without blowing irreversible fuses or modifying Android's AVB state (never touch irreversible fuses or Titan M lockout counters blindly).

## Result log
- 2026-12-09 18:25 SYS-07/gemini [rtr-0014 (CD376B41)]: Phase 1 research & Go/No-Go architecture committed on task/SYS-07 (2568ef67): GO for QSEE keymaster64 (KM 4.0 legacy structs, 0 RPMB writes); sequenced behind KMV-02
