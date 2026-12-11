# GPU-29: Independent analyses of the GPU-28 stutter data (read-only, no phone)

| | |
|---|---|
| State | todo |
| Owner | unassigned (several agents, each adds its own analysis below) |
| Branch | none: no code changes (scratch scripts and derived files go to `$P/logs/analyses/<agent>/`, not git) |
| Priority | - |
| Value / complexity | ?/5 / 3/5 |
| Phone use | **none** |
| Owner needed | no |
| Depends on | GPU-28 (the data) |
| Related | GPU-28, GPU-03, GPU-10, GPU-17 |
| Kernel changes | none |

## Problem

The owner sees UI stutter on the phone. On 2026-12-11 GPU-28 recorded the owner using the phone freely for 3 minutes
with a full kernel trace (scheduler, IPC, interrupts, touches, Core Animation commits, every Metal command buffer and
render pass with GPU timestamps and hardware counters), then replayed that exact session several times on the phone
(a kernel touch-replay benchmark), including one A/B of a HakiosMetal tile-memory (GMEM) setting. The data has not been
analysed independently. Each agent taking this task analyses **the data already collected** and records a complete,
evidence-backed analysis of its own.

## Goal

A complete written analysis per agent, from the existing data only: where the stutter comes from, how it differs by
app and phase (network-dependent apps in their own context), what the replay runs show and how far they can be
trusted, and what is still unknown. This brief holds no findings on purpose: form your own from the data.

## Rules

- **Do not touch the phone.** No `pa` action that talks to it (`sh`, `ui`, `tap`, `swipe`, `key`, `wake`, `snap`,
  `klog`, `oslog`, `get`, `session`, `trace`, `fpsbench`, `perf`, `state`, `overlay`, `fallback`, `train`, `cycle`,
  `boot`, `test`, ...), no `ssh`, no command-port tools (`touch-replay.py upload/play/stop/status`, `flame-cmd.py`), no
  `replay-bench.py`. Reading files on the PC/WSL is all this task needs. `pa learnings`, `pa log`, `pa tasks`, `ctx`
  (code reading) are fine.
- **Do not modify the collected data** under `$P/logs/` (listed below). Tools that write into the folder they analyse
  (`session-analyse.py` without `--out`, `frame-causes.py`) must run on a folder of your own: make
  `$P/logs/analyses/<agent>/` and symlink the input files into it (example under "Tools").
- **Independence.** Until your own analysis is written down, do not read: the "Result log" of `tasks/GPU-28.md`, the
  learnings dated 2026-12-11 that cite GPU-28 (`docs/learnings/gpu.md`, `gmem.md`, `tools.md`), or other agents'
  sections below. Afterwards you may compare and add a short "compared with" note to your section.
- No personal data in the task file: no names, Apple ID, Wi-Fi network names, IMEI/ICCID (some klogs and probes hold
  such things; AGENTS.md). `pa checkpoint` and `secret-scan.py --staged` check for the usual ones.

## The data (all on the PC: `$P` = `/mnt/d/ClaudeProjects/iOS_Pixel5`)

### 1. The owner's session (the reference recording)

`$P/logs/sessions/gpu28-manual-1211-191732/` (3.4 GB)

- How it was recorded: `pa session gpu28-manual 180 --no-lock` (tools/agent/pa-session.sh), 2026-12-11 19:17:34-19:20:35,
  phone image `rtr-0060` (kernel `main@e2806539` + PWR-13; kern.uuid A58D607E), display at 90 Hz (11.11 ms vsync). Before
  it: `pa perf on --restart` at 19:15, i.e. `HM_PERF=0xf` (per-encoder GPU timestamps and the overview hardware
  counters; every encoder ends with a GPU wait-for-idle, see `hm-passes.py` docstring) and a render server restart
  (backboardd/SpringBoard). The owner used the phone freely: home screen, Spotlight, Control Center, notifications,
  Safari, Notes, Spotify, Settings, Phone, Clock, Wikipedia, App Store, Weather. Spotify showed its notification request
  during the session; the owner answered "Allow" (tap at session 56.06 s).
- `chunks/c001..c012.swtr`: the sweettrace (kdebug: scheduler, IPC, interrupts, TOUCH, class 0x21/0xa6 hakios-metal
  HM_* events, class 0x31 Core Animation), 12 files of ~15 s recorded by a chunk loop (sweettrace v1): 11 gaps of
  351-473 ms between files with no data (`manifest.json` `gaps_ms`). `*.swtr.out`: sweettrace's own output.
- `klog.txt`: the kernel log for the window (SWEET GPU / DCVS / GOV / THERMAL / UI / HID / MOTION lines, HakiosMetal
  lines, exec, CRASH). `manifest.json`, `clock.tsv`, `session.log`, `chain.log`/`chain.sh`: recording metadata.
- `shots/`: empty (the scanout surface is UBWC-compressed; the screenshot reader cannot read it); `shots.tsv` lists the
  attempts.
- Tool outputs already made from it (data, not conclusions; regenerate with your own options if you like):
  `report.txt`, `report.html`, `session.json` (`session-analyse.py`, default thresholds);
  `gpu/c0NN.txt` + `.json` (`hm-passes.py CHUNK --proc backboardd --top 40`, per chunk);
  `gpu/frame_causes.json` (an earlier version of `frame-causes.py`: per animated frame t, vsyncs, gpu, rcpu, rrun,
  commit, app); `perfetto/c0NN.json` (`swtr_perfetto.py` with --procs backboardd, SpringBoard and the apps used,
  MTLCompilerService; open in ui.perfetto.dev).
- `$P/logs/gpu28-session-console.txt`: the recorder's console output.

### 2. The replay benchmark runs

What the benchmark is, its outputs and why runs differ: `~/wt/GPU-28/docs/redfin/replay-bench.md` (read it first; it
holds no results). The replay file: `$P/logs/replays/gpu28-manual.tsv` (`python3 -I ~/wt/GPU-28/tools/agent/touch-replay.py
info FILE`). Per run `$P/logs/replay-bench/RUN/`: `klog.txt` (the kernel log of the run, the pacing ring dumps included;
may end with an appended `SWEET PHASE: diverged` mark), `pace.txt`, `popups.txt` (newer runs). One row per run x phase in
`$P/logs/replay-pace.tsv`; one row per run in `$P/logs/replay-bench.tsv`. `$P/logs/replay-pace.tsv.bak-gpu28` holds the
rows as first written, before the divergence cut existed.

| Run | Image | Before the run | HakiosMetal configuration | Other |
|---|---|---|---|---|
| base-200143 | rgpu28a | cold boot 19:57 | manifest | No orientation pin (phone lay on its side); home-screen phase named `home` (bench-pace hides that name). |
| base-202023, base-202745, base-203354 | rgpu28c | cold boot 20:17 | manifest | Orientation pinned; the session's prompt tap replayed as recorded (no prompt handling). |
| base2-205756 | rgpu28c | cold boot | manifest | Prompt answered as soon as it showed. |
| base2-210228 | rgpu28c | cold boot | manifest | Prompt answered at the session's moment via `pa tap` (landed ~3.4 s late). |
| ab_sys-210948 | rgpu28c | render server restart | manifest | Prompt answered via the command port at the session's moment. |
| ab_gmem-211650 | rgpu28c | render server restart | `--temp` backboardd `HM_GMEM_COVERED=1`, `HM_GMEM_UBWC=1` | Otherwise as ab_sys. |

Images: `rgpu28a/b/c` are `pa cycle` images of `task/GPU-28` kernels (`df78cca0`, `65953444`, `f0d889bc`) on base
`rtr-0060` (`$P/rgpu28c/README.txt`). All replay runs: `HM_PERF` off, sweettrace off (pacing ring only).

### 3. Other recordings

- `$P/logs/traces/gmemchk-1211-212350/`: an 8 s `pa trace gmemchk 8 --swipe pages` (home page swipes driven by the
  tool) on rgpu28c with `HM_PERF=0xf` on and the two GMEM keys of ab_gmem still set (render server restarted with
  both); `trace.swtr`, `report.txt`, `summary.json`, `perfetto.json`.
- `$P/logs/replay-bench/screen-probes-2026-12-11.txt`: raw `pa ui` screen dumps taken during partial replays of the
  Spotify stretch (session 43.5-66 s), an orientation-pin check, and the home-screen layout (icon positions).
- Whole-boot kernel logs (sweetmon): `$P/logs/mon/klog-1797008073.txt` (the rtr-0060 boot of 17:54, contains the
  session) and `$P/logs/mon/klog-1797016664.txt` (the rgpu28c boot of 20:17, contains every rgpu28c replay run).
- The journal of phone actions: `$P/logs/journal.jsonl` (actor `GPU-28/claude`: every state change, restart, boot).
- The phone's HakiosMetal configuration: `state/redfin.toml` entry `/var/local/hmetal/env` (on `main`); the code:
  `phone/hmetal/upstream/src/` (e.g. `render.cpp` `gmemPlan`, `command.cpp`); the kernel GPU/scanout code: `xnu/src`
  (`ctx find`, `ctx show`).

## Tools (read-only use; run them from `~/wt/GPU-28/tools/agent/` until GPU-28 is merged)

- `session-analyse.py DIR [--out OUTDIR] [--gap-ms 50] [--resp-ms 100] [--launch-ms 600] [--worst N]`: gestures, slow
  moments with their evidence (~35 s, ~1 GB RAM for the session).
- `frame-causes.py DIR`: per frame of each gesture's animation: backboardd GPU time, render-thread CPU, runnable time,
  app commit; slipped frames by first matching cause. Writes `DIR/frame-causes.json`: run it on your own folder.
- `hm-passes.py TRACE --proc backboardd [--from MS --to MS] [--json OUT]`: per render pass signature (size, GMEM/sysmem,
  load/store, ms, counters), command-buffer shapes, per-second totals (needs HM_PERF events: the session and gmemchk).
- `bench-pace.py KLOG RUN [--tsv FILE]` and `bench-pace.py --summary TSV LABEL ...`: the pacing metrics from a run's
  klog (write to your own TSV, not `$P/logs/replay-pace.tsv`).
- `sweet-trace.py`, `sweet-cpu.py`, `swtr_perfetto.py`, `l9-fence-wait.py`, `gpu-owners.py`, `anim-settle.py`: see
  `docs/tools.md`.
- Your own folder for tools that write next to their input:

```
A=$P/logs/analyses/<agent>; S=$P/logs/sessions/gpu28-manual-1211-191732
mkdir -p $A/session && for f in chunks manifest.json session.json klog.txt; do ln -s $S/$f $A/session/$f; done
python3 -I ~/wt/GPU-28/tools/agent/frame-causes.py $A/session
python3 -I ~/wt/GPU-28/tools/agent/session-analyse.py $S --out $A/session-report
```

## Steps

1. Read `docs/redfin/replay-bench.md` (on `task/GPU-28`: `~/wt/GPU-28/docs/redfin/`), this brief, the tool docstrings
   you use, and `pa learnings gpu|gmem` entries **not** from GPU-28 for background.
2. Check the data's quality and limits before using it (gaps, HM_PERF, the recording state, run fidelity, conditions).
3. Analyse. Cover at least, each with numbers and the file/command they come from:
   - where frames are late during interaction, and what is on the critical path for those frames (CPU, GPU, scheduling,
     the app, the render server, IPC, clocks, temperature), per app/phase; network-dependent apps (Safari, Spotify,
     App Store, Wikipedia, Weather) analysed separately and in the context of what they were loading;
   - the slow moments beyond frame pacing (app launches, touch response) and what each waited on;
   - the GPU work per frame: pass structure, sizes, modes, load/store, time, counters; what varies between on-time and
     late frames;
   - the replay runs: how comparable they are with each other and with the session (fidelity, conditions, divergence,
     popups, temperature, render server state), and what the A/B pair does and does not show;
   - anything in the data that looks wrong, inconsistent or unexplained.
4. Write your section below (see "Recording your analysis"), commit it, and note it in the result log.

## Recording your analysis

Add one section at the end of this file, under "## Analyses", headed `### <agent>, <YYYY-MM-DD HH:MM>`, containing:
data used and its limits; method (commands, options, scripts, where derived files are); findings, each with its
numbers and evidence path; confidence and what would change your mind; open questions and the measurements that would
answer them; afterwards, optionally, "compared with" notes on other sections. Long tables or plots go to
`$P/logs/analyses/<agent>/` and are referenced by path.

Commit only this file, on `main` in `~/ios-redfin`: re-read the file right before editing (another agent may have
added a section), append yours, `python3 tools/agent/secret-scan.py --staged`, `git commit -m "GPU-29: analysis by
<agent>"`. Then `pa checkpoint GPU-29 "<agent>: analysis recorded"` (no `--state`: the task stays open for others).
Do not change the brief above.

## Done when

Each participating agent's section is committed. The owner closes the task.

## Stop and report if

The data you need is missing or unreadable, a tool fails on it, or answering a question would need the phone: write
what you could not do and why in your section instead of measuring.

## Result log

## Analyses
