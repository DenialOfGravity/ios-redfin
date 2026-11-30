# PWR-02: RPMh sleep/wake vote sets

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/PWR-02` (worktree `~/wt/PWR-02`) |
| Priority | tier 2 of 4 (2026-11-26 ranking) |
| Category | Not implemented |
| Value / complexity | 4/5 / 4/5 |
| Estimate | 3-4 agent-days |
| Phone use | heavy |
| Owner needed | no |
| Depends on | nothing |
| Overlaps (coordinate) | TEL-01, PWR-03 |
| Earlier work | in main (xnu/src): patch 1620, 1621, 1622, 1623, 1624 |
| Kernel changes | commits on `task/PWR-02` in `xnu/src` (no patch numbers any more) |

## Read
- claude/redfin-status-2026-11-21-venus-baseline.md (Open issue 8)
- PF/logs/research/venus-rpmh-agg-2026-11-20.md (on disk)

## Where it stands (2026-11-26; verify on the phone before relying on it)
RPMh votes go to the active set only. Linux also programs sleep and wake TCS sets so the AOSS can drop DDR/CX/MX and bus votes when the APSS subsystem enters power collapse. Without them, the SoC can't reach its low-power state even when all CPUs idle.

## Goal
Sleep/wake TCS programming for the votes we own (bus/ARC/VRM) so the SoC drops to its idle rails when the APSS is in collapse; measurable screen-off current drop.

## Steps
1. Read Linux's rpmh-rsc sleep/wake handling (public) and our 1269/1277 vote code.
2. Program sleep/wake sets on vote changes; flush before the last CPU collapses (the cluster PM path in 1299-1304).
3. Measure with kern.sweet_batt current (PWR-03 method) screen off 10 min, on/off.

## Done when
Lower screen-off current with no hangs on 10 sleep/wake cycles.

## Result log

- 2026-11-30 13:56 migration: the report below moved here from agent/briefs/2026-11-26/results/PWR-02.md

### Report


- **Outcome**: done (promoted to `agent/cycle-base.txt` = `rpwr02`) — `rpwr02` (`wq/PWR-02` @ `e152a9a917`, `1620-redfin-rpmh-sleep-wake-tcs.patch`) built cleanly (`ISA check ok`, 485 patches), passed 10× `pa wake`/`pa sleep` cycles (`kern.sweet_rpmh_sw=3`, `sleep_cmds=40`, `wake_cmds=38`, `flushes` `3 -> 63`, `MC0`/`SH0` low/top `-> 0`), and completed a 34.1 min unplugged screen-off soak with `kern.sweet_rpmh_sw=3` cleanly (`panic 0`, `watchdog 0`, `0` stalls/crashes/RPMh errors).

#### Changes
- **Branch / commit**: `wq/PWR-02` (local only, off `rnet02` / `cf842cc0`), HEAD `e152a9a917d5b0ba76e1e65d621ff9ff46889863` (includes `0372dbd9` per-command `RH_MSGID`/`RH_WAIT` fix and `4b294a24` display-change hook outside `dcvs_thread`). Never pushed to `origin`.
- **Bundle / build / image**: `agent/stage/wq-PWR-02.bundle` (verified ok); `builds/xnu/wq_PWR-02-e152a9a917` (`kernel.development.sweet` sha256 `2aff57e8d774cb946effbee32d8d1d4298fb6e16b89c4912f9572393c6b87568`, `ISA check ok`); `rpwr02/redfin-rpwr02.img` (base `rnet02`, sha256 `17e9c825cf6c05be6e402edca77c11b26c82b3561bcb5201f39dfbc7ef44fb91`).
- **Promotion**: `agent/cycle-base.txt` = `rpwr02` (previous `rnet02` backed up in `agent/cycle-base.txt.pre-rpwr02`).
- **Kernel patch**: `xnu/patches/1620-redfin-rpmh-sleep-wake-tcs.patch` (`bsd/dev/sweet_rpmh.c`, `bsd/dev/sweet_gpu.c`, `bsd/dev/sweet_cpufreq.c`) — programs `RH_SLEEP_START=2` (`TCS 2..4`) and `RH_WAKE_START=5` (`TCS 5..7`) with per-command `RH_MSGID` (`RH_WRITE_ACK`), `RH_ADDR`, `RH_DATA`, `RH_WAIT=0`; hooks `sweet_gpu_bus_pm_tick()` into `sweet_cpufreq_display_changed()` and `sysctl_sweet_rpmh_sw`.
- **Sysctls**: `kern.sweet_rpmh_sw` (RW int, default `0`: bit 0 = program SLEEP/WAKE TCS 2–7, bit 1 = drop GPU `MC0`/`SH0` on `sweet_display_off`), `kern.sweet_rpmh_sw_state` (RD string).
- **Phone files**: none (RAM-only boot).

#### Verification
- **10× `pa wake` / `pa sleep` (`kern.sweet_rpmh_sw=3`, `job-20261130-100825-588489`, 175 s)**: `kern.uuid` `39E172BF-0BD5-3A27-A474-9731D01CFA15`; `flushes` `3 -> 63` (+3/transition), `sleep_cmds=40`, `wake_cmds=38`, `errs=0`, `dirty=0`; `kern.sweet_rpmh_tcs_stats` `votes=35 -> 75`, `fast-seen=75`, `timeouts=0`; `klog` `panic 0`, all `MC0`/`SH0` low/top votes `-> 0`.
- **Unplugged screen-off soak (`kern.sweet_rpmh_sw=3`, `t=1930.5..3974.9 s`, 34.1 min)**:
  - Display off `[1930.516]` -> `SWEET GPU: bus vote MC0/SH0 low -> 0`; wake `[3974.895]` -> `MC0/SH0 top -> 0`, clean USB re-attach (`+226..+293 mA`).
  - `kern.sweet_rpmh_sw_state`: `flushes` `65 -> 74`, `sleep_cmds=40`, `wake_cmds=38`, `errs=0`, `dirty=0`.
  - `kern.sweet_rpmh_tcs_stats`: `tcs=3 test=0 votes=115 fast-seen=115 ambiguous=0 retrig=0 accepted=0 timeouts=0 gapmax_us=0`.
  - `klog` (`38406` lines): `panic 0`, `watchdog 0`, `SWEET STALL: 0`, `0` new userland `CRASH` entries during the soak.
  - Battery: `97% (3869 mAh) -> 89% (3561 mAh)` (`308 mAh` over `33.6 min` = `549.9 mA` avg); `SWEET CHG30` (`n=68`) avg `-576.1 mA` (`-476..-708 mA`); `SWEET BATTERY` (`n=33`) avg `-574.7 mA` (`-492..-716 mA`); GPU `45.1..53.4 C`, DDR `44.1..53.1 C`.

#### Leftovers on the Phone
- none (`kern.sweet_rpmh_sw` reverted to `0`; `rpwr02` booted RAM-only).

#### Open issues, NEEDS GEMINI, OWNER ACTION
- **Open issues**: CPU0 remains out of APSS cluster collapse (`0x41002244` / `0x4100c244`), so AOSS hardware execution of SLEEP/WAKE TCS 2–7 waits on cluster collapse enablement (hence ~550–576 mA screen-off floor).
- **NEEDS GEMINI**: none.
- **OWNER ACTION**: none.

#### Follow-up Stack & Unplugged Verification (`rpwr02d` / `rpwr02e` / `rpwr02g` / `rpwr02h`, 2026-11-30)
- **Additional patches on `wq/PWR-02` (`HEAD = 5f7825c748b287ee06415a4801eb64c59976df43`, staged in `agent/stage/wq-PWR-02.bundle`)**:
  - `1621-redfin-psci-os-idle-aoss-resumes.patch` (`d4db501e`): OS-initiated `PSCI_SET_SUSPEND_MODE(1)` (`0x8400000F`), non-fatal `PSCI_DENIED (-3)` recovery, per-core (`3`), cluster (`4`, `0x41002244`), and AOSS (`5`, `0x4100c244`) idle states.
  - `1622-redfin-wlan-ps-usb-unplug-idle.patch` (`523aab4a`, build `builds/xnu/wq_PWR-02-523aab4a11` / UUID `83A614DA-D62A-3FAC-897C-62E073BED757` / `rpwr02e`): sysctl `kern.sweet_wlan_ps` (`0=off`, `1=STA_PS_MODE=1` on display-off, `2=always on`) + `500 ms` unplugged backoff in `ud_thread`, `ud_netlog_thread`, and `ud_log_thread`.
  - `1623-redfin-gpu-gmu-slumber.patch` (`00a8e431`, `56f21ef7`, `e13c6445`, build `builds/xnu/wq_PWR-02-e13c6445c7` / UUID `C0AE27D2-FE21-3690-B0A5-24AA0C9EFE49` / `rpwr02g`): Adreno 620 GMU slumber + GX/CX GDSC power collapse (`kern.sweet_gpu_slumber`, `kern.sweet_gpu_slumber_stats`); fixed `gcc gpu_cfg_ahb` clock-on ordering before `GPUCC` reads in `power_cx()` and retained `gcc gpu_cfg_ahb` in `a6_slumber()`.
  - `1624-redfin-fb-dcs-sleep-in.patch` (`5f7825c7`, build `builds/xnu/wq_PWR-02-5f7825c748` / UUID `971B8627-3A1D-3F43-AD9A-844C2CAAABF9` / `rpwr02h`): opt-in `kern.sweet_fb_sleep_blank` bit 1 (`=3`) pausing `INTF_TEAR_AUTOREFRESH` bit 31 and sending DCS `0x10` (Sleep In) on display off + DCS `0x11` (Sleep Out) / rate restore / autorefresh resume on display on.
- **Subsystem & Full-Stack Verification (`rpwr02e`, `rpwr02g`, `rpwr02h`)**:
  - `rpwr02e` (`kern.sweet_idle=5`, `kern.sweet_rpmh_sw=3`): plugged 61 s screen-off A/B (`job-20261130-124733-438acf`, `chg=0`) showed `wlan_ps=1` (`logs/pwr-drain-ab-wps1-20261130-125005.log`) averaged `+67.2 mA` vs `-20.5 mA` for `wlan_ps=0` (`logs/pwr-drain-ab-wps0-20261130-124848.log`), a **`+87.7 mA` avg (`+87.5 mA` median)** lower SoC draw; `nettest` (`dns`, `tcp :80`, `https 200`) passed after wake.
  - `rpwr02g`: verified `slumber` (`hfi 0`, `gx_gdsc 222801`, `cx_gdsc 222001`, `cx=0 gx=0`), wake (`zap: resume rc 0`, `299 ms`), frames moving (`205 -> 311`), `0` errors across 3 slumber/wake cycles.
  - `rpwr02h` (`kern.sweet_fb_sleep_blank=3`): verified `DCS 0x28 + 0x51 0 + 0x10` (`autoref 0x1`) on sleep, `DCS 0x11 + 0x29` (`autoref 0x80000001`) on wake, frames moving (`669 -> 798`), and `pa shot` clean (`1080x2340`).
  - `rpwr02h` full-stack unplugged screen-off soak (`pwr-drain-unplug-stack-20261130-135438.log`, `666 s` / `11.1 min`, `disp_off 12/12`, all 5 optimizations active): coulomb counter `3997 -> 3949 mAh` (`48 mAh` over `10.2 min` = **`282.2 mA` avg** vs `549.9 mA` on `rpwr02` / `534.4 mA` on `rpwr02d`), `SWEET CHG30` unplugged (`n=22`) avg **`-276.0 mA`** (`-235..-399 mA` vs `-576.1 mA` on `rpwr02`), `pwr-drain` unplugged (`idx=1..11`) avg **`-311.5 mA`** (median `-293.5 mA`), AOSS (`0x4100c244`) resumes `+29,656` (`946 -> 30602`, max `51.9 ms`, `err0`), cluster (`0x41002244`) resumes `+14,090` (`639 -> 14729`, max `23.5 ms`), `flushes` `9->15`, `errs=0`, `panic 0`, `SWEET STALL: 0`, `_ud_thread` 85/s storm eliminated.
