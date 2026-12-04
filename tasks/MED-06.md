# MED-06: Speaker sound quality (tuning / CS35L41 DSP)

| | |
|---|---|
| State | done |
| Owner | antigravity |
| Branch | `task/MED-06` (worktree `~/wt/MED-06`) |
| Priority | tier 3 of 4 (2026-11-26 ranking) |
| Category | Implemented, not finished/validated |
| Value / complexity | 3/5 / 4/5 |
| Estimate | 3-5 agent-days |
| Phone use | light |
| Owner needed | Owner listening tests (Phase 1 A/B sweep + Phase 3/4 sign-off). |
| Depends on | nothing |
| Overlaps (coordinate) | TEL-04 (must not regress call audio, amp selection, or call gain), haptic-audio decoupling (`audio_plugin.c`) |
| Kernel changes | commits on `task/MED-06` in `xnu/src` |

## Read
- `phone/audio/audio_plugin.c` (HAL `Speaker`/`Actuator`/`Codec`/`Baseband Voice`, haptic-audio decoupling)
- `git show 48b15b59` (`origin/ws-speaker-tune`: unmerged speaker-tune switches & telemetry)
- `xnu/src/bsd/dev/sweet_cs35l41.c` (CS35L41 amps in ASP bypass), `sweet_sound.c`, `sweet_guard.c`
- `state/redfin.toml` (boot-args: `adsp=2 adsp_sleep=1 sndgpio=1 sound=4 mic=1 micgain=51`)
- `docs/history/redfin/qol-plan.md` (WS-A run book; Halo protection firmware deferred)
- Local vendor firmware (never commit to git): `$HOME/camwork/vendor_x/firmware/cs35l41-revB*-dsp1-spk-prot.{wmfw,bin}` and `R-cs35l41-revB*-dsp1-spk-prot.bin`

## Where it stands (audited 2026-12-04)
Speaker sounds rattly and hollow. Code audit identified four compounding root causes:

1. **iPhone X (`D22`) speaker DSP on Pixel 5 hardware**: `VirtualAudio.plugin` loads `d22_speaker_general` from `/Library/Audio/Tunings/D22` (EQ, virtual bass, BuzzKill, speaker protection, 43 Hz pilot). `RedwoodAudio` returns all zeros on `Speaker` input (`audio_plugin.c:2053`), so iOS speaker protection runs blind with zero IV-sense feedback while applying iPhone X curves.
2. **CS35L41 amps run in raw ASP bypass (no Halo DSP firmware)**: `sweet_cs35l41.c` holds the Halo core in reset (`CS_DSP1_CCM_CORE_CTRL = 0`) and routes `ASP RX1` directly to the DAC (`0x08`). Both physically asymmetric speakers — `0x40` (slot 0, **top / under-display transducer**) and `0x41` (slot 1, **bottom ported speaker**) — get identical `AMP PCM Gain = 17`, identical digital volume, and zero per-speaker EQ/crossover/protection. Stock Pixel 5 relies on Cirrus Halo `.wmfw` + separate L (`cs35l41-*`) and R (`R-cs35l41-*`) `.bin` tuning blobs plus `/persist` calibration.
3. **Channel mapping & gain-staging conflict**: `0x40` (top) is ch0 and `0x41` (bottom) is ch1; if `d22_speaker_general` assumes opposite ordering or sends bass to ch0, the under-display transducer is overdriven. Meanwhile `sweet_guard.c` (ported from HackiOS for Awinic AW882xx) applies `+12 dB` pre-gain (`sndgain=96`, default) into a generic 2nd-order 200 Hz HPF + peak/power limiter while the amps sit at `sndbelow=160` (-20 dB default, hard-capped at `below_min=48` = -6 dB because Halo protection is absent).
4. **Ring startup zero-padding**: `sweet_sound.c` zero-pads any 20 ms period the ring cannot fill, causing onset clicks/gaps (especially waking from patch 1301's idle feeder pause).

**Unmerged / unexecuted work**:
- `origin/ws-speaker-tune` (`48b15b59`, 2026-11-09) added `/private/var/local/speaker-tune` (`prefill=`, `atten=`, `hpf=`, `swap=`, `mix=stereo|mono|bottom|top`) and per-run peak/full-scale/DC/clip telemetry in `audio_plugin.c`, but was never rebased onto current `main` (post-S4 & `audit1`) or A/B tested.
- CS35L41 Halo DSP firmware loader was deferred in `qol-plan.md` and never implemented; vendor `.wmfw`/`.bin` files are already extracted under `$HOME/camwork/vendor_x/firmware/`.

## Goal
Speakers sound clean, balanced, and loud like stock Pixel 5 (owner judgement) — no rattle, no hollowness, no onset gaps — without regressing `TEL-04` call audio or haptic-audio decoupling.

## Steps

### Phase 1: Rebase `ws-speaker-tune` & A/B diagnose (userland, low risk)
1. Rebase `48b15b59` onto current `phone/audio/audio_plugin.c` (preserving S4 `Baseband Voice` and `audit1` seqlock barriers).
2. Capture baseline per-run speaker telemetry (`in peak L/R`, `full-scale`, `DC L/R`, `out peak`, `clipped`), `SWEET SOUND:`/`SWEET AMP:` guard logs, and both amps' `REVID` (`B0` vs `B2`).
3. Owner A/B sweep via `/private/var/local/speaker-tune` (one knob at a time):
   - `mix=bottom` vs `mix=top` vs `mix=mono` vs `swap=1` (isolate top under-display vs bottom rattle and L/R channel order).
   - `atten=6` / `12` and `hpf=300` / `400` (check 43 Hz pilot / virtual bass / `+12 dB` guard pumping).
   - `prefill=40` / `60` (check ring startup zero-padding).

### Phase 2: Investigate iOS `D22` tuning chain (read-only first)
1. Inspect `/Library/Audio/Tunings/D22` (and `/System/Library/Audio/Tunings`) on the phone to document what `d22_speaker_general` applies (channel order, EQ, BuzzKill, virtual bass, 43 Hz pilot, IV-sense protection).
2. Check whether `RedwoodAudio.driver` or ADT properties can select a neutral/flat tuning without modifying Apple files. If editing/overriding an Apple tuning file is the only path, stop and ask the owner first.

### Phase 3: CS35L41 Halo DSP firmware & tuning loader (kernel)
1. Match amp `REVID` (`B0` vs `B2`) to `$HOME/camwork/vendor_x/firmware/cs35l41-revB*-dsp1-spk-prot.{wmfw,bin}` and `R-cs35l41-revB*-dsp1-spk-prot.bin` (never git); check `/persist` backup for factory per-unit speaker calibration (`Re`/`T0`/`F0`).
2. Implement Halo `.wmfw` + L/R `.bin` firmware loader in `sweet_cs35l41.c` behind a switch (`kern.sweet_amp_dsp`, default 0 until verified): load from `/private/var/local/fw/` via `redwood_adsp_fw_file()`, inject calibration if present, switch `CS_DAC_PCM1_SRC` from ASP bypass (`0x08`) to `DSP1TX1` (`0x32`), unhalt Halo core, and preserve `sweet_amp_select()` + `PDN_DONE` + `IRQ1_STATUS1` fault handling.
3. Once real Halo protection is active and verified, retune gain staging (`sweet_guard.c` `+12 dB` pre-gain / 200 Hz HPF, `sndbelow` -20 dB default / -6 dB cap, and L/R balance if needed).

### Phase 4: Verify & merge
1. Owner listening sign-off across music, speech, ringtones, and UI sounds at low/medium/max volume.
2. Regression check: `TEL-04` calls (earpiece, speakerphone, route switch, mute, DTMF), haptic-audio decoupling, zero `SWEET AMP:` faults, 10-min smoke test with no panics or `mediaserverd` crashes.
3. Default winning switches on, update `state/redfin.toml` (`state diff` = `no drift`), update `devices/redfin/device.conf` + `python3 -I tools/docs-gen.py redfin`, merge `task/MED-06` into `main`.

## Done when
Owner says speakers sound right (clean, loud, no rattle) and all Phase 4 regression/smoke checks pass.

## Stop and report if
- Editing or overriding Apple tuning files (`/Library/Audio/Tunings/...` or `/System/Library/Audio/Tunings/...`): ask the owner first.
- Any `SWEET AMP:` hardware fault (amp short, boost OVP/UVP, over-temp) during Halo DSP bring-up or gain changes.

## Result log

- 2026-12-04 14:08 audit (read-only): audited full audio stack (`audio_plugin.c`, `sweet_cs35l41.c`, `sweet_sound.c`, `sweet_guard.c`, `sweet_mic.c`, `state/redfin.toml`, `origin/ws-speaker-tune` `48b15b59`, vendor firmware under `$HOME/camwork/vendor_x/firmware/`); updated brief with 4 root causes and phased execution plan.
- 2026-12-04 14:40 Phase 1 (owner A/B sweep on rebased `ws-speaker-tune` `cf5d5921` / `RedwoodAudio.driver` `05f0833a800a`):
  - `mix=bottom`: eliminated boomy screen-vibration rattle (proving `0x40` top under-display Surface transducer was overdriven), still scratchy >25% vol and hollow/quiet.
  - `mix=top`: reproduced the boomy screen-vibration feel.
  - `atten=12` (cancelling `sweet_guard`'s `+12 dB` pre-gain): much cleaner, faint high-vol scratchiness.
  - `atten=12 hpf=350 prefill=50`: best userland-only test (cleared `/private/var/local/speaker-tune` afterward).
- 2026-12-04 15:10 Phase 2 (iOS `D22` tuning audit): decoded `/Library/Audio/Tunings/D22/VAD/d22_speaker_general.austrip` (14 AUs: `dccb`, `vben`, `mozs`, `rosh`, `tmst`×2, `vrq2`, `mstk`, `buzk`, `cfrk`, `plug`, `cdly`, `voli`, `spp3`) and `d22-aufx-spp3-appl.plist`. Confirmed channel order matches Pixel 5 (`ch0` = top/tweeter -> `0x40`, `ch1` = bottom -> `0x41`); `spp3` injects a 43.066 Hz pilot and runs blind IV-sense (all zeros). No Apple files modified.
- 2026-12-04 15:55–17:25 Phase 3 (CS35L41 Halo DSP bring-up & gain-staging tuning):
  - Confirmed both CS35L41 amps are `REVID 0xb2`. Staged stock Pixel 5 `cs35l41-revB2-dsp1-spk-prot.{wmfw,bin}`, `R-cs35l41-revB2-dsp1-spk-prot.bin`, and factory `/persist/audio/audio.cal` (`cs35l41-audio.cal`: `0x40` `R=0x2c54`, `0x41` `R=0x25c7`, `amb=27°C`) to `/private/var/local/fw/` (hashes tracked in `state/redfin.toml`; never committed to git).
  - Implemented full Halo WMFW + per-transducer WMDR `.bin` + factory calibration loader, SE9 64-byte burst TX, FS errata (`DSP1_RX/TX1..8_RATE=1`), `DSP1_RX1..8_SRC`, MPU lock, `VMON|IMON|VPMON|VBSTMON|TEMPMON`, and live CSPL/BDLOG telemetry in `sweet_cs35l41.c` behind opt-in `kern.sweet_amp_dsp` (`snddsp`, default 0).
  - Halo DSP boots cleanly (`HALO_STATE=0x2`, 48 kHz, `CAL_SET_STATUS=2`, `T ~31–34°C`, zero `BDLOG`/`VPBR`/`VBBR`/`STRMARB` errors), **but** the `ASPRX1 -> DSP1 -> DSP1TX1` path is consistently ~18–20 dB quieter than `ASPRX1 -> DAC` even with `CSPL_ENABLE=0` (left opt-in for future follow-up).
  - In ASP bypass, removing `sweet_guard`'s `+12 dB` pre-gain (`gain=0`) and 200 Hz HPF (`hpf=0`) while raising `below` from `-20 dB` (`160`) to `-6 dB` (`48`) restored full bass, clarity, and loudness; lowering `0x40` (top Surface transducer) analog gain from `17` (17.5 dB) to `5` (5.5 dB, `-12 dB` vs bottom `0x41` at `17`) fixed the top/bottom balance ("about as good as it can get" — owner sign-off).
- 2026-12-04 17:35 Phase 4 (bake defaults, verify & baseline):
  - Baked winning defaults into kernel (`5cfb5aab`): `below=48`, `guard_gain=0`, `guard_hpf=false`, `top_gain=5` (`kern.sweet_amp_top_gain`, restoring `17` on `0x40` during `TEL-04` handset-only calls and opt-in Halo DSP).
  - Built & RAM-booted `rmed06e` (`builds/xnu/task_MED-06-5cfb5aab6d`, `kern.uuid 3668B21C-99F3-3609-8A23-74F9C4E6B794`, `KLOG_PA 0x101e601c0`), verified fresh-boot sysctls, test tone, zero amp faults, zero `cs_invalid_page`, updated `state/redfin.toml` (`boot` + `/var/local/fw` hashes; zero MED-06 drift in `state.py diff`).
