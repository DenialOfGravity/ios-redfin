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

Builds run in the background: `pa build-jobs` lists them, the log is in `$P/builds/logs/`. `xnu` builds use a 2-slot
isolated-`DSTROOT` pool (`$WORK/xnu-slot-{0,1}`) backed by `ccache` (`$BR/ccache`), so two agents compiling different
kernel branches run concurrently without thrashing incremental objects. The kernel build snapshots the private camera
overlay cleanly from `private/camera` git `HEAD` (`--camera-ref <ref>` for camera tasks); `BUILD.txt` records the SHA.

## Put it on the phone (concurrent multi-agent pipeline, `HK-05`)

- **One-shot build + deploy + partitioned check (preferred when multiple agents are active):**
  `pa test submit --task <ID> --ref task/<ID> --layer xnu|userland|hmetal|none [--manifest ~/wt/<ID>/state/redfin.toml] [--class shared|daemon:NAME|screen|perf] [--oslog PROC] [--klog-grep RE] --wait -- "<check>"`
  Builds on the host first (no phone lock), mounts a userspace overlay or joins the next coalesced kernel train boot,
  runs `<check>` under the requested resource lock, and writes a time-sliced `result.json` + `klog-slice.txt` under
  `logs/jobs/<JOB_ID>/` (stamping any co-resident patches; pass `--isolated` to re-verify on clean `main + task/<ID>`).
- **Kernel:** `pa train enqueue <ID> --ref task/<ID>` + `pa train boot` packs non-conflicting kernel branches
  (`tools/agent/subsystems.toml`, `20 s` idle + `45 s` build-grace coalesce window) into one `rtr-NNNN` RAM image,
  publishes `refs/trains/rtr-NNNN` for `ctx`, and auto-bisects on boot panic so healthy branches stay up. Single-branch
  `pa cycle NAME SRC [BASE] [CMDLINE_FILE] [settle=S] [-- CHECK]` still works as before. See [boot.md](boot.md).
- **Anything installed in iOS** (Metal bundle, daemons, plists, flag files): use composable task overlays while sharing
  the phone (`pa overlay add <ID> --manifest ~/wt/<ID>/state/redfin.toml`, `pa overlay put/set`, `pa overlay drop <ID>`),
  or full `state apply` once merged to `main`. Never write a file on the phone in place: [state/README.md](../state/README.md) says why.

## Check it

- **Smoke test** (needed before a merge into main, see AGENTS.md): boot `verified`, no panic or new `CRASH` lines for
  10 min, display and touch, Wi-Fi, cellular, and whatever the task touched still work. Useful calls: `pa snap --short`,
  `pa klog --digest`, `pa shot`, `pa wake`, `pa tap/swipe/key`, `pa sh CMD`, `pa oslog PROC SECS`.
- **Metal per process:** the first lines of `pa snap` name any process that fell back from HakiosMetal to SweetMetal2
  (`FALLBACK: ...`). The trip survives reboots: check it after every crash or kernel change (`pa fallback`).
- **Live monitoring:** sweetmon (CPU, GPU, thermal, kernel log, traces; dashboard at http://localhost:8765/):
  [docs/redfin/sweetmon-guide.md](redfin/sweetmon-guide.md).
- **Replay benchmark (an owner's own session):** `tools/agent/touch-replay.py extract SESSION_DIR FILE` turns a
  `pa session` recording into a replay file (every touch sample, ~180 Hz, plus the orientation); `tools/agent/
  replay-bench.py LABEL --replay FILE --runs N` resets the phone (apps killed, home page 1 checked with `pa ui`,
  orientation pinned: the live accelerometer is dropped while it holds), has the kernel play the touches back at their
  own times (`replay` on the command port, sub-millisecond), and writes bench-pace rows per app phase to
  `logs/replay-pace.tsv` (compare: `bench-pace.py --summary logs/replay-pace.tsv A B`). A run that stops doing what the
  session did (an app launch missing) counts up to that segment; the rest is phase `diverged`. `frame-causes.py DIR`
  says why frames slipped in a traced session (GPU, render CPU, app, scheduling). Guide: [redfin/replay-bench.md](redfin/replay-bench.md).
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
