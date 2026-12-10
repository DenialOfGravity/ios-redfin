# KMV-09: Native kernel IOAudio2 driver and VideoToolbox encoder slot (retire RedwoodAudio audio/haptics and vtvenc injection)

| | |
|---|---|
| State | doing |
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
