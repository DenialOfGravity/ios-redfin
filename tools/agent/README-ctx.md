# ctx: read the code in small, exact pieces (2026-11-26)

`ctx` (`~/bin/ctx` -> `tools/agent/ctx.py`, pure Python + git; no ctags/ripgrep needed) answers code questions in a few
lines instead of whole-file reads. It reads git refs of `~/ios-redfin` directly (no checkout), so it shows the code
that was really built and installed.

Refs: `run` = the commit of the default boot image's kernel (agent/cycle-base.txt -> image README -> builds/xnu/...-sha10;
the whole repo at that commit, xnu/patches included); `hm` = the commit of the installed HakiosMetal bundle (from the
phone-state manifest named in state/manifest-ref.txt); `xnu` = origin/xnu-main (Apple's tree with patches as commits;
lags: patches after 1266 are only in xnu/patches); `int` = origin/redfin-int; any branch/sha; `--dir PATH` for a folder.
Default: run + hm + xnu. Files under phone/hmetal are read from `hm` first.

| Command | Gives |
|---|---|
| `ctx running [RE]` | which commit every installed component was built from (kernel, Metal, each daemon) |
| `ctx map [PATH] [--depth N]` | folders with file counts + their README's first line |
| `ctx outline FILE` | functions/types/methods/headings with line numbers; for a .patch: files, hunk functions, added functions |
| `ctx find SYM` | definitions (C/C++/ObjC/Python/shell, macros, structs, sysctls); real source first, then patches newest first |
| `ctx refs SYM` / `ctx grep RE [-i]` | hits per file (top 15) + first 12 hits; `--path GLOB` to narrow |
| `ctx show FILE[:A-B|:SYM]` | a range or a whole function (brace/indent matched), max 150 lines |
| `ctx sysctl [RE]` | the kern.sweet_* registry: default, description, where (303 today; cached per commit set) |
| `ctx patches [RE]`, `ctx patch N` | the kernel patch list; one patch's description, files with +/- and functions |
| `ctx notes [TOPIC] [--file F]` | headings of docs/boot.md, docs/build-and-test.md and the old docs/history/NOTES.md and HANDOFF.md, or only the matching sections |
| `ctx fetch` | git fetch origin |

Output over CTX_MAX (200) lines is cut with the full text in logs/ctx-out/; CTX_FULL=1 turns that off.
Typical flow: `ctx find X` -> `ctx show FILE:X` (one function) instead of opening the file; `ctx outline FILE` before
reading any big file; `ctx sysctl RE` before grepping for a switch.
