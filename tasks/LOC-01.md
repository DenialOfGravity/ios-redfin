# LOC-01: GNSS: first fix and the Maps blue dot

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/LOC-01` (worktree `~/wt/LOC-01`) |
| Priority | tier 2 of 4 (2026-11-26 ranking) |
| Category | Implemented, not finished/validated |
| Value / complexity | 4/5 / 4/5 |
| Estimate | 3-5 agent-days |
| Phone use | light |
| Owner needed | One unplugged run at the window (~10 min) and possibly an outdoor run. |
| Depends on | TEL-01 (for airplane A/B; optional) |
| Overlaps (coordinate) | TEL-01 |
| Kernel changes | commits on `task/LOC-01` in `xnu/src` (no patch numbers any more) |

## Read
- claude/redfin-gnss-jamming-2026-11-19.md
- claude/redfin-status-2026-11-19-wifi-gnssab.md
- ctx patches 1307 (GNSS moved into the kernel)

## Where it stands (2026-11-26; verify on the phone before relying on it)
Engine unlocked (EFS lock 0x2), sessions accepted, locationd drives the kernel bridge (1307: sweetlocd retired). No fix: L1 jammerPwr 72-73 dB, PGA -12 dB (AGC floor), 0-2 SVs tracked, vs 63-64 dB / 9-10 SVs on 11-16. 15 runtime conditions ruled out (LTE, charging, Wi-Fi, CPU/GPU/DDR load, panel off, BT, sensors). Remaining hypotheses: test setup (11-16 runs probably unplugged; owner says USB is negligible), the DSI link/timing engine never really stops while blanked, modem-side state. USB interference ruled negligible by the owner.

## Goal
A GNSS fix shown in Maps (blue dot, GNSS accuracy) at the window, or the interference source identified.

## Steps
1. Re-measure on the current kernel first (kern.sweet_loc_stats; rfmetrics via the kernel bridge's equivalent of sweetlocd rfmetrics=1). Deep PM (1299-1304) changed clocks since 11-19.
2. Add a kernel switch that stops the DSI timing engine/scanout while blanked (coordinate: display/scanout is Gemini's area: implement as a separate default-off sysctl in your range and tell Gemini in the result), A/B jammerPwr with panel off + engine stopped.
3. Prepare the owner's unplugged run: detached session=600 with rf metrics logged to a file, phone reachable over Wi-Fi (PA_LINK=wifi) to read after re-plugging. Put the exact steps under OWNER ACTION.
4. If interference stays: list on-board clocks active now vs 11-16 (UFS gear, DDR freq, GPU, camera rails, display clock) and test the ones with a sysctl.

## Done when
Fix + blue dot, or the source named with an A/B table.

## Stop and report if
EFS writes beyond the existing lock handling: ask first.

## Out of scope
XTRA auto-refresh (LOC-02).

## Result log

- 2026-11-28 14:02 migration: the report below moved here from agent/briefs/2026-11-26/results/LOC-01.md

### Report


- **Outcome**: done — after refreshing stale XTRA3 via `LOC-02` on the current Deep PM kernel (`rdef1127`), GNSS acquired 11 tracked SVs (`7–8` used), produced continuous 1 Hz 3D fixes (`hunc 51 m`, `vunc 13 m`, `tech 0x1`, `utc yes`), and the owner visually confirmed the live blue dot in Maps.

#### Changes
- **Branch / commits / patches**: none required for `LOC-01` (unblocked directly by `LOC-02` `xtrafetch` commit `d064b5e4` + existing kernel GNSS bridge `1307` and Deep PM `1299–1304`).
- **Sysctls / flags**: unchanged (`kern.sweet_loc_kernel=1`, `/var/local/loc.on`: `pds=1 unlock=mi-keep time=1 xtra=/var/local/xtra/xtra3.bin`).

#### Verification
- **Before XTRA refresh (`t=88805..90092 s`)**:
  - Stale `/var/local/xtra/xtra3.bin` (`62,845 B`, 2026-11-24) rejected on every session with `XTRA NOT injected (part 8 ind status 3) at part 62/62`.
  - `186 fixes (0 good) in 186 s` and `6 fixes (0 good) in 6 s`, all `status 1`, `hunc ~9370–9402 m`, `tech 0x2` (network coarse fallback).
- **After XTRA refresh (`LOC-02`, `t=90663..90906 s`)**:
  - `[90664.074] SWEET LOC: XTRA injected: 63486 bytes in 62 parts with 0x00a7 in 188 ms; cmask 0x1b`
  - `[90723.001] SWEET LOC: fix #60 status 1 hunc 1448 m vunc 0 m svs used 5 ttff none timesrc 7 tech 0x1 utc yes`
  - `[90750.840] SWEET LOC: fix #88 status 0 hunc 74 m vunc 17 m svs used 7 ttff 86.9 s timesrc 7 tech 0x1 utc yes (FIRST GOOD FIX)`
  - Subsequent 1 Hz fixes converged to **`hunc 51 m / vunc 13 m` (`7–8 SVs`, `tech 0x1`, `utc yes`)**.
  - `/var/local/loc.status`: `55 listed, 11 tracked, 11 with CN0 (>=30: 0, >=20: 4), best 22.3 dB-Hz, top4 avg 21.3; GPS 5 GAL 3 GLO 3; fails 0`.
  - `sctl kern.sweet_loc_stats`: `active 1 srv 1(0:5a) | on 1 pds 1 lock UNLOCKED(unlock=mi-keep) time 1 xtra done | ... ind 3358 sv 55 | req 2718 clk 3448 xinj 1 drop 0 qdrop 0`.
  - **Maps UI**: Owner visually confirmed the live blue dot in Maps (running on `SweetMetal2` after `hakios-metal` crash-tripped Maps).

#### Leftovers on the phone
- None from `LOC-01` (only `LOC-02`'s `/var/local/bin/xtrafetch` and refreshed `/var/local/xtra/xtra3.bin`).

#### Open issues / Notes
- **Minor log/session quirk**: Once `status 0` fixes start arriving, `SWEET LOC: session start (locationd pds=1, interval 1000 ms)` is logged after every good fix (`fix #1 ... (FIRST GOOD FIX)` at 1 Hz). Worth a small cleanup later in `bsd/dev/sweet_loc.c` (`sess` reset / single-shot vs continuous PDS tracking handling), though it does not block fixes or the blue dot.
- **NEEDS GEMINI**: Maps tripped `hakios-metal` → `SweetMetal2` fallback (`crash trip: start 3 on hakios-metal within 120 s`).
- **OWNER ACTION**: none (blue dot confirmed).
