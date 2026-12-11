# Replay benchmark: the owner's own session, played back (GPU-28)

A UI benchmark made from a real person using the phone, not from a scripted gesture list. The owner used the phone
freely for 3 minutes while `pa session` recorded a full kernel trace; every touch sample of that session is played back
by the kernel with its original timing, so each run repeats the same flings, swipes, taps, app launches and pauses at
the same speeds. Two variants (a HakiosMetal switch, a kernel branch, a governor setting) can then be compared on what
the owner actually does with the phone, including web-dependent apps.

This document says what the benchmark is, how to run it, why runs differ, and what data exists. It deliberately holds no
results: draw your own conclusions from the data.

## The pieces

| Piece | Where | What it does |
|---|---|---|
| Kernel `replay` command | `xnu/src/bsd/dev/sweet_usb.c` (command server, udp 5141) | `replay begin/add/go/stop/status`: holds the touch samples and plays them from a priority-92 kernel thread at each sample's absolute deadline through `sweet_hid_touch` (the path a real finger takes). Logs `SWEET REPLAY: start ... T0 <mach abs>` and `SWEET REPLAY: done N/N late p50/p99/max US, K orientation(s)`. |
| Orientation fake | `xnu/src/bsd/dev/sweet_motion.c`, `SweetHID.cpp` | Replay rows with finger 10 set the UI orientation (`sweet_motion_rot`, as `poke m rot N`); while a fake holds, `sweet_hid_sensor` drops the live accelerometer/orientation samples, so how the phone lies on the desk does not matter. Live samples are also traced (`SWT_MOTION`, 0x21) so sessions recorded on these kernels keep their rotations. |
| `touch-replay.py` | `tools/agent/` | `extract SESSION_DIR FILE`: a `pa session` folder -> a replay file. `info`, `upload`, `play`, `stop`, `status`. |
| `replay-bench.py` | `tools/agent/` | One benchmark run (or N): temperature gate, reset, replay, per-phase pacing, fidelity check, popup handling, optional full trace. |
| `bench-pace.py` | `tools/agent/` | The frame-pacing metrics (same as `pa fpsbench`); its docstring defines every column. |
| `frame-causes.py`, `session-analyse.py`, `hm-passes.py`, `swtr_perfetto.py` | `tools/agent/` | Deeper analysis of traced runs (see "What to analyse"). |

Until `task/GPU-28` is merged, the kernel command exists only in images built from that branch (`$P/rgpu28c` is one:
`pa cycle` image of `builds/xnu/task_GPU-28-f0d889bcdf` on base `rtr-0060`), and the tools live in `~/wt/GPU-28`.
Check with `touch-replay.py status`: an older kernel gives no reply.

## The replay file

`$P/logs/replays/gpu28-manual.tsv` (from `$P/logs/sessions/gpu28-manual-1211-191732`, recorded 2026-12-11; phone data,
not in git). `touch-replay.py info FILE` summarises it. Header lines (`# key value`), then rows `t_us finger down x y src`:

- `t_us`: microseconds after the first sample; `finger` 0-9 a touch (x, y panel pixels, 1080x2340), 10 an orientation
  (`down` = UIDeviceOrientation 1-4).
- `src`: `trace` (a TOUCH sample from the session's sweettrace), `klog` (a gesture that fell into one of the recorder's
  0.35-0.47 s gaps between trace chunks, rebuilt as a straight line at 180 Hz from the klog's `SWEET HID: touch` down/up
  lines; `# rebuilt` lines list them), or the orientation source.
- `# g N T DUR APP KIND`: every gesture of the session (from `session-analyse.py`): time, duration, the app that received
  it, its kind (tap, fling, home-bar swipe, ...).
- `# launch T APP`: each app the session cold-launched (klog `exec`), at its time; `# kill`, `# warm`: the apps a run
  kills before it starts, and the apps it launches first so they are warm as in the session.
- `# prompt T X Y APP gN`: a tap the session gave a system alert over an app (here: the Spotify notification request,
  answered "Allow"). That tap is not in the rows; `replay-bench.py` answers the alert itself (see below).
- `# orientations`, `# orientation_source`: the orientation timeline and where it came from. For gpu28-manual the source
  is the klog's sparse accelerometer lines (one sample in 1000), so rotations between those samples are not known.

Make a replay of another session (or a time window of one) with `touch-replay.py extract DIR OUT [--from S] [--to S]`.

## Running it

```
cd ~/wt/GPU-28 && . tools/agent/pf-env.sh && export PA_ACTOR=<TASK>/<you>
python3 -I tools/agent/replay-bench.py LABEL --replay $P/logs/replays/gpu28-manual.tsv [--runs N] [--trace]
    [--temp-max 45] [--no-reset] [--hz 90]
```

Needs: a `verified` boot of a kernel with the replay command, sweetmon running (the tool reads the kernel log from
sweetmon's klog file; the live-log port 5140 is sweetmon's), the display on. A run takes ~3 min of replay plus up to
3 min of the temperature wait plus ~30 s of reset and analysis. Labels: letters, digits, `.`, `_` (the run name adds
`-HHMMSS`).

Per run, in order:

1. **Temperature gate**: waits until sweetmon's `temp.max` <= `--temp-max` (default 45 C), at most 180 s; the start
   temperature is recorded (`temp0`).
2. **Reset**: display on; orientation faked to the session's first orientation (`m rot N`); the session's cold-launched
   apps killed (`psx -k`); its warm apps launched (`openapp`); home pressed twice; `pa ui` must show SpringBoard on
   "Page 1 of N", else the run is skipped.
3. **Replay** with the pacing ring on (`kern.sweet_pace_trace 13`), framed by `fpsbench-start/end RUN` markers. A
   phase mark (`p phase NAME`) is sent between gestures before each app segment of the session (`homescreen`,
   `mobilesafari`, `spotify`, ...), and the ring is dumped at least every 15 s, in idle gaps where possible.
4. **Popups**: for each `# prompt`, `pa ui` is polled from 15 s before to 10 s after the session's answer; when the alert
   shows, the button under the session's tap point is tapped at the session's moment (or at once if the alert comes
   later). An alert the session never had, seen 2 s into an app phase, is dismissed with its "no" button (Don't Allow,
   Not Now, Cancel, ...). Answering an alert changes that app's setting on the phone. Both go to the run's `popups.txt`.
5. **Fidelity**: each `# launch` is matched in the run's klog (`exec APP`, in order, within 1.5 s). At the first one that
   does not happen, or an app of the session launching when none is due, the run has left the session's path: a
   `SWEET PHASE: diverged` mark is appended to the run's klog copy at the start of the segment before it, so frames from
   there on are pooled as phase `diverged`.
6. **Pacing**: `bench-pace.py` on the run's klog -> one row per phase in `$P/logs/replay-pace.tsv`.
7. `--trace`: also one sweettrace file of the whole run (no chunk gaps; ~17 MB/s on the phone), pulled, then
   `session-analyse.py` and `frame-causes.py` on it. Heavier: it adds load of its own.

Compare labels: `python3 -I tools/agent/bench-pace.py --summary $P/logs/replay-pace.tsv LABEL_A LABEL_B` (counts pooled
over a label's runs, p95/p99 the median of the runs', worst the max).

## Outputs

| File | Content |
|---|---|
| `$P/logs/replay-bench/RUN/klog.txt` | The kernel log of the run (from the start marker), plus the `diverged` mark if any. Re-run `bench-pace.py` on it any time. |
| `$P/logs/replay-bench/RUN/pace.txt` | bench-pace's table for the run. |
| `$P/logs/replay-bench/RUN/popups.txt` | Alerts seen and answered (or `none`). |
| `$P/logs/replay-bench/RUN/{trace.swtr,session/}` | `--trace` only: the trace, `session-analyse.py` report (`report.txt/.html`, `session.json`), `frame-causes.json`. |
| `$P/logs/replay-pace.tsv` | One row per run x phase: `run label phase active ontime_pct v2 hitch stall worst_ms p95_ms p99_ms lost_ms_per_s active_s gpu_p50 gpu_p95 gpu_max c_ring c_thread c_client c_render starts frames incomplete ring_lost settle gpu_over_pct` (definitions: `bench-pace.py` docstring). |
| `$P/logs/replay-bench.tsv` | One row per run: `run label replay temp0 fidelity launches late_p50_us late_p99_us late_max_us done` (`fidelity`: `ok` or `diverged@Ns`). |

## Why runs differ

Know these before comparing two numbers:

- **Divergence.** The replay sends the same touches; where they land depends on what is on screen. Anything that makes
  the screen differ at a touch (a slower launch, different network content, an alert at another moment, a page
  animation still running) can send the rest of the run down another path. The fidelity check finds this by app
  launches only; a divergence that changes no launch (e.g. a scroll position in an app) is not detected. Phases after
  a run's cut are in `diverged` and are not the session's workload.
- **Network-dependent content.** Safari, Spotify, App Store, Wikipedia and Weather load content over Wi-Fi: different
  pages, images, feeds and load times each run, and different amounts of decode and layout work. Their phases measure
  the app as the user meets it, with that variance included; analyse them separately from the local phases (home
  screen, Settings, Notes, Phone, Clock) and in the context of what loaded.
- **Alerts.** Spotify asks for notification permission on every cold start on this phone (the answer does not stay);
  its timing follows Spotify's own start-up. Other apps may ask at any run (a stray alert answered "Don't Allow"
  changes that app's setting). See `popups.txt`.
- **Render server state.** A backboardd/SpringBoard restart (`sweetctl render`, needed for HakiosMetal env changes to
  take effect) leaves the status bar without service dots and is measurably lighter than a cold boot. Only compare runs
  made in the same state: restart before every variant, including the baseline.
- **Temperature and clocks.** Above ~75 C the CPU big cores are capped at 1800 MHz (`SWEET THERMAL` lines). The
  temperature gate limits the start temperature, not what happens during the run. GPU DCVS residency is in the klog
  (`SWEET GPU DCVS 5s` lines).
- **Cold vs warm apps.** The reset kills the session's cold-launched apps and pre-launches its warm ones; caches below
  the app (shader caches `/var/local/hmetal/cache`, the file cache, network caches) are not reset and warm up over runs.
- **Background work.** Daemons (indexing, App Store updates, iCloud, ...) run when they like. `pa snap` shows crashes and
  Metal fallbacks (`FALLBACK: PROC -> SweetMetal2`); a process on the fallback renders through another driver.
- **The harness itself.** Ring dumps (`sctl` over ssh) every ~15 s, `pa ui` polls around the prompt, and `--trace`
  (heavy) add load. `HM_PERF` (per-encoder GPU timing, `pa perf on`) puts a GPU wait-for-idle after every encoder: do
  not compare timings taken with it against timings without it.
- **Replay timing** is reported per run (`late p50/p99/max`): how late the kernel put samples out against their
  deadlines.
- **The session recording.** 5 gestures of gpu28-manual are straight-line rebuilds (the `# rebuilt` lines); the
  orientation is known only from sparse samples.
- **Kernel and phone state.** Note the image (`pa snap --short`), `pa state diff`, and any `--temp` overrides
  (`$P/state/temp-overrides.json`) for every run you compare.

How many runs: one run per variant can be enough when differences are large against run-to-run spread; when they are
close, repeat (interleaving the variants) and pool with `--summary`.

## What to analyse

- **Per phase, per label** (`replay-pace.tsv` / `--summary`): on-time %, v2 (one vsync missed), hitch (>= 3 vsyncs),
  stall (>= 6), worst / p95 / p99 frame interval, ms lost per s, share of frames whose GPU time exceeds a vsync
  (`gpu_over_pct`), GPU time per frame (p50/p95/max), and the hitch cause split (ring / thread / client / render, defined
  in `bench-pace.py`). Look at local and network-dependent phases separately, and at `diverged` apart.
- **Fidelity and conditions** (`replay-bench.tsv`, `popups.txt`, klog): did the runs being compared follow the same
  path, at what temperature, with which alerts, on which image.
- **The klog of a run**: `SWEET GPU: 5s` (submits, GPU busy), `SWEET GPU DCVS 5s` (GPU clock residency), `SWEET GOV`
  / `SWEET THERMAL` (CPU clocks, caps), `SWEET UI` (big-core placement of the display and render threads), `CRASH`
  lines, HakiosMetal lines (shader/pipeline builds).
- **Traced runs** (`--trace`, or the original session's trace): `frame-causes.py DIR` (each slipped frame's GPU time,
  render-thread CPU, waiting for a CPU, app commit); `session-analyse.py` (slow moments with their evidence);
  `hm-passes.py TRACE --proc backboardd` (per render pass: size, tile mode, load/store, ms, hardware counters; needs
  `HM_PERF` on while recording); `swtr_perfetto.py TRACE OUT.json --procs ...` (timeline for ui.perfetto.dev).
- **The original session**: `$P/logs/sessions/gpu28-manual-1211-191732/` (12 trace chunks with HM_PERF on, klog,
  `report.txt/.html`, Perfetto exports in `perfetto/`, per-pass tables in `gpu/`).

## Runs recorded so far (configuration only)

All on gpu28-manual, phone kernel noted; metrics are in `replay-pace.tsv` and each run folder.

| Run | Kernel | Before the run | Configuration | Notes |
|---|---|---|---|---|
| base-200143 | rgpu28a | cold boot | manifest | Development run: no orientation pin (the phone lay on its side), home phase named `home` (hidden by bench-pace). Its rows were removed from `replay-pace.tsv` (kept in `replay-pace.tsv.bak-gpu28`). |
| base-202023, base-202745, base-203354 | rgpu28c | cold boot | manifest | Orientation pinned; no prompt handling (the session's prompt tap replayed as recorded). Rows rebuilt with the divergence cut. |
| base2-205756 | rgpu28c | cold boot | manifest | Prompt answered as soon as it showed (before the session's moment). |
| base2-210228 | rgpu28c | cold boot | manifest | Prompt answered at the session's moment via `pa tap` (landed ~3.4 s late). |
| ab_sys-210948 | rgpu28c | render restart | manifest | Prompt answered via the command port at the session's moment. |
| ab_gmem-211650 | rgpu28c | render restart | `--temp` backboardd `HM_GMEM_COVERED=1`, `HM_GMEM_UBWC=1` | As ab_sys otherwise. |
