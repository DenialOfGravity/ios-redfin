# Learnings: boot

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn boot --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-11-30 22:29 · HK-tools/claude · rtel06b (67268D98) · observed
sctl kern.boottime prints the struct timeval as raw little-endian hex (first 8 bytes = seconds since epoch); sctl kern.uuid matches the LC_UUID of the build's kernel.development.sweet(.gz), which is how pa verifies boots.
Evidence: sctl kern.boottime -> 96af0d6b...; LC_UUID of builds/xnu/wq_TEL-06b-0599d53e0f kernel = 67268D98-... = live kern.uuid
