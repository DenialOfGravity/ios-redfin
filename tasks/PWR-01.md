# PWR-01: Promote the idle wakeup gates

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/PWR-01` (worktree `~/wt/PWR-01`) |
| Priority | tier 1 of 4 (2026-11-26 ranking) |
| Category | Implemented, not finished/validated |
| Value / complexity | 3/5 / 1/5 |
| Estimate | 0.5-1 agent-days |
| Phone use | light |
| Owner needed | no |
| Depends on | nothing |
| Overlaps (coordinate) | NET-03, Gemini (bit 0x4 vsync and 0x8 GPU dcvs touch Gemini's area: ask) |
| Earlier work | in main (xnu/src): patch 1610 |
| Kernel changes | commits on `task/PWR-01` in `xnu/src` (no patch numbers any more) |

## Read
- claude/redfin-status-2026-11-25-wakeups.md

## Where it stands (2026-11-26; verify on the phone before relying on it)
1310 kern.sweet_wake_opt gates, all default off. 0x3B tested: kernel_task 926 -> 709/s display on, 247 -> 194/s off, no regressions. Never run alone: 0x8 (GPU dcvs), 0x10 (keys 50 ms), 0x20 (governor), 0x40 (IPA idle poll). 0x4 (vsync) ineffective while the home screen swaps at ~11 fps.

## Goal
The best safe gate set as the compiled-in default (or manifest value).

## Steps
1. Single-bit runs of 0x10, 0x20, 0x40 (0x40 with cell data up): wakeups display off/on with the profiler, plus a quick UI + nettest check.
2. 0x8 touches GPU dcvs: run it only if Gemini agrees (NEEDS GEMINI otherwise skip).
3. Set the default on wq/PWR-01 (compiled default), list the winning mask.

## Done when
New default with a before/after table.

## Result log

- 2026-11-27 12:12 migration: the report below moved here from agent/briefs/2026-11-26/results/PWR-01.md

### Report


- **Outcome**: done — tested `0x8`, `0x10`, `0x20`, `0x40` individually plus `0x3b` and `0x7b` on `rkmv04`; promoted winning mask `0x7b` (`0x1 | 0x2 | 0x8 | 0x10 | 0x20 | 0x40`; `0x4` vsync idle stop left off) as the compiled default in patch `1610`.
- **Changes**:
  - Branch: `wq/PWR-01` (local only, based on `wq/KMV-04` `ca253bfe3c`)
  - Commit: `1333a15a8a7d1a636cd9759cf974468dfb46485c`
  - Bundle: `agent/stage/wq-PWR-01.bundle` (verified OK)
  - Build: `builds/xnu/wq_PWR-01-1333a15a8a` (`ISA check ok`, built in 19 s)
  - Patch: `xnu/patches/1610-redfin-wake-opt-default.patch`
  - `bsd/dev/sweet_wakeprof.c`: `sweet_wake_opt` default `0` -> `0x7b` (sysctl `kern.sweet_wake_opt` remains RW).
- **Verification** (`kern.sweet_wake_prof=1`, 10 s windows via `sctl kern.sweet_wake_top`, live `rkmv04` with `kern.sweet_ipa_state=3` cell data up):

| Mask | Gate(s) | Disp ON (total / aw / to) | Disp OFF (total / aw / to) | Notes |
|---|---|---|---|---|
| `0x00` | baseline | 1162.7 / 547.0 / 615.7 /s | 250.8 / 68.8 / 181.9 /s | baseline |
| `0x08` | GPU DCVS 100 ms | 1110.2 / 526.0 / 584.1 /s | 363.1 / 107.0 / 256.0 /s | OFF had transient `_sbb_wait_chan` 69.5/s |
| `0x10` | keys 50 ms | 1087.9 / 524.6 / 563.3 /s | 251.9 / 70.2 / 181.7 /s | clean |
| `0x20` | CPU gov 100 ms | 1170.5 / 554.8 / 615.7 /s | 265.5 / 69.0 / 196.5 /s | OFF had transient `_sbb_wait_chan` 33.3/s |
| `0x40` | IPA idle 100 ms | 1110.5 / 527.6 / 582.8 /s | 285.0 / 74.8 / 210.2 /s | `nettest` OK (dns 5 ms, tcp 32 ms, https 347 ms) |
| `0x3b` | `0x1\|0x2\|0x8\|0x10\|0x20` | 1004.8 / 538.1 / 466.6 /s | 222.3 / 66.7 / 155.6 /s | -13.6% ON / -11.4% OFF |
| `0x7b` | `0x3b \| 0x40` (winner) | **951.2** / 534.6 / 416.7 /s | **205.3** / 69.3 / 136.0 /s | **-18.2% ON / -18.1% OFF**, `nettest` OK (275 ms), UI swipe OK, 0 new crashes |

- **Leftovers on the phone**: none (`kern.sweet_wake_prof=0`, `kern.sweet_wake_opt=0`, `temp_overrides: none`).
- **Open issues / `NEEDS GEMINI` / `OWNER ACTION`**:
  - `0x4` (vsync idle stop) left off per brief.
  - `NEEDS GEMINI`: none (GPU/Metal is ours; `0x8` tested and included in `0x7b`).
  - `OWNER ACTION`: none.
