# Learnings: usb

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn usb --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-11-30 22:39 · HK-tools/claude · rtel06b (67268D98) · observed
After 'fastboot reboot' into the flashed boot_a (rtel06b), Windows did not enumerate the phone's USB Ethernet at all (usbipd lists Sweet iOS only under Persisted); iOS was up on Wi-Fi and pa fell back to it. RAM boots of the same image had USB. Cause unknown (ABL normal boot vs fastboot boot USB state? cable?). Over Wi-Fi, pa klog's /dev/pmem reads time out and it then shows the OLD logs/klog.txt.
Evidence: pa status 2026-11-30 22:36 (Connected list without 1209:0001); pa klog -> 'read 0x101e4c0e0+8 failed (TimeoutExpired)' x3, lines from uptime 14000 s
