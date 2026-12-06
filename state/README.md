# state/: the phone's configuration, owned by git

`state/redfin.toml` says what the Pixel 5 must hold: the boot image/kernel/cmdline, every installed file and bundle
(with its sha256 and the build it came from), every flag/env file with its content, the boot sysctls, the
processes that must be up, and the paths that must be gone (`retired`). `tools/agent/state.py` compares it with the
phone and fixes the difference. The phone is not the source of truth any more; this file is.

## Use (phone agent requests; or `python3 tools/agent/state.py ...` in WSL, which goes through the agent's inbox)

| request | what it does |
| --- | --- |
| `state diff` | one dump of the phone (`phone/tools/sweetstate.sh` over ssh) against the manifest. Last line `state diff: no drift (...)` or `state diff: DRIFT n item(s): ...`. `retired` and `temp` lines are information, not drift |
| `state apply --dry-run` / `state apply` | installs exactly the drifted files/bundles/flags from their `source`, sets drifted sysctls, restarts only the processes those entries name, re-dumps and verifies. Never reboots, never flashes, refuses paths outside `[managed].roots` and anything under `[managed].firmware`. Overwritten files of unknown provenance are first copied to `PF/state/attic/` |
| `state apply --retire` | also moves the retired paths that are still there into `/var/local/scratch/retired-DATE/` (ask the user first: on 2026-11-14 that was 622 paths, about 1.2 GB of old copies) |
| `state apply --only-new` | only paths that do not exist yet; nothing overwritten, nothing restarted |
| `state set KEY VALUE --temp` | an experiment: `kern.sweet_x 3` (sctl now) or `/var/local/cell.on:p2keep 3` (rewrites that token/line, restart the reader yourself). Recorded in `PF/state/temp-overrides.json`; `diff` lists it as `temp`, and as `temp-lost` after a reboot |
| `state revert KEY` / `state revert all` | back to the manifest value |
| `state promote KEY --manifest ~/wt/BR/state/redfin.toml` | writes the temp value into a manifest file; commit it on the task branch |
| `state snapshot [LABEL]` | dated dump + diff + summary in `PF/state/snapshots/`; prints the line for the status doc |
| `state summary` | the manifest in a few lines (what KNOWN-GOOD.txt used to say) |
| `state adopt --out FILE` | writes the phone's current state as a manifest (bootstrap or a deliberate re-baseline); unknown provenance shows as `source = "unknown"` |
| `pa overlay add <TASK> [--manifest F]` | (`HK-05`) mounts only `<TASK>`'s delta vs `main` (`PF/state/overlays/<TASK>.json`), composing KV flag files by key, rendering `/var/local/sweet-sysctl.conf`, rejecting cross-task collisions (`exit 75`), and verifying touched paths in ~2 s |
| `pa overlay put/set/drop/suspend/resume/status/promote` | quick task-scoped file/key overlays, clean single-task rollback (`drop <TASK>`), temporary stash for `--isolated` runs (`suspend`/`resume`), and manifest promotion |

Which manifest: `state/redfin.toml` on the local `main` (`git:main:state/redfin.toml`, automatically composed with active `PF/state/overlays/*.json` during `state diff` unless `--against-main` is passed), or `--manifest PATH|git:REF:PATH`
on the command line: a task tests its own with `git:task/<ID>:state/redfin.toml` (committed) or
`~/wt/<ID>/state/redfin.toml` (the working file). Nothing goes through GitHub; it merges into main with the task.

## Manifest sections

- `[boot]` the baseline: the image the phone should be running (it may be a RAM `fastboot boot` image). image, base,
  kernel_dir/branch/sha, `kernel_uuid` (= `kern.uuid` on the phone; `diff` checks it and `kern.bootargs`),
  cmdline_file. Not applied: booting is `cycle`/`boot`.
- `[flashed]` the boot slot: what a power press or a reset boots. Same keys + `flashed` (date). Changes only when the
  owner flashes; record it with `pa flashed NAME --manifest ~/wt/ID/state/redfin.toml`, commit, merge (`pa flashed`
  alone shows the live record in `PF/state/flashed-boot.json` and whether main's manifest agrees). `diff` reports a
  `[flashed]` older than `[boot]` as information (`flashed`), not drift, and names the fallback when the phone runs
  it instead of the baseline (after a reset).
- `[managed]` `roots` (what state.py may write), `ignore` (never listed: scratch, tmp, caches, live logs dirs,
  modem EFS), `volatile` (listed but never compared: logs, status files), `stock` (Apple's own), `firmware`
  (read-only for apply), `secret` (hash only, content never leaves the phone), `nohash` (dump speed).
- `[sysctl]` NAME = value: the boot set. state.py writes `/var/local/sweet-sysctl.conf` from it. Today the phone
  applies it with `/var/local/bin/sweet-sysctl.sh`, started by a hook line in `sensd-probe.sh` (launchd job
  `org.iosonpixel.sensdprobe`): no order against CommCenter/mediaserverd. Next boot window (held entries):
  `phone/boot/sweet-early.sh` in its own launchd job `org.iosonpixel.sweetearly` (RunAtLoad, root, Nice -20; already
  installed at `/var/local/bin/sweet-early.sh`, waiting for the launchd.plist made by `tools/launchd-add-job.py`)
  applies it first thing, writes one console/kernel-log line per value plus whether CommCenter/mediaserverd were
  already running, and empties `/var/local/scratch`. Sources: `phone/boot/`.
- `[sysctl_expect]` running values that are checked but not written to the conf (defaults, boot-arg results).
- `[[process]]` name (+ `restart` command; default `psx -k NAME`, launchd restarts the job).
- `[[file]]`, `[[bundle]]` path, `source` (PF-relative: `builds/<target>/<ref>-<sha10>/...`, `agent/stage/...`,
  `r23-user/...`; or `stock`, `moved-aside`, `firmware-copy`, `unknown`), `sha256` / `files`, `mode`, `owner`,
  `restart`, plus `target`/`ref`/`sha` when the source is a build folder.
- `[[link]]`, `[[flag]]` (content; `redacted = n` when PIN-like values were replaced by `@PHONE@` on the phone (0/1 switches such as cell.on `pin=1` are kept):
  apply fills them back in on the phone, the PC never sees them; `secret = true` = sha256 only).
- `[[retired]]` path + reason.

## Rules

- Files are never written in place on the phone: every install (binaries, plists, `_CodeSignature`, flags,
  rollbacks, attic restores) goes to `NAME.st-new` in the target's directory and is `mv`ed over the target, so the
  kernel sees a new vnode. An in-place write over a mapped Mach-O keeps the old code-signature blob, pages fail
  ("cs_invalid_page ... remove VALID"), processes lose CS_VALID and tccd refuses them (2026-11-14 SpringBoard loop).
  After installing, `apply` reads the agent's live kernel log (`PF/logs/live-*.txt`) and fails on any new
  `cs_invalid_page` line. Hand installs follow the same rule.
- `hold = "reason"` on an entry: the target state is recorded but not applied (shown as `held` by `diff`) until a
  window allows it; `apply --include-held` applies it. `apply --only-new` writes only paths that do not exist yet and
  restarts nothing (the safe mode while someone else is testing on the phone).
- Status: a task's result (`pa checkpoint`, tasks/README.md) quotes the `state diff` / `state snapshot` line.

- Change the phone by changing this file (in a worktree branch), pushing, and `state apply`. No hand `files put`,
  no hand-edited flags or conf files, except under `/var/local/scratch/` (ignored by diff; emptied at boot by sweet-early.sh).
- Experiments: `state set ... --temp`, then `revert` or `promote`.
- Status docs start with the `state diff` (or `state snapshot`) line instead of hand-written hashes.
- Never in this file: SIM PIN/PUK, ICCID, IMSI, IMEI, Wi-Fi passwords, abp-policy.conf content. The dump redacts
  them on the phone; `secret` files are pinned by hash only.
