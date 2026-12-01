# Legacy tools (the older ports: ios-sweet, Pixel 4 "flame", Pixel 4a "sunfish")

Scripts from the earlier ports, kept for reference. They are not used for the Pixel 5 (redfin) and are not maintained:
many expect the macOS host of those days (FlameBridge in `flamebridge/`, `build-xnu.sh`, `camsnap`, `watch-boot.sh`,
`mac-share.sh`), the ios-sweet phone (`sweet-*`, `qemu-sweet.py`, `mkinit.py`), the Pixel 4's A640 and SweetMetal v1
pipeline templates (`pm4.py`, `mtl*.py`, `rdtemplate.py`), or the sunfish constants. Moved here 2026-12-01.

Two flame-named tools are still current and stay in `tools/`: `flame-files.py` (the phone's file server) and
`flame-cmd.py` (the phone's command server). `pa` uses both.

Current tools: `docs/tools.md`.
