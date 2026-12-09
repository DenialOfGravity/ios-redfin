# Learnings: usb

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn usb --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-11-30 22:39 · HK-tools/claude · rtel06b (67268D98) · observed
After 'fastboot reboot' into the flashed boot_a (rtel06b), Windows did not enumerate the phone's USB Ethernet at all (usbipd lists Sweet iOS only under Persisted); iOS was up on Wi-Fi and pa fell back to it. RAM boots of the same image had USB. Cause unknown (ABL normal boot vs fastboot boot USB state? cable?). Over Wi-Fi, pa klog's /dev/pmem reads time out and it then shows the OLD logs/klog.txt.
Evidence: pa status 2026-11-30 22:36 (Connected list without 1209:0001); pa klog -> 'read 0x101e4c0e0+8 failed (TimeoutExpired)' x3, lines from uptime 14000 s

### L2 · 2026-11-30 22:48 · HK-tools/claude · rtel06b (67268D98) · observed
Cause of L1: on a normal (non-fastboot) boot ABL leaves the DWC3 USB controller off, and sweet_usb.c only restarts a controller ABL left powered in device mode (comment at the top of its step 2). So boots of the flashed slot have no USB networking, replugging does not help; iOS is on Wi-Fi. To get USB: pa to-fastboot (uses sweetctl reboot over Wi-Fi when USB is down), then pa boot IMAGE.
Evidence: kern.sweet_usb_irqs/rx_frames/tx_frames = 0 on the flashed boot; bsd/dev/sweet_usb.c:147-158; sweetctl reboot -> fastboot -> pa boot rtel06b -> USB attached (journal 2026-11-30 22:41-22:47)

### L3 · 2026-12-09 09:24 · SYS-08/gemini · rsys08b (8CA1BDE7) · observed
SM7250 cold-boot DWC3 bring-up without QMP SS PHY requires QSCRATCH_GENERAL_CFG UTMI clock selection (PIPE_UTMI_CLK_DIS -> PIPE_UTMI_CLK_SEL|PIPE3_PHYSTATUS_SW -> clear DIS) after femto HS PHY init (hsphy@88e3000, L5A/L12A/L2A, GCC_QUSB2PHY_PRIM_BCR at GCC+0x12000, not sunfish 0x126000), or DCTL.CSFTRST hangs waiting for PIPE clock.
Evidence: rsys08b-cold (sweetusb=3, kern.uuid 8CA1BDE7-4FE9-3619-B92F-001E682163CE): GDSC 0x5022f001->0xf822f000 in 10 us, GENERAL_CFG 0x0000000d, CSFTRST 1 ms, ue0 192.168.7.2 up on first boot

### L4 · 2026-12-09 11:20 · SYS-10/gemini · rsys10b-cold (4CDD48C0) · observed
SM7250 QMP USB3-DP combo PHY (0x088e8000) cold-boot init requires clearing COM_RESET_OVRD_CTRL (0x001c) and COM_SW_RESET (0x0004) BEFORE writing PCS_POWER_DOWN_CONTROL (0x1c40=0x01) + PCS_CLAMP_ENABLE (0x1c8c=0x01); writing 0x1c40 before 0x001c leaves 0x1c40=0x00 and PCS_STATUS1 stuck at 0x68. Also PM7250B TYPEC_MISC_STATUS (0x150b) bit 0 = 1 (CC2) maps to USB3_DP_COM_TYPEC_CTRL=0x02 (LANE_A) on redfin, and 0 (CC1) maps to 0x03 (LANE_B).
Evidence: rsys10b-cold (sweetusb=3, kern.uuid 4CDD48C0-20E5-3087-ABF7-CE469CD1C21F): QMP SS PHY init ok after 840 us (ldoa9=0 cc=CC2 typec_ctrl=0x02 pcs_st1=0xa6), enumerated at 5000M USB 3.00
