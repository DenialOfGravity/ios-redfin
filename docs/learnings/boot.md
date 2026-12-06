# Learnings: boot

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn boot --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-11-30 22:29 · HK-tools/claude · rtel06b (67268D98) · observed
sctl kern.boottime prints the struct timeval as raw little-endian hex (first 8 bytes = seconds since epoch); sctl kern.uuid matches the LC_UUID of the build's kernel.development.sweet(.gz), which is how pa verifies boots.
Evidence: sctl kern.boottime -> 96af0d6b...; LC_UUID of builds/xnu/wq_TEL-06b-0599d53e0f kernel = 67268D98-... = live kern.uuid

### L2 · 2026-11-30 22:48 · HK-tools/claude · rtel06b (67268D98) · observed
sweetctl reboot (on the phone, ssh) lands in fastboot while kern.sweet_reboot_fastboot=1 (patch 1640, default 1); there is no reboot/launchctl binary on the phone.
Evidence: pa sh '/var/local/bin/sweetctl reboot' 2026-11-30 22:41 -> fastboot devices: 0A061FDD4000DV fastboot

### L3 · 2026-12-06 12:42 · HK-05/antigravity · rtel13a (51F63D8C) · observed
Pixel 5 ABL decrements slot-retry-count even on temporary fastboot boot; when retry==1 before boot, ABL hits 0 (slot-unbootable:yes) and drops straight back to fastboot with no kernel panic. Reset fastboot --set-active=<slot> proactively when slot-retry-count <= 2.
Evidence: Observed across rdsp06g (23:28), rgpu16c (11:24), and rtr-0001 (12:28) in logs/journal.jsonl; fixed in phonelog.py slot-check (HK-05 15ad3255).
