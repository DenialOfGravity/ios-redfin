# KMV-05: Flag files into kernel-owned settings

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/KMV-05` (worktree `~/wt/KMV-05`) |
| Priority | tier 1 of 4 (2026-11-26 ranking) |
| Category | Userland -> kernel |
| Value / complexity | 3/5 / 2/5 |
| Estimate | 2 agent-days |
| Phone use | light |
| Owner needed | no |
| Depends on | KMV-04 (same pattern) |
| Overlaps (coordinate) | HK-01 |
| Earlier work | in main (xnu/src): patch 1680 |
| Kernel changes | commits on `task/KMV-05` in `xnu/src` (no patch numbers any more) |

## Read
- claude/redfin-status-2026-11-21-venus-baseline.md (Flags row)
- claude/redfin-status-2026-11-19-camera.md (camera-* flag files)

## Where it stands (2026-11-26; verify on the phone before relying on it)
Daemons and plug-ins read many flag files: /var/local/venus.on, venusd-hwrc, venus-rpmh-soft, vtvenc-env, camera-vid-binned, camera-tsfix, camera-awb2, camera-flashae2, camera-ife, camera-ife-still, camera-antiband, camera-noml, camera-minfps, camera-aesettle, camera-afdone, loc.on, cell.on, etc. They're invisible to `ctx sysctl`, scattered, and each reader parses its own.

## Goal
One mechanism: settings live as kern.sweet_* sysctls (or one kernel-owned key/value store readable via sysctl) with defaults in code; the plug-ins/daemons read sysctls; flag files only as an override layer during transition.

## Steps
1. Inventory every flag file and its reader (`ctx grep '/var/local/'`).
2. Pick the mechanism (simplest: sysctls with compiled defaults, settable via boot.conf).
3. Convert the camera and Venus flags first (most numerous); keep reading the old file if present (log a deprecation line).
4. Don't touch Gemini's HakiosMetal env (/var/local/hmetal/env).

## Done when
Converted readers + inventory table; camera and video still work (quick check: 1 photo, 10 s video).

## Result log

- 2026-11-27 12:37 migration: the report below moved here from agent/briefs/2026-11-26/results/KMV-05.md

### Report


- **Outcome**: done. 15 camera/Venus flag files are now `kern.sweet_cam_*` / `kern.sweet_venus_*` sysctls with compiled defaults. Readers use the sysctl first; a flag file that is present still overrides it and logs one `DEPRECATED flag ... (use sysctl ...)` line. Started by Gemini (rate-limited mid-test) and finished by Claude: two fixes added, then the test run.
- **Changes**:
  - Kernel: `wq/KMV-05` `3aafcd53` (on `wq/KMV-04` ca253bfe = default rkmv04; `ui90` ac6801fb adds no xnu change over that base, so this is the newest kernel line). Patch `1680-redfin-flag-sysctls.patch` adds `bsd/dev/sweet_flags.c`. Build `builds/xnu/wq_KMV-05-3aafcd53f6` (ISA check ok). Image `rkmv05` (base rkmv04, same cmdline). Bundle `agent/stage/wq-KMV-05.bundle`. Does NOT contain PWR-01's 1610 (separate branch).
  - Sysctls (all RW, default = old live flag value): cam_aesettle 2, cam_afdone 1, cam_antiband 50, cam_awb2 1, cam_flashae2 1, cam_ife 1, cam_ife_still 1, cam_minfps 24, cam_noml 1, cam_tsfix 1, cam_vid_binned 1, venus_hevc 1, venus_hwrc 1, venus_on 1, venus_rpmh_soft 1.
  - Userland: `wq/KMV-05-u` `7c2f8bb1` (bundle `agent/stage/wq-KMV-05-u.bundle`, build `builds/userland/wq_KMV-05-u-7c2f8bb1f8`):
    - d730cae8 (Gemini): camera_device.c, inject_media.c, venus_rails.c, venusd.c, venusd_enc.inc, vtvenc.c, vtvenus.c read the sysctls.
    - f4f60a64 (Claude): ported the audit1 fixes the installed venusd had but this line lacked: 17020eca `down("missing state")` and 264c086f venus_vmmu unmap-on-failure rollback (kept the encoder line's `vmmu_sync` after `vmmu_alloc`).
    - 7c2f8bb1 (Claude): **bug fix**: `VTVenusEncRegister` still required `/var/local/venus.on`, so without the file 0 encoders registered and VT fell back to software. One `venus_on()` helper now serves registration and CreateInstance.
  - Branch base note: KMV-05-u is on the redfin-int-audit1 line (31f33723) + c06d8b02 (= 5f8738eb camera video60 fix). It is a superset of the installed RedwoodAudio (5f8738eb), venusd (e3fd4320, after f4f60a64) and vtvenc (bc3f7e02), and adds the vtvenc injection that 5f8738eb's tree lacked.
- **Verification** (rkmv05, all 15 flag files renamed to `*.kmv05-hidden`, venusd + mediaserverd restarted):
  - `vtenc_test -R` 1080p avc1: 2 encoders registered, `com.iosonpixel.videoencoder.h264.venus` hardware yes, 90/90 frames, 7930 kbit/s @ 8000 target (same as the 11-21 baseline). hvc1: 90/90, 7979 kbit/s.
  - `kern.sweet_venus_on=0`: 0 encoders registered, Apple software encoder used. Set back to 1.
  - `venusc testclip.h264 --null`: 300/300 frames decoded, 306 fps.
  - Camera: preview through the IFE NV12 path with lens shading (camera-ife from the sysctl), ~29 fps. Photo IMG_0261.JPG 4032x3024 through the IFE still path (clocks up 510/400, down after). 10 s video IMG_0262.MOV: Venus HEVC, firmware RC (hwrc), zero-copy, 282 frames.
  - Control with the flag files restored: identical (HEVC 1504x1128, ~20 fps, 298 frames). So KMV-05 changes no behaviour.
  - Crashes: only CacheDeleteExtension (pre-existing). No panic.
- **Found, not KMV-05**: (1) Camera video now records HEVC 1504x1128 at ~19-20 fps, vs 1080p30 on 11-21: same with and without the change (for MED-01 / camera). (2) vtvenus.dylib is not loaded by anything (no loader in the tree): `vtdecode --hw require` gets -12906 with or without venus.on (MED-03). (3) `pa revert` can't restore a sysctl with no manifest value: set by hand.
- **Leftovers on the phone**: running **rkmv05** (not the default rkmv04; an auto-boot goes back to rkmv04). Temp overrides (pa put, .st-prev kept): /var/local/bin/venusd 840942b5…, /var/local/lib/vtvenc.dylib 643af4b9…, /var/local/lib/vtvenus.dylib 696ac5b6…, RedwoodAudio.driver/RedwoodAudio 14241724…, CodeResources (unchanged bytes d2e21111…). The new userland is safe on kernels without 1680 as long as the flag files stay (missing sysctl → code default, and the file overrides). All 15 flag files restored. kern.sweet_venus_on back to 1. Display asleep. WSL scratch: ~/wt-kmv05u worktree (delete with OK).
- **Promotion (coordinator)**: merge 1680 with 1610 (PWR-01) into the next default kernel; manifest: the 4 userland files from `wq_KMV-05-u-7c2f8bb1f8`, the 15 sysctls in the sysctl table. Then the 15 flag files can retire (HK-01; owner OK for deletes).
- `NEEDS GEMINI`: none. `OWNER ACTION`: none.
