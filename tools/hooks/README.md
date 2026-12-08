# tools/hooks

Git hooks for every checkout of this repo. Enable once per clone (worktrees share it):

    git config core.hooksPath tools/hooks

- `pre-push`: refuses a push that would publish:
  1. `archive/*` tags, `refs/archive/*`, or `priv*` / `scratch/*` branches,
  2. private camera material (`xnu/patches/1257-*`, `sweet_cam_ife.h`, `sweet_icp_ipe.h`, `private/camera/`, and exact blobs under `$PF/private/camera/{kernel,tools,regs}/`),
  3. private FairPlay / AppleID / SweetStore / installd material (`SweetFairPlay*`, `redfin-extract-fairplay.py`, `phone/{appleid,sweetstore,installd}/`, `sweetfpdecrypt.c`, `sweetadhocsign.m`, `sweetipa.m`, `ipainstall*`, `tasks/STR-*.md`, and exact blobs under `$PF/private/store/`),
  4. Apple `launchd.plist` files or staged `state/files/` binaries (by path and exact blob hash against `$PF/state/files/*launchd.plist*`),
  5. secrets or PII detected by `tools/agent/secret-scan.py --range` across the commits being pushed.

Private camera work lives in `$PF/private/camera` and private store/FairPlay work lives in `$PF/private/store`; staged phone binaries and `launchd.plist` copies live in `$PF/state/files/`. Configure `$PF` via environment or `~/.config/ios-redfin/env`.
