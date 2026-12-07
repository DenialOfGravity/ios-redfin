# Learnings: iosurface

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn iosurface --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-07 19:46 · DSP-14/owner · rdsp13a (1BD0A572) · observed
IOSurfaceRootUserClient selector 13 (kSweetSurfaceLimits, 0x18 B) carries max bytesPerRow at +0x8, max width at +0xc, max height at +0x10, and u16 max bytesPerElement at +0x14; leaving them 0 makes IOSurfaceGetPropertyMaximum return 0 and fails CARenderServer image slots >2048 px (e.g. landscape QuickLook 2172x96 scrubber strip) with KERN_FAILURE 0x5
Evidence: IOSurface.framework 0x1a3984e90/0x1a3983eb8 & QuartzCore 0x18836b470/0x188351148 disassembly; fixed in f1942617
