# Working on ios-redfin (Pixel 5; forked from ios-flame, the Pixel 4 port)

- Read `README.md`, then `NOTES.md` (hardware facts, ABL boot image rules, test loop) and the top of
  `HANDOFF.md` ("Start here": the newest state, newest first). ios-sweet's history is in `docs/ios-sweet/`.
- Work is tracked in `tasks/` only (`tasks/README.md`): one file per task, `pa tasks`, `pa checkpoint` for milestones
  (exact results and what is still open; observations apart from guesses). `HANDOFF.md` is no longer updated.
- Kernel changes: commits in `xnu/src` on your `task/<ID>` branch (`xnu/src/REDFIN.md`); `pa build xnu <branch>`.
  `xnu/patches/` is frozen history.
- Owner's working rules: alpha build on a spare phone, so fix forward (no simulated runs, no rollback rehearsals, stability
  checks of minutes, not 30-minute soaks). Never patch iOS apps or Apple binaries around a port bug: make the kernel and
  drivers behave like Apple's hardware. Keep alternative paths alive; prefer simpler, more flexible designs. Trigger
  wake/sleep/taps yourself (`pa wake/sleep/tap/swipe/key`); ask the owner only for what needs hands (calls, tags, cables).
  Reading unknown physical addresses through /dev/pmem resets the phone: don't probe them. No automatic return to
  fastboot from the kernel (battery, thermal or anything else).
- Device bring-up uses temporary `fastboot boot` images. The boot slot holds an older iOS image the owner flashed as a
  fallback (`pa flashed` names it): flash a boot image only with the owner's explicit approval for that flash.
  Never flash ABL, XBL, TZ, modem or other firmware
  partitions, never relock the bootloader on modified software, and keep the partition backups intact.
  Confirm each destructive step with the user before running it. `RECOVERY.md` restores stock Android.
- Keep out of git: partition dumps, device trees and logs from a phone (serials, IMEI, network names),
  Apple's files (IPSW parts, the root image, shared cache, kernelcache, anything translated from Apple's
  shaders), Google and Qualcomm images and firmware, and Wi-Fi credentials (`/var/local/wlan.conf` lives on
  the phone only).

## Every phone session (since 2026-11-30)

- Start: `pa log 20` (what happened before you: actions, boots seen, owner notes), then `pa start <TASK> --agent <you>`
  (refused while someone else holds the phone; never `--force` without the owner) and `pa snap --short`. Its first line
  is the truth about the boot: `verified`, `NOT VERIFIED yet`, `MISMATCH`, `NOT REBOOTED` or `UNEXPECTED`. Do not trust
  a boot that is not `verified`; files such as `agent/last-boot.txt` and `KNOWN-GOOD.txt` are retired history.
- Set `PA_ACTOR=<TASK>/<you>` so the journal (`logs/journal.jsonl` in the workspace) names you. pa journals every action
  that changes the phone by itself; write down what it cannot see with `pa note TEXT`.
- Before working on an area: `pa learnings` / `pa learnings TOPIC`: hints from earlier sessions (not facts: check the
  evidence). Write what you had to find out with `pa learn TOPIC "..." --evidence "..."`.
- Checkpoint as you go: commit work in progress on `task/<ID>` and run `pa checkpoint <ID> "what is done, what is next"`
  at every milestone. A session can stop at any moment (tokens); the next one must be able to continue from that.
- `pa tasks` shows every task; `STALE` means doing but quiet for 2 h (its session probably died). Leave a stale task
  and its worktree alone unless the owner assigns it to you; then `pa start <ID> --resume`.
- The phone lease ends after 20 min without pa calls from the holder (`PA_ACTOR`); then anyone may `pa start`.
- End: `pa end`. The owner adds manual actions with `pa note` ("pressed power", "cellular data off").

## Tools live in this repo (since 2026-11-30)

- `pa`, `ctx`, `state`, the phone agent and sweetmon: `tools/agent/`. The MCP server: `tools/mcp/`. Change them
  here, on a task branch, like any other code. The old copies in `D:\ClaudeProjects\iOS_Pixel5\tools-claude` and
  `mcp-server` are retired: do not edit them.
- `~/ios-redfin` always stays on `main`; `~/bin/pa`, `~/bin/ctx` and the MCP server run from it. Do task work in a
  worktree: `git worktree add ~/wt/<ID> -b task/<ID> main`.
- `D:\ClaudeProjects\iOS_Pixel5` (`$P`/`PF`) holds data only: builds, logs, the state cache.

## Phone state (redfin): `state/redfin.toml` is the source of truth

- The phone's configuration lives in git: `state/redfin.toml` (files + build provenance + sha256, flag/env file
  contents, boot sysctls, expected processes, retired paths). See `state/README.md`.
- To change the phone: edit the manifest in your worktree branch, push, then the phone agent request
  `state apply --manifest git:origin/BRANCH:state/redfin.toml` (dry run first with `--dry-run`). It installs only
  what drifted, restarts only the processes named, re-dumps and verifies. It never reboots or flashes.
- Never write a file on the phone in place, least of all a Mach-O, dylib, bundle file, plist or `_CodeSignature`
  file, and also not for rollbacks: put it as `NAME.st-new` in the same directory and `mv` it over the target (a new
  vnode). Writing over a mapped binary keeps the vnode's cached code-signature blob of the OLD file, new pages fail
  the hash check ("CODE SIGNING: cs_invalid_page ... allowing (remove VALID)"), every process that loads the file
  loses CS_VALID and tccd refuses its entitled requests (the 2026-11-14 SpringBoard crash loop). `state apply` does
  this itself and fails if new cs_invalid_page lines show in the live kernel log.
- No ad-hoc `files put`, `phone cp/mv`, hand-edited flags, env or conf files on the phone. The one exception is
  `/var/local/scratch/` (ignored by `state diff`, wiped at boot).
- Experiments flip values with `state set KEY VALUE --temp` (recorded in `PF/state/temp-overrides.json`), then
  `state revert KEY` or `state promote KEY --manifest FILE` + commit.
- Every status doc starts with the output line of `state diff` or `state snapshot` (expected: `no drift`) instead
  of hand-written hashes; `KNOWN-GOOD.txt` is no longer written by hand (`state summary` / snapshots replace it).
- Never put a SIM PIN/PUK, ICCID, IMSI, IMEI, Wi-Fi password or `abp-policy.conf` content into the manifest,
  a status doc or a log in git. The dump replaces such values with `@PHONE@` on the phone.

## iOSOnAnd tracker

- This port is tracked at https://hackios.appaiproxy.com/device/pixel-5 (`DenialOfGravity/ios-redfin`, device slug
  `pixel-5`).
- Keep auth in `TRACKER_TOKEN` or `node cli.mjs login` (`~/.config/iosonand/tokens.json`), never in tracked files.
- Before recording updates, read the current state first with `node cli.mjs status-get` (and `node cli.mjs areas` if
  needed).
- When a change makes an area work or breaks it, record it in the same session with
  `node cli.mjs status-set pixel-5 <area> <state> --detail "<what the build, log or test showed>" --source "<commit or log link>"`
  (plus `--os ios --version "iOS 16.7.16"`, and `feature-add` / `gpu-set` / `fork-sync` when notable features, GPU,
  or best result change). Attach verified screenshots/clips with `--photo <file>` or `media-upload` when provided.
- Only record what the build, log, or test directly showed; unproven stays `unknown`.
