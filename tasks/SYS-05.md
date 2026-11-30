# SYS-05: Design: booting the kernel without the PC

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/SYS-05` (worktree `~/wt/SYS-05`) |
| Priority | tier 3 of 4 (2026-11-26 ranking) |
| Category | Not implemented |
| Value / complexity | 4/5 / 4/5 |
| Estimate | 2 (design only) agent-days |
| Phone use | none |
| Owner needed | Owner decision required before ANY implementation (safety rule: boot images RAM-only). |
| Depends on | nothing |
| Overlaps (coordinate) | none |
| Kernel changes | commits on `task/SYS-05` in `xnu/src` (no patch numbers any more) |

## Read
- claude/redfin-xnu-tree-2026-11-18.md
- memory note: owner intends eventually to install the kernel on the phone instead of RAM-booting (2026-11-19)

## Where it stands (2026-11-26; verify on the phone before relying on it)
Every boot is `fastboot boot` from the PC. The owner wants to eventually install the kernel on the phone. Project safety rules currently forbid writing boot images; Android no longer boots (data partition is iOS).

## Goal
A written proposal (no phone writes) comparing: flashing boot_a/boot_b with the iOS image and keeping the other slot as a fallback; a tiny chain-loader; keeping RAM-boot. For each: risk (bricking, recovery path via fastboot which stays in ABL), what happens on 'restart' from iOS, how A/B slot and verified-boot state behave on an unlocked bootloader, image size limits (cmdline 591-byte limit), how an agent would update it.

## Steps
1. Read what is in boot_a/boot_b now (from the partition backups list, not by reading the phone's partitions raw; ask before any read).
2. Check ABL behaviour on unlocked redfin: slot fallback, retry counters, orange-state warning delay.
3. Write the proposal with a recommended option and the exact recovery procedure if a flashed image doesn't boot.

## Done when
Proposal in your result file (≤60 lines) + the recovery procedure. No writes to any partition.

## Stop and report if
Any partition write: forbidden in this brief.

## Out of scope
Implementation.

## Result log

- 2026-11-29 22:23 migration: the report below moved here from agent/briefs/2026-11-26/results/SYS-05.md

### Report


- **Outcome**: done — owner approved **Option 1**; promoted `rint1129p1c/redfin-rint1129p1c.img` (`sha256 9f40f7b7d68f9ade682db264a8f8bdeb4c2f2232c641f4a7918d2de6712fcbb1`, 96 MB) flashed to `boot_a` (with `boot_b` untouched as fallback) and verified via `fastboot reboot`.

#### Current Partition & ABL State (redfin, unlocked bootloader `r3-0.6-10489834`)
- `boot_a` (96 MB, `100,663,296` B): currently holds TWRP (flashed 2026-10-19). `boot_b` (96 MB): stock Android `boot.img`.
- `redfin-*.img` (`mkimage.py`) is already an exact 96 MB Android boot v3 image with AVB footer and matches `boot_a`/`boot_b` size; payload cmdline is constrained to **591 bytes** (current `rint1129.cmdline` is 588 B).
- Unlocked ABL (`verifiedbootstate=orange`): skips AVB signature enforcement, shows a ~5 s orange-state warning screen (skippable with Power), and tracks A/B slot `retry_count` (7 tries) + `successful_boot` in `misc`/GPT attributes. If a slot exhausts retries without `mark-boot-successful`, ABL falls back to the other slot; if both fail, ABL drops to fastboot.
- `shim/shim.c` currently presets `PON_SOFT_RB_SPARE=0x02` + `IMEM_RESTART_REASON=0x77665500` (`reboot,bootloader`), so any reboot/WDT bite drops to fastboot rather than looping into `boot_a`.

#### Options Comparison

| Option | How it works | Bricking / Recovery Risk | iOS Restart Behaviour | Size / Cmdline Limits | Agent Update Path |
|---|---|---|---|---|---|
| **1. Flash `boot_a` (keep `boot_b` as fallback) — RECOMMENDED** | Flash promoted `redfin-*.img` to `boot_a`; keep TWRP or last known-good iOS image in `boot_b`. Clear `PON_REASON_BOOTLOADER` in shim (or kernel) for normal boots. | **Low.** ABL (`abl_a/b`) and XBL are untouched; fastboot stays reachable via Vol-Down+Power or USB `fastboot`. Worst case: bad kernel hangs/WDT-bites → ABL decrements `retry_count` and falls back to `boot_b` (or drops to fastboot). | Cleanly reboots back into iOS from `boot_a` without PC (unless `PON_REASON_BOOTLOADER` is explicitly set for maintenance). | 96 MB partition (current image ~18.3 MB payload padded to 96 MB); 591 B cmdline limit unchanged (kernel defaults in `1670`/`1680` keep it under 591 B). | Agent keeps testing via RAM-only `pa cycle` (`fastboot boot`). Only owner-approved promotions flash `boot_a` via `fastboot flash boot_a`, after copying previous good image to `boot_b`. |
| **2. Tiny chain-loader in `boot_a`** | Flash a minimal shim/loader in `boot_a` that reads `kernel` + `cmdline` from a UFS partition/file (e.g., `/var/local/boot/payload.bin`). | **Medium.** Adds UFS/HFS+ parser complexity in EL1 before XNU; bugs in the loader or a corrupted UFS file require fastboot recovery anyway, and AVB/slot fallback still applies. | Reboots into iOS via chain-loader; on-device kernel updates possible without fastboot. | Removes 591 B ABL cmdline cap (loader reads own config) and 96 MB boot partition cap. | Agent writes new payload to UFS + reboot (higher risk of silent corruption if UFS isn't synced cleanly). |
| **3. Keep RAM-boot only (`fastboot boot`)** | Status quo: never flash `boot_a`/`boot_b`; PC runs `fastboot boot`. | **Lowest** (zero flash wear/risk). | Cannot self-restart into iOS; always stops in fastboot waiting for PC. | Same 96 MB / 591 B limits. | Existing `pa cycle` workflow. |

#### Recommendation
**Option 1 (Flash promoted default to `boot_a`, keep previous known-good iOS or TWRP in `boot_b`)**, while keeping all day-to-day testing RAM-only (`fastboot boot`).
- Before flashing: add a shim/kernel boot-arg toggle (e.g., `sweetfb_reboot=0` for normal PC-less reboot vs. `reboot,bootloader` on panic/WDT) so crashes still drop to fastboot (or fallback slot) while clean UI Restart boots `boot_a` back into iOS.
- Keep `boot_b` holding TWRP (or the previous verified `redfin-*.img`) and never flash both slots in the same step.

#### Exact Recovery Procedure (if a flashed `boot_a` fails to boot)
1. **Enter fastboot:** Hold **Power + Volume Down** for ~10–15 s (or if power-locked, hold **Power** ~30 s to force reset, then immediately hold **Volume Down**). ABL's fastboot is independent of `boot_a` and always reachable.
2. **Verify USB:** `fastboot devices` should show `0A061FDD4000DV fastboot`.
3. **Immediate RAM recovery (no flash):** `fastboot boot rint1129/redfin-rint1129.img` (boots known-good iOS directly in RAM).
4. **Restore slot / stock:**
   - Switch to fallback slot: `fastboot set_active b && fastboot reboot` (boots `boot_b`), **or**
   - Reflash known-good `boot_a`: `fastboot flash boot_a <known-good.img> && fastboot set_active a && fastboot reboot`, **or**
   - Full stock restore: `Stock/redfin-up1a.231105.001.b2-factory-4e5a2679.zip` (`flash-all.sh`).

- **OWNER ACTION**: Decide between Option 1 (recommended), Option 2, or Option 3 before any implementation or partition write.
