# Learnings: cellular

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn cellular --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-04 23:31 · TEL-12/antigravity · rtel12d (8B44402C) · observed
sweet_cc_datacap (CommCenter 20H392 offset 0x3cb48c, patch 1156) is an uncalled DataAPNSettings primary vtable +0x460 stub, not vf438 (0x100b3a82c checkActivationStatusBeforeActivate). Cellular data activates natively on cold boot with kern.sweet_cc_datacap=0 and unmodified CommCenter (CS_VALID=1 CS_DEBUGGED=0).
Evidence: rtel12d (837d3ca1, kern.uuid 8B44402C-39D3-37DA-B171-588113F54FFB): CommCenter[100] csflags=0x26000001, dp stage 2 ip 10.29.67.115, cellular_connect_ok=1 to 1.1.1.1:80
