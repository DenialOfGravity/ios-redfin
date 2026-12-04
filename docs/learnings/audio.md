# Learnings: audio

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn audio --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-04 17:42 · MED-06/antigravity · rmed06e (3668B21C) · observed
CS35L41 ASP bypass speaker balance & gain staging: sweet_guard +12 dB pre-gain + 200 Hz HPF with below=160 (-20 dB) caused peak-limiter scratchiness and hollow bass; setting below=48 (-6 dB), guard_gain=0, guard_hpf=0 and lowering 0x40 (top under-display Surface transducer) analog gain to 5 (5.5 dB, -12 dB vs bottom 0x41 at 17 / 17.5 dB) gives clean, loud, balanced audio while keeping gain=17 on 0x40 during TEL-04 handset-only calls.
Evidence: rmed06e owner listening sign-off; sweet_cs35l41.c + sweet_sound.c

### L2 · 2026-12-04 17:42 · MED-06/antigravity · rmed06e (3668B21C) · observed
CS35L41 Halo DSP (opt-in kern.sweet_amp_dsp=1): both redfin amps are REVID 0xb2; WMFW + per-transducer WMDR (.bin) + /persist audio.cal load cleanly (HALO_STATE=0x2, 48 kHz, CAL_SET_STATUS=2, T ~31-34 C, zero BDLOG/VPBR/VBBR/STRMARB faults), and CAL_SET_STATUS is readback-only (1=default, 2=applied). However ASPRX1->DSP1->DSP1TX1 outputs ~18-20 dB quieter than ASPRX1->DAC even with CSPL_ENABLE=0; CSPL_OVERSIGHT_GAIN=0x100000 is read-only Q20 1.0.
Evidence: rmed06c/rmed06d live register A/B (0x41 DAC_PCM1_SRC=0x08 vs 0x40=0x32)
