# Learnings: wifi

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn wifi --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-10 12:22 · NET-05/pi · rtr-0054 (C2B34BBA) · observed
WCN3990 production wlanmdsp.mbn (fw 0x33197fff) fatally crashes/deadlocks WMI+WLFW on HTT raw-mode (pkt_type=0) 802.11 data TX on a WMI_VDEV_TYPE_MONITOR vdev, takes 7.5-12.8 ms for VDEV_RESTART / 18.1-20.6 ms for STOP+START / 12.5-29.2 ms for WMI_START_SCAN off-channel switch, and delivers 0 raw HTT data frames on concurrent monitor vdev.
Evidence: NET-05 empirical probe on rtr-0053 & rtr-0054: pre-HTT liveness VDEV_RESTART got=1 st=0 -> H2T_TX_FRM pkt_type=0 on monitor vdev1 -> 0 TX completion, post-HTT liveness got=0 st=-999, WMI credit stall >10s + WLFW 0x22 timeout; VDEV_RESTART 2437/5220/5745 took 7493-12829us; monitor RX ch6/44/149 got 0 HTT raw data frames and 0 frames on ch149.

### L2 · 2026-12-14 21:56 · TEL-08/antigravity · rtel08m (1CF7C4F0) · observed
WCN3990 SoftAP (vdev 1) firmware rules: (1) create AP vdev 1 + self-peer once per WMI session and reuse across start/stop (VDEV_DELETE right after VDEV_STOP without waiting for EV_VDEV_STOPPED 0x5002 asserts wlan_vdev.c:wlan_vdev_create:905); (2) create client FW peer on Auth, wait for HTT_T2H_MSG_TYPE_PEER_MAP (0x03) before CMD_PEER_ASSOC, filter client rates to valid 802.11b/g/a rates (strip BSS membership selectors), and use ath10k AP PEER_ASSOC flags (AUTH|QOS|HT, no NEED_PTK_4WAY) to avoid ar_wal_peer.c:wal_peer_set_param:2072; (3) defer STA_ARRIVE 25 ms after queuing WMI AssocResp so hostapd HTT EAPOL M1 does not race ahead of AssocResp on the air.
Evidence: TEL-08 rtel08f..rtel08m live WCN3990 tests; commits d9220556, bbcd18a5, a634afc4

### L3 · 2026-12-14 21:56 · TEL-08/antigravity · rtel08m (1CF7C4F0) · observed
iOS 16.7 Personal Hotspot Apple80211 protocol (wifid + hostapd + misd): wifid calls set 25 (HOST_AP_MODE) on en0 then blocks in waiting-for-hostap until en0 posts event 30 (HOST_AP_STARTED), only after which wifid calls NETRBClientStartService -> misd (bridge100 + pdp_ip1 + bootpd + pfd NAT). On stop, en0 get 15 (OP_MODE) must drop bit 0x8 (HOSTAP -> 1) and en0 must post event 8 (MODE_CHANGED) alongside event 49 (RESET_INTERFACE) on ap1 so hostapd exits cleanly. STA_ARRIVE (event 12, mirrored to ap1+en0) must be <= MLEN (~64 B: MAC at +0x00, uint8 staNum at +0x08 for wifid/misd, RSNXE IE 244 or zeros at +0x10 so hostapd does not reject M2); STA_IE_LIST (ioctl 73) returns ONLY the RSN/WPA IE at +0x10; hostapd sends CCMP cipher=5 (map to WMI_CIPHER_CCMP=4).
Evidence: TEL-08 wifid/hostapd disassembly + rtel08g..rtel08m live verification (~30 Mbps); commits 9e57e5fb..af383ab4
