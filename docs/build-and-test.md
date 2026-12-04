# Build and test

Everything builds in WSL, no Mac needed (`tools/agent/localbuild/`). Results land in the workspace
(`$P/builds/<target>/<ref>-<sha>/`), never in the repo. Work in your task's worktree (`~/wt/<ID>`, branch `task/<ID>`).

## Build

| What | Source | Command |
|---|---|---|
| Kernel | `xnu/src` ([REDFIN.md](../xnu/src/REDFIN.md)) | `pa build xnu <branch>`; or build + image + boot + check in one go with `pa cycle` |
| Native Metal (HakiosMetal) | `phone/hmetal` | `pa build hmetal <branch>` (`hmesa`, `hmetal-mesa` for the Mesa parts) |
| SweetMetal2 (the per-process fallback) | `phone/metal2`, `phone/turnip` | `pa build metal2 <branch>` |
| Daemons and phone tools | `phone/*` | `pa build userland <branch>` |
| Shim | `shim/` | `pa build shim <branch>` |

Builds run in the background: `pa build-jobs` lists them, the log is in `$P/builds/logs/`. The kernel build applies
the private camera overlay when `private/camera/kernel/series/` exists (only on the owner's PC); the build's
`BUILD.txt` says whether it did.

## Put it on the phone

- **Kernel:** `pa cycle NAME SRC [BASE] [CMDLINE_FILE] [settle=S] [-- CHECK]` builds SRC (a branch or commit), makes
  image NAME on the flashed baseline, boots it from RAM, waits for iOS, reads the kernel log (panic/CRASH counts) and
  runs CHECK on the phone. `pa cycle-wait` blocks until it ends. Then `pa snap --short` must say `verified`.
  See [boot.md](boot.md).
- **Anything installed in iOS** (Metal bundle, daemons, plists, flag files): through the phone-state manifest only.
  Edit `state/redfin.toml` in your worktree, then `state apply --manifest ~/wt/<ID>/state/redfin.toml --dry-run`, then
  without `--dry-run`. It installs only what drifted, restarts only the named processes and verifies the result. For a
  quick test: `pa put LOCAL REMOTE` (a recorded temporary install; `pa revert`, or `pa keep KEY --manifest FILE` to make
  it permanent). Never write a file on the phone in place: [state/README.md](../state/README.md) says why.

## Check it

- **Smoke test** (needed before a merge into main, see AGENTS.md): boot `verified`, no panic or new `CRASH` lines for
  10 min, display and touch, Wi-Fi, cellular, and whatever the task touched still work. Useful calls: `pa snap --short`,
  `pa klog --digest`, `pa shot`, `pa wake`, `pa tap/swipe/key`, `pa sh CMD`, `pa oslog PROC SECS`.
- **Metal per process:** the first lines of `pa snap` name any process that fell back from HakiosMetal to SweetMetal2
  (`FALLBACK: ...`). The trip survives reboots: check it after every crash or kernel change (`pa fallback`).
- **Live monitoring:** sweetmon (CPU, GPU, thermal, kernel log, traces; dashboard at http://localhost:8765/):
  [docs/redfin/sweetmon-guide.md](redfin/sweetmon-guide.md).
- **Performance:** `pa trace NAME SECS`, `pa session NAME [SECS]` (free use with a slow-moment report),
  `pa fpsbench LABEL` (compare labels with `pa benchsum A B`), A/B experiments with `pa exp PLAN`
  (tools/agent/exp-run.py). For the full GPU/Metal iteration ladder (`ir3sweep.sh`, `mosaic.sh`, `perfrun.sh`,
  `texmatrix.sh`, `drawcost.py`, `tprobe`, `tsample`), see [docs/redfin/gpu-perf-guide.md](redfin/gpu-perf-guide.md).

## Judging UI smoothness: consistency, not fps

A static screen is meant to refresh slowly, so frames per second over a phase mixes idle time into the number and
moves by +-3 fps between identical runs. Judge a change by `pa fpsbench`'s pace table instead (tools/agent/bench-pace.py,
from the kernel's per-frame pacing ring, dumped after each phase): per phase (home pages, app open cold / close /
open warm, the Settings scroll, close, Control Center), only the frames of an interaction (finger down, or an
animation it started) and, for those, on-time % (one vsync), hitches (3+ vsyncs), stalls (6+), worst / p95 / p99
frame interval, ms lost per s, GPU time per frame and each hitch's cause (ring / thread / client / render). Run each
variant 3+ times, back to back with the other, then `pa benchsum A B` (counts pooled over the runs). A slowdown is
acceptable only under a genuine heavy load (a compute-heavy app), not in these everyday gestures. After a backboardd
restart run `pa wake` and `pa key 3` first: the bench's own unlock swipe did not get past the lock screen then.

## Before you quote a benchmark number

fpsbench counts kernel frame swaps; it cannot tell whether anything was drawn. A number counts only if:
1. the boot is `verified` and nothing restarted since you checked the state (`pa snap`);
2. the display is on and CoreAnimation is drawing: backboardd's surfaces have scanout slots in the kernel log (a
   `fmt 0x62336138 ... no slot` line means a black screen), and `SWEET GPU: 5s` shows backboardd submits about equal
   to frames (GPU busy < 2 % with fps > 30 means nothing is being rendered);
3. a `pa shot` from the start screen is not dark, and you looked at it once;
4. you note the status bar: a cold boot has signal bars; any SpringBoard or backboardd restart leaves no-service dots
   and is ~3-8 fps faster. Rows from the two states are not comparable: label them.

## Reading code and history

- `ctx find SYM`, `ctx show FILE:SYM`, `ctx sysctl RE`, `ctx grep RE`: small exact pieces instead of whole files.
- `git log -- xnu/src/<path>` is the kernel's change history; `xnu/patches/` and [docs/history/](history/) are the
  frozen record from before 2026-11-30.
- `pa learnings [TOPIC]`: hints from earlier sessions (check the evidence before relying on them).
