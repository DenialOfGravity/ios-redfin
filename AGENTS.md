# Working on ios-redfin (Pixel 5; forked from ios-flame, the Pixel 4 port)

- Docs (look up what your task needs; no need to read all upfront): `README.md` (layout), `docs/devices/redfin.md`
  (subsystem status), `docs/boot.md` & `docs/build-and-test.md` (boot, build, install, smoke/perf checks),
  `docs/phone-env.md` (on-device binaries, `pa` & UBWC caveats), `docs/tools.md` (generated tool index). Old logs
  and plans are in `docs/history/`: background only, never current truth.
- Work is tracked in `tasks/` only (`tasks/README.md`): one file per task, `pa tasks`, `pa newtask`, `pa checkpoint` for
  milestones (exact results and what is still open; observations apart from guesses).
- **Learnings, every task (host-only analysis and code included):** before you start, run `pa learnings --task <ID>`
  (`pa start` prints it too): the topics in the brief's `Learnings` row with their newest entries; with no row, pick the
  topics your work touches from `pa learnings` (index) and read them (`pa learnings TOPIC`, `--grep RE`). Do not read
  every file. Hints are not facts: verify the evidence. Name the entries you read (or "none relevant") in your first
  checkpoint. Whenever you uncover a non-obvious quirk, dead end or root cause, record it:
  `pa learn TOPIC "..." --evidence "..."` (or `--confirm N` / `--contradict N "why"`). A new brief fills `Learnings`.
- Docs: change a doc in the same merge as the behaviour it describes. A subsystem's status changes in
  `devices/redfin/device.conf` (then `python3 -I tools/docs-gen.py redfin`); a tool's description in its own help or
  header (then `python3 -I tools/agent/tools-doc.py`). No new status, handoff or notes files: results go in the task file.
- Kernel changes: commits in `xnu/src` on your `task/<ID>` branch (`xnu/src/REDFIN.md`); `pa build xnu <branch>`.
  `xnu/patches/` is frozen history. Switches: a `kern.sweet_*` sysctl only for risky behaviour or an A/B test, and
  it defaults on once verified, in the same merge. Everything else just is the new behaviour.
- Merging into main: the task's own agent merges `task/<ID>` into main once (1) its image booted `verified`, (2) a short
  smoke test passed (no panic or new CRASH lines for 10 min; display/touch, Wi-Fi, cellular and whatever the task
  touched still work), and (3) the owner's test passed where the task needs one (calls, headset, NFC tag). Record the
  evidence with `pa checkpoint <ID> "merged: task/<ID> (SHA) ..." --state done`. Both that and the `pre-merge-commit`
  hook run `pa merge-check <ID>`: they refuse a task whose current `xnu/src` files never booted `verified`. Pushing main
  to GitHub stays the owner's call: `pre-push` refuses agents (the owner confirms at a terminal). Never `--no-verify`.
- Owner's working rules: alpha build on a spare phone, so fix forward (no simulated runs, no rollback rehearsals, stability
  checks of minutes, not 30-minute soaks). Never patch iOS apps or Apple binaries around a port bug: make the kernel and
  drivers behave like Apple's hardware. Keep alternative paths alive; prefer simpler, more flexible designs. Trigger
  wake/sleep/taps yourself (`pa wake/sleep/tap/swipe/key`); ask the owner only for what needs hands (calls, tags, cables).
  Reading unknown physical addresses through /dev/pmem resets the phone: don't probe them. No automatic return to
  fastboot from the kernel (battery, thermal or anything else); the watchdog bite of a hung kernel is the exception.
- Risky experiments (system sleep modes, memory-map or reserved-region changes, boot-args): checkpoint first, run them
  only while you can recover the phone, and switch them back off before your turn can end. A hung kernel bites into
  fastboot in ~30 s: `pa status`, then `pa boot` the last verified image. Never leave the phone wedged for the owner.
- Device bring-up uses temporary `fastboot boot` images. The boot slot holds an older iOS image the owner flashed as a
  fallback (`pa flashed` names it; the manifest records it as `[flashed]`, the image that should run as `[boot]`): flash a boot image only with the owner's explicit approval for that flash.
  Never flash ABL, XBL, TZ, modem or other firmware
  partitions, never relock the bootloader on modified software, and keep the partition backups intact.
  Confirm each destructive step with the user before running it. Back to stock Android: `docs/boot.md`.
- Keep out of git: partition dumps, device trees and logs from a phone (serials, IMEI, network names),
  Apple's files (IPSW parts, the root image, shared cache, kernelcache, anything translated from Apple's
  shaders), Google and Qualcomm images and firmware, and Wi-Fi credentials (`/var/local/wlan.conf` lives on
  the phone only), and personal Apple ID info (emails, `altDSID`, numeric `DSID`). Run `python3 tools/agent/secret-scan.py --staged` before committing docs/tools (`pa checkpoint` and `pa learn` enforce it automatically).

## Phone sessions (when touching or inspecting the phone; skip for host-only code/docs work)

- Start: `pa start <TASK> --agent <you>` (registers a concurrent session without locking out other agents; pass
  `--exclusive` only when owner-assisted debugging genuinely needs exclusive control) and `pa snap --short` (check
  `pa log 20` if recent phone activity or owner notes matter). `pa snap --short`'s first line is the truth about the boot:
  `verified`, `NOT VERIFIED yet`, `MISMATCH`, `NOT REBOOTED` or `UNEXPECTED` (plus `[TASK@sha+...]` train constituents
  and `overlays: ...` when co-resident patches are mounted). Do not trust a boot that is not `verified`.
- Set `PA_ACTOR=<TASK>/<you>` so the journal (`logs/journal.jsonl` in the workspace) names you. pa journals every action
  that changes the phone by itself; write down what it cannot see with `pa note TEXT`.
- Log/search hygiene: prefer `pa oslog PROC SECS` over raw `oslog` (which streams unbounded) and filter verbose
  greps/logs in WSL (excluding `xnu/patches/`).
- Checkpoint as you go: commit work in progress on `task/<ID>` and run `pa checkpoint <ID> "what is done, what is next"`
  at every milestone. A session can stop at any moment (tokens); the next one must be able to continue from that.
- `pa tasks` shows every task; `STALE` means doing but quiet for 2 h (its session probably died). Leave a stale task
  and its worktree alone unless the owner assigns it to you; then `pa start <ID> --resume`.
- Concurrency & locks (`HK-05`, `tools/agent/palock.py`): commands acquire short resource-scoped POSIX locks automatically
  (Class 0 reads run in parallel; Class 1 daemon/overlay writes lock only that resource; Class 2 UI actions queue FIFO on
  `screen.lock`; Class 3 perf benches drain background activity; Class 4 reboots coalesce). Wrap multi-step UI sequences
  in `pa run --class screen --task <ID> -- '...'` so locks are never held across LLM turns; use `pa test submit` to build,
  mount/boot, and capture partitioned klog/oslog results independently alongside other agents.
- End: `pa end <TASK>` (and `pa overlay drop <TASK>` once your task is merged or paused). The owner adds manual actions
  with `pa note` ("pressed power", "cellular data off").

## Visual checks (screenshots, pixel diffs)

- Decide at the start whether the task needs to look at the screen (the brief's `Visual check` row; also any change
  to what is drawn: composition, blur, UBWC, scanout, canvas, shaders). With UBWC scanout on (`HM_UBWC_DISPLAY=1`, the
  default) `pa shot` cannot read the frame and saves a magenta hatched placeholder.
- Turn it off once, at the start of the visual work: `pa state set /var/local/hmetal/env:HM_UBWC_DISPLAY 0 --temp`,
  `pa sh '/var/local/bin/sweetctl render'` (backboardd restart; the current app UI is lost), `pa wake`. Check the first
  shot is a real frame. Take all shots in that window; a pixel A/B keeps the same setting on both sides.
- Turn it back on before your session ends, even after a failure: `pa state revert /var/local/hmetal/env:HM_UBWC_DISPLAY`,
  `sweetctl render`, `pa wake`; `pa snap --short` must no longer list it under temp_overrides.
- Never benchmark (`fpsbench`, `replay-bench`, `pa trace`) with UBWC scanout off: it changes GPU and DRAM cost.

## Tools live in this repo (since 2026-11-30)

- `pa`, `ctx`, `state`, the phone agent and sweetmon: `tools/agent/`. The MCP server: `tools/mcp/`. Change them
  here, on a task branch, like any other code. These are the only copies.
- `~/ios-redfin` always stays on `main`; `~/bin/pa`, `~/bin/ctx` and the MCP server run from it. Do task work in a
  worktree: `git worktree add ~/wt/<ID> -b task/<ID> main`.
- `$PF` / `$P` (configured via `~/.config/ios-redfin/env`) holds data only: builds, logs, the state cache.
- From Windows, run WSL commands as `wsl -e bash -lc '...'` or a script file (`wsl -e bash FILE`): plain `wsl bash -lc`
  expands `$VARS` in the wrong shell, and PowerShell here-strings add CRLF and a BOM.

## Phone state (redfin): `state/redfin.toml` is the source of truth

- The phone's configuration lives in git: `state/redfin.toml` (files + build provenance + sha256, flag/env file
  contents, boot sysctls, expected processes, retired paths). See `state/README.md`.
- While multiple tasks work concurrently, test your task's userspace changes with **composable overlays** instead of
  overwriting another agent's files via whole-manifest `state apply`: `pa overlay add <ID> --manifest ~/wt/<ID>/state/redfin.toml`
  (or `pa overlay put <ID> LOCAL REMOTE` / `pa overlay set <ID> KEY VAL`, then `pa overlay drop <ID>`). Overlays diff
  against `main`, compose KV flag files by key, reject cross-task path/key collisions (`exit 75`), and survive kernel
  train reboots (`sync-post-boot`). Use full `state apply` once merged to `main` (or when resetting the whole phone).
- Never write a file on the phone in place (especially Mach-Os, dylibs, plists, or `_CodeSignature` files, including
  rollbacks): stage as `NAME.st-new` in the same directory and `mv` over the target for a fresh vnode. Overwriting a
  mapped binary keeps the stale cached code-signature blob and triggers `cs_invalid_page` / lost `CS_VALID` (see
  `state/README.md`). `state apply` / `pa overlay` do this automatically.
- No ad-hoc `files put`, `phone cp/mv`, hand-edited flags, env or conf files on the phone. The one exception is
  `/var/local/scratch/` (ignored by `state diff`, wiped at boot).
- Experiments flip values with `state set KEY VALUE --temp` (recorded in `PF/state/temp-overrides.json`), then
  `state revert KEY` or `state promote KEY --manifest FILE` + commit.
- A task's result quotes the `state diff` or `state snapshot` line (expected: `no drift`) instead of hand-written hashes.
- Never put a SIM PIN/PUK, ICCID, IMSI, IMEI, Wi-Fi password or `abp-policy.conf` content into the manifest,
  a status doc or a log in git. The dump replaces such values with `@PHONE@` on the phone.
