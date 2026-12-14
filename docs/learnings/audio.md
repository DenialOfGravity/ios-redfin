# Learnings: audio

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn audio --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-04 17:42 · MED-06/antigravity · rmed06e (3668B21C) · observed
CS35L41 ASP bypass speaker balance & gain staging: sweet_guard +12 dB pre-gain + 200 Hz HPF with below=160 (-20 dB) caused peak-limiter scratchiness and hollow bass; setting below=48 (-6 dB), guard_gain=0, guard_hpf=0 and lowering 0x40 (top under-display Surface transducer) analog gain to 5 (5.5 dB, -12 dB vs bottom 0x41 at 17 / 17.5 dB) gives clean, loud, balanced audio while keeping gain=17 on 0x40 during TEL-04 handset-only calls.
Evidence: rmed06e owner listening sign-off; sweet_cs35l41.c + sweet_sound.c

### L2 · 2026-12-04 17:42 · MED-06/antigravity · rmed06e (3668B21C) · observed
CS35L41 Halo DSP (opt-in kern.sweet_amp_dsp=1): both redfin amps are REVID 0xb2; WMFW + per-transducer WMDR (.bin) + /persist audio.cal load cleanly (HALO_STATE=0x2, 48 kHz, CAL_SET_STATUS=2, T ~31-34 C, zero BDLOG/VPBR/VBBR/STRMARB faults), and CAL_SET_STATUS is readback-only (1=default, 2=applied). However ASPRX1->DSP1->DSP1TX1 outputs ~18-20 dB quieter than ASPRX1->DAC even with CSPL_ENABLE=0; CSPL_OVERSIGHT_GAIN=0x100000 is read-only Q20 1.0.
Evidence: rmed06c/rmed06d live register A/B (0x41 DAC_PCM1_SRC=0x08 vs 0x40=0x32)

### L3 · 2026-12-09 09:57 · KMV-03/mcp · rkmv03a (93D988E4) · observed
ADSP sensors PD FastRPC apps_std (pd=2) makes 0 INIT_MMAP/apps_mem calls and 0 runtime calls after its ~1.8s boot burst (~1504 RPCs), but is NOT read-only at boot: it writes temp.json and frenames ~108 registry items under /mnt/vendor/persist/sensors/registry, and requires tcs3701*/lsm6dsr*/sns_* sorted first in opendir so CHRE sar.cc does not fatal-timeout. Now served in-kernel by sweet_adsp.c (kern.sweet_fastrpc_kernel=1).
Evidence: KMV-03 2026-12-09: 169-boot fastrpcd.log audit + rkmv03a (93D988E4) kern.sweet_fastrpc_stats calls=1504 err=0 opens=266 reads=360 writes=132 stats=163 dirs=3 renames=108, 6/6 SEE sensors online

### L4 · 2026-12-14 14:33 · KMV-09/gemini · rkmv09c (7A281597) · observed
iOS 16.7 CoreAudio IOAudio2 ABI quirks (verified from CoreAudio.framework + live HALS_IOA2Device): (1) device control array key is 'controls' (not 'control list'); (2) 'wants input trap' / 'wants output trap' OSBooleans must be true or AMCP::IOAudio2::Engine skips IOConnectTrap6; (3) Trap 0 (DoIO) arg2 is numFrames (not streamID): (isInput, numFrames, sampleTime_hi, sampleTime_lo, hostTime_hi, hostTime_lo); (4) IOAudio2Device::setProperties() must accept 'exclusive access owner' (hog mode, init -1) or VirtualAudio.plugin rejects the device with 0xE00002C7; (5) sample rates, min/max sample rates, and volume range-map 'start db value'/'db per step' are 64-bit signed 32.32 fixed-point; (6) StartIOWithFlags (sel 10) and StopIOWithFlags (sel 11) expect scalarOutputCount=1; (7) kernel IOAudio2NotificationMsg has a 32-byte mach_msg_header_t followed by pad(4)+count(4)+IOAudio2Notification(32B).
Evidence: KMV-09 Piece C disassembly of 16.7 CoreAudio.framework and live verification on rkmv09b/rkmv09c
