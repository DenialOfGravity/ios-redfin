# xnu/src: the redfin kernel source

This folder is the one source of the Pixel 5 port's kernel: Apple's XNU (xnu-8796.141.3, macOS 13.5, APSL 2.0) with
every port change as a normal git commit. Edit files here, on your task branch, and commit like any other code.

- History: the first commits replay `xnu/patches/` as it was on 2026-11-30 (INT-01), one commit per patch file, with
  the author and date of the commit that added that patch. `xnu/patches/` is frozen history from then on: never add
  or edit a .patch file again.
- Build: `pa build xnu <branch>` builds this folder of that branch (tools/agent/localbuild/xnu.sh, tree mode).
- Private overlay: a few camera patches derived from the owner's vendor binaries are not in git. On the owner's PC
  the build applies `private/camera/kernel/series/*.patch` on top of this tree; elsewhere the public kernel is built.
  Each build's BUILD.txt (and each image's README) says which (`private overlay ... | none`).
- Switches: add a `kern.sweet_*` sysctl only for risky behaviour or an A/B test, and default it on once verified.
- Find code with `ctx find SYM`, `ctx show FILE:SYM`, `ctx sysctl RE` instead of reading whole files.
