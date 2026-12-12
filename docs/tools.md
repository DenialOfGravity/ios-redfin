# Tools

Made by `tools/agent/tools-doc.py` from the tools' own help and header lines: do not edit this page, change
the tool and run `python3 -I tools/agent/tools-doc.py`. These are the only current tools; Pixel 4/4a scripts
are in `tools/legacy/`.

## pa: the phone

Every phone action goes through `pa` (tools/agent/pa + phone-agent.sh). `pa help ACTION` shows one action.

```
pa help [ACTION|--brief]  this text, the agent's line(s) for ACTION, or one line per action (--brief)
pa q ACTION ARGS  send ACTION through the running agent's queue instead (needs phone-agent.sh running).
pa start TASK [--agent NAME] [--exclusive [--ttl S]] [--force]
pa end [TASK]  end session (and release any lease)     pa holder   active sessions, leases & locks
pa run [--class shared|daemon:NAME|screen|perf|reboot] [--task T] [--wait S] -- CMD...
pa lease acquire TASK --class screen|perf|exclusive [--ttl 180] [--wait 300] | renew TASK | release [TASK|--all] | sta
pa locks [--json]  live flock + lease status
pa overlay add|put|set|drop|suspend|resume|status|promote ...
pa train enqueue|status|boot|drop ...
pa test submit|status|wait|result|list|cancel ...
pa log [N] [--task T]  the journal: every action that changed the phone, every boot seen, notes
pa note TEXT  journal something done by hand ("pressed power", "cellular data off")
pa flashed [NAME] [--manifest FILE]
pa approve flash-boot NAME  the OWNER, typing in a terminal: allow one pa flash-boot NAME within 30 min
pa start ID --resume  take over a task whose session died: its checkpoints, worktree state, phone actions
pa tasks [--all]  every task: state, owner, last activity, uncommitted files; STALE = doing but 2 h quiet
pa newtask ID TITLE  a new tasks/ID.md from the template (state todo), committed to main
pa checkpoint ID TEXT [--state todo|doing|blocked|paused|done]  a dated line in tasks/ID.md, committed to main;
pa merge-check ID [--ref REF]  merge rule (1): an image with the task's current xnu/src files booted verified
pa learn TOPIC TEXT --evidence E [--status observed|inferred|guess]  a hint for later sessions in
pa learnings [TOPIC] [--grep RE]  read them: hints, not facts (flags: confirmed, CONTRADICTED, other kernel)
pa learnings --task ID  the topics in ID's Learnings row with their newest entries (pa start prints it too)
pa crashdump [LABEL] [--twrp] [--stay-twrp] | list [N] | show [NAME|latest]  (alias: pa crash)
pa sh CMD  run CMD on the phone over SSH: USB, or Wi-Fi when USB doesn't answer (PA_LINK=usb|wifi)
pa put LOCAL REMOTE [MODE] [--kg NOTE]
pa revert KEY|all  undo temp overrides (file:REMOTE restores REMOTE.st-prev; kern.X / FLAG:VAR back to manifest)
pa keep KEY --manifest F  promote a temp override into manifest file F (a worktree's state/redfin.toml; commit it)
pa get REMOTE LOCAL [gunzip]  = agent `pull` (ssh cat, size check); LOCAL only inside the project folder ($P)
pa klog [PA] [N] [--tail N] [--grep RE] [--count RE] [--last S] [--after RE] [--digest]
pa digest klog|FILE [--last S] [--after RE] [--grep RE] [--lines N] [--max N]
pa oslog PROC SECS [--grep RE] [--raw] [--debug]
pa snap [--json] [--drift] [--short]
pa fallback [clear PROC...|clear all|test PROC]
pa lock  who holds the phone lock
pa disp [on|off]  the panel only: report, or force it (kernel 1162 `p disp on|off`; older kernels: the
pa wake  iOS awake and the UI usable: power key only when iOS is asleep (its last own display
pa sleep  iOS's own sleep (power key, only when it is awake), then p disp off
pa shot [NAME]  screenshot -> logs/shots/NAME-MMDD-HHMMSS.png + .thumb.jpg (360 px, cheap to look at);
pa tap X Y | pa swipe X1 Y1 X2 Y2 [MS] | pa key N [MS]
pa ui [--wait-idle [MS]] [--find TEXT] [--json]
pa tap-ui [--wait-idle MS] [--press] [--index N] QUERY
pa fpsbench LABEL  the UI bench (redfin-fpsbench.sh v4, ~4-5 min, takes the phone): home pages, app open /
pa benchsum LABEL [LABEL ...]
pa perf on|off [--restart] | status
pa trace NAME SECS [--swipe pages|cc|none] [--procs LIST] [--app NAME]
pa session NAME [SECS] [--chunk S] [--shots S] [--pull auto|live|end] [--no-analyse] [--no-lock] [--no-rotate]
pa session-stop  stop a running session early
pa tidy [AREA...] [--days N] [--apply]
agent actions (pa help ACTION for args):
adb-to-fastboot attach boot boot-twrp build build-apt build-diag build-env build-jobs build-setup crashdump cycle 
cycle-status cycle-stop cycle-wait exp exp-status exp-stop fb-info fb-reboot-bootloader files flash-boot fpsbench 
git-pull install-audio klog mkimage mon mon-start net netifs netlog-start phone poke pull reload ssh-key state status 
to-fastboot twrp-get twrp-pull twrp-pull-camera twrp-pull-ipa twrp-pull-log twrp-pull-qol twrp-pull-sensors 
twrp-pull-venus twrp-push twrp-sh 
```

## ctx: reading the code

```
ctx: read the ios-redfin code in small, exact pieces (the code-side twin of `pa digest`).

Works on git refs of ~/ios-redfin (no checkout needed), so it always reads the code that was really built:
  run   the commit of the kernel running on the phone (state/booted.json -> its README -> builds/xnu/REF-sha10):
        the whole repo at the running build (userland, tools, xnu/patches up to the newest patch)
  hm    the commit of the HakiosMetal bundle in the phone-state manifest (state/redfin.toml on main): phone/hmetal as installed
  xnu   origin/xnu-main: Apple's xnu tree with patches applied as commits (lags: newer patches only in xnu/patches)
  int   origin/redfin-int
  any other branch / sha, or --dir PATH for a plain folder (e.g. ~/redfin-build/author-xnu)
Default refs: run + hm + xnu (unresolvable ones fall back to int). --ref R (repeatable) overrides.
  ctx running                      which commit every installed component was built from (kernel, Metal, daemons)

  ctx map [PATH] [--depth N]       folders with file counts and their README's first line
  ctx outline FILE                 functions / types / methods / headings with line numbers (C, ObjC, Python, shell,
                                   .patch: files touched + functions added and hunk contexts, markdown)
  ctx find SYM                     where SYM is defined (functions, macros, structs, sysctls, methods, py/sh defs)
  ctx refs SYM [--path GLOB]       how often SYM is used, per file, plus the first hits
  ctx grep RE [--path GLOB]        hits per file plus the first hits (POSIX ERE, case-insensitive with -i)
  ctx show FILE[:A[-B]|:SYM]       a line range, or SYM's body (brace/indent matched); never more than 150 lines
  ctx sysctl [RE]                  kern.sweet_* registry: name, default, where, description (cached per commit)
  ctx patches [RE]                 kernel patch list (xnu/patches on the ref) matching RE
  ctx patch N|NAME                 one patch: header, description, files with +/- counts, functions touched
  ctx notes [TOPIC] [--file F]     headings of docs/boot.md, build-and-test.md and the old NOTES/HANDOFF, or the matching sections
  ctx fetch                        git fetch origin (refreshes int/xnu)
Output over CTX_MAX (200) lines is cut; the full text goes to logs/ctx-out/ (path printed). CTX_FULL=1: no cut.
```

## MCP server (tools/mcp): what Gemini web and other MCP clients get

| Tool | What |
|---|---|
| `read_redfin_doc_resource` |  |
| `redfin_guide` | Return compact project orientation, roots, hints, and safety rules. |
| `redfin_doc` | Read core project docs ('list', 'agents', 'common', 'tools', 'boot', 'build', 'state', 'status', 'pa', 'ctx'). |
| `ctx_run` | Run ~/bin/ctx (running, map, outline, find, refs, grep, show, sysctl, patches, notes). Pass root='<worktree>' (e.g. 'DSP-15') or 'redfin-build' to inspect that directory via --dir. |
| `pa_run` | Run ~/bin/pa and return its output (supports concurrent sessions, overlay, train, test, run --class, locks). Pass task='TASK' (or actor='TASK/agent') so concurrent MCP agents get distinct PA_ACTOR attribution. Long actions (build, cycle, session, trace, fpsbench, train enqueue/boot, test submit --wait, test wait >90s, run --class perf/reboot) wait up to 90 s via job_manager then return a job_id for job('status', job_id, wait_s=90). No call waits past the client's reply limit (45 s for Claude, 90 s otherwise): a longer one comes back as a job id. Bounded `pa test wait JOB_ID SECS` (SECS <= 90) runs inline without double job-id indirection. Lock-taking commands default to 180 s timeout so they queue cleanly behind an in-progress train reboot. |
| `pa_start_job` | Start ~/bin/pa in background for long tasks (build, cycle, trace, session, fpsbench, train enqueue/boot, test wait, run --class perf/reboot). For `pa build TARGET [REF]`, attaches directly to the detached lb.sh build PID and log so job('status', job_id, wait_s=90) tracks it. |
| `pa_shot` | Capture a phone screenshot via 'pa shot' and return viewable MCP ImageContent. Pass wake=True to run wake + shot atomically under a single screen.lock; pass task='TASK' for multi-agent attribution. Default timeout is 180 s so screenshots queue cleanly behind an in-progress kernel train reboot. |
| `fs_list` | List directory entries under a root ('pf', 'repo', or worktree dirname), with optional glob filter. |
| `fs_read` | Read a bounded line range from a text file under a configured root. ref='main' (or any branch/sha) reads the file as committed on that git ref instead of the checkout (roots 'repo' and worktrees). |
| `fs_read_image` | Read a .png/.jpg/.webp image file under a configured root as viewable ImageContent. |
| `fs_write` | Create or overwrite a file under a configured root. |
| `fs_edit` | Replace exact text in a file under a configured root. |
| `fs_manage` | Move or delete a file or directory within a configured root. |
| `fs_search` | Search with extended regex in a file or directory under a configured root. Directory searches skip bulky data (builds, Stock, archives, images); a slow search returns the hits found so far. ref='main' (or any branch/sha) searches that git ref instead of the checkout (roots 'repo' and worktrees). |
| `run_shell` | Run a bash command in root/subpath synchronously or as a background job. A command still running at the client's reply limit (45 s for Claude, 90 s otherwise) goes on as a job: the reply names it. Don't `sleep N` to wait; job('status', job_id, wait_s=...) waits and reports in one call. |
| `job` | Manage background jobs: action='list' / 'status' (prefer one wait_s up to the reply limit, 45 s Claude / 90 s others, over short polls; delta=True skips unchanged log tails while running; tail_lines=0 uses 15 while running / 40 when finished) / 'kill'. |
| `batch_read` | Read-only batch: run up to 10 strictly read-only MCP tool calls in one round-trip. Each item is {"tool": "<name>", "args": {...}} (supports ONLY: redfin_guide, redfin_doc, ctx_run, fs_list, fs_read, fs_search). Prefer this over batch() for pure reads/searches. |
| `batch` | Run up to 10 MCP tool calls in one round-trip to conserve per-turn tool-call limits. Each item is {"tool": "<name>", "args": {...}} (supports redfin_guide, redfin_doc, ctx_run, pa_run, pa_start_job, fs_list, fs_read, fs_write, fs_edit, fs_manage, fs_search, run_shell, job). Use batch_read() when all calls are read-only; set stop_on_error=True for dependent sequences. |

## tools/agent: the phone agent's helpers (most are called by pa)

| Tool | What |
|---|---|
| `anim-settle.py` | anim-settle.py PERFETTO.json (a pa trace folder's perfetto.json): SpringBoard settle window (700 ms after each swipe's last TOUCH) split by phase: |
| `bench/` | files: g10-test.sh, g9-diff.py, g9-shots.sh, p4-census.sh, p4-shot.sh, p4-sum.py, p5-agg.py, p5-trace.sh |
| `bench-pace.py` | bench-pace.py: frame consistency during interaction, from the kernel's per-frame pacing ring (xnu 1114/1118, |
| `bt-launchd.py` | Bluetooth jobs in the iOS root's launchd.plist (redfin, kernel 1010 + 1015, phone/bt btd + bluetool). |
| `bt-spike.sh` | bt-spike.sh: what does iOS 16.7's Bluetooth stack (bluetoothd, BlueTool, wirelessproxd, ...) expect from the |
| `crashdump.py` | crashdump.py: save, list, and inspect crash dumps when the phone drops to fastboot. |
| `ctx.py` | ctx: read the ios-redfin code in small, exact pieces (the code-side twin of `pa digest`). |
| `exp-agg.py` | exp-agg.py OUT.json EXPDIR... -> one row per (experiment, variant, scene): medians over valid rounds |
| `exp-run.py` | exp-run.py PLAN [--dry-run] [--out DIR] [--analyze-only DIR]: run a whole A/B experiment on the phone with no LLM in |
| `fatx.py` | fatx.py IMAGE SRCDIR OUTDIR [ls]: read-only FAT12/16 extractor (stdlib only). |
| `fb-shot.py` | fb-shot.py RAW PNG [STEP]: panel-buffer dump (/dev/pmem 0xa0000000, 1088x2340 BGRA, stride 4352; same layout as |
| `fbref/` | files: ccopen.feat, old-page1-widgets.feat, page1.feat, page2.feat, settings-a.feat, settings-tap.feat, settings.feat |
| `fps-parse.py` | fps-parse.py KLOG RUN [TSV [key=value ...]]: one row from the lines between 'fpsbench-start RUN' and |
| `frame-causes.py` | frame-causes.py DIR: why frames slipped (>= 2 vsyncs) during gesture animations (GPU-28). |
| `frames-export.py` | frames-export.py OUT.json LABEL=REPORT [LABEL=REPORT ...] |
| `gpu-owners.py` | Per-phase, per-process GPU busy from a klog (SWEET PHASE + SWEET GPU: 5s lines). hm-vs-turnip 2026-11-15. |
| `hfsgrow-backup.sh` | 2026-10-28: raw backup of the iOS root (first 16 GiB of userdata) from TWRP before growing it, |
| `hm-passes.py` | hm-passes.py: per-pass / per-encoder GPU breakdown from hakios-metal's HM_PERF kdebug events in a sweettrace file. |
| `hm-trace.py` | hm-trace.py: read hakios-metal's HM_TRACE dumps (ws-hm-trace) and say where the time went. |
| `install-modem-rfc.sh` | install-modem-rfc.sh: put the modem's per-board RF card (RFC) modules on the phone, so that the TFTP server in wland |
| `klog-r9.py` | Read the running kernel's log ring (r9 kernel 30ba401b only) through the file server's /dev/pmem. |
| `klog-tail.py` | klog-tail.py TOTAL_PA [BYTES]: the last BYTES (default 65536) of the running kernel's log ring to stdout, with two |
| `klog.py` | Read the running kernel's log ring through the file server's /dev/pmem. |
| `labtrace.sh` | labtrace.sh OUT MODE [SWEETTRACE FLAGS...]: one exp-run.py trace on the phone (exp-run.py copies this file to |
| `lastlog.sh` | lastlog.sh [--current] [--lines N]: the previous boot's klog from the reset-surviving copy in the alt_ramoops |
| `localbuild/` | Local builds in WSL (no Mac, no GitHub runners) |
| `logdigest.py` | logdigest.py FILE [options]: a short digest of a big log, so an agent reads ~30 lines instead of thousands. |
| `mdp-layers.py` | mdp-layers.py: the frame the display engine (MDP/DPU at 0x0ae00000) composes, from its own registers (read-only). |
| `mkimage.py` | mkimage.py NAME KERNEL_DIR [BASE] [CMDLINE_FILE]: a bootable redfin image, made locally (WSL) by repacking BASE |
| `netlog-rx.py` | netlog-rx.py [--port 6666] [--dir LOGDIR]: receive the kernel's NETLOG (xnu 1313 stall-det: every klog line as |
| `nfc-on.sh` | nfc-on.sh [FWIF] [DLVER] [APDU_SW] [WAIT]: switch the NFC persona on (test settings, reset at reboot) and restart nfcd. |
| `nfc-oslog.sh` | nfc-oslog.sh PULLED_DIR [OUT_DIR] |
| `pa` | pa: the phone agent as a direct command (WSL). Same actions, checks and logs as phone-agent.sh, without the |
| `pa-cap.py` | pa-cap.py FILE MAX: pa's output cap. Everything goes to FILE; stdout gets at most MAX lines (head + tail, lines |
| `pa-session.sh` | pa-session.sh: free-form UI session recorder (called as `pa session ...`; also runs on its own). |
| `pa-snap.sysctls` | sysctls `pa snap` reads (one per line; edit freely; missing ones show an sctl error line) |
| `pa-tidy.py` | pa-tidy.py: find what can be archived in the project folder and WSL, and (only with --apply) move it to an attic. |
| `pace-k5.py` | pace-k5.py KLOG [RUN]: xnu 1114 pacing ring (SWEET PACE: f lines from kern.sweet_pace_dump=1) per fpsbench phase. |
| `palock.py` | palock.py: deadlock-free resource-scoped POSIX locks, crash-safe barriers, and short TTL leases for WSL `pa`. |
| `pf-env.sh` | Source optional local workspace config (~/.config/ios-redfin/env) without overriding env vars. |
| `pf_env.py` | Load local workspace settings (PF, WIFI_HOST) from env or ~/.config/ios-redfin/env. |
| `phone-agent.sh` | phone-agent: lets Claude drive the phone from this WSL session through the shared project folder. |
| `phonelog.py` | phonelog: what was done to the phone, by whom, and which kernel is really running. |
| `prof/` | files: abshots-ctl.sh, abshots-diff.py, abshots.sh, drawcost.py, frame.py, ir3sweep-diff.py, ir3sweep.cpp, ir3sweep.sh, ... |
| `pstk.py` | pstk.py OUT NAME... : pstack every phone process whose path contains NAME, symbolicate with ipsw + the |
| `pwr-drain.sh` | pwr-drain.sh — PWR-03 repeatable battery drain & top-waker sampler (survives USB unplug). |
| `quickwins-launchd.py` | Optional boot-time tweaks for the iOS root: launchd.plist jobs and one SpringBoard default. |
| `rd-summary.py` | rd-summary.py: one submission's command stream (an hm HM_RD_DUMP or Turnip FD_RD_DUMP .rd / .rd.gz), summarised per |
| `redfin-fpsbench.sh` | redfin-fpsbench.sh LABEL [KLOG_PA]: fixed touch script over the kernel command server, then one row in |
| `replay-bench.py` | replay-bench.py LABEL --replay FILE [--runs N] [--trace] [--temp-max C] [--no-reset] [--hz 90] |
| `secret-scan.py` | secret-scan.py: scan repo text, staged changes, or a commit range for accidental PII, secrets, and private files. |
| `session-analyse.py` | session-analyse.py DIR [options]: slow-moment finder for a free-form UI session (pa session) or any sweettrace. |
| `spindump-sym.py` | spindump-sym.py REPORT [-o OUT] [--kernel KDIR] [--top N]: symbolicate an on-phone spindump report. |
| `state.py` | state.py: the redfin phone's desired state (state/redfin.toml, in git) against what is on the phone. |
| `sweet-cpu.py` | sweet-cpu.py TRACE.swtr [--from MS --to MS] [--procs SpringBoard,backboardd] [--top N] |
| `sweet-prof.py` | sweet-prof.py: profiles from the kernel sampler (xnu 0991, p prof) on redfin. |
| `sweet-trace-rs.py` | sweet-trace.py: read a sweettrace file (phone/tools/sweettrace.c, kdebug: sched, IPC, interrupts and 0994's |
| `sweet-trace.py` | sweet-trace.py: read a sweettrace file (phone/tools/sweettrace.c, kdebug: sched, IPC, interrupts and 0994's |
| `sweetmon/` | sweetmon: live monitor and one-button traces for redfin |
| `sweetstate.sh` | sweetstate.sh: one machine-readable dump of the phone's managed state for tools/agent/state.py. |
| `swtr-reduce.py` | swtr-reduce.py IN.swtr OUT.swtr [PROC ...]: keep only what sweet-trace.py needs for the frame chain of the given |
| `swtr_perfetto.py` | swtr_perfetto.py TRACE.swtr OUT.json [--procs NAME,...] [--from MS] [--to MS] |
| `sym-setup.sh` | 2026-10-28: symbolication kit in WSL: ipsw (blacktop) + the phone's iOS 16.7 dyld shared cache, from the IPSW dmgs. |
| `testrunner.py` | testrunner.py: Phase 3 declarative multi-agent build + overlay/train + partitioned test runner (`pa test`). |
| `tid-bringup.sh` | Touch ID bring-up for ws-tid-g/h kernels. sweetfpcd is started BEFORE biometrickitd's first catacomb load |
| `token-ledger.py` | token-ledger.py: tokens the phone agent hands back to Claude, per kernel cycle. |
| `tools-doc.py` | Make docs/tools.md from the tools' own help text, so the list of tools is never out of date. |
| `touch-replay.py` | touch-replay.py: replay a recorded touch stream on the phone, sample for sample, with its own timing (GPU-28). |
| `track.py` | track: task checkpoints and learnings, committed straight to main so every session sees them at once. |
| `train.py` | train.py: Phase 3 ephemeral multi-patch kernel train packer, coalescer, ctx ref publisher, and bounded auto-bisect. |
| `vendor/` | files: avb, mkbootimg |
| `wake-top.sh` | wake-top.sh [--kernel BUILD_DIR] [--file SAVED] [--irq] [--reset] [--secs N] |
| `xnu-tree-convert.sh` | Used once on 2026-11-18 (redfin-int d07a2b7 -> xnu-main af6d91e). Env: PRISTINE, DXB, REDFIN_MD. |

## tools/: image, device tree, install and analysis scripts

| Tool | What |
|---|---|
| `adt-mesa.py` | Add (or remove) IODeviceTree:/arm-io/mesa in an existing flat ADT (SweetMesa / Touch ID persona, opt-in). |
| `adt.py` | Apple Device Tree (ADT) tools. |
| `air2glsl.py` | air2glsl.py: a specialised AIR vertex + fragment function pair (airspec.py output) -> Vulkan GLSL. |
| `airspec.py` | airspec.py: specialise one AIR function of a metallib with Metal function constants, then optimise. |
| `build-m2v-bridge.sh` | Build the native Metal bridge (phone/metal2/bridge/NativeMetalBridge.rs: UniXNU's bridge over the metal2vulkan |
| `build-turnip-ios.sh` | Build Turnip (Mesa's Vulkan driver for Adreno) for iOS 16 arm64 with the darwin kernel backend. |
| `check-exports.py` | Reproduce xnu's check_all_exports / symbolset check offline. |
| `dis.sh` | dis.sh FILE BASEADDR: raw aarch64 code at BASEADDR, with branch and adrp targets at their real addresses |
| `docs-gen.py` | Make a device's status page out of its device.conf (the HakiOS vayu port's convention), so the status is |
| `fd` | Mesa's freedreno tools (built in the Lima VM iosroot: work/mesa/build.sh -> ~/mesa-build). |
| `fdt.py` | Read a flattened device tree (the live FDT from the phone). |
| `flame-cmd.py` | Send commands to the phone's command server (bsd/dev/sweet_usb.c, udp 192.168.7.2:5141) |
| `flame-files.py` | Files on the running phone (bsd/dev/sweet_files.c, TCP 2223 via FlameBridge 127.0.0.1:2223). |
| `hooks/` | tools/hooks |
| `l9-fence-wait.py` | L9 fence-wait cost from a sweettrace (.swtr/.red): kernel GPU_WAIT calls per thread (count, timeouts, on-CPU inside, |
| `launchd-add-job.py` | launchd-add-job.py: add (or replace) one LaunchDaemons job in a copy of the phone's launchd.plist. |
| `linux-share.sh` | Share this Linux PC's internet with the phone over the USB Ethernet link (phone 192.168.7.2, PC 192.168.7.1). |
| `lz4py.py` | Pure-Python LZ4 frame (de)compression for the shim slot of boot images (no lz4 module or binary needed). |
| `metallib.py` | metallib.py: list a .metallib's functions or extract one function's AIR bitcode. |
| `mkadt.py` | Build the minimal Apple Device Tree that the SWEET xnu needs to boot on flame. |
| `mkiosroot.sh` | Build the SWEET iOS root: one case-sensitive HFS+ image holding an iOS OS |
| `mkpayload.py` | Pack an xnu kernel Mach-O + ADT into the payload the sweet shim boots. |
| `poke/` | files: apps-smmu-dump.txt |
| `pstack-sym.py` | pstack-sym.py PSTACK.txt: symbolicate phone/tools pstack output (shared-cache frames, via ipsw + a lookup cache). |
| `redfin-backup.ps1` | Back up every Pixel 5 (redfin) partition except userdata and super, from TWRP. |
| `redfin-boot.sh` | Pack kernel + ADT + boot-args into a shim boot image and fastboot-boot it |
| `redfin-camera-nolive.sh` | Camera.app's Live Photo off by default (and kept off), or back as it was. Live Photo (Iris) keeps mediaserverd's |
| `redfin-camraw.py` | Make a picture of a raw camera frame from the kernel's capture path (bsd/dev/sweet_cam.c "poke c 20" / |
| `redfin-camsensor.py` | Read a Pixel 5 camera sensor module file (Qualcomm CamX "QTI Chromatix Header", Parameter Parser V2.0.0): |
| `redfin-camtab.py` | Make a camera sensor's register tables for the kernel (bsd/dev/sweet_cam.c, "poke c 21 N [MODE]") out of |
| `redfin-camtune.py` | Make a camera's colour tuning for the phone's camera plug-in (phone/audio/camera_isp.c, isp_load_tuning(): the |
| `redfin-install-audio.sh` | Install RedwoodAudio.driver (phone/audio, the CoreAudio HAL plug-in for the speaker and the haptics) |
| `redfin-install-hexagon-wsl.sh` | Install fastrpcd and the files the ADSP's sensors PD reads (WS-D) -- in WSL, like redfin-install-wifi-wsl.sh. |
| `redfin-install-root-wsl.sh` | Write the iOS root image to the Pixel 5's userdata partition, from WSL, through TWRP. |
| `redfin-install-wifi-wsl.sh` | Add Wi-Fi to the iOS root image in WSL (the Pixel 5 has no USB/SSH path from Windows yet, so |
| `redfin-mkroot-wsl.sh` | Build the iOS 16.7.16 (iPhone X, 20H392) root image for the Pixel 5 port in WSL (Ubuntu). |
| `redfin-pull-logs-wsl.sh` | Read files from the phone's iOS root without USB/SSH: copy only the GiBs that changed on the phone |
| `redfin-ram-base.py` | redfin-ram-base.py BASE_IMG SHIM_LZ4/patch OUT_IMG MKBOOTIMG_DIR AVB_DIR |
| `redfin-recon.ps1` | Windows version of tools/redfin-recon.sh: collect the Pixel 5 (redfin) facts the port |
| `redfin-recon.sh` | Collect the Pixel 5 (redfin) facts the port needs but the kernel source can't give: |
| `redfin-usb-wsl.sh` | USB Ethernet to the phone from WSL (Windows has no CDC-ECM driver; usbipd-win passes the device to |
| `remotezip.py` | List or extract single members of a remote zip (e.g. an IPSW) via HTTP range requests. |
| `soc-args.py` | The SM7250 (lito) addresses the redfin port hard-codes, read back from a phone's own flattened device tree, |
| `sparsediff.py` | Write an Android sparse image holding only the blocks where NEW differs from OLD. |
| `sweet-log.py` | Decode the SWEET persistent console log (kernel patch 0047). |
| `sweet-root-tweaks.py` | Apply the SWEET bring-up changes to an iOS root made by tools/mkiosroot.sh. |
| `sweetmon-client.py` | sweetmon-client.py: minimal test client for phone/tools/sweetmon (protocol: docs/redfin/sweetmon.md). |
| `unpack_bootv2.py` | Unpack an Android boot image header v0-v2 into kernel/ramdisk/second/dtb + header.txt. |
| `validate-repo.py` | Validate repository integrity, patch sequences, and script syntax. |
