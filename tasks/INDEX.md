# Task index

Generated from the task files by `pa tasks` tooling (track.py index) on every state change: do not edit it.
The task file is the truth. Live view with activity and STALE flags: `pa tasks` (`--all` for done ones).

## doing (5)

| Task | Title | Owner | Priority | Value / complexity | Phone | Owner needed | Depends on |
|---|---|---|---|---|---|---|---|
| [DSP-07](DSP-07.md) | DSP-02/04/05 audit fixes: VIG1 isolation, VIG0 NV12, DS0/1 edge cases, and DMA screenshot tooling | DSP-07/antigravity | tier 2 of 4 | 4/5 (fixes live VIG0 NV12 bug, protects DSP-06 VIG1 ownership on sleep/fallback, restores tear-free DMA shots) / 2/5 | medium (RAM boot to verify live VIG0 NV12 video + sleep/wake VIG1 isolation + Night Shift/True Tone + pmemsnap) | light (quick eyeball of live NV12 video colour + Night Shift/True Tone under DS0/DS1) | DSP-05 (merged `9a88fa10`, `rdsp05d`); coordinates with active DSP-06 |
| [GPU-18](GPU-18.md) | Photos media playback & thumbnail glitch, >360p Safari video, and Google Maps blank vector canvas | GPU-18/antigravity | tier 2 of 4 | 4/5 (fixes remaining everyday media/app rendering regressions in Photos, Safari & Google Maps after GPU-16) / 3/5 | medium (oslog + sweettrace + RAM boot / HakiosMetal hot-reload + Photos/Safari/Google Maps eyeball) | light (eyeball Google Maps vector map, Photos grid scrolling, Photos video playback, and Safari YouTube >360p) | GPU-16 (merged `a37e3c35`, `rgpu16c`), DSP-06 (merged `5301f322`) |
| [SYS-02](SYS-02.md) | Root-cause the spontaneous resets | mcp | tier 2 of 4 | 5/5 / 4/5 | light | no | SYS-01 (helps, not required) |
| [STR-05](STR-05.md) | App Store Stage C — on-device encrypted IPA + SINF download | STR-05/claude | tier 4 of 4 | 3/5 / 3/5 | heavy | no (uses an owner-owned app under the already signed-in research Apple ID) | STR-04 |
| [HK-03](HK-03.md) | Agent tooling: cut shell bypass and context use (redfin-mcp fixes, Claude ctx nudges) | HK-03/claude | - | 3/5 / 2/5 | none | restart of the running MCP server after merge | nothing |

## blocked (2)

| Task | Title | Owner | Priority | Value / complexity | Phone | Owner needed | Depends on |
|---|---|---|---|---|---|---|---|
| [LOC-03](LOC-03.md) | Gyroscope and compass | unassigned | tier 2 of 4 | 3/5 / 3/5 | light | no | nothing |
| [STR-03](STR-03.md) | App Store Stage A — com_apple_driver_FairPlayIOKit shim (fairplayd.H2 + adid) | STR-03/antigravity | tier 4 of 4 | 3/5 / 4/5 | heavy (RAM boots + interactive AppStore/Settings logs) | no (RAM boot only; never flash) | STR-01, STR-02 |

## paused (4)

| Task | Title | Owner | Priority | Value / complexity | Phone | Owner needed | Depends on |
|---|---|---|---|---|---|---|---|
| [MED-01](MED-01.md) | Camera: 4K30 recording runs at ~14 fps | unassigned | tier 3 of 4 | 2/5 / 3/5 | heavy | no | nothing |
| [MED-02](MED-02.md) | Camera: Time-lapse crash loop | unassigned | tier 3 of 4 | 2/5 / 3/5 | light | no | nothing |
| [MED-04b](MED-04b.md) | Camera back end M1: ICP alive | MED-04b/gemini | tier 3 of 4 | 4/5 / 5/5 | heavy | no | MED-04a |
| [TEL-06b](TEL-06b.md) | Bluetooth HFP call audio | unassigned | tier 4 of 4 | 3/5 / 5/5 | heavy | Several calls with a BT headset. | TEL-06a |

## todo (31)

| Task | Title | Owner | Priority | Value / complexity | Phone | Owner needed | Depends on |
|---|---|---|---|---|---|---|---|
| [NET-04](NET-04.md) | Bluetooth on the kernel bridge: validation incl. LE | unassigned | tier 1 of 4 | 3/5 / 2/5 | light | Owner pairs headphones and an LE device (watch/tracker/keyboard) if available. | nothing |
| [RES-01](RES-01.md) | Never-tried feature sweep | unassigned | tier 1 of 4 | 3/5 / 1/5 | heavy (interactive) | Some items need the owner (USB-C audio adapter, USB stick, BT LE device). | nothing |
| [SEN-03](SEN-03.md) | Night Shift: validate the hardware matrix path | unassigned | tier 1 of 4 | 3/5 / 2/5 | light | Owner eyeballs the colour change. | nothing |
| [KMV-07](KMV-07.md) | Native APFS f_fstypename override in kernel (retire fstypeovr and FPAPFS.dylib) | unassigned | tier 2 of 4 | 3/5 (removes a boot-time launchd daemon + fileproviderd restart race in a few lines of XNU) / 1/5 | light (one RAM boot + Files app / Storage smoke check) | no (owner OK only when retiring files from the phone manifest) | nothing |
| [KMV-08](KMV-08.md) | Bake remaining boot sysctls into kernel defaults and prune retired launchd jobs | unassigned | tier 2 of 4 | 4/5 (eliminates boot-time sysctl race against CommCenter/mediaserverd/GPU + removes 5 dead launchd jobs & leftover shims) / 1/5 | light (one RAM boot + `state diff` + 10-min smoke check) | yes (owner OK before retiring files from the phone manifest) | nothing |
| [MED-05](MED-05.md) | Camera: ultra-wide, flash and anti-banding validation | unassigned | tier 2 of 4 | 3/5 / 2/5 | heavy | Owner: one bright-light anti-banding check and a flash photo in a dim room. | nothing |
| [PWR-04](PWR-04.md) | Charging: charger detection and fast-charge policy | unassigned | tier 2 of 4 | 3/5 / 3/5 | light | Owner plugs a wall charger (and USB-PD charger if available). | nothing |
| [TEL-05](TEL-05.md) | Proximity: on during calls, off otherwise | unassigned | tier 2 of 4 | 3/5 / 3/5 | heavy (calls) | One test call. | nothing |
| [DSP-08](DSP-08.md) | Native 90 Hz IOMobileFramebuffer timing advertisement (retire SweetFPS CADisplayLink swizzle) | unassigned | tier 3 of 4 | 3/5 (eliminates global DYLD_INSERT_LIBRARIES injection of SweetFPS.dylib into every UI app and backboardd env overrides) / 3/5 | light (research first, then RAM boot + v4 fpsbench / scroll-settle 90 Hz check) | no | nothing |
| [KMV-02](KMV-02.md) | Move the fingerprint / QSEECOM path into the kernel | unassigned | tier 3 of 4 | 3/5 / 4/5 | heavy | Re-enrol a finger at the end if the template store has to move. | nothing |
| [KMV-03](KMV-03.md) | fastrpcd audit (ADSP FastRPC) | unassigned | tier 3 of 4 | 2/5 / 2/5 | light | no | nothing |
| [KMV-06](KMV-06.md) | Camera sensor control and 3A timing in the kernel | unassigned | tier 3 of 4 | 3/5 / 4/5 | heavy | no | nothing |
| [KMV-09](KMV-09.md) | Native kernel IOAudio2 driver and VideoToolbox encoder slot (retire RedwoodAudio audio/haptics and vtvenc injection) | unassigned | tier 3 of 4 | 3/5 (moves audio, haptics, and video encoder discovery to Apple-native kernel/plug-in boundaries inside mediaserverd) / 5/5 | none for Phase 1 (research & ABI spec); heavy for Phase 2 (audio/call/haptic/video-encode regression tests) | yes (Phase 2 audio/call/haptic listening check) | nothing (KMV-01 done; coordinates with KMV-06 / MED-06) |
| [NET-01](NET-01.md) | NFC: tag reading and long writes | unassigned | tier 3 of 4 | 2/5 / 2/5 | light | Owner taps an NFC tag (needs one). | nothing |
| [NET-03](NET-03.md) | Wi-Fi: interrupt-driven CE path and WMI power save | unassigned | tier 3 of 4 | 3/5 / 4/5 | heavy | no | nothing |
| [SEN-04](SEN-04.md) | Torch: UI state sync + shared SPMI lock | unassigned | tier 3 of 4 | 2/5 / 2/5 | light | no | nothing |
| [SEN-05](SEN-05.md) | Research & design: AppleSPU / AppleSPUTimesync offload backed by ADSP SEE | unassigned | tier 3 of 4 | 3/5 (hardware-timestamped sensor sync, FIFO batching, low-power motion/wake gestures via ADSP SEE) / 4/5 | none for Phase 1 (research & design); light/heavy for Phase 2 (kernel driver + power/wakeup tests) | no (motion/raise-to-wake eyeball test in Phase 2) | LOC-03 (gyroscope + compass validation on `sweet_sensors`) |
| [SYS-04](SYS-04.md) | Siri: re-test on the native Metal path | unassigned | tier 3 of 4 | 2/5 / 2/5 | light | no | nothing |
| [SYS-06](SYS-06.md) | Give iOS all 8 GB of RAM | unassigned | tier 3 of 4 | 3/5 / 4/5 | heavy (boots) | no | nothing |
| [TEL-07](TEL-07.md) | MMS send and receive | unassigned | tier 3 of 4 | 3/5 / 3/5 | heavy | Owner sends an MMS to the port and receives one (SFR data cap: tiny images). | nothing |
| [TEL-08](TEL-08.md) | Personal Hotspot | unassigned | tier 3 of 4 | 3/5 / 4/5 | heavy | Owner connects a second device to the hotspot. | NET-02 (helps) |
| [MED-07](MED-07.md) | Research & design: AppleJPEGDriver hardware JPEG codec backed by SM7250 cam_jpeg | unassigned | tier 4 of 4 | 2/5 (hardware JPEG offload for 12 MP Camera bursts & Photos; Kryo 475 NEON CPU JPEG is already fast) / 4/5 | none for Phase 1 (research & benchmark planning); heavy for Phase 2 (SM7250 cam_jpeg bring-up + tests) | no | nothing |
| [NET-05](NET-05.md) | AirDrop / AWDL research | unassigned | tier 4 of 4 | 2/5 / 5/5 | none | no | nothing |
| [NET-06](NET-06.md) | Research & design: native Bluetooth host transport (Skywalk and stock BlueTool) | unassigned | tier 4 of 4 | 2/5 (eliminates the last 2 Bluetooth userland plist overrides: custom bluetool stub and BT_HCI_TRANSPORT env var) / 4/5 | none for Phase 1 (desk research); light for Phase 2 if Go | no | NET-04 (validate current kernel BT bridge first) |
| [PWR-05](PWR-05.md) | Wireless and reverse charging research | unassigned | tier 4 of 4 | 1/5 / 4/5 | none | no | PWR-04 |
| [PWR-07](PWR-07.md) | Research & design: ApplePPM Peak Power Manager backed by SM7250 PMIC BCL | unassigned | tier 4 of 4 | 2/5 (battery peak-current protection and clean `thermalmonitord`/`powerd` integration) / 3/5 | none for Phase 1 (research & DT/ABI inspection); light for Phase 2 (PMIC BCL readback + load tests) | no | nothing (`PWR-04` helpful for charger/PM7250B coordination) |
| [SYS-07](SYS-07.md) | Research & design: Hardware-backed AppleKeyStore (SEP replacement) via QSEE / Titan M | unassigned | tier 4 of 4 | 3/5 (real hardware-sealed Keychain / Data Protection keys instead of stub keystore) / 5/5 | none for Phase 1 (research & security design); heavy for Phase 2 (QSEE/Titan M integration + boot/lock tests) | yes (sign-off on any key-wrapping / data-protection migration before touching persisted keychain data) | KMV-02 (kernel QSEECOM path makes QSEE Keymaster/Gatekeeper access much cleaner; helpful, not required for Phase 1) |
| [TEL-09](TEL-09.md) | Visual Voicemail revisit | unassigned | tier 4 of 4 | 1/5 / 2/5 | light | no | nothing |
| [TEL-10](TEL-10.md) | VoLTE / Wi-Fi calling research | unassigned | tier 4 of 4 | 2/5 / 5/5 | none | no | nothing |
| [RES-02](RES-02.md) | Owner hands-on eyeball validation for DSP-07 + GPU-18 (Maps, Photos, NV12, Night Shift, Safari >360p policy) | unassigned | - | ?/5 / ?/5 | none / light / heavy | no | nothing |
| [TEL-11](TEL-11.md) | Mobile data activation retry storm (CommCenter ~290 % CPU, phone at 75-78 °C) | unassigned | - | 5 / 3 | light (read-only diagnosis first; one owner action) | yes: toggle Cellular Data off/on once (step 1); confirm the SIM's data plan still has allowance | nothing |

## done (63)

| Task | Title | Owner | Priority | Value / complexity | Phone | Owner needed | Depends on |
|---|---|---|---|---|---|---|---|
| [GPU-01](GPU-01.md) | Metal performance: eliminate remaining UI/scroll hitches and 90 Hz swap->latch gap | mcp | tier 1 of 4 | 5/5 / 4/5 | heavy (A/B benchmarks, hm-trace, visual checks) | no (optional eyeball check for UBWC/GMEM visual cleanliness) | nothing |
| [GPU-03](GPU-03.md) | Static-prefix reuse and hidden-draw removal for CoreAnimation's full-screen passes (the wallpaper stack) | GPU-03/claude | tier 1 of 4 | 5/5 / 4/5 | heavy (profiles, v4 bench A/B, pixel diffs) | no | GPU-01 merged (its result is the baseline: HakiosMetal `188fa00d` + `HM_MEMLESS=1`) |
| [GPU-04](GPU-04.md) | Per-draw GPU cost: slow colour fills, Control Center's blur chain, app-open snapshot passes | GPU-04/claude | tier 1 of 4 | 4/5 / 3/5 | heavy (hmbench, profiles, v4 bench) | no | GPU-03's HM_CULL fix merged (HakiosMetal ffac7d0edc: the baseline) |
| [GPU-10](GPU-10.md) | HakiosMetal & Adreno 620 enhancements: completion QoS, GMEM binning, upstream backports, screen-off OPP | unassigned | tier 1 of 4 | 5/5 / 2/5 | medium (mosaic gate, tprobe, hmbench, fpsbench v4 A/B) | no | GPU-09 (done, `b3afd308`: `ir3sweep`, `mosaic.sh`, `tprobe`/`tsample`, `docs/redfin/gpu-perf-guide.md`) |
| [GPU-16](GPU-16.md) | GPU pool exhaustion/fragmentation, 4K YCbCr copy OOM, Safari white-screen, Photos thumbnail pop-in flash, and mediaserverd refusal storm | GPU-16/antigravity | tier 1 of 4 | 5/5 (unblocks Gallery video playback, Safari YouTube rendering, Photos thumbnails, and eliminates 98% CPU `mediaserverd` OOM storms) / 3/5 | heavy (RAM boots + HakiosMetal / GPU pool testing with Photos, Gallery video, Safari YouTube, Camera) | yes (eyeball check on Photos grid tiles, Gallery video playback, Safari YouTube watch page) | GPU-12, GPU-13, DSP-06 |
| [HK-01](HK-01.md) | Retire leftover stand-ins and temp tools | unassigned | tier 1 of 4 | 3/5 / 2/5 | light | Owner OK needed for any file deletion on the phone. | nothing |
| [HK-02](HK-02.md) | Phone state drift cleanup | unassigned | tier 1 of 4 | 3/5 / 1/5 | light | Owner OK for deletions. | nothing |
| [KMV-04](KMV-04.md) | boot.conf defaults into the kernel | unassigned | tier 1 of 4 | 4/5 / 2/5 | heavy (boots) | no | nothing |
| [KMV-05](KMV-05.md) | Flag files into kernel-owned settings | unassigned | tier 1 of 4 | 3/5 / 2/5 | light | no | KMV-04 (same pattern) |
| [LOC-02](LOC-02.md) | GNSS: XTRA assistance auto-refresh | unassigned | tier 1 of 4 | 3/5 / 2/5 | light | no | nothing |
| [PWR-01](PWR-01.md) | Promote the idle wakeup gates | unassigned | tier 1 of 4 | 3/5 / 1/5 | light | no | nothing |
| [SYS-01](SYS-01.md) | Crash record that survives a reset | unassigned | tier 1 of 4 | 4/5 / 3/5 | light | no | nothing |
| [SYS-03](SYS-03.md) | Triage looping / crashing system daemons | unassigned | tier 1 of 4 | 3/5 / 2/5 | light | no | nothing |
| [TEL-04](TEL-04.md) | Call audio polish and validation | unassigned | tier 1 of 4 | 4/5 / 2/5 | heavy (calls) | Owner places/answers test calls and reports what they hear. | nothing |
| [TEL-06a](TEL-06a.md) | Bluetooth during calls: safe refusal + chip recovery | unassigned | tier 1 of 4 | 4/5 / 2/5 | heavy | One call with BT headphones connected. | nothing |
| [DSP-01](DSP-01.md) | Display-plane composition: CoreAnimation's 2-layer swaps on MDP pipes (Source Split + MDP SMMU) | DSP-01/gemini | tier 2 of 4 | 4/5 (zero-copy Photos/Camera/Video 2-layer scanout + MDP SMMU) / 4/5 | heavy (display engine work, SMMU bank 2, scanout tests, visual diff) | no | nothing |
| [DSP-02](DSP-02.md) | Native 1080×2340 (iPhone mini) display resolution — 1:1 DMA scanout & freeing VIG scaler pipes | unassigned | tier 2 of 4 | 4/5 (frees VIG0/VIG1 scaler pipes via 1:1 DMA scanout, -7.8% GPU pixels/frame, sharper native 1:1 text) / 3/5 | medium–heavy (RAM boot with `sweetfb_native=1`, UIKit/SpringBoard/MDP DMA verification, v4 fpsbench A/B) | optional (eyeball check of status bar, notch/corner layout, and app UI scaling at 360×780 pt) | DSP-01 (done: Source Split + MDP SMMU bank-2 stage-1) |
| [DSP-04](DSP-04.md) | Destination scalers (DS0/DS1) for a 375 pt canvas with both VIG pipes free | DSP-04/claude | tier 2 of 4 | 5/5 (375 pt iPhone X canvas with 1:1 DMA scanout & both VIG pipes free) / 3/5 | heavy (pmem DS0/DS1 probe, live write test, RAM boots, fpsbench) | yes (eyeball check of centre seam & scaling artefacts) | DSP-02 (DMA0/DMA1 Source Split) |
| [GPU-05](GPU-05.md) | Why CoreAnimation's full-screen image layers cost 2-3 ms: texture size/format and the UBWC target (hmbench) | GPU-05/claude | tier 2 of 4 | 4/5 (image layers are the heaviest draws left after GPU-03's cull fix) / 2/5 (a microbenchmark first) | light (hmbench runs in `/var/local/scratch`, GPU counters) | no | GPU-04 merged (hmbench W8-W12, `tools/agent/prof/perfrun.sh`, `stagedis.cpp`) |
| [GPU-06](GPU-06.md) | Fix graphical artefacts on app launch and app switcher preview edges | GPU-06/gemini | tier 2 of 4 | 4/5 (eliminates two long-standing visible UI artefacts + removes ~40 ms app-close GPU stall) / 2/5 | light (snapshot inspection, repro tools, v4 bench, smoke test) | no | GPU-05 merged (`HakiosMetal` `f7f37f0357`, `HM_UBWC_MEMLESS=1`) |
| [HK-04](HK-04.md) | Manifest: [boot] (baseline) and [flashed] (boot slot) as separate sections | HK-04/claude | tier 2 of 4 | 3/5 / 2/5 | light (state diff reads) | no | nothing |
| [HK-05](HK-05.md) | Multi-agent phone CI/CD pipeline (resource locks, overlays, kernel trains, test runner) | HK-05/antigravity | tier 2 of 4 | 5/5 / 4/5 | light (validation of overlays, train boots, and fast verify after host unit tests pass) | yes (spec review before implementation; `build-apt` / `ccache` install once; final review before merge to `main`) | nothing |
| [KMV-01](KMV-01.md) | Move venusd into a kernel video driver | antigravity | tier 2 of 4 | 4/5 / 4/5 | heavy | no | nothing |
| [LOC-01](LOC-01.md) | GNSS: first fix and the Maps blue dot | unassigned | tier 2 of 4 | 4/5 / 4/5 | light | One unplugged run at the window (~10 min) and possibly an outdoor run. | TEL-01 (for airplane A/B; optional) |
| [MED-03](MED-03.md) | Video: decode plug-in update, zero-copy decode, HEVC/CBR properties | unassigned | tier 2 of 4 | 3/5 / 3/5 | light | no | nothing |
| [MED-04a](MED-04a.md) | Camera back end M0: ICP/BPS/IPE desk work | MED-04a/gemini | tier 2 of 4 | 4/5 / 4/5 | none | no | nothing |
| [NET-02](NET-02.md) | Wi-Fi robustness on the kernel driver (scan stall, firmware reset, 5 GHz) | unassigned | tier 2 of 4 | 4/5 / 3/5 | heavy | no | nothing |
| [PWR-02](PWR-02.md) | RPMh sleep/wake vote sets | unassigned | tier 2 of 4 | 4/5 / 4/5 | heavy | no | nothing |
| [PWR-03](PWR-03.md) | Screen-off battery drain measurement | unassigned | tier 2 of 4 | 3/5 / 2/5 | light (long idle) | Ideally one unplugged hour (phone on Wi-Fi link). | nothing |
| [PWR-06](PWR-06.md) | Shutdown and restart from the iOS UI | unassigned | tier 2 of 4 | 3/5 / 2/5 | heavy | Owner decides what 'Restart' should do (see goal) before testing. | SYS-05 (related) |
| [SEN-01](SEN-01.md) | Auto-brightness | unassigned | tier 2 of 4 | 3/5 / 3/5 | light | no | nothing |
| [STR-12](STR-12.md) | sweetipa: fix large-IPA jetsam crash loop and staging dir leak | STR-12/claude | tier 2 of 4 | 4/5 (prevents 77% idle CPU burn, heat, and ~220 MB/10 s UFS flash leak on large IPAs) / 1/5 | light (deploy rebuilt `sweetipa` + `org.iosonpixel.sweetipad.plist`, test Google Maps 296 MB IPA) | no | STR-06, STR-11 (merged `43c55ec4`) |
| [TEL-01](TEL-01.md) | Modem survives offline/LPM (AOSS QMP) | unassigned | tier 2 of 4 | 5/5 / 4/5 | heavy (modem resets need reboots) | no | nothing |
| [TEL-02](TEL-02.md) | Native SOS / baseband node in the device tree | unassigned | tier 2 of 4 | 4/5 / 3/5 | heavy (boots) | no | nothing |
| [TEL-03](TEL-03.md) | Signal bars on home and lock screen | unassigned | tier 2 of 4 | 3/5 / 3/5 | light | no | TEL-02 (do after; may fix this) |
| [GPU-07](GPU-07.md) | Research & design: AppleM2ScalerCSCDriver (IOSurfaceAccelerator) backed by Adreno / DPU | unassigned | tier 3 of 4 | 3/5 (hardware 2D scale/CSC offload for high-res video, camera, Photos, and IOSurfaceAccelerator callers) / 4/5 | none for Phase 1 (research & ABI spec); heavy for Phase 2 (kernel prototype + benchmarks) | no | GPU-06 (baseline numbers for `VTPixelTransferSession` NEON CPU vs `VTMetalTransferSession`) |
| [GPU-08](GPU-08.md) | Research & design: Metal Apple4+ / GMEM framebuffer fetch and XR10 10-bit support in HakiosMetal | antigravity | tier 3 of 4 | 3/5 (faster CoreImage/MPS/Metal apps via GMEM programmable blending + optional true 10-bit P3/XR10) / 4/5 | none for Phase 1 (research & audit); heavy for Phase 2 (HakiosMetal + hmbench + v4 bench + visual diffs) | no (optional visual check if 10-bit P3/XR10 is enabled) | GPU-06 (baseline `HakiosMetal` `fc166227a3`) |
| [GPU-14](GPU-14.md) | Integer framebuffer fetch (Spotify/Rive PLS), optional unbound buffer tolerance (`HM_ZERO_UNBOUND`), and A620 `W5`/`W8` colour-shader root cause | antigravity | tier 3 of 4 | 4/5 / 3/5 | medium | no (remaining `GPU-03` `HM_PREFIX_CACHE` owner decision moved to `tasks/GPU-15.md`) | GPU-13 |
| [GPU-17](GPU-17.md) | Apple-GPU assumptions audit: half precision, preamble, pushed constants, framebuffer fetch, ballot width, robustness | antigravity | tier 3 of 4 | 3/5 (finds where Apple-tuned shaders lose occupancy or reload per-draw values on the A620) / 2/5 | light (step 4 only; steps 0-3, 5, 6 are WSL host-only) | no | GPU-09 (ir3sweep), GPU-14 (framebuffer-fetch pipelines) |
| [MED-06](MED-06.md) | Speaker sound quality (tuning / CS35L41 DSP) | antigravity | tier 3 of 4 | 3/5 / 4/5 | light | Owner listening tests (Phase 1 A/B sweep + Phase 3/4 sign-off). | nothing |
| [SEN-02](SEN-02.md) | True Tone feasibility | unassigned | tier 3 of 4 | 2/5 / 3/5 | light | no | SEN-01 |
| [SYS-05](SYS-05.md) | Design: booting the kernel without the PC | unassigned | tier 3 of 4 | 4/5 / 4/5 | none | Owner decision required before ANY implementation (safety rule: boot images RAM-only). | nothing |
| [GPU-15](GPU-15.md) | Owner decision on `GPU-03` `HM_PREFIX_CACHE` policy & residual `Measure` depth-clear store action | unassigned | tier 4 of 4 | 2/5 / 2/5 | light | yes (decision on `GPU-03` `HM_PREFIX_CACHE` stale-pixel / parallax policy) | GPU-14 |
| [STR-01](STR-01.md) | Observe and spec the App Store stack's missing-hardware calls | mcp | tier 4 of 4 | 2/5 / 3/5 | heavy (one RAM boot + interactive: launch AppStore, attempt sign-in, capture logs) | yes: approve the `fastboot boot` of the observation image; optionally sign in once with the owner's own Apple ID typed on the phone (never by the agent) | nothing |
| [STR-02](STR-02.md) | On-device App Store (browse → download → install → run) — implementation strategy | STR-02/antigravity | tier 4 of 4 | 3/5 / 5/5 | none for the plan itself (its child tasks are heavy) | yes: sign off on the research-build scope below; later, perform the one-time credential extraction on the owner's own jailbroken device and the on-phone Apple ID sign-in | STR-01 (its shim spec is Stage A's input) |
| [STR-04](STR-04.md) | App Store Stage B — standalone on-device Apple ID sign-in (no Mac) | mcp | tier 4 of 4 | 3/5 / 4/5 | heavy | yes: enter the owner's designated research Apple ID password and 2FA code directly on the phone (agent never handles them) | STR-03 |
| [STR-06](STR-06.md) | App Store Stage D — FairPlay decryption in the install path | STR-11/antigravity | tier 4 of 4 | 3/5 / 4/5 | medium (on-device install-path test; initial decrypt unit tests can run in WSL against `secrets/leboncoin-sample.ipa`) | no (donor extraction already completed 2026-12-02; see `secrets/README.md`) | STR-05 (offline decryptor prototype can start in parallel against `secrets/leboncoin-sample.ipa`) |
| [STR-07](STR-07.md) | App Store Stage E — AMFI, installd, and LaunchServices acceptance | STR-07/antigravity | tier 4 of 4 | 3/5 / 3/5 | heavy | no | STR-06 |
| [STR-08](STR-08.md) | App Store Stage F — launch and per-app validation | unassigned | tier 4 of 4 | 3/5 / 3/5 | heavy | optional (if testing an app that needs manual sign-in or interactive confirmation) | STR-07 |
| [STR-09](STR-09.md) | App Store Stage G (research) - browse via proxy: feed App Store UI from Apple web storefront / 3rd-party store data instead of the attestation-gated apiToken | mcp | tier 4 of 4 | 2/5 / 3/5 | medium (on-device browse UI test) | no | nothing (pairs with STR-05 download / STR-06 decrypt for the run-the-app path) |
| [STR-10](STR-10.md) | Restore the Settings Apple ID banner — fix the type-20 AppleAccount loginDelegates credential | unassigned | tier 4 of 4 | 3/5 / 4/5 | medium (account probes; owner sign-in may be needed) | maybe (a fresh Apple ID sign-in to re-wire the credential) | STR-04 (the seamless completion mechanism is in place as the baseline) |
| [STR-11](STR-11.md) | App Store Stage H - ipatool in SweetStore: on-phone Apple ID login + encrypted IPA download | STR-11/antigravity | tier 4 of 4 | 3/5 / 3/5 | medium (ipatool runs, SweetStore UI test) | yes: types their own Apple ID password and 2FA code on the phone (Step 3, Step 5) | STR-09 (SweetStore.app, done) |
| [DSP-03](DSP-03.md) | Center Control Center portrait grid at native 1080x2340 (360 pt) | unassigned | - | 1/5 (superseded at 375 pt) / 1/5 | none | no | DSP-02 |
| [DSP-05](DSP-05.md) | DSP-04 follow-ups: scaler features, DMA2, M2Scaler, tooling, status bar | DSP-05/gemini | - | 4/5 / 4/5 (per item below; take them one at a time) | heavy (RAM boots, fpsbench, poke reads/writes of MDP registers) | yes: eyeball checks for items 2, 3, 4 and 7; item 5 needs a video/JPEG test pass | DSP-04 (merged 4d1b9652, baseline rdsp04b, kern.uuid C2A1817F) |
| [DSP-06](DSP-06.md) | AppleM2ScalerCSCDriver on SM7250 VIG1 + WB2 + CDM0 | DSP-06/gemini | - | 4/5 / 4/5 | heavy (RAM boots, VideoToolbox / AppleJPEG / Photos / Camera test passes) | yes: video/JPEG/Camera eyeball test pass | DSP-05 (M2Scaler WB2+CDM0 hardware proof GO on `rdsp05d`, `b768c290`) |
| [GPU-02](GPU-02.md) | Bench v4: frame consistency during interaction (per-frame pacing ring) and app open/close animations, via pa and the MCP | GPU-02/claude | - | 4/5 / 2/5 | light (test runs) | no | nothing |
| [GPU-09](GPU-09.md) | GPU perf tooling: ir3sweep, mosaic gate, tprobe/tsample, and handbook guide | unassigned | - | ?/5 / ?/5 | none / light / heavy | no | nothing |
| [GPU-11](GPU-11.md) | HakiosMetal Maps and Safari re-evaluation, global switches, purgeable memory, waiter QoS, upstream backports, and GPU DCVS | antigravity | P1 | 4/5 / 3/5 | heavy | no | GPU-10 |
| [GPU-12](GPU-12.md) | HakiosMetal OOM purge recovery, memoryless MSAA/depth, dormant switch A/B, GMU slumber and DCVS v2 | antigravity | P1 | 5/5 / 2/5 | heavy | no | GPU-11 |
| [GPU-13](GPU-13.md) | Fix Maps lazy memoryless MSAA stencil regression, eliminate HM_SPEC mask NIR-clone stalls, and add missing device capability queries | antigravity | P1 | 5/5 / 2/5 | heavy | no | GPU-08, GPU-12 |
| [INT-01](INT-01.md) | One integration pass onto the rtel06b baseline, kernel as a git tree, camera 1257 as private overlay | HK-tools/claude | - | 5 / 5 | heavy at the end (boot + smoke test), owner call test | yes: the call test before main moves | nothing |
| [TEL-12](TEL-12.md) | Eliminate in-kernel CommCenter binary patches (real ABM boot + native data-capable) | TEL-12/antigravity | P1 | 4/5 / 3/5 | heavy (CommCenter restarts + RAM-boots) | yes (SIM PIN unlock after RAM-boots; final call/SMS/data smoke confirmation if needed) | nothing |
| [TEL-13](TEL-13.md) | Status bar missing cellular item (cellularRadioCapabilityEnabled = NO) | TEL-13/antigravity | - | 3/5 / 3/5 | light (oslog CommCenter + SpringBoard, possible kernel/DT/baseband check) | no | nothing |
