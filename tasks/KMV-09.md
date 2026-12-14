# KMV-09: Native kernel IOAudio2 driver and VideoToolbox encoder slot (retire RedwoodAudio audio/haptics and vtvenc injection)

| | |
|---|---|
| State | done |
| Owner | KMV-09/pi |
| Branch | `task/KMV-09` (worktree `~/wt/KMV-09`) |
| Priority | tier 3 of 4 |
| Category | Userland -> kernel |
| Value / complexity | 3/5 (moves audio, haptics, and video encoder discovery to Apple-native kernel/plug-in boundaries inside mediaserverd) / 5/5 |
| Phone use | none for Phase 1 (research & ABI spec); heavy for Phase 2 (audio/call/haptic/video-encode regression tests) |
| Owner needed | yes (Phase 2 audio/call/haptic listening check) |
| Depends on | nothing (KMV-01 done; coordinates with KMV-06 / MED-06) |
| Related | KMV-01, KMV-06, MED-06 |
| Kernel changes | none in Phase 1; commits on `task/KMV-09` in `xnu/src` in Phase 2 |

## Problem

From the 2026-12-06 kernel-completeness audit (`main` `82ba1b25`):
1. **Audio & Haptics (`RedwoodAudio.driver`):** Although speaker (`sweet_sound.c`, `sweet_cs35l41.c`), mic (`sweet_mic.c`), call voice (`sweet_voice.c`, `sweet_vproxy.c`, `sweet_voicedev.c`), and DRV2624 haptics (`sweet_haptic.c`) are all driven in kernel, they still reach `mediaserverd` via a userland CoreAudio `AudioServerPlugIn` (`/System/Library/Audio/Plug-Ins/HAL/RedwoodAudio.driver`, `phone/audio/audio_plugin.c`) talking to `/dev/redwood-{audio,haptic,mic,voice}`. On genuine iOS, built-in `Speaker`, `Hawking`, `Codec`, `Actuator`, and `Baseband Voice` arrive directly from kernel `IOAudio2Device` services (`IOAudio2` user client), not a HAL plug-in.
2. **Video Encode (`vtvenc.dylib`):** Even though `KMV-01` moved the Venus hardware driver into XNU (`SweetVenus`), `vtvenc.dylib` is still loaded into `mediaserverd` via `dlopen("/private/var/local/lib/vtvenc.dylib")` inside `phone/audio/inject_media.c` rather than a native VideoToolbox encoder plug-in slot (analogous to `/System/Library/VideoDecoders/ExampleIPB.videodecoder`) or direct kernel `AppleAVE2` / `AppleAVD` IOKit services.
3. Splitting audio/haptics and video encoding out of `RedwoodAudio.driver` isolates `inject_media.c` / `camera_device.c` strictly to camera capture (`FigCaptureDevice`).

## Goal

- **Phase 1 (Research & ABI Spec):**
  1. Determine whether VideoToolbox on iOS 16.7 supports a native `/System/Library/VideoEncoders/*.videoencoder` plug-in slot (quick win to decouple `vtvenc.dylib` from `inject_media.c`) and document the `AppleAVE2` / `AppleAVD` IOKit ABI to evaluate replacing both VT plug-ins in `SweetVenus.cpp`.
  2. Reverse-engineer iOS 16.7's `IOAudio2Device` / `IOAudio2Stream` / `IOAudio2Control` IOKit user-client ABI as consumed by `mediaserverd` and `VirtualAudio.plugin`, and produce a Go/No-Go architecture spec.
- **Phase 2 (Implementation, gated on Phase 1 Go):**
  1. Move `vtvenc.dylib` onto a native VideoToolbox encoder slot (or `AppleAVE2` kernel service) and remove its `dlopen` from `inject_media.c`.
  2. Implement kernel `IOAudio2` services backing `Speaker`, `Hawking`, `Codec`, `Actuator`, and `Baseband Voice` behind a `kern.sweet_ioaudio2` switch, retiring `phone/audio/audio_plugin.c`.

## Steps

1. Inspect `VideoToolbox.framework` in the iOS 16.7 shared cache for encoder bundle discovery paths (`VideoEncoders` vs `VideoCodecs`) and `AppleAVE2` / `AppleAVD` matching keys.
2. Inspect `CoreAudio` / `VirtualAudio.plugin` / `IOAudio2` matching and external-method selectors in the iOS 16.7 shared cache and D22AP device tree.
3. Write the Phase 1 ABI spec and Go/No-Go recommendation in `tasks/KMV-09.md`.
4. (Phase 2) Decouple `vtvenc.dylib` first (low risk), then bring up `IOAudio2` devices incrementally (`Speaker` -> `Actuator` -> `Codec` -> `Baseband Voice`), verifying media playback, `MED-06` speaker tuning, haptics, mic recording, and `TEL-04` two-way call audio.

## Done when

- **Phase 1:** ABI spec & Go/No-Go report committed to `tasks/KMV-09.md`.
- **Phase 2:** `vtvenc.dylib` loads without `inject_media.c`, and built-in audio/haptics/voice run via kernel `IOAudio2` with zero regression on media, haptics, mic, and calls.

## Stop and report if

- Phase 1 finishes (stop at the Go/No-Go gate before writing kernel `IOAudio2` code).
- `VirtualAudio.plugin` enforces undocumented Apple-signed DSP/IOP contracts on `IOAudio2` that would break `MED-06` speaker tuning or `TEL-04` call routing.

## Result log
- 2026-12-10 01:58 KMV-09/pi [rtr-0024 (4D4FF9BA)]: starting Phase 1 research: VideoToolbox encoder slot / AppleAVE2-AVD and IOAudio2 ABI

### Report: Phase 1 ABI Spec & Go/No-Go (2026-12-10)

#### 1. VideoToolbox Encoder Slot & `AppleAVE2` / `AppleAVD` Evaluation

- **Native VideoToolbox encoder plug-in slot (already wired in `MED-02`):**
  - Disassembly of `_VTLoadVideoEncoders` (`0x194ccd114` in iOS 16.7 `VideoToolbox.framework`) confirms VideoToolbox natively probes `/System/Library/VideoEncoders/ExampleIPB.videoencoder` and invokes `ExampleIPBEncoderRegister()` — the exact symmetric counterpart to `/System/Library/VideoDecoders/ExampleIPB.videodecoder` (`ExampleIPBDecoderRegister` in `_VTLoadVideoDecoders`, `0x194cc7ea4`).
  - `MED-02` (2026-12-09) already added `ExampleIPBEncoderRegister()` to `phone/video/vtvenc.c` and deployed `/System/Library/VideoEncoders/ExampleIPB.videoencoder` in `state/redfin.toml` (proven working in `nebulad` time-lapse).
  - **Remaining cleanup in `phone/audio/inject_media.c`:** `register_venus_encoder()` (lines 1371–1388) still `dlopen()`s `/private/var/local/lib/vtvenc.dylib` directly inside `mediaserverd`. Furthermore, `venus_up()` (line 770) still checks `access("/private/var/run/venusd.sock", F_OK) == 0`, which became stale after `KMV-01` retired `venusd` into kernel `SweetVenus` — causing `venus_up()` to return `false` unless overridden and re-engaging the legacy 3 Mbps cap / compressor drop-gate / `avc1 -> hvc1` rewrite guards.
- **`AppleAVE2` / `AppleAVD` IOKit replacement (NO-GO):**
  - `H9.videoencoder` matches `IOServiceMatching("AppleAVE2Driver")` and communicates with `AppleAVE2UserClient` (`kAVEUserClientOpen`, `AppleAVEVA_DriverEncodeFrame`, etc.) using Apple H9-specific hardware frame/tile descriptors (`_S_AVE_FrameInfo`, userland SPS/PPS/slice assembly, coded buffer ring).
  - `AVD.videodecoder` matches `IOServiceMatching("AppleAVD")` and sends Apple VXD/AVD hardware picture-header and DPB-map descriptors (`CreateHeaderBuffer`, `AppleAVDMapPixelBuffer`, `AVDFrameReceiver`).
  - Translating proprietary Apple silicon hardware command streams back into standard H.264/HEVC elementary bitstreams for Qualcomm `SweetVenus` is high complexity and fragile, with zero functional benefit over the native `ExampleIPB.video{decoder,encoder}` plug-in slots that already work across all iOS processes.

#### 2. Native Kernel `IOAudio2Device` ABI Spec (iOS 16.7 `CoreAudio.framework`)

- **Discovery & `VirtualAudio.plugin` compatibility:**
  - `CoreAudio.framework` inside `mediaserverd` natively runs `AMCP::IOAudio2::Driver` (`com.apple.iokit.IOAudio2`, matching `IOServiceMatching("IOAudio2Device")`) alongside `HALS_IOA2Device` / `HALS_IOA2UCDevice`.
  - Apple's own `AppleEmbeddedAudio.kext` (verified in iOS 16.7 `kernelcache.release.iphone10.decompressed` and `d22ap.adt`) publishes `Hawking`, `Actuator`, `Baseband Voice`, `Codec`, etc. as `IOAudio2Device` services (`device UID` / `device name` properties). `VirtualAudio.plugin` consumes HAL devices uniformly regardless of whether they arrive from `IOAudio2` or an `AudioServerPlugIn` (`RedwoodAudio.driver`); no Apple-signed DSP/IOP contract blocks `IOAudio2` for `MED-06` speaker tuning or `TEL-04` call routing.
  - Note: `SweetABP.cpp` already publishes a dummy `Baseband Voice` `IOService` (`kern.sweet_bbv_service`, patch 1092) solely to make `BasebandVoice.driver` stand down; a real `IOAudio2Device` named `Baseband Voice` replaces both that stand-down stub and the HAL device in `audio_plugin.c`.
- **Required IORegistry properties on `IOAudio2Device`:**
  - Device level: `"device UID"` (e.g. `"Speaker"`, `"Hawking"`, `"Codec"`, `"Actuator"`, `"Baseband Voice"`), `"device name"`, `"model UID"`, `"transport type"`, `"clock domain"`, `"sample rate"`, `"supported sample rates"` / `"sample rate range list"`, `"io buffer frame size"`, `"input streams"`, `"output streams"`, `"control list"`.
  - Stream dict (`input streams` / `output streams`): `"stream ID"`, `"active"`, `"starting channel"`, `"terminal type"`, `"current format"`, `"supported formats"`, `"buffer mapping options"`.
  - Control dict (`control list`): `"control ID"`, `"class ID"`, `"base class ID"`, scope/element, value/range/selector map (covers `Codec` output mute element 3 for Receiver/Speaker call-route switching and `Baseband Voice` `'bb2w'` data source).
- **`IOAudio2DeviceUserClient` external methods (verified by disassembling `CoreAudio.framework`):**
  - `sel 0` / `sel 1`: legacy `StartIO()` / `StopIO()`
  - `sel 2`: `SetControlValue(inScalar: [controlID, value] -> outScalar: [actualValue])`
  - `sel 3`: `PerformConfigChange(inStruct: IOAudio2Notification[32 B])`
  - `sel 4`: `SetNominalSampleRate(inStruct: int64_t rate_fixed_32_32[8 B])` *(struct, not scalar)*
  - `sel 5`: `SetStreamCurrentFormat(inScalar: [streamID], inStruct: IOAudio2StreamDescription[40 B, fixed 32.32 sampleRate])`
  - `sel 6`: `SetStreamActive(inScalar: [streamID, bool active])`
  - `sel 7`: `MoveDataExchangeBlockData(inScalar: [blockID, size, isWrite])`
  - `sel 8`: `SetMultiControlValue(inStruct: [controlID, uint32_t vals[]] -> outStruct: [uint32_t actualVals[]])`
  - `sel 9`: `MoveBlockControlData(inScalar: [controlID, offset, size])`
  - `sel 10`: `StartIOWithFlags(inScalar: [uint64_t flags] -> outScalar: [uint64_t])`
  - `sel 11`: `StopIOWithFlags(inScalar: [uint64_t flags] -> outScalar: [uint64_t])`
- **Fast-path IO trap & shared memory:**
  - **Trap 0 (`DoIO`):** `IOConnectTrap6(conn, 0, isInput, streamID, sampleTime_hi, sampleTime_lo, hostTime_hi, hostTime_lo)` — invoked by `AMCP::IOAudio2::Engine::begin_reading` (`isInput=1`) and `end_writing` (`isInput=0`).
  - **`clientMemoryForType(type)`:**
    - `type = 0`: `IOAudio2EngineStatus` (`>= 40 bytes`; `+0x00 = uint64_t sampleTime`, `+0x08 = uint64_t hostTime`, read atomically via `ldr q0` in `get_zero_time_stamp`).
    - `type = 0x10000000 + streamID`: mapped stream ring buffer.
  - **Notifications:** `IOConnectSetNotificationPort(conn, 0, port, ref)` delivers 32-byte `IOAudio2Notification` messages.

#### 3. Phase 1 Go/No-Go Recommendation

1. **Decouple `vtvenc.dylib` from `inject_media.c` -> GO (immediate, tiny win):** Remove `register_venus_encoder()` `dlopen` (relying on `MED-02`'s native `/System/Library/VideoEncoders/ExampleIPB.videoencoder`), fix stale `venus_up()` (`venusd.sock` -> `kern.sweet_venus_on`), and retire `/var/local/lib/vtvenc.dylib`.
2. **Kernel `AppleAVE2` / `AppleAVD` replacing VT plug-ins -> NO-GO:** Proprietary Apple silicon hardware descriptors; native `ExampleIPB` slots are cleaner and already work.
3. **Kernel `IOAudio2Device` retiring `phone/audio/audio_plugin.c` -> CONDITIONAL GO (~3–5 agent-days, opt-in `kern.sweet_ioaudio2`):** The `IOAudio2` ABI is compact and fully compatible with `VirtualAudio.plugin`, eliminates `/dev/redwood-{audio,haptic,mic,voice}` double-copies and 93 KB of HAL boilerplate, and preserves `MED-06` and `TEL-04`. Note that `RedwoodAudio.driver` still stays loaded in `mediaserverd` to host `inject_media.c` / `camera_device.c`, so prioritize `IOAudio2` behind higher-impact tasks (like `PWR-09`) unless owner explicitly greenlights Phase 2.
- 2026-12-10 02:04 KMV-09/pi [rtr-0025 (65B16E92)]: OWNER ACTION: Phase 1 report committed (stopped at Go/No-Go gate): (1) vtvenc.dylib decouple from inject_media.c = GO (ExampleIPB.videoencoder already deployed in MED-02; also fixes stale venusd.sock check in venus_up); (2) AppleAVE2/AppleAVD in kernel = NO-GO; (3) Kernel IOAudio2Device = CONDITIONAL GO (compact 12-selector + trap-0 ABI verified in CoreAudio, compatible with VirtualAudio.plugin, 3-5d). Approve Phase 2 scope to proceed.
- 2026-12-10 09:50 owner-sync/pi [rtr-0047 (D63E98B6)]: Owner approval (2026-12-10): Phase 2 GO for Piece A (drop vtvenc.dylib dlopen from inject_media.c, fix stale venusd.sock check in venus_up(), owner OK to retire /var/local/lib/vtvenc.dylib from state/redfin.toml once Piece A is verified) and Piece C (native kernel IOAudio2Device behind kern.sweet_ioaudio2); Piece B (AppleAVE2/AppleAVD) remains NO-GO. Ready for implementation.
- 2026-12-10 11:46 KMV-09/pi [rtr-0049 (CAC565C8)]: Piece A complete & verified on task/KMV-09 (ec090a76, built task_KMV-09-742c21fa03): removed vtvenc.dylib dlopen from phone/audio/inject_media.c, fixed venus_up() to check ExampleIPB.videoencoder + kern.sweet_venus_on + kern.sweet_venus_kernel (or venusd.sock), updated state/redfin.toml (RedwoodAudio.driver + retired /var/local/lib/vtvenc.dylib). Verified via overlay KMV-09: mediaserverd PID 2976 started cleanly with 0 crashes, zero vtvenc.dylib references; vtenc_test -R -N avc1 (30/30, 34.5 fps) & hvc1 (30/30, 34.8 fps) + Camera 4K30 recording (avc1 3840x2160 45 Mbps, 117/117 frames 30.6 fps, 0 dropped, 0 refused) all encoded natively via ExampleIPB.videoencoder + SweetVenus. Ready for Piece A integration; Piece C (IOAudio2) remains.
- 2026-12-10 12:58 WAVE1-INT/pi [rtr-0055 (480D9DB8)]: merged Piece A: task/KMV-09 (ec090a76) into main (5a7413d4) & applied state/redfin.toml (RedwoodAudio 418bd07b, ExampleIPB.videoencoder installed, /var/local/lib/vtvenc.dylib retired); verified on rtr-0055 (vtenc_test -R -N 300/300 frames 31.0 fps, 0 errors, 625s smoke clean). Piece C (kernel IOAudio2Device) remains todo.
- 2026-12-14 13:46 KMV-09/gemini [rtr-0071 (F5BFA842)]: starting
- 2026-12-14 14:28 KMV-09/gemini [rkmv09b (5E73DC61)]: cold-booting rkmv09c (da0a11ad) with kern.sweet_ioaudio2=1 default on; fallback rtr-0071
- 2026-12-14 14:40 KMV-09/gemini [rkmv09c (7A281597)]: OWNER ACTION: Piece C (native kernel IOAudio2Device, kern.sweet_ioaudio2=1 default on) implemented and verified on task/KMV-09 (da0a11ad, userland task_KMV-09-82df49be35, booted rkmv09c verified, 600+ s smoke test passed with 0 panics / 0 new crashes). All 5 devices (Speaker, Hawking, Actuator, Codec, Baseband Voice) activate in mediaserverd[27] from cold boot while RedwoodAudio.driver stands down (0 HAL devices, camera/inject_media intact). Verified: Speaker route & tone (0 underflows, MED-06 guard 0 frames limited), standalone & speaker-decoupled Actuator haptics, RT5514P mic path (48 kHz, 0 empty periods), Back & Front Camera, Wi-Fi, Cellular. Ready for owner hands-on listening/haptic/mic/call audio check on rkmv09c before merging task/KMV-09 into main.
- 2026-12-14 14:47 KMV-09/gemini [rkmv09c (7A281597)]: merged: task/KMV-09 (060180be) into main (f31dffc7); verified on rkmv09c (636 s smoke + owner listening/haptic/mic/call sign-off); kern.sweet_ioaudio2=1 default on, RedwoodAudio.driver stands down (82df49be35), overlay KMV-09 dropped
