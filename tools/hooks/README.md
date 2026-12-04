# tools/hooks

Git hooks for every checkout of this repo. Enable once per clone (worktrees share it):

    git config core.hooksPath tools/hooks

- `pre-push`: refuses a push that would publish private camera material (patch 1257 and the rest of
  `private/camera/kernel/`, by path and by exact file contents), Apple `launchd.plist` files or staged `state/files/`
  binaries (by path and by exact blob hash against `PF/state/files/*launchd.plist*`), or an `archive/*` ref (those
  point at the history from before the 2026-11-30 rewrite, which still contains 1257). Private camera work lives in
  `private/camera` on the owner's PC and reaches builds only as the overlay (`xnu/src/REDFIN.md`); staged phone binaries
  and `launchd.plist` copies live in `PF/state/files/`.
