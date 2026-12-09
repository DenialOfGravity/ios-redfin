# Learnings: iosurface

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn iosurface --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-07 19:46 · DSP-14/owner · rdsp13a (1BD0A572) · observed
IOSurfaceRootUserClient selector 13 (kSweetSurfaceLimits, 0x18 B) carries max bytesPerRow at +0x8, max width at +0xc, max height at +0x10, and u16 max bytesPerElement at +0x14; leaving them 0 makes IOSurfaceGetPropertyMaximum return 0 and fails CARenderServer image slots >2048 px (e.g. landscape QuickLook 2172x96 scrubber strip) with KERN_FAILURE 0x5
Evidence: IOSurface.framework 0x1a3984e90/0x1a3983eb8 & QuartzCore 0x18836b470/0x188351148 disassembly; fixed in f1942617
- CONTRADICTED 2026-12-07 20:49 by DSP-14/claude on rdsp14a (F101F256): +0x14 is not max bytesPerElement: it is the detach-mode byte; 16 there crashed backboardd with SIGBUS on rdsp14a (see L2)

### L2 · 2026-12-07 20:49 · DSP-14/claude · rdsp14a (F101F256) · observed
kSweetSurfaceLimits (sel 13, 0x18 B) = IOSurface's _ioSurfaceLimits: IOSurfaceClientGetPropertyMaximum reads only +0x8 (BytesPerRow/PlaneBytesPerRow), +0xc (Width/PlaneWidth), +0x10 (Height/PlaneHeight); the BYTE at +0x14 is not a max bytesPerElement but the detach-mode switch: nonzero makes IOSurfaceClientInitDetachModeCode store into the surface shared state (client+0x78 +0x20), which SweetSurface maps kIOMapReadOnly -> SIGBUS in backboardd (update_image_sample). Keep +0x14 = 0.
Evidence: rdsp14a (xnu ff1d2da449, +0x14=16): backboardd 461/582/600 sig 10 pc IOSurfaceClientInitDetachModeCode+52 (str x8,[x19,#0x20]) map prot 1/1 tag 21, bt update_image_sample <- CAShmemImageQueueCopyImageInfo <- Updater::prepare_layer0; selector-13 unpacker 0x1a3983eb8 fills _ioSurfaceLimits @0x1e1ddd1cc, detach-mode code tests ldrb 0x1e1ddd1e0; GetPropertyMaximum 0x1a3984e90 loads 0x1d4/0x1d8/0x1dc only (key cfstrings IOSurfaceBytesPerRow/Width/Height)

### L3 · 2026-12-09 19:46 · scan/claude · rtr-0014 (CD376B41) · observed
IOSurface.framework (16.7) lets go of a surface in two traps: _IOSurfaceClientRelease drops its own count under __iosCacheMutex, at zero removes the id from __iosCacheDict and calls trap 4 (detach) with the mutex held, unlocks, releases the client object, then calls trap 5 (release). A lookup of the same id from another thread can land between them; SweetSurface mapping both traps to trapRelease lets trap 5 drop that fresh mapping (GPU-22).
Evidence: ipsw dyld disass of _IOSurfaceClientRelease @0x1a39827bc in apple-ref/16.7 dsc: IOConnectTrap1(conn,4,id) before pthread_mutex_unlock(__iosCacheMutex), IOConnectTrap1(conn,5,id) after; SweetSurface.cpp:2582-2583; hakios MiniIOSurface.cpp kSurfaceTrapDetach=4

### L4 · 2026-12-09 19:58 · scan/claude · rtr-0014 (CD376B41) · observed
IOSurface.framework 16.7 selector map: 0 create, 4 lookup, 5 SetYCbCrMatrix, 6/7 WrapClientImage/Memory, 9/10/11 set/copy/remove value, 12 BindAccel, 13 limits, 17/18 surface notify, 19 log, 20 SetPurgeable, 21 SetOwnership, 22 SetTiled, 24 SetTimestamp, 25 GetTileFormat, 26 CopyDataValueBytes, 27 SetBulkAttachments, 31 SetCompressedTileDataRegionMemoryUsedOfPlane, 32 GetGraphicsCommPageAddress, 33 SetIndexedTimestamp, 34/35 mach port lookup/create, 36-38+45 accelerator custom filter, 39-42 shared event notify/add/remove listener/signal, 43 detach mode, 44 SetOwnershipIdentity, 50-52 data properties. Traps: 0/1 use count, 2/3 lock/unlock, 4 release (detach), 5 release + undo of a failed create/lookup. SweetSurface ignores 5, 20, 21, 32, 40, 41, 43, 46, 47 (GPU-23).
Evidence: ipsw dyld disass of IOSurface in apple-ref/16.7 dsc: mov w1,#N before IOConnectCallMethod/IOConnectTrap1 per function; callers from SWEET SURF sel/trap log lines in logs/mon klogs 2026-12-09
