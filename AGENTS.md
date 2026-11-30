# Working on ios-redfin (Pixel 5; forked from ios-flame, the Pixel 4 port)

- Read `README.md`, then `NOTES.md` (hardware facts, ABL boot image rules, test loop) and the top of
  `HANDOFF.md` ("Start here": the newest state, newest first). ios-sweet's history is in `docs/ios-sweet/`.
- Record each milestone in `HANDOFF.md` under "Start here", with the kernel number, the boot args, exact
  results and what is still open. Keep observations apart from guesses. A new kernel patch is one line in
  `NOTES.md` ("Flame patches") too.
- Kernel changes: edit `work/dxb/xnu` (a git repo, HEAD = baseline + applied patches), commit, and save the diff
  as the next `xnu/patches/NNNN-flame-*.patch`. `tools/build-xnu.sh` builds locally in minutes.
- Device bring-up uses temporary `fastboot boot` images. Never flash ABL, XBL, TZ, modem or other firmware
  partitions, never relock the bootloader on modified software, and keep the partition backups intact.
  Confirm each destructive step with the user before running it. `RECOVERY.md` restores stock Android.
- Keep out of git: partition dumps, device trees and logs from a phone (serials, IMEI, network names),
  Apple's files (IPSW parts, the root image, shared cache, kernelcache, anything translated from Apple's
  shaders), Google and Qualcomm images and firmware, and Wi-Fi credentials (`/var/local/wlan.conf` lives on
  the phone only).

## Tools live in this repo (since 2026-11-30)

- `pa`, `ctx`, `state`, the phone agent and sweetmon: `tools/agent/`. The MCP server: `tools/mcp/`. Change them
  here, on a task branch, like any other code. The old copies in `D:\ClaudeProjects\iOS_Pixel5\tools-claude` and
  `mcp-server` are retired: do not edit them.
- `~/ios-redfin` always stays on `main`; `~/bin/pa`, `~/bin/ctx` and the MCP server run from it. Do task work in a
  worktree: `git worktree add ~/wt/<ID> -b task/<ID> main`.
- `D:\ClaudeProjects\iOS_Pixel5` (`$P`/`PF`) holds data only: builds, logs, the state cache, briefs.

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
