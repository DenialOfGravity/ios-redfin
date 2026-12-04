# KMV-01: Move venusd into a kernel video driver

| | |
|---|---|
| State | done |
| Owner | antigravity |
| Branch | `task/KMV-01` (worktree `~/wt/KMV-01`) |
| Priority | tier 2 of 4 (2026-11-26 ranking) |
| Category | Userland -> kernel |
| Value / complexity | 4/5 / 4/5 |
| Estimate | 5-7 agent-days |
| Phone use | heavy |
| Owner needed | no |
| Depends on | nothing |
| Overlaps (coordinate) | MED-01, MED-03 |
| Kernel changes | commits on `task/KMV-01` in `xnu/src` |

## Read
- claude/redfin-status-2026-11-21-venus-baseline.md
- PF/logs/research/venus-robust-2026-11-20.md and venus-hw-video-2026-11-20.md (on disk; targeted)

## Where it stands (2026-11-26; verify on the phone before relying on it)
venusd (userland, launchd job org.iosonpixel.venusd) owns the Venus firmware: loads it once per boot, runs HFI sessions, power collapse, watchdog; the VideoToolbox plug-ins (vtvenc.dylib in mediaserverd, vtvenus.dylib for decode) talk to it over a socket. Must not be SIGKILLed while it holds Venus. On a real iPhone the codec engines are kernel drivers (AppleAVE2 / AppleAVD) with an IOUserClient, and the VT plug-ins talk to the kernel directly.

## Goal
A kernel Venus driver (IOKit service + user client) owns firmware, HFI queues, sessions, power and recovery; the VT plug-ins open the user client instead of the socket; venusd retired (exits early under a sysctl, like sensd/wland).

## Steps
1. Map venusd's responsibilities (ctx outline on venusd sources at its `ctx running` ref): firmware load, HFI cmd/msg queues, session table, buffer registration with /dev/vmmu, power collapse timer, error recovery.
2. Design the user-client API close to what the plug-ins already send (keep the plug-ins' change small). Write it in the result before coding.
3. Move in stages behind kern.sweet_venus_kernel (risky); default it on once verified: firmware + sys init, then encode sessions, then decode, then power collapse.
4. Check: vtenc_test 1080p H.264 90/90 frames at bitrate, Camera 1080p30 recording, decode test clip, power collapse 1.5 s after last session.

## Done when
All checks pass with venusd absent; kill-safety problem gone (a crashing client can't wedge the hardware).

## Result log
### 2026-12-04: Architecture & User-Client ABI Design (offline implementation)

#### Responsibilities moved from `venusd` into XNU
1. **Hardware power & clocks (`xnu/src/bsd/dev/sweet_venus.c`)**:
   - Direct MMIO mappings (`ml_io_map_unmappable`) for GCC (`0x00100000`), VIDEO_CC (`0x0ab00000`), Venus core (`0x0aa00000`), SMMU (`0x15000000`), efuse (`0x00786000`), TBU (`0x15182000`), cmd-db (`0x80860000`), PIL carve-out (`0x86a00000` + 5 MB), HFI queue block (`0xa2600000` + 4 MB), and CVP secure persist slot (`0xac900000` + 1 MB).
   - Preserves all hardware safety invariants: `vcc_gate` / `core_gate` (3 reads, 1 ms apart), `tbu_ok`, `ahb_hwctl_clear`/`restore`, raise-only `cx.lvl` voting (never ARC 0), `mnoc_sf_0_tbu` hlos1 vote (`0x17d054`), BCM client-4 (`venus`) voting via `sweet_rpmh_vote`, Lucid PLL0 (`240/338/365 MHz` + efuse check), `video_cc_xo`, GDSCs `mvsc`/`mvs0`/`mvs1` (CVP), and strict **LEFT POWERED** fault latch if PAS shutdown fails.
   - Replaces `setjmp`/`longjmp` STOP unwind with explicit error propagation (`-EIO`), SFR dump, and `hw_down()` recovery (never panics).
2. **Firmware loading & SMMU**:
   - Reads `/vendor/firmware/venus.mdt` + `venus.bNN` (fallback `/var/local/fw/venus/`) via VFS (`vnode_open`/`vn_rdwr`) and authenticates via `sweet_smc` PAS (`supported`/`init_image`/`mem_setup`/`auth_and_reset`/`shutdown` + `SCM_MP_VIDEO_VAR` + `SCM_VIDEO_SET_STATE`).
   - Sets up the SMMU window bank (`0x1380/0x13a0/0x13c0/0x13e0/0x1360`, L1/L2 at `0xa29fe000`) and attaches `sweet_vmmu` directly in-kernel (`sweet_vmmu_k_attach`), plus the secure non-pixel bank (`0x1304/0xe0`) + `hyp_assign` (`VMID_HLOS <-> VMID_CP_NP`) for encoder firmware RC persist buffers.
3. **HFI engine, sessions, zero-copy `SweetSurface`, power collapse & watchdog**:
   - Dedicated kernel worker thread (`sweet_venus_worker`) owns all Venus hardware access, HFI `cmdq`/`msgq`/`dbgq`, `tx_req` doorbell (once per drain pass), `A2HWD` watchdog checks, `SESSION_ABORT` fallback on close-step timeouts, H.264 & HEVC 8-bit Main decode (with `SEQUENCE_CHANGED` reconfig + `VD_CREDIT`/`VD_UNCREDIT` direct kernel `SweetSurface` placement + coherence/seed updates), H.264 & HEVC encode (zero-copy `SweetSurface` VMMU mapping + fallback direct kernel plane copy, firmware VBR/CBR RC via `kern.sweet_venus_hwrc` + constant QP + dynamic `VD_ENC_QP`/`VD_ENC_RATE`), and idle power collapse (`kern.sweet_venus_pc_ms`, default 1500 ms, strict `PC_READY + WFI` check, up to 10 skips before full down; RPMh soft-recovery retries on resume via `kern.sweet_venus_rpmh_soft`).
   - All session buffers use ordinary wired kernel pages mapped into the Venus SMMU bank via new kernel-internal `sweet_vmmu_k_*` APIs (`sweet_vmmu.c` + `SweetVideoMMU.cpp`), keeping `/dev/vmmu` intact for `venusctl`/`venusd`.

#### IOKit Service & `IOUserClient` ABI (`xnu/src/iokit/Kernel/arm/SweetVenus.cpp`, `phone/video/venus_xport.h`)
- **Service name**: `SweetVenus` (published on `IOService::getResourceService()`, `kIOUserClientClassKey = "SweetVenusUserClient"`).
- **`IOServiceOpen(svc, mach_task_self(), 0, &conn)`**: succeeds only when `kern.sweet_venus_kernel != 0` (otherwise returns `kIOReturnUnsupported` so plug-ins fall back transparently to `/var/run/venusd.sock`).
- **Kill safety**: `SweetVenusUserClient::clientClose()` wakes blocked callers and notifies the worker thread to tear down any owned session (HFI flush/stop/abort, VMMU unmap, `SweetSurface` release, schedule power collapse) before freeing the client slot. A `SIGKILL`ed client cannot wedge Venus.
- **Wire protocol**: reuses `struct venusd_msg` (96 bytes, `VENUSD_MAGIC`, `VENUSD_VERSION = 3`) and `struct venusd_enc_open` (64 bytes) verbatim so `vtvenus.c`, `vtvenc.c`, and `venusc.c` keep their state machines intact via a thin transport abstraction (`phone/video/venus_xport.h`).
- **External method selectors**:
  - `SVENUS_SEL_SEND (0)`: `structureInput` = `struct venusd_msg` (96 B), `scalarInput[3]` = `{ payload_uaddr, payload_len, timeout_ms }`. Copies payload in (`<= VENUSD_MAX_AU = 8 MiB`), enforces TX backpressure (blocks interruptibly while Venus input slots are full), and dispatches to the worker thread.
  - `SVENUS_SEL_RECV (1)`: `scalarInput[3]` = `{ payload_uaddr, payload_cap, timeout_ms }`, `structureOutput` = `struct venusd_msg` (96 B), `scalarOutput[1]` = `{ needed_len }`. Pops next queued message for this client (or sleeps up to `timeout_ms`, returning `kIOReturnTimeout`; if `msg.len > payload_cap`, returns `kIOReturnSuccess` with `structureOutputSize = 0` and `needed_len = msg.len` without popping — because XNU `IOUserClient` skips `scalarOutput` copy-out on error returns — so the client grows its buffer and retries).
  - `SVENUS_SEL_SHUTDOWN (2)`: marks connection shutting down and wakes blocked `SEND`/`RECV` threads immediately (semantic equivalent of `shutdown(fd, SHUT_RDWR)`).
  - `SVENUS_SEL_INFO (3)`: `structureOutput` = `struct sweet_venus_info` (64 B: abi_version, kernel_active, hw_up, pc_down, fault, sess_state, clients, sessions, pc_count, etc.).

#### Sysctls & Transition
- `kern.sweet_venus_kernel` (RW int, default `0` during initial on-device validation, boot-arg `sweetvenusk=1`; flip default to `1` once verified).
- `kern.sweet_venus_state` (RD string), `kern.sweet_venus_pc_ms` (RW uint, 1500), `kern.sweet_venus_idle_s` (RW uint, 0), `kern.sweet_venus_debug` (RW uint, 0x18), `kern.sweet_venus_verbose` (RW int, 0), `kern.sweet_venus_bus` (RW int, 1).
- Reuses KMV-05 sysctls `kern.sweet_venus_on`, `kern.sweet_venus_hwrc`, `kern.sweet_venus_rpmh_soft`, `kern.sweet_venus_hevc`.
- `venusd` checks `kern.sweet_venus_kernel != 0` at startup and exits `0` immediately (not restarted by launchd), matching `wland`/`sensd`.
#### Offline Implementation & Build Verification (2026-12-04, no device used)
- **Branch / worktree**: `task/KMV-01` at `~/wt/KMV-01` (branched from `main` @ `659fb200`).
- **Kernel changes (`xnu/src`)**:
  - `bsd/dev/sweet_venus_abi.h`: shared wire/selector ABI (`SVENUS_SEL_SEND/RECV/SHUTDOWN/INFO`, `sweet_venus_msg`, `sweet_venus_enc_open`, `sweet_venus_info`).
  - `bsd/dev/sweet_venus.c`: full kernel Venus/IRIS1 driver (MMIO, clock/GDSC safety gates, raise-only `cx.lvl` + TBU vote + RPMh BCM client-4 aggregation, Lucid PLL0, SMMU window + CVP secure non-pixel bank + `hyp_assign`, VFS firmware loader via `vnode_lookup`/`vn_rdwr`/`vnode_put`, PAS SMC lifecycle + LEFT POWERED latch, HFI queues + `tx_req` doorbell + `A2HWD` watchdog + `SESSION_ABORT`, H.264/HEVC SPS parsers, H.264/HEVC decode with `SEQUENCE_CHANGED` reconfig + direct `SweetSurface` `VD_CREDIT`, H.264/HEVC encode with zero-copy `SweetSurface` + firmware VBR/CBR RC + integer fixed-point QP, idle power collapse + RPMh soft-recovery resume, worker thread, client RX/TX queues, kill-safe teardown).
  - `iokit/Kernel/arm/SweetVenus.cpp`: `SweetVenus` IOService + `SweetVenusUserClient` (`clientClose()` tears down owned session and releases VMMU/surfaces).
  - `bsd/dev/sweet_vmmu.c` + `iokit/Kernel/arm/SweetVideoMMU.cpp`: kernel-internal `sweet_vmmu_k_*` API (`VM_KERN_CLIENT = -2`) and `sweet_venus_surf_*` helpers (`SweetSurface` direct kernel access, coherence lock/unlock, seed bump).
  - `bsd/dev/sweet_flags.c` + `bsd/dev/sweet_rpmh.c`: exported getters `sweet_flag_venus_*`, `sweet_rpmh_last_vote`, `sweet_rpmh_agg_get`.
  - Wired into `bsd/conf/files`, `iokit/conf/files.arm64`, `bsd/dev/sweet_ufs.c` (`sweet_venus_init`), and `iokit/Kernel/arm/SweetKeyStore.cpp` (`sweet_venus_publish`).
- **Userland changes (`phone/video`)**:
  - `venus_xport.h`: dual transport (`SweetVenus` IOUserClient when `kern.sweet_venus_kernel != 0`, transparent fallback to `/var/run/venusd.sock`, override `VENUS_FORCE_SOCK=1`).
  - `vtvenus.c`, `vtvenc.c`, `venusc.c`, `build.sh`: switched to `venus_xport.h` + linked `-framework IOKit`.
  - `venusd.c`: exits `0` immediately when `kern.sweet_venus_kernel != 0` (launchd does not restart it).
  - `test/kmv01_test.c`: host unit test verifying ABI struct sizes/offsets/enums, fixed-point QP accuracy (`max_diff=0` across 320 cases), and BCM bus math.
- **Built artifacts (ready for phone testing)**:
  - **XNU**: `builds/xnu/task_KMV-01-2f11beccac/kernel.development.sweet.gz` (`sha256 e3602780514b...`, ISA check ok, private camera overlay applied, 107 linked symbols verified via `llvm-nm`).
  - **Userland**: `builds/userland/task_KMV-01-feb73c4896/` (`venusd` `8a9bb975...`, `venusc` `3a832cff...`, `vtvenus.dylib` `fc76710c...`, `vtvenc.dylib` `c96e995e...`, zero new warnings, `IOKit` linkage verified).
  - **Host test**: `cc -O2 -Wall -Wextra -Werror phone/video/test/kmv01_test.c -lm` -> `ALL PASS`.

#### On-device Bring-up & Verification (2026-12-04, phone `rkmv01b` -> `rkmv01c` -> `rkmv01d`)
- **Bugs found & fixed during live bring-up (`5d999d61` / `297ff714`)**:
  1. `SVENUS_SEL_RECV` buffer-grow copy-out: XNU `IOUserClient` omits `scalarOutput` copy-out when `externalMethod` returns non-zero (`kIOReturnNoSpace`). Changed `SweetVenus.cpp` to return `kIOReturnSuccess` with `structureOutputSize = 0` and `scalarOutput[0] = needed` (and updated `venus_xport.h` to grow `*buf` and retry on `m_sz == 0 && needed > 0`).
  2. `SV_MSG_CLOSE` / `owner_drop_pending` close race: if `clientClose()` arrived while `sv_worker_thread` was inside `sv_sess_end("close")`, `sv.owner` became `-1` before the worker loop re-checked `owner_drop_pending`, leaving `IOServiceClose` waiting. Fixed in `sv_sess_end()` (clears `sv.owner = -1` and wakes `owner_drop_pending` under `sv_lock`) and `sv_worker_thread` (scans all slots for stale `owner_drop_pending`).
- **All acceptance checks passed with `venusd` absent and `/var/run/venusd.sock` absent**:
  - **Firmware + sys init + decode (`rkmv01c`)**:
    - Cold bring-up + `OPEN` in **182 ms** (`VIDEO.IR.1.2-00068-PROD-2`, CB6, VMMU attached).
    - `venusc /var/local/testclip.h264 /dev/null` (copy-out): **300/300 frames**, power collapse #1 after 1500 ms idle (`pc=1`, `vmmu=0/0KB`, `fsr=0x0`).
    - `venusc --surf /var/local/testclip.h264 /dev/null`: **9 ms** resume from power collapse, **300/300 frames at 438.9 fps** (270 credited `SweetSurface`, 30 copy-out, 0 handed back).
    - `vtdecode --raw /var/local/testclip.h264 --hw require`: **300/300 frames at 316.2 fps**, 0 dropped, 0 errors via `mediaserverd` + `ExampleIPB.videodecoder`.
  - **Encode + Camera 1080p30 recording (`rkmv01c`)**:
    - `vtenc_test -R -c avc1 -s 1920x1080 -n 90 -f 30 -b 8000000`: **90/90 zero-copy frames** (3 sync, 0 dropped, 0 errors), **7926 kbit/s** at 31.2 fps, CVP secure non-pixel persist (`CB12 SMR16`), firmware VBR RC, clean power collapse.
    - `vtenc_test -R -c hvc1 -s 1920x1080 -n 90 -f 30 -b 8000000`: **90/90 zero-copy frames**, **7964 kbit/s** at 31.4 fps.
    - Round-trip 1080p decode (`venusc --surf` / `--hevc --surf`): H.264 **90/90 at 86.0 fps**, HEVC **90/90 at 99.7 fps** (100% credited surfaces).
    - Copy-input encode (`vtenc_test -R -p own -s 1280x720 -n 60 -b 4000000`): **60/60 at 3968 kbit/s**.
    - Live `Camera.app` 1080p30 HEVC recording (`IMG_0303.MOV`, 2.06 MB): **158/158 zero-copy frames at 30.6 fps, 3067 kbit/s**, clean power collapse; AVFoundation/VideoToolbox playback via `vtdecode IMG_0303.MOV`: **158 frames at 109.7 fps** (hardware decoder).
  - **Kill-safety (`rkmv01c`)**:
    - `kill -9` mid-decode (`venusc --surf`, session 14): kernel logged `client closed`, unmapped 43 VMMU mappings (`0/0KB`), power-collapsed after 1500 ms; immediate next decode passed **300/300 at 439.9 fps**.
    - `kill -9` mid-encode (`vtenc_test` 1080p zero-copy, session 16 at 31/120 frames): kernel logged `client closed`, unmapped 19 VMMU mappings (`0/0KB`), power-collapsed after 1500 ms; immediate next 1080p encode passed **60/60 at 7898 kbit/s**.
  - **Fallback check**: setting `kern.sweet_venus_kernel=0` cleanly triggered `Venus down (kern.sweet_venus_kernel=0)` (`up=0 pc=0 vmmu=0/0KB fsr=0x0`).
- **Final default-on build & manifest (`rkmv01d`, `kern.sweet_venus_kernel=1` default)**:
  - **XNU**: `builds/xnu/task_KMV-01-d58db76fcb/kernel.development.sweet.gz` (`sha256 7c576666cdfc...`, `kern.uuid 0C86727F-726B-39F3-A0A7-09F7C41C4D09`, ISA check ok, private camera overlay applied).
  - **Userland**: `builds/userland/task_KMV-01-5d999d6192/` (`venusd` `8a9bb975...`, `venusc` `4057bc60...`, `vtvenus.dylib` / `ExampleIPB.videodecoder` `a44141ff...`, `vtvenc.dylib` `f69153e4...`).
  - **Cold boot & smoke test (`rkmv01d` verified)**: `venusd` exited 0 at boot (`NO_VENUSD`, `/var/run/venusd.sock` absent), `venusc --surf` 300/300 (431.4 fps, 100% credited surfaces), `vtdecode --raw --hw require` 300/300 (179.9 fps), 1080p H.264 60/60 (7898 kbit/s) + HEVC 60/60 (7918 kbit/s), power collapse (`pc=1`, `vmmu=0/0KB`, `fsr=0x0`), Wi-Fi (DNS/HTTPS 200), cellular (LTE registered, 3 bars), audio, display/touch, Metal all on `hm`, zero panics or new crashes over 10+ min uptime.
- 2026-12-04 18:32 KMV-01/antigravity [rkmv01d (0C86727F)]: merged: in-kernel SweetVenus driver (rkmv01d, kern.sweet_venus_kernel=1 default), venusd retired; decode/encode/Camera/PC/kill-safety and 10-min smoke verified
