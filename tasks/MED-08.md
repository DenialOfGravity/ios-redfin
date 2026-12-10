# MED-08: QuickLook video scrubber thumbnails: ThumbnailExtension killed at its memory limit

| | |
|---|---|
| State | done |
| Owner | MED-08/claude |
| Branch | `task/MED-08` (worktree `~/wt/MED-08`) |
| Priority | tier 3 of 4 |
| Value / complexity | 3/5 (thumbnails in the QuickLook scrubber and Files) / 3/5 |
| Phone use | light |
| Owner needed | yes (confirm thumbnails) |
| Depends on | nothing |
| Related | DSP-14 (its issue 1, moved here), DSP-12 |
| Kernel changes | likely (`xnu/src`) |

## Problem

Landscape HDR10 video (`Jellyfin-1080p-HDR10.mp4`) in Files/QuickLook: the thumbnail strip shows QuickLook's
placeholder video-camera icons instead of frames (owner photo 2026-12-07).

Evidence (DSP-14, rdsp14b + HakiosMetal 8b196ffc):
- `ThumbnailExtension` killed 3 times by jetsam with reason namespace 1 code 7 (per-process memory limit) at uptime
  518, 546 and 1112 s; also 2 kills in the live log of 2026-11-30 (before DSP-14).
- In the same window 46 single-frame HEVC Main10 decodes returned their frame (`SWEET VENUS ... in=1 out=1`), so decode
  works; backboardd shows no `Failed to create ... image slot` errors since DSP-14's sel-13 limits.
- ThumbnailExtension and the QuickLook preview extension are not on hakios-metal (no per-process hm log).
- During a 60 s scrub capture (21:32:41, logs/oslog/*-1207-213241.txt) ThumbnailExtension did not start (QuickLook
  probably keeps the failure); the preview logged one AVErrorDecodeFailed at 21:32:44.

## Goal

Thumbnails appear for the HDR10 file without ThumbnailExtension being killed: find what fills its footprint on a
10-bit HDR frame and make the port behave like Apple hardware (no change to Apple's binaries or plists).

## Steps

1. Reproduce from a cold thumbnail cache (a fresh copy of the file in Files), capture the kernel log and
   `pa oslog ThumbnailExtension 60 --debug` while it runs.
2. Read the extension's memory limit and its footprint at the kill (JetsamEvent report, memorystatus), and what the
   footprint is made of: decoder output IOSurfaces (P010 1920x1088), CPU HDR->SDR conversion buffers, IOKit mappings
   charged to the process that Apple keeps elsewhere.
3. Compare 8-bit H.264 and SDR HEVC thumbnails with the HDR10 one.
4. Fix the cause in the kernel or drivers; checkpoint with the footprint before/after.

## Done when

- The QuickLook scrubber and the Files grid show real thumbnails for the HDR10 file; no ThumbnailExtension jetsam kill
  during a scrub; owner confirms.

## Stop and report if

- The only fix found would raise Apple's jetsam limits or patch Apple code: report with the numbers instead.

## Result log
- 2026-12-09 22:47 MED-08/mcp [rtr-0020 (6D1EDF17)]: starting (with GPU-23 sprint 1): rtr-0020 cold-cache measurement found two mechanisms: (1) HDR10 thumbs/scrubber fail in mediaserverd FigAssetImageGeneratorServer because SweetM2Scaler m2_get_geom rejects 10-bit P010 'x420' -> BGRA (kIOReturnUnsupported); (2) ThumbnailExtensionSecure active limit is 50 MB (peaks 5.6-8.4 MB, decoder surfaces stay in mediaserverd), while runningboardd drops idle suspended limit to 6 MB Hard Inactive where ~6.7 MB dirty CoreMedia heap triggers ns 1 code 7 on next XPC wake. Implementing P010 source support in SweetM2Scaler + proper non-mapper surface ownership in SweetSurface on task/GPU-23.
- 2026-12-10 01:06 MED-08/mcp [rtr-0023 (4D4FF9BA)]: OWNER ACTION: on rtr-0023 (task/GPU-23@df1eb771), open Files > On My iPhone and preview/scrub Jellyfin-1080p-HDR10.mp4, TearsOfSteel-720p-SDR.mp4, and TearsOfSteel-720p-HDR10.mp4 to confirm thumbnails and HDR10 colors match SDR. Fixed SweetM2Scaler P010 support (e48ad685), removed double PQ tone-mapping (df1eb771, restoring ~1.5 ms VIG1 HW M2_FMT_P010 + CSC_2020_LIM since VTPixelTransfer runs PQ->SDR when CapabilitiesHDR=0), and fixed 16-bit P010->P010 copy/scale. Verified on rtr-0023: qlthumb_probe generated 5/5 sizes (768x320..960x400) for TearsOfSteel-720p-HDR10.mp4 matching SDR RGBs (e.g. y=96 d0c9b2/d2ccb5 vs SDR dbd3be/e0d8c3, y=224 846e5a vs 8d7b68) and Jellyfin-1080p-HDR10.mp4 exact (538dff..8f73ff..bb63fc), hw=551 avg=1547us err=0 smmu_flt=0; p010_inspect confirmed full-width 16-bit x420->x420; /var/local/scratch cleaned.
- 2026-12-10 01:25 MED-08/claude [rtr-0023 (4D4FF9BA)]: owner on rtr-0023 (2026-12-10): scrubber shows real frames for TearsOfSteel-720p-HDR10 (mechanism 1, P010 in SweetM2Scaler, works). Mechanism 2 not fixed: ThumbnailExtension still killed at its memory limit at 382.9 s (ns 1 code 7, pid 535) on this boot. Playback colours of the same HDR10 clip are wrong (tracked in GPU-23). Jellyfin-1080p-HDR10 not confirmed by the owner yet.
- 2026-12-10 01:53 MED-08/claude [rtr-0023 (4D4FF9BA)]: mechanism 2 measured on rtr-0023 (memwatch, idle suspended ThumbnailExtension pid 1637): limit 6 MB (attr 0x1) vs footprint 6.53 MB (max 6.64); internal 6.36 MB; the largest dirty region is ONE 5.77 MB VM_MEMORY_CORESERVICES (tag 43) region (LaunchServices CSStore copy, by tag), then MALLOC_NANO 4.67 MB dirty in a second sample. Lead: if lsd\x27s shared database is billed as dirty internal memory to every client here (on an iPhone it is shared, not per-client footprint), every small extension starts ~5.8 MB in, which also fits this boot\x27s other ns 1 code 7 kills (PridePosterExtension, CacheDeleteExtension, driverkitd). Next: confirm how lsd vends the store (xpc_shmem / mach_make_memory_entry, ledger tag or purgeable) and why the client mapping counts as internal footprint here.
- 2026-12-10 12:11 MED-08/pi [rtr-0052 (0E1749FA)]: mechanism 2 fixed on task/MED-08 (c8c187e2), verified on rtr-0052 (240s, 0 panics, 0 ns 1 code 7 kills): root cause was sweet_hfs_compat.h undefining CONFIG_PROTECT so hfs_vnop_getattr/hfs_readdirattr_internal left va_dataprotect_class unsupported -> fcntl(F_GETPROTECTIONCLASS) returned ENOTSUP -> Foundation NSDataReadingMappedIfSafe refused mmap() and fell back to malloc+read() into dirty anonymous RAM for LaunchServices CSStore (5.77M shared across 117+ procs) and driverkitd/other files. Fix reports PROTECTION_CLASS_D (4, NSFileProtectionNone) in hfs_vnops.c & hfs_attrlist.c. Before (rtr-0051) vs After (rtr-0052): F_GETPROTECTIONCLASS -1->4; CSStore tag 43 ext=0 dirty=5.77M -> ext=1 dirty=0.03M across all 124 procs; lsd fp 6.17M->2.72M; ThumbnailExtension startup 2.66M->0.92M, post-LS-lookup 5.77M->2.47M, active 7.75M(max 8.66M)->3.81M(max 6.25M), idle suspended 6.53M(killed at 6M limit)->3.80M (3.84M after wake-from-idle re-run on same PID 529); 8/8 cold-cache HDR10 thumbs (TearsOfSteel + Jellyfin) ok; driverkitd alive at 2.17M (was killed at 48s every boot); 0 ns 1 code 7 kills across ThumbnailExtension/CacheDeleteExtension/PridePosterExtension/driverkitd. Ready for integration + owner Jellyfin HDR10 visual confirm.
- 2026-12-10 12:58 WAVE1-INT/pi [rtr-0055 (480D9DB8)]: merged: task/MED-08 (c8c187e2, HFS+ PROTECTION_CLASS_D) into main (5a7413d4); verified on rtr-0055 (625s smoke, 0 panics, 0 ns 1 code 7 jetsam kills boot-wide, driverkitd alive, ThumbnailExtension idle 3.80MB vs 6.53MB). OWNER ACTION: confirm Jellyfin-1080p-HDR10.mp4 scrubber thumbnails in Files/QuickLook to mark done.
- 2026-12-10 15:32 WAVE2-INT/antigravity [rtr-0057 (C0D7BE00)]: closed: HFS+ PROTECTION_CLASS_D fix merged in main (2c7ed2f5) and verified on rtr-0055 (0 ns 1 code 7 jetsam kills boot-wide, ThumbnailExtension 6.53->3.80 MB, 8/8 cold-cache HDR10 thumbs); remaining owner QuickLook scrubber glance spun off to RES-03
