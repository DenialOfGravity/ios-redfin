# Phone Shell & Agent Environment Reference

Quick reference for working on the Pixel 5 (`redfin`) without trial-and-error. Everything in the "Not currently on the phone" list reflects the current image (not a hard rule — tools can be staged temporarily when truly needed, though kept out of final builds).

## On-device binaries & replacements

| Need | Not currently on the phone | Use instead |
|---|---|---|
| Read/set sysctls | `sysctl` | `/var/local/bin/sctl <key> [val]` |
| List processes | `ps` (toybox has no `ps`/`pgrep`), `killall` | `/var/local/bin/psx`, `/var/local/bin/kill` (or `curl localhost:8765/api/now`) |
| Launch an app | `uiopen`, `sblaunch` | `/var/local/bin/openapp <bundleId>` |
| Install/uninstall IPA or `.app` | `ldid`, `launchctl` | `/var/local/bin/sweetipa`, `/var/local/bin/ipainstall`, `/var/local/bin/sweetadhocsign` |
| Change ownership / basic POSIX | `chown` in PATH, `basename` | `/var/local/bin/toybox chown ...` (note: toybox has **no** `awk`, `unzip`, `ps`, `pgrep`) |
| Inspect plists / Mach-Os / IPAs | `plutil`, `unzip`, `python3` | Pull to `$PF/scratch/` via `pa pull` and inspect on WSL with Python / `~/bin/ipsw` |
| Capture unified logs | raw `oslog` without `-t` (streams forever!) | **`pa oslog PROC SECS [--grep RE] [--debug]`** (runs `/var/local/bin/oslog -t SECS` bounded) |

## High-friction `pa` & host-boundary notes

- **Lease naming:** Always pass `--agent <name>` (`pa start <TASK> --agent <you>`) along with `PA_ACTOR=<TASK>/<you>`; omitting `--agent` registers the OS username and triggers holder-mismatch notes.
- **`pa pull REMOTE LOCAL`:** `LOCAL` must be inside `$PF` (configured via `~/.config/ios-redfin/env`, e.g. `scratch/...`), never `/tmp/...`.
- **`pa shot` and UBWC:** When `HM_UBWC_DISPLAY=1` + `sweetubwc=2` are active, `mdp-layers.py` reports `NOT READ: UBWC-compressed` and draws a hatched frame. Toggling UBWC off requires editing `/var/local/hmetal/env` and restarting `backboardd` (which resets the current app UI). Do not burn a wake+shot cycle expecting pixels on UBWC screens; use `oslog`/`pa snap` instead. *(Future improvement: host-side Adreno UBWC 3.0 decoding in `tools/agent/mdp-layers.py`, which already dumps `SRC0` data + `SRC2` metadata.)*
- **Cold boot from flashed slot (`pa flash-boot`):** USB Ethernet may stay `Persisted` in `usbipd` after a normal boot (`docs/learnings/usb.md`). Use `PA_LINK=wifi` or `pa attach`, and check `$PF/logs/phonelog-observe.log` to confirm boot verification.
- **State diffs:** `python3 tools/agent/state.py diff` groups >12 `temp` or `unexpected` items by directory to keep output compact; pass `--verbose` or `--json` when you need every path.
- **Windows -> WSL shell hygiene:** Batch multi-step SSH/git/binary checks through `@' ... '@ | wsl python3 -`, filter verbose output in WSL before returning it, and exclude `xnu/patches/` when grepping the repo.
- **Learnings & secrets:** Check `pa learnings` / `docs/learnings/INDEX.md` or `pa learnings --grep RE` before deep dives. Run `python3 tools/agent/secret-scan.py --staged` before committing docs/tools (`pa checkpoint` and `pa learn` run it automatically).
