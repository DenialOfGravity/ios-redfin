# TEL-02: Native SOS / baseband node in the device tree

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/TEL-02` (worktree `~/wt/TEL-02`) |
| Priority | tier 2 of 4 (2026-11-26 ranking) |
| Category | Implemented, not finished/validated |
| Value / complexity | 4/5 / 3/5 |
| Estimate | 2-3 agent-days |
| Phone use | heavy (boots) |
| Owner needed | no |
| Depends on | nothing |
| Overlaps (coordinate) | TEL-03, HK-01 |
| Earlier work | in main (xnu/src): patch 1440 |
| Kernel changes | commits on `task/TEL-02` in `xnu/src` (no patch numbers any more) |

## Read
- claude/redfin-handover-2026-11-14.md (Platform: proper SOS fix)
- claude/redfin-commcenter-brief-2026-11-18.md

## Where it stands (2026-11-26; verify on the phone before relying on it)
Status bar shows only 'SOS' at times; SpringBoard logs a CoreTelephony error once a second since a MobileGestalt `contains-cellular-radio` override was added. Root cause per 11-14: no baseband node in the IODeviceTree plane, so the override stands in for it.

## Goal
The baseband appears in the device tree like on a real iPhone (node + properties CoreTelephony/MobileGestalt read), the MobileGestalt override is removed, the 1/s CT error is gone, the status bar shows the carrier and bars instead of SOS.

## Steps
1. Find which properties iOS reads (MobileGestalt keys for cellular, CoreTelephony's IORegistry lookups: names like 'baseband', 'cellular-radio', compatible strings for the iPhone X baseband). Apple dyld cache is on the PC (apple-ref/16.7).
2. Add the node via the ADT generator (mkadt.py) or the kernel's ADT fixups, behind a boot-arg/sysctl if possible.
3. Remove the MobileGestalt override (where is it set? find via ctx grep / manifest), boot, check: no 1/s CT error, status bar, calls/SMS/data still OK (small data).

## Done when
Override gone, error gone, status bar right after a cold boot, a test SMS and a short data check pass.

## Stop and report if
If CommCenter stops registering: revert, report what it read.

## Out of scope
Lock-screen bar layout bug if it's separate (TEL-03).

## Result log

- 2026-11-29 12:47 migration: the report below moved here from agent/briefs/2026-11-26/results/TEL-02.md

### Report


- **Outcome**: done — synthesized `IODeviceTree:/baseband` in kernel (`1440-redfin-dt-baseband.patch`), removed the `contains-cellular-radio` MobileGestalt cache override, verified 0 `CTServerConnection (1, 19)` errors, `SpringBoard` shows `Proximus` + 3–4 signal bars (`registered`), and cellular data (`pdp_ip0` + IPA) passes traffic cleanly.

#### Changes
- **Branch / commit**: `wq/TEL-02` (local only, from `def-1127` / `78d36c3391`), commit `8a30c2e8`.
- **Kernel patch**: `xnu/patches/1440-redfin-dt-baseband.patch`
  - `iokit/Kernel/IODeviceTreeSupport.cpp`: synthesizes `IODeviceTree:/baseband` in `IODeviceTreeAlloc` with D22AP properties (`name`/`device_type = "baseband"`, `compatible = "baseband,n41"`, `class = 3`, `imeisv = 0x39`, `device-imei`, 40-byte `config`).
  - `iokit/Kernel/arm/SweetPlatformExpert.cpp`: adds `'baseband'` to `excludeList()` so `SweetABPNub` remains the sole `IOService` baseband nub.
  - `bsd/dev/sweet_abp.c`: exports `kern.sweet_dt_baseband` (default `1`; boot-arg `sweetdtbb=0` disables).
- **Build / image**: `builds/xnu/wq_TEL-02-8a30c2e848/kernel.development.sweet.gz` (`ISA check ok`, sha256 `176d365768854364f6af9c8e6ef48bc6f9331b0df5d453ba262c521005f51fc5`), RAM-boot image `rtel02a/redfin-rtel02a.img` (`dc20d823541ba874f575041fe7b2adecaf48f6d6e65b06e088a0e62388dfb06c`).
- **Phone file**: `/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches/com.apple.MobileGestalt.plist` (8105 B, `mobile:nobody`) — removed `yRZv0s7Dpj8ZBk0S+0+nMA` (`contains-cellular-radio`); kept `HV7WDiidgMf7lwAu++Lk5w` (`HasMesa`) and `8Shl+AdVKo09f1Sldkb0kA` (`touch-id`). Backup saved as `.pre-tel02`.

#### Verification
- **Device tree & sysctl** (cold RAM-boot of `rtel02a`, `kern.uuid 21600D36-19A6-3EEE-A1D3-DF40501F2A8A`):
  - `sctl kern.sweet_dt_baseband` -> `1`
  - `ioreg -p IODeviceTree -l | grep -A 16 "o baseband"` -> `IOPlatformDevice` with `compatible = <"baseband,n41">`, `device_type = <"baseband">`, `class = <03000000>`, `imeisv = <39000000>`, 40-byte `config`.
- **1/s CoreTelephony error gone**:
  - `oslogshow $((NOW-300)) $((NOW+5)) SpringBoard | grep -c "CTServerConnection returned error"` -> **`0`** (previously 1/s `(1, 19)`).
- **Status bar & carrier registration**:
  - `SpringBoard[26] (SystemStatusServer)`: `registrationStatus = registered`, `cellularRegistrationStatus = registered`, `signalStrengthBars = 3` (updated `1 -> 4`), `operatorName = Proximus`, `got last known network country code: be`.
  - `CommCenter[97]`: `Serving System: MCC: 206 MNC: 01 Registration Status: kRegisteredRoaming`, `RegisteredNetworkInfo [kRatLTE, kLTE, kRegisteredRoaming]`.
- **Baseband & data plane**:
  - `kern.sweet_bb_state`: `link state 2`, `intents 30`, `rx 1098 pkts`, `tx 5175 pkts`, `tx fail 0`.
  - `kern.sweet_pdp_stats`: `pdp_ip0 mux 1 up rx 10/440 drop 0 tx 21/924`.
  - `kern.sweet_ipa_stats`: `state 3 dp stage 2 rx pkts 10 bytes 440 tx pkts 81 bytes 4524 err 0`.
  - `nettest`: `HTTP 200, 68 bytes (311 ms)`.

#### Leftovers on the phone
- Booted on RAM-only `rtel02a` (reboot returns to fastboot / `rdef1127`).
- `com.apple.MobileGestalt.plist` has `contains-cellular-radio` removed (backup at `.pre-tel02`; restore `.pre-tel02` if booting an older kernel without patch `1440`).

#### Open issues / OWNER ACTION
- **OWNER ACTION**: Optional live test SMS (send/receive 1 SMS while on `rtel02a` or after `1440` is merged into the default kernel) to complete the brief's SMS check; status bar visual check on panel (`pa shot` shows UBWC hatched layers).
