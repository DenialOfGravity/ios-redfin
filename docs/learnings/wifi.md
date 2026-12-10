# Learnings: wifi

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn wifi --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-10 12:22 · NET-05/pi · rtr-0054 (C2B34BBA) · observed
WCN3990 production wlanmdsp.mbn (fw 0x33197fff) fatally crashes/deadlocks WMI+WLFW on HTT raw-mode (pkt_type=0) 802.11 data TX on a WMI_VDEV_TYPE_MONITOR vdev, takes 7.5-12.8 ms for VDEV_RESTART / 18.1-20.6 ms for STOP+START / 12.5-29.2 ms for WMI_START_SCAN off-channel switch, and delivers 0 raw HTT data frames on concurrent monitor vdev.
Evidence: NET-05 empirical probe on rtr-0053 & rtr-0054: pre-HTT liveness VDEV_RESTART got=1 st=0 -> H2T_TX_FRM pkt_type=0 on monitor vdev1 -> 0 TX completion, post-HTT liveness got=0 st=-999, WMI credit stall >10s + WLFW 0x22 timeout; VDEV_RESTART 2437/5220/5745 took 7493-12829us; monitor RX ch6/44/149 got 0 HTT raw data frames and 0 frames on ch149.
