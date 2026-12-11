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

### gemini, 2026-12-11 22:05

#### Data used and its limits

- **Artifacts inspected (read-only; derived outputs in `$P/logs/analyses/gemini/`):**
  - Reference session `$P/logs/sessions/gpu28-manual-1211-191732/`: `manifest.json`, `session.log`, `klog.txt`, `report.txt`, `session.json`, `gpu/c001..c012.{txt,json}`, `gpu/frame_causes.json`, and raw `chunks/c001..c012.swtr` (`179.8 s`, `48,766,594` events, `0` wrapped/dropped, `11,352` frames at `90 Hz` / `11.11 ms`, `203` gestures on `rtr-0060` `A58D607E`).
  - Replay stream & 8 runs: `$P/logs/replays/gpu28-manual.tsv`, `$P/logs/replay-bench.tsv`, `$P/logs/replay-pace.tsv` (+ `.bak-gpu28`), `$P/logs/replay-bench/*/klog.txt`, `pace.txt`, `popups.txt`, and `screen-probes-2026-12-11.txt` (`rgpu28a` and `rgpu28c` `5C8336AD`).
  - Trace `$P/logs/traces/gmemchk-1211-212350/` (`trace.swtr`, `report.txt`, `summary.json`), whole-boot logs `$P/logs/mon/klog-1797008073.txt` and `klog-1797016664.txt`, `$P/logs/journal.jsonl`, `state/redfin.toml`, and driver/kernel/tool sources (`phone/hmetal/upstream/src/{render,command}.cpp`, `include/hakios-metal/perf.hpp`, `xnu/src/bsd/dev/{sweet_thermal,sweet_cpufreq,sweet_gpu}.c`, `~/wt/GPU-28/tools/agent/*.py`).
- **Limits and recording perturbations identified before analysis:**
  1. **Chunk blind spots:** `sweettrace` v1 without `-s` left 11 inter-chunk gaps of `350.7-472.8 ms` (`4,656.4 ms` total = `2.59%` of wall time; `manifest.json`), masking 10 animation gaps (`356-499 ms`) and Spotify's `5,405 ms` launch (`report.txt:152-164`) and requiring 5 straight-line `180 Hz` touch rebuilds in `gpu28-manual.tsv:7-14`.
  2. **`HM_PERF=0xf` serialization & process scope:** Enabled via `pa perf on --restart` at `19:15:56` (`journal.jsonl:3158`). Because `tools/agent/pa:806` writes `HM_PERF=0xf` without a `*:` prefix (`state/redfin.toml:1338-1340`), `HM_PERF` applied **only to `backboardd`** (client apps emitted `0` `HM_CB`/`HM_PASS` events) and inserted `CP_WAIT_FOR_IDLE` + 13 `CP_REG_TO_MEM` counter reads at the end of every `backboardd` encoder (`perf.hpp:4-11`), serializing `4.6-13.2` encoders/CB and slightly inflating session GPU times relative to `HM_PERF=0` replays. Encoder label hashes (`#5624f77f`, `#c3bbaf24`) have `0` decoded `HM_LABEL` strings because `HM_LABEL` fires once per process per hash (`perf.hpp:75`), during the `97.6 s` between `backboardd[815]` start (`mach 4925.355`) and `c001.swtr` (`mach 5022.909`).
  3. **Recorder exec storm:** `session/klog.txt` recorded `1,486` harness `exec`s in `180 s` (`895` `toybox`, `397` `sweettrace`, `194` `toybox-full`; `klog_audit.txt:212`), including 61 failed UBWC screenshot polls (`shots_every_s: 3.0`, `0` PNGs; `manifest.json:700-733`). `exec: toybox-full` coincided with 11 of the top 15 slow moments (`report.txt:17-149`).
  4. **Render-server & canvas state:** The session recorded `98 s` after `sweetctl render` (lighter than a cold boot) at `375 pt` logical canvas (`1125x2436` = `2.74 MP`, `+8.4%` pixels over the `1080x2340` panel, downscaled via DPU `DS0/DS1`).

#### Method

- Symlinked the session inputs into `$P/logs/analyses/gemini/session/` (never modifying `$P/logs/`).
- Ran unmodified tools from `~/wt/GPU-28/tools/agent/`:
  - `touch-replay.py info $P/logs/replays/gpu28-manual.tsv` -> `$A/replay_info.txt`
  - `hm-passes.py $P/logs/traces/gmemchk-1211-212350/trace.swtr --proc backboardd --top 35 --cbs 5 --json $A/gmemchk_passes.json` -> `$A/gmemchk_passes.txt`
  - `frame-causes.py $A/session` -> `$A/frame_causes_out.txt`, `$A/session/frame-causes.json`
- Ran three custom read-only audit scripts (saved with their outputs in `$P/logs/analyses/gemini/`):
  - `check_klogs_and_cuts.py` -> `klog_audit.txt` (whole-boot `SWEET THERMAL` level transitions, `SWEET GOV`, `SWEET GPU DCVS`, `SWEET UI`, `HakiosMetal` init/specialize/prewarm, `CRASH`, and `HM FALLBACK` timelines across `klog-1797008073.txt` and `klog-1797016664.txt`).
  - `replay_deep_audit.py` -> `replay_deep_audit.txt`, `pace_cut96.tsv`, `pace_cut96_summary.txt`, `replay_segments.tsv` (window-matched `0..96.2 s` `bench-pace.py` cuts across all 7 `rgpu28c` runs, Level-1 thermal residency, `SWEET GPU: 5s` totals, and unpooled per-segment `s01..s15` pacing).
  - `trace_join_and_clients.py` -> `trace_join_and_clients.txt`, `trace_join_summary.json` (single-pass scan of `c001..c012.swtr` joining all `10,593` deduplicated animated frames by kernel fence ID to `HM_CB`/`HM_PASS`/`HM_CTR` records, all-process GPU fences and `RB0` queue waits, `SWT_GPU_GATE` stalls, and strict 1-vsync commit-deadline decomposition of `frame-causes.py`'s `unattributed` bucket).

#### Findings

1. **UI stutter splits into two distinct regimes—`backboardd` blur-split composition on `2-vsync` micro-stutter vs late app commits and shader/CPU stalls on `3+-vsync` hitches (`frame_causes_out.txt`, `trace_join_and_clients.txt`):**
   - Across `10,593` deduplicated animated gesture frames (`8,748` `1 vsync` = `82.6%`, `1,356` `2 vsyncs` = `12.8%`, `489` `3+ vsyncs` = `4.6%`), default `frame-causes.py` (budget `10.56 ms`) reports: `37.7%` (`696`) `backboardd` GPU > 1 vsync, `28.7%` (`530`) `backboardd` render CPU + GPU serial > 1 vsync, `21.0%` (`388`) unattributed, `10.6%` (`196`) app no-commit, `1.4%` (`26`) `backboardd` CPU > 1 vsync, and `0.5%` (`9`) `backboardd` display thread runnable > 3 ms.
   - **Tool attribution fix (`21.0%` unattributed resolved):** `frame-causes.py:82-83` checks whether the front app committed anywhere in `(F[i-1] - per, F[i]]`, which spans `33.3+ ms` when `vs >= 2`. Testing a strict 1-vsync deadline (`commit <= F[i-1] + 0.15*per`) shows **`225 / 388` (`58.0%`) of unattributed frames—including `178 / 221` (`80.5%`) of unattributed `3+ vsync` hitches—were late app commits** that missed the first vsync and landed in a later vsync of the gap. The remaining unattributed frames are `136` (`35.1%`) vsync/IPC handoff phase misses where `rcpu + gpu < 10.56 ms` still crossed a vsync edge, `24` (`6.2%`) `SwapEnd -> SCAN_LATCH > 16.5 ms` scanout phase misses, and `3` (`0.8%`) frames with no new GPU submit (`trace_join_and_clients.txt:32-36`).
   - **Resulting regime split:**
     - **`2 vsyncs` (`1,356` frames, `22.2 ms`):** **`79.6%` (`611` GPU + `468` CPU+GPU serial)** is `backboardd` render-server composition (`gpu p50 10.18 / p90 14.76 ms`, `rcpu p50 6.73 / p90 9.88 ms`, vs `5.34` and `4.30 ms` on `1-vsync` frames), `10.3%` (`93 + 47`) missing/late app commits, and `7.4%` (`100`) vsync/IPC phase alignment. Direct proof in `report.txt:365-367` (`g194-196`): `SpringBoard` committed every `1.0 vsync`, yet on-screen frames averaged `1.8 vsyncs` (`55.2 fps`, `153` `1v` vs `182` `2v`).
     - **`3+ vsyncs` (`489` frames, `33.3+ ms`):** Median `backboardd` GPU is only **`1.74 ms`** and median `rcpu` is **`3.35 ms`** (`DRAM p50 6.6 MB`). With strict 1-vsync commit attribution, **app commit stalls account for `57.5%` (`281 = 103 + 178`) of `3+ vsync` hitches** (`22.8%` = `421 / 1,845` of all slipped frames), followed by heavy `backboardd` GPU (`85`, `17.4%`), `backboardd` CPU+GPU serial (`62`, `12.7%`), vsync/IPC phase (`36`, `7.4%`), and `backboardd` CPU spikes (`10`, `2.0%`, `p99 69.71 ms` shader specializations).
   - **Client GPU contention on `RB0` is negligible:** `backboardd` consumed **`99.32%` (`68,750.2 ms`, `12,008` fences)** of all GPU fence time (`RB0` queue wait `p90 = 0.00 ms` across `1v`, `2v`, and `3+v` frames). All other Metal clients totaled **`471.5 ms` (`0.68%`)**: `chronod` `402.2 ms` (`142` fences), `com.apple.WebKit.GPU` `58.0 ms` (`56` fences), `Spotify` `9.9 ms` (`31` fences), and `Wikipedia` `1.4 ms` (`2` fences; `trace_join_and_clients.txt:9-13`). `backboardd` did, however, hit scanout surface gating (`SWT_GPU_GATE`, `kern.sweet_scangate_mode=3`) `285` times for `1,355.4 ms` (`p50 3.91 / p90 9.90 / max 24.43 ms`) when all 3 swap-ring surfaces were occupied (`trace_join_and_clients.txt:15-17`, `sweet_gpu.c:4014-4048`).

2. **Per-app & local vs network-dependent behavior (`report.txt:199-387`, `trace_join_and_clients.txt:38-45`, `replay_deep_audit.txt:61-75`):**
   - **Local shell & apps:**
     - `Spotlight` (`95` deduplicated frames): lowest on-time rate (`77.9%`), highest GPU (`p50 7.68 / p90 15.79 ms`) and DRAM (`p50 54.2 / p90 196.1 MB/frame`), with `92.2%` of frames running `3+` full-screen passes.
     - `SpringBoard` (`6,898` deduplicated frames): `79.4%` on-time (`1,055` `v2`, `364` `v3+`; `gpu p50 6.06 / p90 11.34 ms`, `DRAM p50 37.1 / p90 107.7 MB`, `60.6%` `3+` full-screen passes) and `51 / 76` slow moments (`15` SpringBoard main-thread CPU bursts up to `345 ms` `#10`, `9` `backboardd` post-commit stalls including a `403 ms` block on `backboardd/25581` `#9` and a `223 ms` synchronous shader specialization `#15`, and `9` SpringBoard thread blocks including `267 ms` `#12`).
     - `Preferences` (`630` deduplicated frames): `88.1%` on-time (`gpu p50 4.80 / p90 12.42 ms`). Replay segmentation (`replay_deep_audit.txt:68,72`) reveals bimodal GPU load: Visit 1 (`s08`, main table) hits `94.3-96.1%` on-time with `0.0%` `gpu>vs` (`gpu p95 5.0-5.5 ms`), while Visit 2 (`s12`) drops to `88.3-91.0%` on-time with `11.9-15.3%` `gpu>vs` (`gpu p95 14.0-14.1 ms`).
     - `MobileNotes`, `MobilePhone`, `MobileTimer`: `0` in-app gestures (cold-launched, then exited via home-bar swipe).
   - **Network-dependent apps in loading context:**
     - `MobileSafari` (`875` frames, `87.1%` on-time, `gpu p50 6.50 / p90 10.09 ms`, `DRAM p50 39.9 / p90 61.9 MB`): loading `youtube.com` (`screen-probes-2026-12-11.txt:10`) caused initial tap/load hitches (`g29-31`: `54.7-76.3 fps`, `155.7 ms` worst gap, `44` app no-commits + `6` `WebKit.GPU` shader specializations); once loaded (`g32-38`), scrolling ran at `80.0-86.2 fps`, though Safari drives the highest replay `gpu>vs` among apps (`13.8-28.4%`, `replay-pace.tsv`).
     - `Spotify` (`691` frames, `89.9%` on-time, `gpu p50 6.63 / p90 9.32 ms`, light `DRAM p50 11.6 / p90 20.6 MB`, replay `gpu>vs 0.3-3.7%`): steady composition is not GPU-bound (`52/70` slipped frames are `bb CPU+GPU serial`), while **`7/7` slow moments are app main-thread CPU stalls (`194-449 ms`, `#8/#11/#14`)** hydrating the home feed right after a `5.4 s` cold start + notification prompt under continuous `1728/1766 MHz` CPU thermal capping.
     - `Wikipedia` (`719` frames, `91.7%` on-time, `gpu p50 5.88 / p90 8.82 ms`, `DRAM p50 7.9 / p90 49.4 MB`, only `11.2%` `3+` full-screen passes, replay `gpu>vs 0.0-0.4%`): lightest GPU workload in the session; stutters come from cold launch (`1,465 ms`, `33` pipeline builds) and main-thread feed/article layout (`3` CPU-bound, `2` blocked).
     - `AppStore` (warm, `685` frames, `87.3%` on-time, `gpu p50 2.43 / p90 10.89 ms`, `DRAM p50 12.2 / p90 75.1 MB`): fast median GPU (`2.43 ms`) during plain feed scrolling (`78-83 fps`), punctuated by `44` GPU-over-budget frames on blurred shelf cards and a `155.9 ms` spike (`g182`).
     - `Weather` (`0` in-app gestures): `1,355 ms` cold launch (`#2`) where the main thread sat idle (`2 ms` CPU) waiting on worker `Weather/31746` (`570.4 ms` big-core CPU) and `5` synchronous `backboardd` shader specializations (`65.7 ms`; `report.txt:19-28`).

3. **Cold launches, touch response, little-core spill, and `75 -> 65 C` Thermal Level-1 hysteresis (`report.txt:7-150`, `sweet_thermal.c`, `klog_audit.txt`):**
   - **All 8 cold launches exceeded `840 ms` (`843-5,405 ms` tap-up to first content frame):** `Spotify 5,405 ms` (crossed chunk gap), `Wikipedia 1,465 ms`, `Weather 1,355 ms`, `MobileSafari 1,169 ms`, `MobilePhone 999 ms` (`exec +76 ms` amid 4 `toybox-full` spawns), `MobileTimer 932 ms`, `Preferences 871 ms` (`ready +5,321 ms`), `MobileNotes 843 ms`. In the 6 main-thread-CPU-bound launches, `SpringBoard` and `backboardd` occupied Gold/Prime for the zoom animation, forcing **`25-49%` (`212-286 ms`) of the launching app's main-thread CPU onto Cortex-A55 little cores** plus `114-150 ms` runnable delay. `SWEET UI: bigcore2` also shows `backboardd`'s display thread spilling `~17-19%` of its CPU onto little cores under load (`klog_audit.txt:59,208`).
   - **Touch response & synchronous specialization freezes:** Touch-to-first-frame medians were `3.0 ms` (`MobileSafari`), `42.2 ms` (`SpringBoard`, worst `190.2 ms` at `g109`), and `53.1 ms` (`Spotify`, worst `507.5 ms` at `g59`). With `HM_HANG_BLAME=1` and `HM_SPEC_ASYNC=0` (`state/redfin.toml:1350,1372`), `backboardd` stalled synchronously **`30` times** in `180 s` (`specialise (waited for, hmv7): fixed_vert_lph_gen+fixed_frag_lph_cpf`), peaking at `22` pipeline builds / `249.5 ms` compile / `189 ms` display-thread CPU during Control Center long-press `g201` (`223 ms` freeze `#15`; `report.txt:140-150`, `klog_audit.txt:214`).
   - **Why `SWEET GOV` capped big cores at `1728/1766 MHz` at `64.7-69.0 C`:** `sweet_thermal.c:77,272,312-316` samples die temperature every `1.0 s`, enters Level 1 (`1800 MHz` ceiling -> `1728 MHz` Gold `-21.7%`, `1766 MHz` Prime `-26.4%`) above `75.0 C`, and holds Level 1 until `< 65.0 C`, whereas `SWEET THERMAL` prints only every `5.0 s`. Brief `>75 C` spikes latched Level 1 for **`49.24 s` (`27.4%` of the session)** across 5 episodes (`49.7-59.7 s` Spotify, `70.8-75.8 s` Home, `87.9-89.9 s` CC, `104.0-111.0 s` Home, `149.2-174.3 s` AppStore + late SpringBoard; `klog_audit.txt:137-146`). Level-1 capping overlapped `36.8%` of `2-vsync` slipped frames vs `26.1%` of on-time frames (`trace_join_and_clients.txt:20-21`), while GPU clocks stayed locked at `625 MHz` (`0` switches across `40` `SWEET GPU DCVS` windows; `klog_audit.txt:190-198`).

4. **Per-frame GPU pass structure and DRAM saturation on late frames (`gpu/c001..c012.txt`, `trace_join_and_clients.txt:19-23`):**
   - `97.70%` of `backboardd` passes (`120,122` vs `2,823` GMEM) executed in sysmem (`HM_GMEM=auto`, 8-tile cap, `HM_UBWC_DISPLAY=1`, `HM_UBWC_MEMLESS=1`, `HM_UBWC_RT=0`). Two 2-attachment (`c2`: UBWC display `color0` + UBWC memoryless `color1`) `1125x2436 sys load/store` signatures (`#c3bbaf24` + `#5624f77f`) consume `69.6-90.0%` of GPU time (`4.2-5.5 MB` rd + `9.3-14.5 MB` wr per primary pass). GMEM is used only on small masks (`64x64`/`256x64`/`269x107`/`284x102 gmem1`, `0.05-0.21 ms`) and occasional memoryless-lifted `509x1099 gmem5/gmem10` passes (`render.cpp:5600`, `c001.txt:13,15`).
   - Joining animated frames to `HM_CB`s by fence ID shows **backdrop-blur pass splitting** is the primary GPU differentiator between on-time and `2-vsync` frames:
     - `1-vsync` frames (`n=8,748`): median **`8.0` encoders** (`p90 21.0`), **`23.3 MB` DRAM `rd+wr`** (`p90 86.0 MB`), `54.1%` with `3+` full-screen passes (unblurred single-pass CBs take `2.67-3.95 ms`).
     - `2-vsync` frames (`n=1,356`): median **`18.0` encoders** (`p90 30.0`, `2.25x`), **`81.5 MB` DRAM `rd+wr`** (`p90 139.5 MB`, **`3.50x`**), and **`86.0%` (`1,165 / 1,354`) split `1125x2436` into `3+` `load/store` passes** interspersed with linear (`HM_UBWC_RT=0`) offscreen blur passes (`1127x2438` up to `11.0 MB rd / 34.3 MB wr`, `p90 5.8-7.3 ms`; `509x1099` `p90 2.66 ms`; and multi-tap downsamples `285x613`/`144x308`/`130x278` hitting **`28.4-48.8 GB/s` at `ALU 1.7-2.3%` and `TP L1 miss 91.9-92.4%`**, `c001.txt:11,17,28`, `c011.txt:8,22`).

5. **Replay benchmark comparability, window-matched GMEM A/B (`ab_sys` vs `ab_gmem`), and `gmemchk` reconciliation (`replay_deep_audit.txt`, `gmemchk_passes.txt`, `klog_audit.txt`):**
   - **Comparability & conditions:** Kernel touch timing is exact (`late p50/p99 = 50/250 us`, `max 361-897 us`), but end-to-end UI path fidelity is fragile: `base-200143` lacked orientation pinning; `base-202023`, `base-202745`, and `base2-205756` diverged around Spotify's notification alert; 5 unlogged `21.1 s` partial replays ran between `base` and `base2` (`klog_audit.txt:411-425`); and **every `rgpu28c` run started at `56.1-67.7 C` die temperature at `T0`** (after reset/pre-launch warming, despite the `45 C` pre-reset gate, spending `34.2-77.2 s` of the first `96.2 s` in Thermal Level 1; `replay_deep_audit.txt:19-25`). Post-render-restart `ab_sys-210948` is faster on `0..96.2 s` `homescreen` (`84.4%` on-time, `160.7 lost/s`) than cold-boot `base-203354` (`82.5%`, `178.9 lost/s`) and `base2-210228` (`81.7%`, `188.1 lost/s`), confirming cold-boot and render-restart runs cannot be mixed.
   - **Asymmetric background noise against `ab_sys-210948`:** `ab_sys` carried `backboardd[1205]` `HM_PREWARM` during `0..87.1 s` (`15` manifests compiled, `4 s` CPU; `klog_audit.txt:692,1073`), suffered an **undetected divergence at `149.8 s`** when `stray_alert()` tapped `"Don't Allow"` in `appstore` (`popups.txt:2`, shrinking `s14_appstore` from `726` to `90` frames and `s15_homescreen` from `1,173` to `253` frames while `fidelity()` still reported `ok`; `replay_deep_audit.txt:74-75`), and absorbed two `NTKFaceSnapshotS` `sig 6` crashes (`151.4 s`, `173.3 s`) + `HM FALLBACK -> SweetMetal2` (`176.0 s`; `klog_audit.txt:1178-1244`). `ab_gmem-211650` had `0` prewarm compiles (`finished 165.3 s before T0`) and `0` crashes.
   - **Window-matched (`0..96.2 s`) `ab_sys-210948` vs `ab_gmem-211650` (`HM_GMEM_COVERED=1`, `HM_GMEM_UBWC=1`):** Cutting `ab_sys` at `ab_gmem`'s `96.2 s` divergence point (`pace_cut96_summary.txt`, `replay_segments.tsv`) removes post-96.2 s and `s14` distortions (and un-pools Preferences Visit 2 from Visit 1), showing `ab_gmem` regresses **every pre-divergence phase and every segment `s01..s09`**:
     - `homescreen` (`0..96.2 s`): on-time **`84.4% -> 72.2%` (`-12.2 pts`)**, `lost/s 160.7 -> 262.4`, `gpu>vs 9.8% -> 31.0%`, `gpu p50/p95 6.1/12.5 -> 8.5/19.6 ms`, `c_ring 25 -> 66`, `c_render 2 -> 15`.
     - `mobilesafari`: on-time **`82.1% -> 74.1%` (`-8.0 pts`)**, `lost/s 175.2 -> 252.8`, `gpu>vs 13.8% -> 31.3%`, `gpu p95 13.6 -> 22.9 ms`.
     - `spotify`: on-time **`91.2% -> 87.4%` (`-3.8 pts`)**, `lost/s 112.6 -> 153.5`, `gpu>vs 0.3% -> 7.1%`, `gpu p95 9.8 -> 17.4 ms`.
     - `preferences` (`s08` Visit 1 matched): on-time **`94.3% -> 71.8%` (`-22.5 pts`)**, `lost/s 59.9 -> 242.1` (`4.0x`), **`gpu>vs 0.0% -> 44.4%`**, **`gpu p95 5.5 -> 20.9 ms` (`3.8x`)**.
     - Over `0..96.2 s`, `SWEET GPU: 5s` total GPU busy time rose **`+20.3%` (`36,840 -> 44,325 ms`; `5.20 -> 6.65 ms/submit`, `+28.0%`)** (`replay_deep_audit.txt:24-25`). Per `render.cpp:5554-5567`, `HM_GMEM_COVERED=1` forces any pass whose first draw is a full-screen opaque cover into `~38-70+` GMEM tiles without draw-count caps or dual-stream auto-tuning, multiplying CP per-tile draw replay and UBWC tile resolve/reload across blur-split `1125x2436` passes.
   - **Why `gmemchk-1211-212350` showed `2.99 ms` median GPU despite both GMEM keys remaining set:** `hm-passes.py` (`gmemchk_passes.txt`) shows **`0 / 560` `1125x2436` passes ran in GMEM** (only `20` `64x64 gmem1` passes did, confirming `HM_GMEM_UBWC=1` was active). `51.3%` (`193/376`) of `gmemchk` CBs were `0.042 ms` single-encoder partial updates during `0.9 s` inter-swipe sleeps (where `119/131` multi-vsync intervals were `app_rate` idle cadence, and `GPU done -> SwapEnd = -2.61 ms` reflects asynchronous `SwapEnd` before fence completion; `summary.json:44-48,130-164`), while the `183` 6-encoder page-swipe CBs (`3.08-3.14 ms`) did not trigger `cullNote()`'s first-draw full-screen opaque cover (`coverLoad == 0`), letting `HM_GMEM=auto` stay in sysmem.

6. **Anomalies and tooling defects found:**
   - `frame-causes.py:82-83` multi-vsync commit window misclassifies `225` late app commits (`58%` of `unattributed`) as non-app causes.
   - `replay-bench.py:272-292` `fidelity()` checks only `exec` launches, missing warm-app (`AppStore`) and post-alert divergences (`ab_sys-210948` `149.8-175.1 s`).
   - `replay-bench.py:212-231` `phases()` folds 4 touchless cold launches (`MobileNotes`, `MobilePhone`, `MobileTimer`, `Weather`) into `homescreen`, splits `spotify` with a `0.50 s` `homescreen` mark at `51.56 s` (`g55` stripped prompt tap), and pools `Preferences` Visit 1 (`0%` `gpu>vs`) with Visit 2 (`15.3%` `gpu>vs`).
   - `replay-bench.py:309-314` checks `--temp-max 45` before `reset()` and continues on timeout; `reset()` (`openapp AppStore`, wake, home) heats the die to `56.1-67.7 C` before `T0`.
   - `tools/agent/pa:806` `pa perf on` sets `HM_PERF=0xf` only for `backboardd` (missing `*:`), and `pa perf off` at `21:24:11` exited `rc=1` (`journal.jsonl:3198`).

#### Confidence and what would change my mind

- **High confidence** on the two-regime stutter split (`79.6%` `backboardd` composition on `v==2` vs `57.5%` app-commit stalls on `v>=3`), the blur pass-split / DRAM scaling (`23.3 -> 81.5 MB/frame`), the `75 -> 65 C` Level-1 hysteresis mechanism (`49.2 s` capped), the `gmemchk` `0/560` GMEM explanation, and the `HM_GMEM_COVERED=1` + `HM_GMEM_UBWC=1` regression (`-12.2` to `-22.5 pts` on-time on matched pre-divergence phases despite `ab_sys` carrying `HM_PREWARM`).
- **Moderate confidence** on exact steady-state `backboardd` GPU margins without `HM_PERF=0xf` (per-encoder `CP_WAIT_FOR_IDLE` inflates multi-encoder CBs by ~0.5-1.5 ms; replay `homescreen` `gpu_p50` is `5.4-6.1 ms` vs session `6.06 ms`) and on how much of cold-launch latency is `1,486` harness `exec`s vs little-core placement.
- **What would change my mind:** A traced (`HM_PERF=0`, single-file `sweettrace` v2 without chunk gaps or `shots_every_s` spawns) run showing `2-vsync` slips persist when `backboardd` renders a single unsplit `1080x2340` pass, or `3x` interleaved A/B replays showing selective GMEM (restricted to unsplit single-attachment passes with low draw counts) beating sysmem.

#### Open questions and measurements to answer them

1. **How much `2-vsync` micro-stutter disappears at native `360 pt` (`1080x2340` 1:1 scanout, `DS0/DS1` off) and/or UBWC offscreen blur targets?** `3x` interleaved `replay-bench` A/B (`360 pt` vs `375 pt`, after `HM_PREWARM` completes) directly tests `-8.4%` pixels across all `3+` full-screen passes/frame; inspecting why `1127x2438` / `509x1099` blur passes stay linear (`HM_UBWC_RT=0` due to 2026-11-26 slider artifacts) tests whether selective UBWC on intermediate CA blur buffers cuts the `28-49 GB/s` `TPmiss 92%` bottleneck.
2. **What blocks `backboardd/25596` on `backboardd/25581` for `323 ms` (`#9`) and how much freeze time does `HM_SPEC_ASYNC=1` remove?** Inspecting `perfetto/c009.json` around `t = 127.26 s` (host-only) identifies thread `25581`'s role; an A/B of `HM_SPEC_ASYNC=1` measures elimination of the `30` synchronous `hmv7` specialization stalls (`#15`, Weather launch).
3. **How much faster are cold launches and Spotify/SpringBoard CPU bursts without little-core spill, harness `exec`s, and `65 C` Level-1 thermal hysteresis?** Measure cold launches with `shots_every_s` disabled (`sweettrace` v2 `-s`), test big-core promotion for launching app main threads during `SpringBoard` transitions, and evaluate raising `sweet_thermal.c` Level-1 release (`down`) from `65.0 C` to `70.0-72.0 C` (or adding an intermediate `2.0-2.1 GHz` step).
4. **Why did `NTKFaceSnapshotService` abort (`sig 6` at `pc 0x1d2a17198`, matching `ScreenTimeAgent` and `backupd`)?** Inspecting crash dumps / dyld shared cache at `pc - slide` determines whether a common framework/entitlement abort is tripping `m2shim` fallbacks during benchmarks.

#### Compared with GPU-28's notes (added after writing the independent analysis above)

- **Agreement:** Independently cutting `ab_sys-210948` at `96.2 s` reproduced `docs/learnings/gmem.md` L4 (`84.4 -> 72.2%` `homescreen`, `82.1 -> 74.1%` `mobilesafari`, `94.3 -> 71.8%` `preferences`), and confirmed `docs/learnings/gpu.md` L27 that `backboardd` sysmem pass-splitting at fixed `625 MHz` GPU clocks dominates `2-vsync` micro-stutter (`79.6%` of `v == 2` frames) and `docs/learnings/tools.md` L4 on the two `NTKFaceSnapshotService` aborts during `ab_sys`.
- **Key refinements beyond GPU-28's notes:** (1) `gpu.md` L27 cites `"only 11% were the app not committing"` across all `1,845` slipped frames, but `frame-causes.py:82-83`'s multi-vsync window `(F[i-1] - per, F[i]]` hid `225` late app commits inside the `21%` unattributed bucket—with a strict 1-vsync deadline, **app commit stalls cause `57.5%` (`281/489`) of `3+-vsync` visible hitches** (`22.8%` of all slipped frames), separating `2-vsync` render-server micro-stutter from `3+-vsync` app/CPU hitches; (2) `gmemchk`'s `2.99 ms` median GPU did not measure full-screen GMEM (`0/560` `1125x2436` passes entered GMEM because `coverLoad == 0` kept `HM_GMEM=auto` in sysmem); (3) `sweet_thermal.c`'s `75 -> 65 C` hysteresis capped Gold/Prime at `1728/1766 MHz` for `27.4%` (`49.2 s`) of the session and `34-77 s` of `0..96.2 s` in replays; and (4) `ab_sys-210948` had an undetected divergence at `149.8 s` (`appstore` `90` vs `726` frames, trailing `homescreen` `253` vs `1,173` frames) plus `HM_PREWARM` active during `0..87.1 s`.
- 2026-12-11 22:08 GPU-29/gemini [rgpu28c (5C8336AD)]: gemini: analysis recorded
