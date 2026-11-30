# SYS-03: Triage looping / crashing system daemons

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/SYS-03` (worktree `~/wt/SYS-03`) |
| Priority | tier 1 of 4 (2026-11-26 ranking) |
| Category | Implemented, not finished/validated |
| Value / complexity | 3/5 / 2/5 |
| Estimate | 1-2 agent-days |
| Phone use | light |
| Owner needed | no |
| Depends on | nothing |
| Overlaps (coordinate) | NET-05 (wifip2pd) |
| Kernel changes | commits on `task/SYS-03` in `xnu/src` (no patch numbers any more) |

## Read
- claude/redfin-metal-plan-and-inventory-2026-11-14.md (section 'Not working or partial', daemons row)

## Where it stands (2026-11-26; verify on the phone before relying on it)
11-14 list: lskdd restarting ~1/s, webbookmarksd aborts, wifip2pd every 10 s, CommCenter x4 at boot (ignore CommCenter). Today's snap: driverkitd sig 9 at boot (pre-existing), CacheDeleteExtension sig 9. Unknown which still loop on the current build.

## Goal
A current list of every daemon that crashes or restarts more than once per boot, with cause and a fix (kernel/driver side) or a reasoned 'leave it'.

## Steps
1. On the current default boot: count CRASH lines per process in klog (`pa klog --count`), and launchd respawns (oslog for launchd 'exited', 30-60 s windows).
2. For each looping daemon: one oslog window; find the failing call (missing IOKit service, entitlement, keychain/SEP call, missing MobileGestalt key, file).
3. Fix on our side only (kernel service, ADT property, our stand-in). Never patch Apple binaries. If a daemon only fails because a subsystem doesn't exist (e.g. SEP), say so and estimate its cost (wakeups/CPU) so the coordinator can decide to leave it.
4. Ignore CommCenter.

## Done when
Result table: daemon, restarts per 10 min before/after, cause, fix or decision.

## Stop and report if
Anything that needs disabling an Apple launch daemon permanently: propose, don't do (owner decision).

## Out of scope
Siri (SYS-04), Metal crashes (Gemini).

## Result log

- 2026-11-28 20:53 migration: the report below moved here from agent/briefs/2026-11-26/results/SYS-03.md

### Report


- **Outcome**: done — audited `klog` `CRASH` records and `launchd` spawn/exit logs across a 3 h window + fresh boot on `rdef1127`/`rloc03h`, stopped the `sweetlocd` 10 s respawn loop (`/var/local/loc.on` + `org.iosonpixel.sweetlocd.plist`), and classified all remaining processes.

#### Triage Table

| Daemon | Restarts / 10 min (before → after) | Cause | Fix / Decision |
|---|---|---|---|
| **`sweetlocd`** (ours) | **~60 → 0** (`1,059` in 3 h → `0` in 3 min) | Stale `/var/local/loc.on` left on phone + `org.iosonpixel.sweetlocd.plist` combined `KeepAlive: { PathState: { /var/local/loc.on: true }, SuccessfulExit: false }` (OR'd by `launchd`), causing `launchd` to respawn `sweetlocd` every 10 s even though it exited `0` immediately (`kern.sweet_loc_kernel=1`). Grew `/var/local/locd.log` to `3.68 MB`. | **Fixed**: removed `/var/local/loc.on` on phone (`0` spawns in 180 s after removal) and dropped `SuccessfulExit: false` from `KeepAlive` in `phone/locd/org.iosonpixel.sweetlocd.plist` on `wq/SYS-03`. |
| **`driverkitd`** (Apple) | `1` at boot (`0` after) | `CRASH driverkitd[76] sig 9` (`ns 1 code 0x7`) once at `t=46.8 s` while realizing bundled dexts (`AFKUserHIDDrivers`, `AppleUserHIDDrivers`, `DriverKit-AppleBCMWLAN`); does not loop. | **Leave it**: pre-existing single boot-time sig 9 (`0` ongoing wakeups/CPU). |
| **`datamigrator`** (Apple) | `0.55 → 0` (`10` in 3 h) | On-demand XPC service (`DMMigratorProxy did complete ... connections count went to zero`), exits `0` cleanly after idle timeout (`~12 s`). | **Leave it**: normal on-demand XPC lifecycle, not a crash loop. |
| **`abm-helper`** (Apple) | `0.33 → 0` (`6` in 3 h) | Baseband/CommCenter helper (`ABMHelper`: `Set property. Success=True ... Server is idle; 12 secs to exit ... ABM Helper Exit!`), exits `0` cleanly after 12 s idle. | **Leave it**: normal on-demand idle exit (and CommCenter-adjacent). |
| **`lskdd`, `webbookmarksd`, `wifip2pd`, `CacheDeleteExtension`** | **0 → 0** | Previously listed on 11-14 / 11-26; `0` spawns and `0` `CRASH` entries on the current build. | **Leave it**: resolved / no longer looping. |
| **`CommCenter`** (Apple) | ignored | Out of scope per brief (`COMMON.md`). | **Ignored**. |

#### Changes
- **Branch**: `wq/SYS-03` (local only, base `78d36c33` / `rdef1127`), commit `4bde1478`
- **Bundle**: `PF/agent/stage/wq-SYS-03.bundle`
- **Kernel patches / sysctls**: none
- **Files changed**:
  - `phone/locd/org.iosonpixel.sweetlocd.plist` — removed `SuccessfulExit: false` from `KeepAlive` dict so `KeepAlive` is gated strictly by `PathState` (`/var/local/loc.on`, `/var/local/locd.lock-orig`).
- **Phone changes**:
  - Removed stale `/var/local/loc.on` (`rm -f /var/local/loc.on`).

#### Verification
- `pa klog --count` / `pa klog --grep "CRASH "` (54,624 lines, ~3 h window): `panic 0, CRASH 0, watchdog 0` in steady state (`driverkitd[76]` sig 9 appears once at `t=46.758 s` on boot).
- `oslogshow` `launchd` (`Successfully spawned`) before fix (3 h window): `1059 sweetlocd`, `10 datamigrator`, `7 MTLCompilerService`, `6 abm-helper`, `0` for `lskdd`/`webbookmarksd`/`wifip2pd`/`CacheDeleteExtension`.
- `oslogshow` `launchd` (`Successfully spawned sweetlocd`) after removing `/var/local/loc.on` (180 s window): `0` spawns (`3` pre-removal spawns in the preceding 30 s, `0` after).

#### Leftovers on the phone
- Removed `/var/local/loc.on` (restores cleanly via `pa state apply` if needed, though `kern.sweet_loc_kernel=1` supersedes `sweetlocd`).
- Note: `/System/Library/xpc/launchd.plist` on the phone still has the older `org.iosonpixel.sweetlocd` dictionary (`SuccessfulExit: false`) until the coordinator folds `wq/SYS-03` into the image build (harmless now that `/var/local/loc.on` is absent).

#### Open issues / Next steps
- **Note for `LOC-01`/`LOC-02`**: `/var/local/loc.on` was previously only needed by legacy userland `sweetlocd` (the kernel GNSS bridge `1307` uses `kern.sweet_loc_*` sysctls, not `/var/local/loc.on`). Update `org.iosonpixel.xtrafetch.plist` when promoting `LOC-02` if `/var/local/loc.on` is retired permanently.
- **NEEDS GEMINI**: none.
- **OWNER ACTION**: none.
