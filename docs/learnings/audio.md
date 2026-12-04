# Learnings: audio

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn audio --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-04 17:42 · MED-06/antigravity · rmed06e (3668B21C) · observed
CS35L41 ASP bypass speaker balance & gain staging: sweet_guard +12 dB pre-gain + 200 Hz HPF with below=160 (-20 dB) caused peak-limiter scratchiness and hollow bass; setting below=48 (-6 dB), guard_gain=0, guard_hpf=0 and lowering 0x40 (top under-display Surface transducer) analog gain to 5 (5.5 dB, -12 dB vs bottom 0x41 at 17 / 17.5 dB) gives clean, loud, balanced audio while keeping gain=17 on 0x40 during TEL-04 handset-only calls.
Evidence: rmed06e owner listening sign-off; sweet_cs35l41.c + sweet_sound.c
