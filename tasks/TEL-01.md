# TEL-01: Modem survives offline/LPM (AOSS QMP)

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/TEL-01` (worktree `~/wt/TEL-01`) |
| Priority | tier 2 of 4 (2026-11-26 ranking) |
| Category | Not implemented |
| Value / complexity | 5/5 / 4/5 |
| Estimate | 3-5 agent-days |
| Phone use | heavy (modem resets need reboots) |
| Owner needed | no |
| Depends on | nothing |
| Overlaps (coordinate) | LOC-01 (airplane A/B), PWR-02 (sleep votes) |
| Earlier work | in main (xnu/src): patch 1430 |
| Kernel changes | commits on `task/TEL-01` in `xnu/src` (no patch numbers any more) |

## Read
- claude/redfin-status-2026-11-19-gnss.md (Airplane-mode A/B section)
- claude/redfin-status-2026-11-19-mpsslpm.md

## Where it stands (2026-11-26; verify on the phone before relying on it)
Airplane mode (modem offline/LPM) crashes the modem: `mcpm_modem_offline: AOSS RSC sequence failed` ([npaschedule]); the earlier `qmp_msg_client.c:812` crash is the same area. MPSS never restarts: no cell, Wi-Fi or GNSS until reboot. Linux serves this with qcom_aoss (QMP mailbox to AOSS, e.g. 'ddr_res', 'cx_mol', 'load state' messages) which our kernel lacks. Note 11-19 wifi-gnssab says airplane mode 'no longer crashes the modem (ipaqtime fix)': verify which is true on the current build before coding.

## Goal
Airplane mode on/off and modem LPM transitions work repeatedly with no modem crash; GNSS/Wi-Fi survive.

## Steps
1. First: on the current default, toggle airplane mode once (Settings) and watch for the npaschedule crash. If it no longer crashes, test 5 on/off cycles + check GNSS/Wi-Fi/cell recover, then report (smaller job).
2. If it crashes: study the AOSS QMP protocol from public sources (Linux drivers/soc/qcom/qcom_aoss.c, the lito/sm7250 devicetree's aoss_qmp node: mailbox base, IPCC/APCS doorbell) and what the modem's offline sequence expects from the AP (logs from the crash: last QMP messages).
3. Implement a minimal QMP mailbox client (sweet_aoss.c) answering/forwarding what's needed: link up handshake, the load-state messages the modem's power manager uses. Switch kern.sweet_aoss.
4. Test: airplane on/off x5, cell data back each time (small transfer only: SFR data cap), GNSS session still accepted, Wi-Fi up.

## Done when
5 clean airplane cycles, no modem crash, cell + Wi-Fi + GNSS recover.

## Stop and report if
Any change to modem firmware or EFS: forbidden.

## Out of scope
Modem SSR (restart after a real crash): note if easy, separate item.

## Result log

- 2026-11-29 13:01 migration: the report below moved here from agent/briefs/2026-11-26/results/TEL-01.md

### Report


- **Outcome**: done — `bsd/dev/sweet_mpss.c` already has a working AOSS QMP client (`sweet_qmp_send`), and the real airplane-mode stall on `rdef1127` was missing `ipa_cfg_qtime()` in kernel IPA init (`bsd/dev/sweet_ipa.c`), which had been fixed in `wland` (`4189d6e2`) but omitted when IPA moved into the kernel. Added `1430-redfin-ipa-qtime.patch` (`kern.sweet_ipa_qtime=1`); verified **5 consecutive clean Airplane Mode on/off cycles** (`Online -> LowPower -> Online`) with zero modem crashes, zero QMI stalls, zero GLINK TX failures, and full cell + Wi-Fi + GNSS server survival.

#### Changes
- **Branch / commit**: `wq/TEL-01` (local only, from `def-1127` / `78d36c3391`), commit `5de9fa43`.
- **Kernel patch**: `xnu/patches/1430-redfin-ipa-qtime.patch`
  - `bsd/dev/sweet_ipa.c`: runs downstream `ipa_cfg_qtime()` in `ipa_hw_init()` (`QTIME_TIMESTAMP_CFG = 0x00180e8e`, `TIMERS_PULSE_GRAN_CFG = 0x00000123`, toggles `TIMERS_XO_CLK_DIV_CFG` bit 31 on), gated by `kern.sweet_ipa_qtime` (default `1`, boot-arg `sweetipaqtime=0` disables).
- **Build / image**: `builds/xnu/wq_TEL-01-5de9fa4344/kernel.development.sweet.gz` (`ISA check ok`, sha256 `49a080f7966e029c05935182ea244fcfdde1d2679a72f45b9b52ba701f17807d`), RAM-boot image `rtel01a/redfin-rtel01a.img` (`a956e4fb249cd496448a51225d882270f13c6de30cd1fe47d3c5e53463bf67e3`).
- **Phone files**: none left (temporary `/var/local/tmp/airplane_ctl` `RadiosPreferences` helper removed after testing).

#### Verification
- **Before fix (`rdef1127`)**: Airplane Mode ON (`RadiosPreferences`) sent `WDS 0x0021`/`0x002d` + `DMS 0x002e` (`LowPower`), stalling modem WDS/DMS/QOS/DSD (`NO ANSWER in 5 s`), filling `sweet_bb.c`'s `gl.ri[]` (`intents 256`), and permanently failing TX (`tx fail 1431`, `error 5`).
- **Boot log (`rtel01a`, `kern.uuid 4F19761A-B5F3-3EFD-9872-0726CC366A1D`)**:
  - `sctl kern.sweet_ipa_qtime` -> `1`
  - `[  62.753] SWEET IPA: qtime: QTIME_TIMESTAMP_CFG=0x180e8e PULSE_GRAN=0x123 XO_CLK_DIV 0xbf -> 0x800000bf`
- **5 Airplane Mode on/off cycles** (`airplane_ctl 1` -> `0`, `dp stage 2` active with traffic):
  - Every cycle transitioned `Online -> LowPower` in `154–216 ms`, `LowPower -> Online` in `15–27 ms`, and returned to `Serving System: MCC: 206 MNC: 01 Registration Status: kRegisteredRoaming` + `IPv4Service: online` in `< 1 s`.
  - After Cycle 5:
    - `kern.sweet_bb_state`: `link state 2`, `intents 30`, `rx 1834 pkts`, `tx 5557 pkts`, `tx fail 0`.
    - `kern.sweet_bb_stats`: `fwd 462 resp 462 ind 701`, `sendfail 0`, `late 0`.
    - `kern.sweet_ipa_stats`: `state 3 dp stage 2 rx pkts 5 bytes 220 tx pkts 43 bytes 2404 err 0`.
    - `kern.sweet_pdp_stats`: `pdp_ip0 mux 1 up rx 5/220 drop 0 tx 20/880`.
    - `kern.sweet_wlan_stats`: `state 5 tx 8946/8946 fail 0 rx 14273`.
    - `kern.sweet_loc_stats`: `active 1 srv 1(0:57)` (modem LOC QRTR server alive).
    - `nettest`: `HTTP 200, 68 bytes (317 ms)`.
    - `sctl kern.sweet_mdm_crash 3`: SMEM 421 unchanged (`SFR Init: wdog or kernel error suspected.`), 0 modem crashes, 0 `NO ANSWER` during all 5 cycles.

#### Leftovers on the phone
- Booted on RAM-only `rtel01a` (`airplaneMode=0`; `com.apple.MobileGestalt.plist` restored to `.pre-tel02`).

#### Open issues
- None blocking TEL-01. (Side note: `bsd/dev/sweet_bb.c`'s `gl.ri[]` 256-slot intent table can still wedge if a modem QMI server ever stalls permanently, though it no longer triggers under airplane mode.)
