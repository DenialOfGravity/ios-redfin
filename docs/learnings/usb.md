# Learnings: usb

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn usb --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-11-30 22:39 · HK-tools/claude · rtel06b (67268D98) · observed
After 'fastboot reboot' into the flashed boot_a (rtel06b), Windows did not enumerate the phone's USB Ethernet at all (usbipd lists Sweet iOS only under Persisted); iOS was up on Wi-Fi and pa fell back to it. RAM boots of the same image had USB. Cause unknown (ABL normal boot vs fastboot boot USB state? cable?). Over Wi-Fi, pa klog's /dev/pmem reads time out and it then shows the OLD logs/klog.txt.
Evidence: pa status 2026-11-30 22:36 (Connected list without 1209:0001); pa klog -> 'read 0x101e4c0e0+8 failed (TimeoutExpired)' x3, lines from uptime 14000 s

### L2 · 2026-11-30 22:48 · HK-tools/claude · rtel06b (67268D98) · observed
Cause of L1: on a normal (non-fastboot) boot ABL leaves the DWC3 USB controller off, and sweet_usb.c only restarts a controller ABL left powered in device mode (comment at the top of its step 2). So boots of the flashed slot have no USB networking, replugging does not help; iOS is on Wi-Fi. To get USB: pa to-fastboot (uses sweetctl reboot over Wi-Fi when USB is down), then pa boot IMAGE.
Evidence: kern.sweet_usb_irqs/rx_frames/tx_frames = 0 on the flashed boot; bsd/dev/sweet_usb.c:147-158; sweetctl reboot -> fastboot -> pa boot rtel06b -> USB attached (journal 2026-11-30 22:41-22:47)
