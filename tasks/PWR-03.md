# PWR-03: Screen-off battery drain measurement

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/PWR-03` (worktree `~/wt/PWR-03`) |
| Priority | tier 2 of 4 (2026-11-26 ranking) |
| Category | Implemented, not finished/validated |
| Value / complexity | 3/5 / 2/5 |
| Estimate | 1-2 (wall clock) agent-days |
| Phone use | light (long idle) |
| Owner needed | Ideally one unplugged hour (phone on Wi-Fi link). |
| Depends on | nothing |
| Overlaps (coordinate) | PWR-01, PWR-02 |
| Kernel changes | commits on `task/PWR-03` in `xnu/src` (no patch numbers any more) |

## Read
- claude-docs/redfin-wrapup-2026-11-25-xnu-bridges.md (Open 2) on disk

## Where it stands (2026-11-26; verify on the phone before relying on it)
Deep PM (1299-1304) and the userland-to-kernel moves are in, but long-window screen-off drain has never been measured. kern.sweet_batt and kern.sweet_ipcc_stats exist. On USB from the PC the phone charges at SDP 500-900 mA, which hides drain.

## Goal
mA (or %/h) screen-off and screen-on idle, plugged vs unplugged, with the top wakers; a repeatable script for later A/Bs.

## Steps
1. Script: sample kern.sweet_batt + wakeups every 60 s into a phone-side file (survives USB unplug), read later over Wi-Fi/USB.
2. Run 1: plugged with charging paused (kern.sweet_chg 0 for the run, restore after). Run 2: owner unplugs 1 h (OWNER ACTION).
3. Compare with stock Pixel 5 published idle numbers (roughly).

## Done when
Numbers + script committed (tools-claude).

## Stop and report if
Don't leave charging off.

## Result log

- 2026-11-30 13:56 migration: the report below moved here from agent/briefs/2026-11-26/results/PWR-03.md

### Report


- **Outcome**: done — built repeatable detached phone-side drain & top-waker sampler (`tools-claude/pwr-drain.sh`), ran plugged screen-off A/B (`kern.sweet_chg=0`, `kern.sweet_rpmh_sw=0` vs `3`), and combined with the 34.1 min unplugged screen-off soak on `rpwr02` (`39E172BF-0BD5-3A27-A474-9731D01CFA15`).

#### Changes
- **Script**: `PF/tools-claude/pwr-drain.sh` (sha256 `ffaec2c6a60a7dbe97b2d9219030113520e0f7e244519c3a1bbcf1f6292809cd`, `bash -n` ok). Deploys `/var/tmp/pwr-drain-phone.sh` on the phone (detached `/bin/sh` loop, survives USB unplug), samples `kern.sweet_batt`, `kern.sweet_rpmh_sw_state`, `kern.sweet_ipcc_stats`, `kern.sweet_wlan_stats`, `kern.sweet_chg`, `kern.sweet_wake_top`, and `kern.sweet_irq_top`, pulls logs to `logs/pwr-drain-*.log`, and symbolises wakers/IRQs via `llvm-nm`.
- **Kernel patches / branch**: none (tooling + measurement only).
- **Phone files**: `/var/tmp/pwr-drain-phone.sh` + `/var/tmp/pwr-drain-ab-sw{0,3}.log` (volatile `/var/tmp`, no persistent system files modified).

#### Verification
- **Plugged screen-off A/B (`pwr-drain.sh ab --secs 120 --interval 30 --chg 0`, `job-20261130-111217-da4405`, 500 mA USB SDP hardware limit)**:
  - `kern.sweet_rpmh_sw=0` (`logs/pwr-drain-ab-sw0-20261130-111436.log`, 122 s, `disp_off 5/5`): net batt avg **`+4.4 mA`** (median `+8.0`, `-23..+25 mA`, `4330->4319 mV`), IPCC `+20` (`0.2/s`), WLAN `+4429` (`36.3/s`).
  - `kern.sweet_rpmh_sw=3` (`logs/pwr-drain-ab-sw3-20261130-111657.log`, 122 s, `disp_off 5/5`): net batt avg **`+26.2 mA`** (median `+27.0`, `-5..+46 mA`, `4328->4326 mV`), IPCC `+17` (`0.1/s`), WLAN `+2664` (`21.8/s`).
  - **Delta (`sw=3` vs `sw=0`)**: **`+21.8 mA` avg (`+19.0 mA` median)** net battery shift (~20 mA lower screen-off SoC draw from GPU `MC0`/`SH0` keepalive drop).
- **Unplugged screen-off soak (`rpwr02`, `kern.sweet_rpmh_sw=3`, `t=1930.5..3974.9 s`, 34.1 min)**:
  - `97% (3869 mAh) -> 89% (3561 mAh)` = **`308 mAh` / `33.6 min`** = **`549.9 mA` avg** (`~13.8%/h`); `SWEET CHG30` (`n=68`) avg **`-576.1 mA`** (`-476..-708 mA`); `SWEET BATTERY` (`n=33`) avg **`-574.7 mA`** (`-492..-716 mA`).
- **Unplugged screen-on active reference (`rpwr02`, `kern.sweet_rpmh_sw=0`, `t=953..1500 s`, 9.1 min)**: `100% (3995 mAh) -> 96% (3840 mAh)` at `-598..-1166 mA` (~26%/h).
- **Top screen-off `kernel_task` wakers (`122 s` windows)**: `_thread_call_thread+0x308` (`32.7–32.9/s`), `_ud_netlog_thread+0x88` (`23.2–23.4/s`), `_sweet_wlan_thread+0x5cd8` (`21.7–36.2/s`), `_keys_thread+0x8c` (`19.5/s`), `_ud_log_thread+0xe8` (`12.6–12.7/s`), `__mpsc_queue_thread_continue+0x50` (`12.0–12.2/s`), `_ipa_thread+0x38cc` (`7.4–9.9/s`), `_ssr_thread+0x1e0` (`7.4–9.9/s`).
- **Top screen-off IRQs**: `INTID 1` IPI (`355–371/s`), `INTID 19` vtimer (`280–286/s`), `INTID 40` SPI 8 (`118–124/s`), `INTID 272` SPI 240 (`4.6–4.8/s`), `INTID 261` SPI 229 (`0.1–0.2/s`).
- **Stock Pixel 5 comparison (4080 mAh)**: Stock Android screen-off deep sleep is ~10–25 mA (~0.3–0.6%/h); current iOS port is ~550–576 mA (~13.8%/h) because CPU0 stays out of APSS cluster collapse (`0x41002244`/`0x4100c244`) so AOSS never executes SLEEP TCS 2–4, plus ~350/s IPI + ~280/s vtimer + ~120/s SPI 8 IRQs.

#### Leftovers on the Phone
- Sysctls verified clean: `kern.sweet_chg=1`, `kern.sweet_wake_prof=0`, `kern.sweet_rpmh_sw=0`, `batt=4384 mV +447 mA (plugged)`, no running `pwr-drain` PID. Temporary `/var/tmp/pwr-drain-*` files only.

#### Open issues, NEEDS GEMINI, OWNER ACTION
- **Open issues**: Main ~550 mA screen-off floor is blocked on APSS cluster collapse + reducing `INTID 40` (SPI 8, `120/s`) and `_sweet_wlan_thread` (`22–36/s`). Also note `kern.sweet_chg=0` restores ABL's 500 mA USB SDP limit rather than suspending charging completely (true zero-input drain requires unplugging).
- **NEEDS GEMINI**: none.
- **OWNER ACTION**: Optional — for a full 1 h unplugged screen-off baseline with per-minute waker logs, run `tools-claude/pwr-drain.sh start unplug-1h --interval 60 --rpmh-sw 3`, unplug 1 h, then run `tools-claude/pwr-drain.sh stop unplug-1h`.

#### Full Power Stack Unplugged Screen-Off Run (`rpwr02h`, 2026-11-30)
- **Run & log**: `unplug-stack` (`logs/pwr-drain-unplug-stack-20261130-135438.log`, `12` samples over `666 s` / `11.1 min`, `uuid=971B8627-3A1D-3F43-AD9A-844C2CAAABF9`, `disp_off: 12/12`, `chg=1`, `wake_prof=1`) with `kern.sweet_idle=5`, `kern.sweet_rpmh_sw=3`, `kern.sweet_wlan_ps=1`, `kern.sweet_gpu_dcvs=1`, `kern.sweet_gpu_slumber=1`, and `kern.sweet_fb_sleep_blank=3`.
- **Current & battery metrics (unplugged window `idx=1..11`)**:
  - Coulomb counter (`SWEET BATTERY` `mAh`): `3997 mAh` (`t=502.0 s`) -> `3949 mAh` (`t=1114.4 s`) = **`48 mAh` over `10.2 min` = `282.2 mA` avg** (`~6.9%/h` on 4080 mAh vs `549.9 mA` / `~13.8%/h` on `rpwr02` and `534.4 mA` on `rpwr02d`).
  - `SWEET CHG30` unplugged (`n=22`, `t=486.0..1118.2 s`): **`-276.0 mA` avg** (`-235..-399 mA` vs `-576.1 mA` on `rpwr02` and `-547.8 mA` on `rpwr02d`).
  - `pwr-drain` unplugged samples (`idx=1..11`): **`-311.5 mA` avg**, median **`-293.5 mA`** (`-246..-407 mA`, `4392 -> 4351 mV`).
  - Plugged `wlan_ps` A/B on `rpwr02e` (`job-20261130-124733-438acf`, `chg=0`, `61 s` each, `idle=5`, `rpmh_sw=3`): `wlan_ps=0` (`logs/pwr-drain-ab-wps0-20261130-124848.log`) avg **`-20.5 mA`** vs `wlan_ps=1` (`logs/pwr-drain-ab-wps1-20261130-125005.log`) avg **`+67.2 mA`** (`+87.7 mA` avg / `+87.5 mA` median SoC draw reduction).
  - Plugged `gpu_slumber` A/B on `rpwr02g` (`job-20261130-132108-d3cb1b`, `chg=0`, `60 s` each, battery at `4427..4428 mV` CV taper): `gpu_slumber=0` (`logs/pwr-drain-ab-gpusl0-20261130-132223.log`) avg `+17.8 mA` vs `gpu_slumber=1` (`logs/pwr-drain-ab-gpusl1-20261130-132341.log`) avg `+12.8 mA` (IPIs `426.7 -> 312.8/s`, vtimers `408.5 -> 281.8/s`, `_dcvs_thread` `9.8/s` eliminated).
- **Top wakers (`unplug-stack`, `665.0 s` profiled)**: `_sweet_wlan_thread+0x6888` (`36.4/s`), `_thread_call_thread+0x308` (`34.8/s`), `_ud_netlog_thread+0xdc` (`19.7/s`), `_keys_thread+0x8c` (`19.5/s`), `__mpsc_queue_thread_continue+0x50` (`16.1/s`), `_ud_log_thread+0x100` (`10.0/s`), `_ssr_thread+0x1e0` (`9.0/s`), `_ipa_thread+0x38cc` (`8.1/s`). Unplugged `_ud_thread` 85/s storm no longer appears in top wakers.
- **Top IRQs (`unplug-stack`, `665.5 s` profiled)**: `INTID 1` (`438.7/s`), `INTID 19` (`316.6/s`), `INTID 40` (`118.8/s`), `INTID 261` (`0.6/s`), `INTID 638` (`0.3/s`), `INTID 272` (`0.3/s`), `INTID 240` (`0.2/s`), `INTID 332` (`0.1/s`).
- **Hardware sleep**: AOSS (`0x4100c244`) resumes `+29,656` (`946 -> 30602`, max `51.9 ms`, `err0`), cluster (`0x41002244`) resumes `+14,090` (`639 -> 14729`, max `23.5 ms`), `panic 0`, `SWEET STALL: 0`.
