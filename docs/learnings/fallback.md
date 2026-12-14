# Learnings: fallback

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn fallback --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-02 01:19 · GPU-05/claude · rdsp01a (0944DF45) · observed
A CollectionsPoster 'crash trip' to SweetMetal2 follows 3 backboardd restarts (sweetctl render) within 120 s: its exits line up with exec sweetctl and there is no CRASH line. Repeated respring tests trip it; pa fallback clear (owner) undoes it.
Evidence: GPU-05: klog-1796146050 lines 1066515-1074000; trips 2026-12-01 21:58/22:10/23:20 UTC

### L2 · 2026-12-14 11:19 · PWR-14/antigravity · rtr-0071 (F5BFA842) · observed
Non-backboardd daemons (mediaserverd, CollectionsPoster) killed by SIGKILL (jetsam/launchd/syssleep) write no NAME-*.ips report; m2shim.m now marks reportless non-backboardd exits 'k' (not counted) when zero Metal .ips reports exist in the window, while backboardd keeps reportless counting for GPU hang recovery (PWR-14).
Evidence: m2shim_test 0 failures + mediaserverd 3x reportless kills in 16 s during 2026-12-14 syssleep storm
