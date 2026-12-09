# pa (tools/agent/pa)

The phone agent as a direct command. `pa help` lists everything; `pa help ACTION` shows one action. The one-line list of
every command is in docs/tools.md; this file has the details that don't fit there.

    pa status | pa snap | pa sh CMD | pa put LOCAL REMOTE [MODE] [--kg NOTE] | pa get REMOTE LOCAL
    pa klog [--tail N] [--grep RE] [--count RE] | pa holder | pa q ACTION | pa <any phone-agent action>

- Same code as phone-agent.sh (loaded with PA_LIB=1). Screen/boot actions share /tmp/pa-phone.lock with the agent;
  the rest run in parallel.
- cycle, exp, mon-start/stop, reload, attach, net, net-use, build-apt go through the running agent's queue.
- `pa put` = `state put --temp`: recorded test install (.st-new, sha check, old -> .st-prev once, mv), managed roots
  only. `pa revert file:PATH` undoes it, `pa keep KEY --manifest FILE` makes it permanent. `pa state ...` = state.py.
- Locks (`HK-05`, `tools/agent/palock.py`, `/tmp/pa-locks/`): ordered resource-scoped `flock`s (`train`, `perf`,
  `screen`, `state`, `daemon-<name>`, `pmem-klog`, plus crash-safe `want-train`/`want-perf` barriers). `pa start TASK`
  registers a concurrent session (`pa start TASK --exclusive` or `pa lease acquire` for temporary exclusive control);
  `pa run --class ... -- CMD` holds a resource lock across multi-step sequences; `pa overlay`, `pa train`, and `pa test`
  let multiple agents deploy overlays/trains and capture partitioned test outputs simultaneously.
- Journal and checked boots (phonelog.py): `pa log`, `pa note`, `pa flashed`; `pa boot`/`cycle` verify the kernel by
  kern.uuid, the agent re-checks whenever iOS reappears, `pa snap` prints the result first. See `pa help start`.
- The desktop relay drops a wsl__run reply after ~80 s: keep calls short or use start_job.
- `pa wake` (final 2026-11-19): no input within 15 s of a backboardd start (its pid's line in the hm starts file;
  PA_WAKE_BBD_QUIET=N changes it), since an early touch leaves SpringBoard hanging the screen; after the wake it checks
  kern.sweet_fb_frames moves within 3 s of a no-op swipe (an idle screen draws nothing), else one real power off/on (key 0, pause, key 0) and checks again;
  "WAKE FAILED: frames still not moving" = the screen is stuck.
- `pa shot` reads through /var/local/bin/pmemsnap when it is installed (re-reads the black runs a ~1 s /dev/pmem read
  of a slot redrawn every frame produces; PA_SHOT_PLAIN=1 = the plain file-server read).
- `pa snap [--drift]` reads the sysctls listed in pa-snap.sysctls and shows temp overrides + the last state diff counts.
  Its first lines are the Metal driver per process: `FALLBACK: NAME -> SweetMetal2 for AGE: REASON` for each process
  the hakios-metal dispatcher tripped, or `metal: all on hm`.
- `pa fallback [clear PROC...|clear all|test PROC]` (ws-hm-fallback, 2026-11-19): the dispatcher's trip markers with
  their reasons (MARKER.why, /var/local/hmetal/trips/NAME.why), the hm build (from the journal's `pa put` lines), fallback.log.
  `clear` deletes the trip marker (the owner allows clearing to return to the newest driver) and restarts the process
  once on purpose. `test PROC` arms /var/local/hmetal/trip-test: the next start trips with reason "test".
  Deliberate restarts (`sweetctl kill NAME`, render, respring) are not counted toward a trip: sweetctl notes them in
  /var/local/hmetal/intent/ first (backboardd and SpringBoard also intent/_ui, for the processes that go down with them).
- Installed as ~/bin/pa (symlink to tools/agent/pa in ~/ios-redfin, which stays on main).

## pa session: free-form UI session recorder + slow-moment finder (2026-11-17)

    pa session NAME [SECS=180] [--chunk 15] [--shots 3] [--pull auto|live|end] [--no-analyse] [--no-lock] [--no-rotate]
    pa session-stop                                   (or Ctrl-C in the session's terminal)
    python3 tools/agent/session-analyse.py DIR [--gap-ms 50] [--resp-ms 100] [--launch-ms 600] [--worst 15]

- Run it in a WSL terminal (it lasts SECS + pull + analysis; through wsl__run use start_job). Wake the phone yourself
  first: the session injects nothing, never wakes/sleeps the display, restarts nothing. It holds the phone lock and
  refuses while a cycle or another sweettrace runs. Use the phone between "RECORDING STARTED" and "STOPPED".
- Trace (tools/agent/pa-session.sh writes a small dash script to /var/tmp/pa-sess-NAME/; session.log and
  manifest.json "trace_mode" say which mode ran):
  - rotate (the phone's sweettrace says "rotate" in `sweettrace -V`, sweettrace 2 from branch ws-tools-sweettrace-rotate):
    ONE `sweettrace -t SECS -s CHUNK` for the whole session: one kdebug session, a new file every CHUNK s, no gap at all
    (file N ends at the time stamp where N+1 starts; the analyser reads them as one trace).
  - chunks (older sweettrace, or --no-rotate): one sweettrace per chunk; chunk N+1 is retried from 1 s before chunk N
    ends (absolute phone clock) and gets kdebug when N releases it, before N writes its file. The first loop (hands1,
    2026-11-17) lost 0.97-2.02 s per boundary: it counted 1 s sleeps whose process starts added ~70-140 ms each
    under trace load, so it started the next chunk after the previous one had ended ("tries 0" every time). Gaps are
    listed in manifest.json "gaps_ms".
  Same classes as pa trace (0x21/0xa6, 0x31), -m 8M events, ~9-22 MB/s (hands1: ~20 MB/s while busy). --pull auto = keep everything on the
  phone and pull after the stop when /private/var has room (no ssh copies during the session), else pull + delete each
  chunk while the next records. Pull ~30 MB/s (~60 s for 180 s).
- Screenshots: every --shots s the `pa shot` path (64 bytes of VIG0 registers, fb-shot.py --where, the scanout surface
  from /dev/pmem; read-only) -> shots/NNN.png + .thumb.jpg; PC times in shots.tsv, mapped to trace time through the
  ssh clock probe and each chunk's wall clock. UBWC-compressed scanout (xnu 1111 path) gives no image ("ubwc" rows).
- Kernel log: the sweetmon copy (logs/mon/klog-*.txt) cut to the window; the ring (`klog`) if sweetmon isn't running.
- Output logs/sessions/NAME-MMDD-HHMMSS/: chunks/, shots/, klog.txt, manifest.json, chain.log, session.log, then
  report.txt, session.json, report.html (frame-interval timeline per 30 s with finger-down bands, slow moments,
  thumbnails; worst-15 and gesture tables).
- Analysis: ~1.4 s per 100 MB of trace (180 s session ~25-35 s, ~1 GB RAM). Also works on one pa trace folder
  (writes to its session/ subfolder; --klog FILE for the boot's klog; a klog of another boot is detected and dropped).
- Reading the report: worst list = frame gaps > 50 ms inside a running animation (or while the finger drags) and
  touch -> first frame > 100 ms from a still screen (a tap with no frame while down counts from the up) and launches
  (the gesture right before the klog exec: up -> the first frame after the app's first CONTENT commit, a >= 4 KB
  layer tree; plus "ready", an ESTIMATE of launch -> interactable: the first 500 ms after that frame with the app's
  main thread >= 85 % idle and no >= 2 KB commit) > 600 ms, each with one cause + evidence (app main thread on CPU per cluster /
  runnable / blocked + wakers, commits, backboardd display thread, GPU busy and frame GPU ms, SwapWait, shader builds,
  CPU load, GOV/THERMAL, CRASH/exec). "app idle until a timer fired" and low-rate app animations (commits every 2+
  vsyncs: Apple's 20-30 fps fades) are listed separately and not counted; so are frame gaps across a trace gap
  (between chunk files: no data) and idle gaps (render server + app idle, no app commits, big cores < 30 %, the app
  not blocked on another thread: nothing was animating). Gaps that end with a new touch > 100 ms into them are
  skipped (that touch's response is measured instead).

## 2026-11-20: TWRP shell actions (venus agent)
`pa twrp-sh CMD` (adb shell, timeout TWRP_SH_TIMEOUT s, default 120), `pa twrp-push LOCAL /tmp/...` (push only under
/tmp/), `pa twrp-get REMOTE LOCAL` (exec-out cat). For read-only diagnostics in a RAM-booted TWRP: never mount
userdata/metadata, never wipe/format/decrypt, never write a partition. Backups: phone-agent.sh.pre-twrpsh, pa.pre-twrpsh.


## 2026-11-26: low-context output (backup: pa.pre-ctx)
- **Output cap**: when pa's stdout goes straight back to the WSL bridge (Claude's wsl__run), output over
  PA_MAX_LINES (200) is cut to head 100 + tail 100, lines to 300 chars, and saved in full to logs/pa-out/ACT-*.txt (path
  printed). Pipes and redirects in scripts are never cut (the cap compares pa's stdout with the bridge shell's).
  PA_FULL=1 turns it off. `help`, `session` are exempt. Implementation: tools/agent/pa-cap.py.
- **pa digest klog|FILE [--last S] [--after RE] [--grep RE] [--lines N] [--max N]** (tools/agent/logdigest.py): any
  log in ~30 lines: lines that differ only in numbers grouped with counts and time span, important ones first
  (counter-style "failed 0" doesn't count), most repeated, newest one-offs, then the path. [ts] logs are time-sorted
  (the klog ring is dumped wrapped), so "last N" really is the newest.
- **pa klog** gained --last S, --after RE, --max N, --digest; its tail/grep output is now time-sorted.
- **pa oslog PROC SECS [--grep RE] [--raw] [--debug]**: bounded (≤60 s) unified log -> logs/oslog/PROC-*.txt, digested.
- **pa help --brief**: ~28 lines (one per pa command + agent action names). **pa snap --short**: ~8 lines.

## 2026-11-26: fastboot crash dumps & managed NETLOG (`pa crashdump`)
- **`pa crashdump [LABEL] [--twrp] [--stay-twrp]`** (alias `pa crash`): saves a timestamped bundle under
  `logs/crashes/LABEL-YYYYMMDD-HHMMSS/` with `summary.txt`, `meta.json`, `fastboot-vars.txt` (when in fastboot),
  flushed kernel `netlog.txt` + `netlog-stall.txt`, sweetmon `mon-klog.txt` / `mon-now.json` / `mon-metrics.jsonl`,
  `live-tail.txt`, and `boot-readme.txt` / `boot.cmdline` / `temp-overrides.json`. Compares the newest kernel uptime
  across all log sources and highlights panic/stall/WDT/watchdog lines.
  - **`--twrp`**: when the phone is in fastboot, RAM-boots TWRP (`twrp-3.7.0_11-0-redfin.img`), pulls and decodes the
    UFS persistent console log (`sweetlog`, last 1025 blocks of `userdata`) and any `/sys/fs/pstore` files **before**
    booting iOS overwrites them, then returns to fastboot (unless `--stay-twrp`).
  - **`pa crashdump list [N]`** and **`pa crashdump show [NAME|latest]`** browse saved dumps.
- **Automatic capture on fastboot drop**: `phone-agent.sh` `auto_usb()` tracks when iOS is up and automatically saves a
  crash dump (`auto-fastboot-*`) if the phone unexpectedly drops into fastboot (ignoring planned `to-fastboot` and
  `cycle` reboots; set `PA_AUTO_CRASHDUMP_TWRP=1` to include automatic TWRP rescue). `cycle_job()` also saves a crash
  dump if a kernel resets into fastboot during boot.
- **Managed `netlog-rx.py` (`pa netlog-start|stop|status`)**: `phone-agent.sh` now starts and monitors
  `tools/agent/netlog-rx.py` (UDP 6666, 50 ms kernel NETLOG + polled stall dumps) alongside `sweetmon` and `live`, and
  `netlog-rx.py` now flushes buffered partial lines after 0.5 s of silence or on `SIGUSR1` so final crash lines are not
  held in memory. Backups: `pa.pre-crashdump`, `phone-agent.sh.pre-crashdump`, `netlog-rx.py.pre-crashdump`.
