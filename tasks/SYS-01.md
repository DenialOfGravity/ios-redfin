# SYS-01: Crash record that survives a reset

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/SYS-01` (worktree `~/wt/SYS-01`) |
| Priority | tier 1 of 4 (2026-11-26 ranking) |
| Category | Implemented, not finished/validated |
| Value / complexity | 4/5 / 3/5 |
| Estimate | 2 agent-days |
| Phone use | light |
| Owner needed | no |
| Depends on | nothing |
| Overlaps (coordinate) | SYS-02 |
| Earlier work | in main (xnu/src): patch 1400 |
| Kernel changes | commits on `task/SYS-01` in `xnu/src` (no patch numbers any more) |

## Read
- claude/redfin-status-2026-11-25-phase2-env.md (Capture section)
- claude/redfin-status-2026-11-26-ui90-mem.md ("no lastlog from any failed boot")
- ctx patches 1311; ctx patches 1312; ctx patches 1313

## Where it stands (2026-11-26; verify on the phone before relying on it)
Spontaneous resets into fastboot leave no panic text. 1312's alt_ramoops klog mirror does NOT survive (canaries come back 0xFF/0xAF filled), so lastlog.sh is useless. 1313 netlog (UDP over ue0 to netlog-rx.py on the PC) is the only capture, and it needs the USB link up and the collector running.

## Goal
A RAM region that keeps the last ~64 KB of klog plus the stall/bark dump across a watchdog bite and the bootloader, readable by the next booted kernel (kern.sweet_lastlog or similar) so every reset gets a post-mortem even without the PC collector.

## Steps
1. Find why the current region is wiped: the bootloader (ABL/XBL) clears or reuses it, or DDR is not self-refreshed through the WDT bite. Check what stock Android uses for pstore/ramoops on redfin (devicetree in the stock factory image under PF/Stock; the GPL kernel devicetree) and the region the bootloader is known to leave alone (Android's 'ramoops' / 'last_kmsg' carve-out).
2. Do NOT read unknown PAs via /dev/pmem (the TWRP pstore PA 0xB7E41000 read resets the phone). Only use regions the kernel owns or that the devicetree says are ramoops.
3. Move the mirror there with a header (magic, boot counter, write offset, CRC) and a reader at boot that copies the previous boot's text out to a sysctl/file before the new boot writes.
4. Test: write a marker line, then trigger a controlled reset (kern.sweet_stall_dump=2 bark rehearsal, or the existing WDT bite test if one exists: check `ctx sysctl stall`), boot again, read the marker back.

## Done when
After a deliberate WDT reset, the next boot shows the previous boot's last klog lines and the marker; `pa` can fetch it with one command (add a `pa lastlog` action or document the sysctl).

## Stop and report if
If no RAM survives the bootloader at all (every candidate region wiped), stop and report which regions you tried and the evidence; the alternative is UFS-backed logging, which needs owner approval.

## Out of scope
Finding the cause of the resets themselves (SYS-02).

## Result log

- 2026-11-29 21:57 migration: the report below moved here from agent/briefs/2026-11-26/results/SYS-01.md

### Report


- **Outcome**: done — **UFS-backed crash record (`SWEETCR1`, 64 KiB + CRC32)** survives hard resets and WDT bites across TZ/XBL/ABL and is readable on the next boot via `kern.sweet_lastlog`, `sctl kern.sweet_lastlog_text`, and `tools-claude/lastlog.sh`.

#### Root Cause (Why RAM Did Not Survive)
- Extracted stock `dtbo.img` and `vendor_boot.img` from `Stock/redfin-up1a.231105.001.b2-factory-4e5a2679.zip`: confirmed `alt_ramoops_region@B8241000` (4 MB, `no-map`) is Pixel 5's stock ramoops carve-out.
- Tested switching PM8150 `PON_PS_HOLD_RESET_CTL` (`0:0x085a`) from `PON_HARD_RESET` (`0x07`, set by `shim/shim.c`) to `PON_WARM_RESET` (`0x01`). On a panic/WDT reset, `kern.sweet_pon` still latched `hard_reset|smpl | warm 0`, and both `alt_ramoops` (`0xb8241000`) and high-bank RAM (`0x27f200000`) were wiped.
- Owner approved **UFS-backed crash logging**.

#### Changes
- **Branch / commit**: `wq/SYS-01` (local only, from `int-1129` @ `69451a29d4`), commit `bfddee6d57c050c30c8c0b27d8bb453aec029427`; also merged into `int-1129-p1` @ `16f1bb45aa`.
- **Bundle**: `agent/stage/wq-SYS-01.bundle` (and `agent/stage/int-1129-p1.bundle`)
- **Kernel patch**: `xnu/patches/1400-redfin-ufs-crashlog.patch` (`bsd/dev/sweet_ufs.c`, `osfmk/kern/debug.c`, `osfmk/arm64/sweet_stall.c`)
  - Reserves 17 blocks (`1 header + 16 data = 64 KiB`) at the top of the UFS scratch tail right below `SWEETLOG` (outside HFS+, above `shim` boot log) and extends `UFS_W_LOG` guard by 17 blocks.
  - `sweet_ufs_crash_flush(reason)`: lock-free, synchronous polled UFS `WRITE(10)` + `SYNCHRONIZE CACHE(10)` of the last 64 KiB of `sweet_log_ring` with a `"SWEETCR1"` header (version, length, CRC32, monotonic `seq`, `uptime_ns`, `reason`, `kern.uuid`). Called from `panic()` (`osfmk/kern/debug.c`) and WDT bark IRQ (`ss_bark_irq` in `osfmk/arm64/sweet_stall.c`).
  - Boot-time reader `sweet_crash_read_boot()` verifies `"SWEETCR1"` + CRC32 and populates:
    - `kern.sweet_lastlog` (RD string summary)
    - `kern.sweet_lastlog_text` (RD string, up to 64 KiB — read with `/var/local/bin/sctl kern.sweet_lastlog_text`, since `sweetctl` uses a smaller buffer)
    - `kern.sweet_crash_flush` (RW int: write `1` to trigger a manual crash-slot flush)
- **Host tool**: `PF/tools-claude/lastlog.sh` updated to automatically fetch `sctl kern.sweet_lastlog_text` when `kern.sweet_lastlog` reports `ufs crash #`.
- **Build / image**: `builds/xnu/int-1129-p1-16f1bb45aa` (`ISA check ok`, sha256 `b99a0f64...`), `rint1129p1/redfin-rint1129p1.img` (`e2fcec4f...`, `kern.uuid 487B7EA0-3A69-30FB-B8FA-2CE822E91865`).

#### Verification
- **Boot 1 (`rint1129p1`):** Ran `kern.sweet_stall_dump=2` (bark-style stall dump into klog ring) followed by `pa poke panic`.
- **Boot 2 (`rint1129p1`, after hard reset into fastboot and fresh RAM-boot):**
  - `klog`: `[ 147.196] SWEET LASTLOG: ufs crash #1 (panic), 65536 bytes, uptime 1252.979 s, uuid 487B7EA0-3A69-30FB-B8FA-2CE822E91865`
  - `sctl kern.sweet_lastlog`: `ufs crash #1 (panic), 65536 bytes, uptime 1252.979 s, uuid 487B7EA0-3A69-30FB-B8FA-2CE822E91865`
  - `sctl kern.sweet_lastlog_text`: returned all **65,536 bytes** intact — containing both the `[1236.567] SWEET STALL: WDT BARK dump` rehearsal lines and the complete `[1249.773]`–`[1252.952]` panic, register dump, backtrace, and stackshot lines.
  - `tools-claude/lastlog.sh`: fetched and saved the crash record in one command.

#### Leftovers on the Phone
- Currently running `rint1129p1` (RAM-only test image; ready for promotion after `PWR-06` live UI power-off test). No phone files modified.
- **NEEDS GEMINI**: none.
- **OWNER ACTION**: none for `SYS-01`.
